#include "sample.h"

#include <cstring>
#include <vector>

namespace dcf_sample {

void Commands::init(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type) {
    check(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
    check(device->CreateCommandList(0, type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)),
          "CreateCommandList");
    end();
}

List* Commands::begin() {
    check(allocator->Reset(), "Allocator::Reset");
    check(list->Reset(allocator.Get(), nullptr), "CommandList::Reset");
    return list.Get();
}

void Commands::end() {
    check(list->Close(), "CommandList::Close");
}

void Queue::init(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type) {
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = type;
    check(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
    check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
    event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) throw std::runtime_error("CreateEvent failed");
}

void Queue::execute(const Commands& commands) {
    ID3D12CommandList* lists[] = {commands.list.Get()};
    queue->ExecuteCommandLists(1, lists);
}

void Queue::signal() {
    check(queue->Signal(fence.Get(), ++value), "Signal");
}

void Queue::waitFor(const Queue& other) {
    check(queue->Wait(other.fence.Get(), other.value), "Queue::Wait");
}

void Queue::drain() {
    signal();
    if (fence->GetCompletedValue() < value) {
        check(fence->SetEventOnCompletion(value, event), "SetEventOnCompletion");
        if (WaitForSingleObject(event, 30000) != WAIT_OBJECT_0)
            throw std::runtime_error("Timeout waiting for GPU work");
    }
    if (fence->GetCompletedValue() == UINT64_MAX)
        throw std::runtime_error("Device removed while waiting for GPU work");
}

void transition(List* list, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &barrier);
}

static Resource committed(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc, D3D12_HEAP_TYPE heap,
                          D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear = nullptr) {
    D3D12_HEAP_PROPERTIES props{};
    props.Type = heap;
    props.CreationNodeMask = props.VisibleNodeMask = 1;
    Resource resource;
    check(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, clear,
                                          IID_PPV_ARGS(&resource)), "CreateCommittedResource");
    return resource;
}

Resource buffer(ID3D12Device* device, UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    auto state = heap == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ :
                 heap == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST :
                                                    D3D12_RESOURCE_STATE_COMMON;
    return committed(device, desc, heap, state);
}

Resource texture(ID3D12Device* device, UINT size, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
                 D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE* clear) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = desc.Height = size;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = flags;
    return committed(device, desc, D3D12_HEAP_TYPE_DEFAULT, initial, clear);
}

void* mapUpload(ID3D12Resource* resource) {
    D3D12_RANGE noRead{};
    void* ptr = nullptr;
    check(resource->Map(0, &noRead, &ptr), "Map(upload)");
    return ptr;
}

ComPtr<ID3D12DescriptorHeap> makeHeap(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type,
                                     unsigned count, bool visible) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = type;
    desc.NumDescriptors = count;
    desc.Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ComPtr<ID3D12DescriptorHeap> heap;
    check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)), "CreateDescriptorHeap");
    return heap;
}

static ComPtr<IDXGIAdapter1> chooseAdapter(IDXGIFactory4* factory, bool warp) {
    ComPtr<IDXGIAdapter1> chosen;
    if (warp) {
        check(factory->EnumWarpAdapter(IID_PPV_ARGS(&chosen)), "EnumWarpAdapter");
        return chosen;
    }
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        HRESULT hr = factory->EnumAdapters1(i, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        check(hr, "EnumAdapters1");
        DXGI_ADAPTER_DESC1 desc{};
        check(adapter->GetDesc1(&desc), "GetDesc1");
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (desc.VendorId == 0x10de) return adapter;
        if (!chosen) chosen = adapter;
    }
    if (!chosen) throw std::runtime_error("No hardware adapter found, try --warp for offline tests");
    return chosen;
}

Graphics::Graphics(HWND hwnd, const Options& opt) {
    if (opt.debug) {
        ComPtr<ID3D12Debug> debug;
        check(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)), "D3D12GetDebugInterface");
        debug->EnableDebugLayer();
    }

    ComPtr<IDXGIFactory4> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
    auto adapter = chooseAdapter(factory.Get(), opt.warp);
    DXGI_ADAPTER_DESC1 desc{};
    check(adapter->GetDesc1(&desc), "GetDesc1");
    std::printf("[D3D12] Adapter: %ls (vendor 0x%04x)\n", desc.Description, desc.VendorId);
    check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)),
          "D3D12CreateDevice");
    if (opt.debug) check(device.As(&debugLog), "ID3D12InfoQueue");
    direct.init(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
    render.init(device.Get());

    DXGI_SWAP_CHAIN_DESC1 sc{};
    sc.Width = sc.Height = extent;
    sc.Format = colorFormat;
    sc.SampleDesc.Count = 1;
    sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc.BufferCount = backbufferCount;
    sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> swap;
    check(factory->CreateSwapChainForHwnd(direct.queue.Get(), hwnd, &sc, nullptr, nullptr, &swap),
          "CreateSwapChainForHwnd");
    check(swap.As(&chain), "IDXGISwapChain3");
    check(factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER), "MakeWindowAssociation");

    // The third descriptor is the additional render target of the advanced scene.
    rtvHeap = makeHeap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, backbufferCount + 1);
    rtvStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (UINT i = 0; i < backbufferCount; ++i) {
        check(chain->GetBuffer(i, IID_PPV_ARGS(&back[i])), "GetBuffer");
        device->CreateRenderTargetView(back[i].Get(), nullptr, rtv(i));
    }
    if (opt.verify) read.init(device.Get());
}

D3D12_CPU_DESCRIPTOR_HANDLE Graphics::rtv(UINT index) const {
    auto handle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(index) * rtvStride;
    return handle;
}

void Graphics::verify(std::string_view scene, UINT index, ID3D12Resource* secondTarget,
                      ID3D12Resource* depth, unsigned frame) {
    // Readback is opt-in. The normal capture workload never creates a verification copy.
    ID3D12Resource* targets[] = {back[index].Get(), secondTarget, depth};
    const D3D12_RESOURCE_STATES original[] = {D3D12_RESOURCE_STATE_PRESENT,
        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_DEPTH_WRITE};
    const UINT count = secondTarget ? 3 : 1;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout[3]{};
    UINT64 total = 0;
    for (UINT i = 0; i < count; ++i) {
        const auto desc = targets[i]->GetDesc();
        device->GetCopyableFootprints(&desc, 0, 1, total, &layout[i], nullptr, nullptr, nullptr);
        total = layout[i].Offset + UINT64(layout[i].Footprint.RowPitch) * extent;
    }
    if (!readback) readback = buffer(device.Get(), total, D3D12_HEAP_TYPE_READBACK);
    List* list = read.begin();
    for (UINT i = 0; i < count; ++i) {
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = targets[i];
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = layout[i];
        transition(list, targets[i], original[i], D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        transition(list, targets[i], D3D12_RESOURCE_STATE_COPY_SOURCE, original[i]);
    }
    read.end();
    direct.execute(read);
    direct.drain();

    D3D12_RANGE range{0, static_cast<SIZE_T>(total)};
    void* start = nullptr;
    check(readback->Map(0, &range, &start), "Map(readback)");
    auto pixel = [&](UINT i, unsigned x, unsigned y) {
        return static_cast<const uint8_t*>(start) + layout[i].Offset +
               y * layout[i].Footprint.RowPitch + 4 * x;
    };
    bool valid = verifyPixels(scene, extent, extent, [&](unsigned x, unsigned y) {
        auto p = pixel(0, x, y);
        return std::array<float,4>{p[0]/255.f, p[1]/255.f, p[2]/255.f, p[3]/255.f};
    });
    if (secondTarget) {
        auto depthAt = [&](unsigned x, unsigned y) {
            float z;
            std::memcpy(&z, pixel(2, x, y), sizeof(z));
            return z;
        };
        // MRT1 stores inverse RGB. Dynamic vertices shift a foreground edge across x=68.
        const uint8_t* auxiliary = pixel(1, 144, 256);
        if (auxiliary[0] != 31 || auxiliary[1] != 175 || auxiliary[2] != 207 ||
            depthAt(204, 256) != 0.25f || depthAt(256, 256) != 0.75f ||
            depthAt(2, 2) != 1.f || depthAt(68, 256) != ((frame & 1) ? 1.f : 0.25f)) {
            std::fprintf(stderr, "[FAIL] MRT, depth or dynamic vertex mismatch at frame %u\n", frame);
            valid = false;
        }
    }
    D3D12_RANGE noWrite{};
    readback->Unmap(0, &noWrite);
    if (!valid) throw std::runtime_error("Pixel verification failed");
}

void Graphics::checkMessages() {
    if (!debugLog) return;
    bool error = false;
    const UINT64 count = debugLog->GetNumStoredMessages();
    for (UINT64 i = 0; i < count; ++i) {
        SIZE_T size = 0;
        check(debugLog->GetMessage(i, nullptr, &size), "GetMessageSize");
        std::vector<BYTE> bytes(size);
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
        check(debugLog->GetMessage(i, msg, &size), "GetMessage");
        if (msg->Severity <= D3D12_MESSAGE_SEVERITY_WARNING)
            std::fprintf(stderr, "[D3D12] %s\n", msg->pDescription);
        if (msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) error = true;
    }
    debugLog->ClearStoredMessages();
    if (error) throw std::runtime_error("D3D12 debug layer reported an error");
}

} // namespace dcf_sample

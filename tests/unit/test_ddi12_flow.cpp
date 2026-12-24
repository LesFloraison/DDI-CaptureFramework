// Synthetic DDI inputs, real adapter observers, IPC and RDC sink. Does not attach
// to a physical driver and is not evidence of successful hardware interception.
#include "capture/ddi12_headers.h"
#include "capture/ddi12_adapter.h"
#include "capture/ipc_client.h"
#include "capture/ring_client.h"
#include "ctl/ring_sink.h"
#include "rdc/rdc_writer.h"
#include "../d3d12_samples/scene_data.h"
#include "../../third_party/lz4/lz4.h"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <span>
#include <stdexcept>
#include <type_traits>

namespace {
using Microsoft::WRL::ComPtr;
using Adapter = D3D12DDI_ADAPTERFUNCS;
using Device = D3D12DDI_DEVICE_FUNCS_CORE_0109;
using List = D3D12DDI_COMMAND_LIST_FUNCS_3D_0108;
using Queue = D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001;

#define REQUIRE(expr) do { if (!(expr)) throw std::runtime_error( \
    std::string("line ") + std::to_string(__LINE__) + ": " #expr); } while (0)

template<class T>
T readAt(std::span<const char> bytes, size_t offset) {
    REQUIRE(offset <= bytes.size() && bytes.size() - offset >= sizeof(T));
    T v{};
    std::memcpy(&v, bytes.data() + offset, sizeof(T));
    return v;
}

// Check each version on the wire. The final color alone would not expose a
// submission that had been dropped, duplicated or changed by a later Reset.
void checkSubmissions(std::span<const char> stream, std::span<const UINT> instances,
                      std::span<const uint8_t> expectedBC1) {
    constexpr UINT execute = 1028, close = 1033, reset = 1034, draw = 1041;
    constexpr UINT contents = 3, srv = 1021, copyTexture = 1046;
    UINT64 textureId = 0, srvId = 0;
    std::set<UINT64> unique;
    UINT64 pending = 0;
    size_t submitted = 0;
    bool recording = false, drew = false;
    while (!stream.empty()) {
        const UINT control = readAt<UINT>(stream, 0);
        size_t pos = 4;
        REQUIRE((control & dcf::kChunkFlag_Callstack) == 0);
        if (control & dcf::kChunkFlag_ThreadID) pos += 8;
        if (control & dcf::kChunkFlag_Duration) pos += 8;
        if (control & dcf::kChunkFlag_Timestamp) pos += 8;
        const bool wide = control & dcf::kChunkFlag_64BitSize;
        const UINT64 length = wide ? readAt<UINT64>(stream, pos) : readAt<UINT>(stream, pos);
        pos += wide ? 8 : 4;
        REQUIRE(length <= stream.size() - pos);
        auto payload = stream.subspan(pos, length);
        switch (control & 0xffff) {
        case contents:
            // ResourceId, type, subresource array, sparse flag, size, byte buffer.
            if (!expectedBC1.empty() && readAt<UINT64>(payload, 25) == expectedBC1.size()) {
                REQUIRE(!textureId && readAt<UINT64>(payload, 33) == expectedBC1.size());
                textureId = readAt<UINT64>(payload, 0);
                constexpr size_t mask = dcf::kRdcChunkAlignment - 1;
                const auto start = ((pos + 41 + mask) & ~mask) - pos;
                REQUIRE(start + expectedBC1.size() <= payload.size());
                REQUIRE(std::memcmp(payload.data() + start, expectedBC1.data(), expectedBC1.size()) == 0);
            }
            break;
        case srv:
            if (!expectedBC1.empty()) {
                REQUIRE(readAt<UINT>(payload, 24) == DXGI_FORMAT_BC1_UNORM);
                REQUIRE(readAt<UINT>(payload, 40) == 5);
                srvId = readAt<UINT64>(payload, 16);
            }
            break;
        case copyTexture:
            REQUIRE(expectedBC1.empty()); // The upload was submitted before capture.
            break;
        case reset:
            REQUIRE(!recording && !pending);
            recording = true;
            drew = false;
            break;
        case draw:
            REQUIRE(recording && !drew && submitted < instances.size());
            REQUIRE(readAt<UINT>(payload, 8) == 3);
            REQUIRE(readAt<UINT>(payload, 12) == instances[submitted]);
            drew = true;
            break;
        case close:
            REQUIRE(recording && drew);
            recording = false;
            pending = readAt<UINT64>(payload, 8);
            REQUIRE(pending && unique.insert(pending).second);
            break;
        case execute:
            REQUIRE(!recording && pending);
            REQUIRE(readAt<UINT>(payload, 8) == 1 && readAt<UINT64>(payload, 12) == 1);
            REQUIRE(readAt<UINT64>(payload, 20) == pending);
            pending = 0;
            ++submitted;
            break;
        }
        constexpr size_t mask = dcf::kRdcChunkAlignment - 1;
        const size_t next = (pos + length + mask) & ~mask;
        REQUIRE(next <= stream.size());
        stream = stream.subspan(next);
    }
    REQUIRE(submitted == instances.size() && !recording && !pending);
    if (!expectedBC1.empty()) REQUIRE(textureId && srvId == textureId);
}

struct TestHost {
    HANDLE mapping{};
    dcf_drv::DcfSharedControl* ctl{};
    dcf_ctl::CaptureRingSink sink;
    std::filesystem::path directory = std::filesystem::current_path() / L"test_ddi12_flow_output";

    void start() {
        // Never disturb a real controller, or another test using the named data ring.
        mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                     sizeof(*ctl), dcf_drv::kSharedMemName);
        REQUIRE(mapping && GetLastError() != ERROR_ALREADY_EXISTS);
        HANDLE existing = OpenFileMappingW(FILE_MAP_READ, FALSE, dcf_drv::kDataRingMemName);
        if (existing) {
            CloseHandle(existing);
            throw std::runtime_error("DCF ring already in use");
        }
        REQUIRE(GetLastError() == ERROR_FILE_NOT_FOUND);
        ctl = static_cast<dcf_drv::DcfSharedControl*>(
            MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(*ctl)));
        REQUIRE(ctl);
        std::filesystem::create_directories(directory);
        REQUIRE(directory.native().size() + 80 < dcf_drv::kMaxPathLen);
        wcscpy_s(ctl->captureDir, directory.c_str());
        ctl->version = dcf_drv::kSharedVersion;
        ctl->structSize = sizeof(*ctl);
        ctl->logLevel = 3;
        // Leave target selection disabled, as this test supplies its own adapter.
        ctl->magic = dcf_drv::kSharedMagic;
        REQUIRE(sink.Start(ctl));
    }

    ~TestHost() {
        dcf::RingStreamClient::Get().Shutdown();
        dcf::CaptureIpcClient::Get().Shutdown();
        sink.Stop();
        if (ctl) UnmapViewOfFile(ctl);
        if (mapping) CloseHandle(mapping);
    }

    void verifyFile(const dcf_drv::ActiveProcessEntry& entry, LONG count,
                    std::initializer_list<UINT> instances, std::span<const uint8_t> expectedBC1 = {}) const {
        REQUIRE(entry.captureState == dcf_drv::CAP_IDLE && entry.captureCount == count);
        const std::filesystem::path output(entry.lastCapturePath);
        REQUIRE(output.parent_path() == directory);
        std::ifstream input(output, std::ios::binary);
        std::array<char, 128> header{};
        REQUIRE(input.read(header.data(), header.size()));
        REQUIRE(std::memcmp(header.data(), "RDOC", 4) == 0);
        REQUIRE(readAt<UINT>(header, 48) == dcf::kRdcDriver_D3D12);
        REQUIRE(std::memcmp(header.data() + 53, "D3D12", 6) == 0);
        const size_t section = readAt<UINT>(header, 12);
        REQUIRE(readAt<UINT64>(header, section + 24) == 0x20);
        REQUIRE(readAt<UINT>(header, section + 32) == dcf::kRdcSectionFlag_LZ4Compressed);
        const auto bytes = readAt<UINT64>(header, section + 16);
        const auto nameSize = readAt<UINT>(header, section + 36);
        // This small fixture must fit in one 1 MiB LZ4 block.
        REQUIRE(bytes > 1024 && bytes <= 1024 * 1024);
        input.seekg(section + 40 + nameSize);
        int compressed = 0;
        REQUIRE(input.read(reinterpret_cast<char*>(&compressed), sizeof(compressed)));
        REQUIRE(compressed > 0 && compressed <= LZ4_compressBound(static_cast<int>(bytes)));
        std::vector<char> block(compressed), raw(bytes);
        REQUIRE(input.read(block.data(), compressed));
        REQUIRE(LZ4_decompress_safe(block.data(), raw.data(), compressed, static_cast<int>(bytes))
                == static_cast<int>(bytes));
        checkSubmissions(raw, {instances.begin(), instances.size()}, expectedBC1);
        std::printf("[OK] Synthetic DDI12 triangle RDC (%zu submits): %ls\n", instances.size(), output.c_str());
    }
};

// The simulated driver returns S_OK and leaves the caller's pre-filled tables
// unchanged. Special callbacks provide data that the observers need to read.
template<class R, class... Args>
R APIENTRY pass(Args...) {
    if constexpr (!std::is_void_v<R>) return R{};
}

constexpr UINT version = 110u << 16;
constexpr DXGI_FORMAT colorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr auto& triangle = dcf_sample::tri;
constexpr auto& source = dcf_sample::shaders;

ComPtr<ID3DBlob> compile(const char* entry, const char* profile, const char* hlsl = source) {
    ComPtr<ID3DBlob> code;
    REQUIRE(SUCCEEDED(D3DCompile(hlsl, std::strlen(hlsl), nullptr, nullptr, nullptr,
                                entry, profile, 0, 0, &code, nullptr)));
    return code;
}

struct DrawFixture {
    Adapter adapter{};
    Device dev{};
    Queue queue{};
    List cmd{};
    // Driver handles are unique addresses, never runtime handles or real GPU addresses.
    int ids[22]{};
    D3D12DDI_HADAPTER a{&ids[0]};
    D3D12DDI_HDEVICE d{&ids[1]};
    D3D12DDI_HCOMMANDQUEUE q{&ids[2]};
    D3D12DDI_HCOMMANDLIST l{&ids[3]};
    D3D12DDI_HROOTSIGNATURE root{&ids[4]};
    D3D12DDI_HPIPELINESTATE pipeline{&ids[5]};
    D3D12DDI_HRESOURCE backbuffer{&ids[6]}, vb{&ids[7]};
    D3D12DDI_CPU_DESCRIPTOR_HANDLE target{};
    D3D12DDI_VERTEX_BUFFER_VIEW vertexView{};
    std::array<uint8_t, sizeof(triangle)> upload{};

    void setup() {
        adapter.pfnCalcPrivateDeviceSize = [](D3D12DDI_HADAPTER, const D3D12DDIARG_CALCPRIVATEDEVICESIZE*) {
            return SIZE_T{64};
        };
        adapter.pfnCreateDevice = pass;
        adapter.pfnCloseAdapter = pass;
        adapter.pfnFillDDITable = pass;
        adapter.pfnDestroyDevice = pass;
        D3D12DDIARG_OPENADAPTER open{};
        open.hAdapter = a;
        open.pAdapterFuncs = &adapter;
        REQUIRE(dcf::AttachAdapter12(&open));
        D3D12DDIARG_CALCPRIVATEDEVICESIZE sizes{};
        sizes.Interface = D3D12DDI_INTERFACE_VERSION_R8;
        sizes.Version = 999u << 16;
        List unknown{};
        unknown.pfnDrawInstanced = pass;
        const auto original = unknown.pfnDrawInstanced;
        auto checkPassThrough = [&](SIZE_T tableSize) {
            REQUIRE(adapter.pfnCalcPrivateDeviceSize(a, &sizes) == 64);
            REQUIRE(SUCCEEDED(adapter.pfnFillDDITable(a, D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D,
                                                       &unknown, tableSize, 0, {})));
            REQUIRE(unknown.pfnDrawInstanced == original);
        };
        checkPassThrough(sizeof(unknown));
        sizes.Version = version;
        checkPassThrough(sizeof(unknown) - 1);

        dev.pfnCreateCommandQueue = pass;
        dev.pfnCreateCommandList = pass;
        dev.pfnCreateRootSignature = pass;
        dev.pfnCreateVertexShader = pass;
        dev.pfnCreatePixelShader = pass;
        dev.pfnCreateRasterizerState = pass;
        dev.pfnCreateBlendState = pass;
        dev.pfnCreateDepthStencilState = pass;
        dev.pfnCreateElementLayout = pass;
        dev.pfnCreatePipelineState = pass;
        dev.pfnCreateHeapAndResource = pass;
        dev.pfnOpenHeapAndResource = pass;
        dev.pfnCreateDescriptorHeap = pass;
        dev.pfnCreateRenderTargetView = pass;
        dev.pfnCreateShaderResourceView = pass;
        dev.pfnGetCPUDescriptorHandleForHeapStart = [](D3D12DDI_HDEVICE, D3D12DDI_HDESCRIPTORHEAP heap) {
            return D3D12DDI_CPU_DESCRIPTOR_HANDLE{reinterpret_cast<SIZE_T>(heap.pDrvPrivate)};
        };
        dev.pfnGetGPUDescriptorHandleForHeapStart = [](D3D12DDI_HDEVICE, D3D12DDI_HDESCRIPTORHEAP) {
            return D3D12DDI_GPU_DESCRIPTOR_HANDLE{0x4000};
        };
        dev.pfnGetDescriptorSizeInBytes = [](D3D12DDI_HDEVICE, D3D12DDI_DESCRIPTOR_HEAP_TYPE) {
            return UINT{32};
        };
        dev.pfnCheckResourceVirtualAddress = [](D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE) {
            return D3D12DDI_GPU_VIRTUAL_ADDRESS{0x20000};
        };
        dev.pfnMapHeap = [](D3D12DDI_HDEVICE, D3D12DDI_HHEAP heap, void** mem) {
            *mem = heap.pDrvPrivate;
            return S_OK;
        };
        dev.pfnUnmapHeap = pass;
        queue.pfnExecuteCommandLists = pass;
        cmd.pfnCloseCommandList = pass;
        cmd.pfnResetCommandList = pass;
        cmd.pfnResourceBarrier = pass;
        cmd.pfnResourceCopy = pass;
        cmd.pfnCopyTextureRegion = pass;
        cmd.pfnSetDescriptorHeaps = pass;
        cmd.pfnSetGraphicsRootDescriptorTable = pass;
        cmd.pfnSetPipelineState = pass;
        cmd.pfnSetGraphicsRootSignature = pass;
        cmd.pfnClearRenderTargetView = pass;
        cmd.pfnOMSetRenderTargets = pass;
        cmd.pfnRsSetViewports = pass;
        cmd.pfnRsSetScissorRects = pass;
        cmd.pfnIASetVertexBuffers = pass;
        cmd.pfnIaSetTopology = pass;
        cmd.pfnDrawInstanced = pass;
        cmd.pfnPresent = pass;

        REQUIRE(adapter.pfnCalcPrivateDeviceSize(a, &sizes) == 64);
        auto fill = [&](D3D12DDI_TABLE_TYPE type, auto& table) {
            REQUIRE(SUCCEEDED(adapter.pfnFillDDITable(a, type, &table, sizeof(table), 0, {})));
        };
        fill(D3D12DDI_TABLE_TYPE_DEVICE_CORE, dev);
        fill(D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, cmd);
        fill(D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D, queue);
        REQUIRE(cmd.pfnDrawInstanced != original);
        D3D12DDIARG_CREATEDEVICE_0003 create{};
        create.Interface = sizes.Interface;
        create.Version = sizes.Version;
        create.hDrvDevice = d;
        REQUIRE(SUCCEEDED(adapter.pfnCreateDevice(a, &create)));
        D3D12DDIARG_CREATECOMMANDQUEUE_0050 queueArgs{};
        queueArgs.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D;
        REQUIRE(SUCCEEDED(dev.pfnCreateCommandQueue(d, &queueArgs, q, {})));
        D3D12DDIARG_CREATE_COMMAND_LIST_0040 listArgs{};
        listArgs.QueueFlags = queueArgs.QueueFlags;
        REQUIRE(SUCCEEDED(dev.pfnCreateCommandList(d, &listArgs, l, {})));
    }

    void createPipeline(bool textured = false) {
        D3D12DDI_ROOT_SIGNATURE_0100 signature{};
        signature.Flags = D3D12DDI_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        D3D12DDI_DESCRIPTOR_RANGE_0013 range{};
        D3D12DDI_ROOT_PARAMETER_0013 parameter{};
        if (textured) {
            range.RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV;
            range.NumDescriptors = 1;
            parameter.ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            parameter.DescriptorTable = {1, &range};
            signature.NumParameters = 1;
            signature.pRootParameters = &parameter;
        }
        D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 rootArgs{};
        rootArgs.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_2;
        rootArgs.pRootSignature_1_2 = &signature;
        REQUIRE(SUCCEEDED(dev.pfnCreateRootSignature(d, &rootArgs, root)));
        D3D12DDIARG_CREATE_PIPELINE_STATE_0099 pso{};
        pso.hRootSignature = root;
        pso.hVertexShader = {&ids[8]};
        pso.hPixelShader = {&ids[9]};
        pso.hBlendState = {&ids[10]};
        pso.hDepthStencilState = {&ids[11]};
        pso.hRasterizerState = {&ids[12]};
        pso.hElementLayout = {&ids[13]};
        pso.PrimitiveTopologyType = D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.SampleMask = UINT_MAX;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = colorFormat;
        pso.SampleDesc.Count = 1;
        D3D12DDIARG_CREATE_SHADER_0026 shader{};
        shader.hRootSignature = root;
        auto vs = compile("TriangleVS", "vs_5_0");
        auto ps = textured ? compile("main", "ps_5_0", R"(
            Texture2D image : register(t0);
            float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
                return image.Load(int3(0, 0, min(4, int(uv.x * 5))));
            })") : compile("TrianglePS", "ps_5_0");
        shader.pShaderCode = static_cast<const UINT*>(vs->GetBufferPointer());
        dev.pfnCreateVertexShader(d, &shader, pso.hVertexShader);
        shader.pShaderCode = static_cast<const UINT*>(ps->GetBufferPointer());
        dev.pfnCreatePixelShader(d, &shader, pso.hPixelShader);
        D3D12DDI_BLEND_DESC_0010 blend{};
        blend.RenderTarget[0] = {
            FALSE, FALSE, D3D12DDI_BLEND_ONE, D3D12DDI_BLEND_ZERO, D3D12DDI_BLEND_OP_ADD,
            D3D12DDI_BLEND_ONE, D3D12DDI_BLEND_ZERO, D3D12DDI_BLEND_OP_ADD, D3D12DDI_LOGIC_OP_NOOP, 15
        };
        dev.pfnCreateBlendState(d, &blend, pso.hBlendState);
        D3D12DDI_DEPTH_STENCIL_DESC_0095 depth{};
        depth.DepthFunc = D3D12DDI_COMPARISON_FUNC_LESS;
        dev.pfnCreateDepthStencilState(d, &depth, pso.hDepthStencilState);
        D3D12DDI_RASTERIZER_DESC_0102 raster{};
        raster.FillMode = D3D12DDI_FILL_MODE_SOLID;
        raster.CullMode = D3D12DDI_CULL_MODE_BACK;
        raster.DepthClipEnable = TRUE;
        dev.pfnCreateRasterizerState(d, &raster, pso.hRasterizerState);
        D3D12DDIARG_INPUT_ELEMENT_DESC elements[2]{};
        elements[0].Format = DXGI_FORMAT_R32G32B32_FLOAT;
        elements[1].Format = DXGI_FORMAT_R32G32_FLOAT;
        elements[1].AlignedByteOffset = 12;
        elements[1].InputRegister = 1;
        D3D12DDIARG_CREATEELEMENTLAYOUT_0010 layout{};
        layout.NumElements = 2;
        layout.pVertexElements = elements;
        dev.pfnCreateElementLayout(d, &layout, pso.hElementLayout);
        REQUIRE(SUCCEEDED(dev.pfnCreatePipelineState(d, &pso, pipeline, {})));
    }

    void createSurface(D3D12DDI_HHEAP allocation, D3D12DDI_HRESOURCE resource) {
        D3D12DDIARG_CREATEHEAP_0001 heap{};
        heap.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
        heap.ByteSize = 512 * 512 * 4;
        D3D12DDIARG_CREATERESOURCE_0109 surface{};
        surface.ResourceType = D3D12DDI_RT_TEXTURE2D;
        surface.Width = surface.Height = 512;
        surface.DepthOrArraySize = surface.MipLevels = 1;
        surface.SampleDesc.Count = 1;
        surface.Format = colorFormat;
        surface.Flags = D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET;
        surface.InitialBarrierLayout = D3D12DDI_BARRIER_LAYOUT_COMMON;
        REQUIRE(SUCCEEDED(dev.pfnCreateHeapAndResource(d, &heap, allocation, {}, &surface,
                                                       nullptr, {}, resource)));
    }

    void createResources() {
        createSurface({&ids[14]}, backbuffer);
        D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 descriptors{};
        descriptors.Type = D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV;
        descriptors.NumDescriptors = 1;
        D3D12DDI_HDESCRIPTORHEAP descriptorHeap{&ids[15]};
        REQUIRE(SUCCEEDED(dev.pfnCreateDescriptorHeap(d, &descriptors, descriptorHeap)));
        REQUIRE(dev.pfnGetDescriptorSizeInBytes(d, descriptors.Type) == 32);
        target = dev.pfnGetCPUDescriptorHandleForHeapStart(d, descriptorHeap);
        D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 rtv{};
        rtv.Format = colorFormat;
        rtv.hDrvResource = backbuffer;
        rtv.ResourceDimension = D3D12DDI_RD_TEXTURE2D;
        rtv.Tex2D.ArraySize = 1;
        dev.pfnCreateRenderTargetView(d, &rtv, target);

        D3D12DDIARG_CREATEHEAP_0001 heap{};
        heap.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE;
        heap.ByteSize = upload.size();
        D3D12DDI_HHEAP vbHeap{upload.data()};
        D3D12DDIARG_CREATERESOURCE_0109 buffer{};
        buffer.ResourceType = D3D12DDI_RT_BUFFER;
        buffer.Width = heap.ByteSize;
        buffer.Height = buffer.SampleDesc.Count = 1;
        buffer.DepthOrArraySize = buffer.MipLevels = 1;
        buffer.Layout = D3D12DDI_TL_ROW_MAJOR;
        buffer.InitialBarrierLayout = D3D12DDI_BARRIER_LAYOUT_GENERIC_READ;
        REQUIRE(SUCCEEDED(dev.pfnCreateHeapAndResource(d, &heap, vbHeap, {}, &buffer, nullptr, {}, vb)));
        vertexView = {dev.pfnCheckResourceVirtualAddress(d, vb), sizeof(triangle), sizeof(triangle[0])};
        void* ptr = nullptr;
        REQUIRE(SUCCEEDED(dev.pfnMapHeap(d, vbHeap, &ptr)) && ptr);
        std::memcpy(ptr, triangle, sizeof(triangle));
        dev.pfnUnmapHeap(d, vbHeap);
    }

    void record(UINT instances = 1, D3D12DDI_HDESCRIPTORHEAP srvHeap = {}) {
        D3D12DDIARG_RESETCOMMANDLIST_0040 reset{};
        cmd.pfnResetCommandList(l, &reset);
        D3D12DDIARG_RESOURCE_BARRIER_0022 barrier{};
        barrier.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {backbuffer, UINT_MAX, D3D12DDI_RESOURCE_STATE_COMMON,
                              D3D12DDI_RESOURCE_STATE_RENDER_TARGET};
        cmd.pfnResourceBarrier(l, 1, &barrier);
        cmd.pfnClearRenderTargetView(l, target, dcf_sample::background, 0, nullptr);
        cmd.pfnSetGraphicsRootSignature(l, root);
        cmd.pfnSetPipelineState(l, pipeline);
        if (srvHeap.pDrvPrivate) {
            cmd.pfnSetDescriptorHeaps(l, 1, &srvHeap);
            cmd.pfnSetGraphicsRootDescriptorTable(l, 0, dev.pfnGetGPUDescriptorHandleForHeapStart(d, srvHeap));
        }
        D3D12DDI_VIEWPORT viewport{0, 0, 512, 512, 0, 1};
        RECT scissor{0, 0, 512, 512};
        cmd.pfnRsSetViewports(l, 1, &viewport);
        cmd.pfnRsSetScissorRects(l, 1, &scissor);
        cmd.pfnOMSetRenderTargets(l, 1, &target, FALSE, nullptr);
        cmd.pfnIASetVertexBuffers(l, 0, 1, &vertexView);
        cmd.pfnIaSetTopology(l, D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmd.pfnDrawInstanced(l, 3, instances, 0, 0);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        cmd.pfnResourceBarrier(l, 1, &barrier);
        cmd.pfnCloseCommandList(l);
    }

    void present() {
        D3D12DDI_ARG_PRESENTSURFACE surface{backbuffer, 0};
        D3D12DDIARG_PRESENT_0001 present{};
        present.SurfacesToPresent = 1;
        present.phSurfacesToPresent = &surface;
        D3D12DDI_PRESENT_0051 output{};
        cmd.pfnPresent(l, q, &present, &output, nullptr, nullptr);
    }
};

void checkBC1Mips(TestHost& host) {
    DrawFixture sample;
    sample.setup();
    sample.createPipeline(true);
    sample.createResources();
    // Simulate the observed physical DDI footprints of a 16x12 BC1 texture.
    // Physical extents are already rounded to 4x4 texels. Logical sizes are
    // 16x12, 8x6, 4x3, 2x1, 1x1. Each block contributes exactly eight bytes.
    struct Mip { UINT width, height, srcOffset, dstOffset; };
    constexpr Mip levels[] = {
        {16,12,  512,   0}, {8,8, 2048,1024}, {4,4, 3072,1536},
        { 4, 4, 3584,2048}, {4,4, 4096,2560}
    };
    constexpr UINT srcPitch = 512, dstPitch = 256;
    std::array<uint8_t,4608> upload{};
    std::array<uint8_t,3072> expected{};
    auto& dev = sample.dev;
    D3D12DDI_HRESOURCE buffer{&sample.ids[16]}, texture{&sample.ids[17]};
    D3D12DDI_HHEAP staging{upload.data()};
    D3D12DDIARG_CREATEHEAP_0001 heap{};
    heap.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE;
    heap.ByteSize = upload.size();
    D3D12DDIARG_CREATERESOURCE_0109 desc{};
    desc.ResourceType = D3D12DDI_RT_BUFFER;
    desc.Width = upload.size();
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12DDI_TL_ROW_MAJOR;
    desc.InitialBarrierLayout = D3D12DDI_BARRIER_LAYOUT_GENERIC_READ;
    REQUIRE(SUCCEEDED(dev.pfnCreateHeapAndResource(sample.d, &heap, staging, {}, &desc, nullptr, {}, buffer)));
    void* mapped = nullptr;
    REQUIRE(SUCCEEDED(dev.pfnMapHeap(sample.d, staging, &mapped)) && mapped == upload.data());
    upload.fill(0xe7); // Padding must never leak into the repacked rows.
    for (UINT mip = 0; mip < std::size(levels); ++mip) {
        auto& m = levels[mip];
        for (UINT y = 0; y < m.height / 4; ++y) {
            for (UINT x = 0; x < m.width / 4 * 8; ++x) {
                auto value = static_cast<uint8_t>(1 + mip * 37 + y * 32 + x);
                upload[m.srcOffset + y * srcPitch + x] = value;
                expected[m.dstOffset + y * dstPitch + x] = value;
            }
        }
    }
    dev.pfnUnmapHeap(sample.d, staging);
    heap.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
    heap.ByteSize = 65536;
    desc = {};
    desc.ResourceType = D3D12DDI_RT_TEXTURE2D;
    desc.Format = DXGI_FORMAT_BC1_UNORM;
    desc.Width = 16;
    desc.Height = 12;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = static_cast<UINT16>(std::size(levels));
    desc.SampleDesc.Count = 1;
    desc.InitialBarrierLayout = D3D12DDI_BARRIER_LAYOUT_COPY_DEST;
    REQUIRE(SUCCEEDED(dev.pfnCreateHeapAndResource(sample.d, &heap, {&sample.ids[18]}, {},
                                                  &desc, nullptr, {}, texture)));
    D3D12DDIARG_RESETCOMMANDLIST_0040 reset{};
    sample.cmd.pfnResetCommandList(sample.l, &reset);
    for (UINT mip = 0; mip < std::size(levels); ++mip) {
        auto& m = levels[mip];
        D3D12DDIARG_BUFFER_PLACEMENT src{}, dst{};
        src.BaseAddress.UMD = {buffer, m.srcOffset};
        dst.BaseAddress.UMD = {texture, mip};
        D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT layout{
            desc.Format, m.width, m.height, 1, srcPitch, srcPitch * (m.height / 4)};
        sample.cmd.pfnCopyTextureRegion(sample.l, &dst, {D3D12DDI_RL_SELECT_SUBRESOURCE, nullptr},
            0, 0, 0, &src, {D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED, &layout}, nullptr);
    }
    D3D12DDIARG_RESOURCE_BARRIER_0022 barrier{};
    barrier.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {texture, UINT_MAX, D3D12DDI_RESOURCE_STATE_COPY_DEST,
                          D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    sample.cmd.pfnResourceBarrier(sample.l, 1, &barrier);
    sample.cmd.pfnCloseCommandList(sample.l);
    sample.queue.pfnExecuteCommandLists(sample.q, 1, &sample.l);
    sample.present();

    D3D12DDI_HDESCRIPTORHEAP srvHeap{&sample.ids[19]};
    D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 descriptors{};
    descriptors.Type = D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    descriptors.NumDescriptors = 1;
    descriptors.Flags = D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    REQUIRE(SUCCEEDED(dev.pfnCreateDescriptorHeap(sample.d, &descriptors, srvHeap)));
    REQUIRE(dev.pfnGetDescriptorSizeInBytes(sample.d, descriptors.Type) == 32);
    D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 srv{};
    srv.hDrvResource = texture;
    srv.Format = desc.Format;
    srv.ResourceDimension = D3D12DDI_RD_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Tex2D.ArraySize = 1;
    srv.Tex2D.MipLevels = desc.MipLevels;
    dev.pfnCreateShaderResourceView(sample.d, &srv, dev.pfnGetCPUDescriptorHandleForHeapStart(sample.d, srvHeap));
    auto& entry = host.ctl->procs[0];
    const auto prior = entry.captureCount;
    InterlockedExchange(&entry.triggerApi, 12);
    InterlockedIncrement(&entry.triggerSeq);
    sample.present();
    REQUIRE(entry.captureState == dcf_drv::CAP_RECORDING);
    sample.record(1, srvHeap);
    sample.queue.pfnExecuteCommandLists(sample.q, 1, &sample.l);
    sample.present();
    host.verifyFile(entry, prior + 1, {1}, expected);
    sample.adapter.pfnDestroyDevice(sample.d);
    REQUIRE(SUCCEEDED(sample.adapter.pfnCloseAdapter(sample.a)));
}

void checkHybrid(TestHost& host) {
    // Use a separate device: a real Present disables inferred frame boundaries.
    DrawFixture sample;
    sample.setup();
    sample.createPipeline();
    sample.createResources();
    sample.record(4);
    auto& entry = host.ctl->procs[0];
    const auto priorFrame = entry.frameCount;
    const auto priorCaptures = entry.captureCount;

    D3D12DDI_HCOMMANDQUEUE copyQueue{&sample.ids[16]};
    D3D12DDI_HCOMMANDLIST copyList{&sample.ids[17]};
    D3D12DDIARG_CREATECOMMANDQUEUE_0050 queueArgs{};
    queueArgs.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
    REQUIRE(SUCCEEDED(sample.dev.pfnCreateCommandQueue(sample.d, &queueArgs, copyQueue, {})));
    D3D12DDIARG_CREATE_COMMAND_LIST_0040 listArgs{};
    listArgs.QueueFlags = queueArgs.QueueFlags;
    REQUIRE(SUCCEEDED(sample.dev.pfnCreateCommandList(sample.d, &listArgs, copyList, {})));

    D3D12DDI_HRESOURCE scratch{&sample.ids[18]}, display{&sample.ids[20]};
    sample.createSurface({&sample.ids[19]}, scratch);
    D3DDDI_OPENALLOCATIONINFO allocation{};
    D3D12DDIARG_OPENHEAP_0003 open{};
    open.NumAllocations = 1;
    open.pOpenAllocationInfo = &allocation;
    REQUIRE(SUCCEEDED(sample.dev.pfnOpenHeapAndResource(sample.d, &open, {&sample.ids[21]},
                                                       {}, {}, display)));
    auto recordCopy = [&](D3D12DDI_HRESOURCE dst, D3D12DDI_HRESOURCE src) {
        D3D12DDIARG_RESETCOMMANDLIST_0040 reset{};
        sample.cmd.pfnResetCommandList(copyList, &reset);
        sample.cmd.pfnResourceCopy(copyList, dst, src);
        sample.cmd.pfnCloseCommandList(copyList);
    };
    auto copy = [&] { sample.queue.pfnExecuteCommandLists(copyQueue, 1, &copyList); };
    auto draw = [&] { sample.queue.pfnExecuteCommandLists(sample.q, 1, &sample.l); };

    InterlockedExchange(&entry.triggerApi, 12);
    InterlockedIncrement(&entry.triggerSeq);
    recordCopy(display, sample.backbuffer);
    copy(); // No direct queue has submitted the recorded RTV yet.
    REQUIRE(entry.frameCount == priorFrame && entry.captureState == dcf_drv::CAP_IDLE);
    draw();
    REQUIRE(entry.frameCount == priorFrame && entry.captureState == dcf_drv::CAP_IDLE);
    recordCopy(scratch, sample.backbuffer); // Reset must discard the earlier display destination.
    copy();
    REQUIRE(entry.frameCount == priorFrame && entry.captureState == dcf_drv::CAP_IDLE);
    recordCopy(display, scratch); // RTV-capable, but never a direct queue output.
    copy();
    REQUIRE(entry.frameCount == priorFrame && entry.captureState == dcf_drv::CAP_IDLE);
    recordCopy(display, sample.backbuffer);
    REQUIRE(entry.frameCount == priorFrame && entry.captureState == dcf_drv::CAP_IDLE);
    copy();
    REQUIRE(entry.frameCount == 1 && entry.api == 12 && entry.captureState == dcf_drv::CAP_RECORDING);

    draw();
    REQUIRE(entry.frameCount == 1 && entry.captureState == dcf_drv::CAP_RECORDING);
    copy();
    REQUIRE(entry.frameCount == 2);
    host.verifyFile(entry, priorCaptures + 1, {4}); // Only the app's draw belongs in the RDC.
    copy();
    REQUIRE(entry.frameCount == 2 && entry.captureState == dcf_drv::CAP_IDLE);

    sample.present();
    draw();
    copy(); // Native Present and the display copy must not both count this frame.
    REQUIRE(entry.frameCount == 3 && entry.captureCount == priorCaptures + 1);
    sample.adapter.pfnDestroyDevice(sample.d);
    REQUIRE(SUCCEEDED(sample.adapter.pfnCloseAdapter(sample.a)));
}
} // namespace

int main() {
    try {
        TestHost host;
        host.start();
        DrawFixture sample;
        sample.setup();
        sample.createPipeline();
        sample.createResources();
        sample.record(); // Deliberately recorded before the global trigger.
        sample.present();
        auto& entry = host.ctl->procs[0];
        REQUIRE(entry.inUse && entry.api == 12 && entry.pid == LONG(GetCurrentProcessId()));
        REQUIRE(entry.captureCount == 0);
        // One process can present from multiple APIs. The first consumer must
        // leave a request addressed to another API pending for its recipient.
        InterlockedExchange(&entry.triggerApi, 11);
        InterlockedIncrement(&entry.triggerSeq);
        sample.present();
        REQUIRE(entry.captureState == dcf_drv::CAP_IDLE && entry.api == 12);
        auto& client = dcf::CaptureIpcClient::Get();
        REQUIRE(client.PollTriggerOnPresent(2, 11));
        REQUIRE(!client.PollTriggerOnPresent(3, 11));

        // An armed frame with no submissions is a capture failure. A new trigger
        // must work and the failed attempt must not publish a spurious file.
        InterlockedExchange(&entry.triggerApi, 12);
        InterlockedIncrement(&entry.triggerSeq);
        sample.present();
        REQUIRE(entry.captureState == dcf_drv::CAP_RECORDING);
        sample.present();
        REQUIRE(entry.captureState == dcf_drv::CAP_ERROR);
        REQUIRE(entry.captureCount == 0 && entry.lastCapturePath[0] == L'\0');

        InterlockedIncrement(&host.ctl->globalTriggerSeq);
        sample.present();
        REQUIRE(entry.captureState == dcf_drv::CAP_RECORDING);
        sample.queue.pfnExecuteCommandLists(sample.q, 1, &sample.l);
        sample.present();
        host.verifyFile(entry, 1, {1});
        const std::wstring first = entry.lastCapturePath;

        InterlockedIncrement(&entry.triggerSeq);
        sample.present();
        REQUIRE(entry.captureState == dcf_drv::CAP_RECORDING);
        sample.queue.pfnExecuteCommandLists(sample.q, 1, &sample.l);
        sample.queue.pfnExecuteCommandLists(sample.q, 1, &sample.l);
        sample.record(2);
        sample.queue.pfnExecuteCommandLists(sample.q, 1, &sample.l);
        sample.record(3); // Unsubmitted recording must not mutate any earlier draw.
        sample.present();
        host.verifyFile(entry, 2, {1, 1, 2});
        REQUIRE(first != entry.lastCapturePath && std::filesystem::exists(first));
        sample.adapter.pfnDestroyDevice(sample.d);
        REQUIRE(SUCCEEDED(sample.adapter.pfnCloseAdapter(sample.a)));
        checkHybrid(host);
        checkBC1Mips(host);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[FAIL] Synthetic DDI12 flow: %s\n", e.what());
        return 1;
    }
}

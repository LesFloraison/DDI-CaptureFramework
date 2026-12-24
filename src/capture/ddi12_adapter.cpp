#include "capture/ddi12_adapter.h"
#include "capture/ddi12_shader.h"
#include "capture/ddi12_headers.h"
#include "capture/dxbc_recover.h"
#include "capture/ipc_client.h"
#include "capture/ring_client.h"
#include "common/logging.h"
#include "rdc/d3d12_chunk_writer.h"
#include <algorithm>
#include <intrin.h>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <map>
#include <functional>
#include <deque>
#include <bit>
#include <stdexcept>

namespace dcf::ddi12 {
using namespace d3d12_rdc;
using Key = void*;
using Bytes = std::vector<uint8_t>;
using ListHandle = D3D12DDI_HCOMMANDLIST;
using QueueHandle = D3D12DDI_HCOMMANDQUEUE;
using DeviceHandle = D3D12DDI_HDEVICE;
using AdapterHandle = D3D12DDI_HADAPTER;
using ResourceHandle = D3D12DDI_HRESOURCE;
using CpuHandle = D3D12DDI_CPU_DESCRIPTOR_HANDLE;
using GpuHandle = D3D12DDI_GPU_DESCRIPTOR_HANDLE;
using HeapHandle = D3D12DDI_HDESCRIPTORHEAP;

namespace {
Id NewId() {
    static std::atomic<uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}
std::mutex& Lock() { static std::mutex m; return m; }

struct Object {
    Id id = NewId();
    ByteStream create;
    std::shared_ptr<Object> parent;
    bool usesDxil = false;
    const char* error = nullptr;
};
using Ref = std::shared_ptr<Object>;
struct Signature : Object {
    struct Range {UINT offset, count;};
    std::unordered_map<UINT, std::vector<Range>> ranges;
    template<class T> void capture(const T& root) {
        for (UINT i=0; i<root.NumParameters; ++i) {
            const auto& p = root.pRootParameters[i];
            if (p.ParameterType != D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
            UINT next = 0;
            for (UINT j=0; j<p.DescriptorTable.NumDescriptorRanges; ++j) {
                auto& range = p.DescriptorTable.pDescriptorRanges[j];
                UINT base = range.OffsetInDescriptorsFromTableStart;
                if (base == UINT_MAX) base = next;
                ranges[i].push_back({base,range.NumDescriptors});
                next = range.NumDescriptors > UINT_MAX-base ? UINT_MAX : base+range.NumDescriptors;
            }
        }
    }
};
struct Heap {
    UINT64 size{};
    D3D12DDI_CPU_PAGE_PROPERTY cpu{};
    void* mapped{};
    std::shared_ptr<Bytes> saved;
};
struct Frame;
struct Resource : Object {
    std::weak_ptr<Frame> producer;
    std::shared_ptr<Heap> heap;
    D3D12_RESOURCE_DESC desc{};
    uint64_t address{}, offset{};
    D3D12_RESOURCE_STATES state{};
    std::vector<D3D12_RESOURCE_STATES> subStates;
    UINT subCount() const {
        return UINT(desc.MipLevels)*(desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize);
    }
    void transition(UINT index,D3D12_RESOURCE_STATES after) {
        if (index == UINT_MAX || subCount() == 1) {
            subStates.clear();
            state = after;
        } else if (index < subCount()) {
            if (subStates.empty()) subStates.assign(subCount(),state);
            subStates[index] = after;
            state = subStates[0];
        }
    }
    std::shared_ptr<Bytes> shadow;
    bool crossAdapter = false;
    const char* history = "no observed uploads";
};
using Res = std::shared_ptr<Resource>;
struct View {
    Descriptor dest{};
    Res resource;
    // Keep a value snapshot so descriptor copies survive source heap reuse.
    std::function<void(ByteStream&,Descriptor)> emit;
};
struct DescriptorHeap : Object {
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    uint64_t cpu{}, gpu{};
    std::unordered_map<UINT, View> views;
};
using DH = std::shared_ptr<DescriptorHeap>;
struct Copy {
    Res dst, src;
    uint64_t to{}, from{}, size{};
    uint64_t textureSize{};
    UINT rows = 1, dstPitch{}, srcPitch{};
};
struct List : Object {
    Id allocator = NewId();
    D3D12_COMMAND_LIST_TYPE type{};
    ByteStream commands;
    std::unordered_map<Id, Ref> objects;
    std::unordered_map<Id, Res> resources;
    struct Transition { Res resource; UINT sub; D3D12_RESOURCE_STATES after; };
    std::vector<Transition> transitions;
    std::vector<Copy> copies;
    std::array<std::shared_ptr<Signature>,2> roots;
    struct Binding { DH heap; UINT start; UINT count = 1; bool clear = false; size_t position = 0; };
    std::vector<Binding> tables;
    std::unordered_set<Id> writes, outputs;
    std::unordered_set<Id> reads, boundTargets, unorderedAccess;
    std::unordered_map<Id,size_t> firstWrite;
    void markWrite(Id rid) {
        writes.insert(rid);
        firstWrite.try_emplace(rid,commands.Size());
    }
    void draw() {
        for (auto rid : boundTargets) markWrite(rid);
    }
    ResourceHandle displaySource{};
    bool openedDestination = false;
    UINT copyCount = 0;
    bool closed = false;

    void reset() {
        error = nullptr;
        commands.Clear(); objects.clear(); resources.clear(); transitions.clear();
        roots = {}; tables.clear(); copies.clear(); outputs.clear(); writes.clear(); reads.clear();
        displaySource = {};
        openedDestination = false;
        copyCount = 0;
        firstWrite.clear(); boundTargets.clear(); unorderedAccess.clear();
        closed = false;
    }
    void fail(const char* why) { if (!error) error = why; }
    Id use(const Ref& obj) {
        if (!obj) { fail("missing object"); return 0; }
        if (obj->error) fail(obj->error);
        objects.emplace(obj->id, obj);
        return obj->id;
    }
    Id resource(const Res& r) {
        if (!r) { fail("unknown resource"); return 0; }
        resources.emplace(r->id, r);
        return r->id;
    }
    Id read(const Res& r) {
        Id rid = resource(r);
        if (!writes.contains(rid)) reads.insert(rid);
        return rid;
    }
};
struct Snapshot {
    Res res;
    D3D12_RESOURCE_STATES state;
    std::shared_ptr<Bytes> initial;
    std::vector<D3D12_RESOURCE_STATES> subStates;
};
struct Frame {
    uint32_t number{};
    LARGE_INTEGER start{};
    const char* error = nullptr;
    ByteStream objects, commands, prefix;
    bool producer = false;
    size_t retained = 0;
    std::vector<Ref> definitions;
    bool usesDxil = false;
    std::unordered_set<Id> ids, written;
    std::map<Id, Snapshot> resources;
    std::unordered_map<Id, std::shared_ptr<Bytes>> uploads;
    Id lastQueue = 0, replayFence = 0;
    UINT64 fenceValue = 0;
    // Some runtimes signal via the kernel and never call the UMD fence DDIs.
    // Serialize dependent replay submissions before reusing CPU-written memory.
    // These chunks only affect replay, never the application's queues.
    void orderBefore(Id queue) {
        if (!lastQueue) return;
        if (!replayFence) {
            replayFence = NewId();
            WriteFence(objects,replayFence,0);
        }
        WriteSignal(commands,lastQueue,replayFence,++fenceValue);
        if (queue != lastQueue) WriteWait(commands,queue,replayFence,fenceValue);
        lastQueue = 0;
    }
    void fail(const char* why) { if (!error) error = why; }
    void add(const Ref& obj) {
        if (!obj) { fail("untracked frame dependency"); return; }
        if (obj->error) fail(obj->error);
        if (!ids.insert(obj->id).second) return;
        usesDxil |= obj->usesDxil;
        if (obj->parent) add(obj->parent);
        if (producer) {
            auto frozen = std::make_shared<Object>(*obj);
            frozen->parent.reset();
            definitions.push_back(std::move(frozen));
        } else objects.AppendAligned(obj->create);
    }
};
struct Queue : Object {
    D3D12_COMMAND_LIST_TYPE type{};
};
struct Fence : Object { uint64_t value{}; };

template<class T>
using Handles = std::unordered_map<Key,T>;
template<class T, class H>
T lookup(const Handles<T>& map, H handle) {
    auto it = map.find(handle.pDrvPrivate);
    return it == map.end() ? T{} : it->second;
}
struct Device {
    uint64_t frameNo{};
    std::unique_ptr<Frame> frame;
    std::deque<std::shared_ptr<Frame>> producers;
    Handles<Bytes> shaders;
    Handles<std::vector<D3D12DDIARG_INPUT_ELEMENT_DESC>> layouts;
    Handles<D3D12_BLEND_DESC> blends;
    Handles<D3D12_RASTERIZER_DESC> rasters;
    Handles<D3D12_DEPTH_STENCIL_DESC> depths;
    Handles<std::shared_ptr<Signature>> roots;
    Handles<Ref> pipelines, indirect;
    Handles<std::shared_ptr<Heap>> heaps;
    Handles<Res> resources;
    Handles<DH> descriptors;
    Handles<std::shared_ptr<Fence>> fences;
    UINT increments[4]{};
    Handles<std::shared_ptr<List>> lists;
    Handles<std::shared_ptr<Queue>> queues;
    std::weak_ptr<Queue> lastDirect;
    std::unordered_set<Id> rendered;
    std::unordered_set<Key> opened;
    bool nativePresent = false;

    std::pair<DH,UINT> descriptor(uint64_t handle, bool gpu = false) {
        for (auto& [key, h] : descriptors) {
            const auto stride = increments[h->desc.Type];
            const auto base = gpu ? h->gpu : h->cpu;
            if (!base || handle < base) continue;
            // Apps may only use the first descriptor and never query the increment.
            if (handle == base && h->desc.NumDescriptors) return {h,0};
            if (!stride) continue;
            const uint64_t delta = handle - base;
            if (delta % stride == 0 && delta / stride < h->desc.NumDescriptors)
                return {h, UINT(delta / stride)};
        }
        return {};
    }
    std::pair<Res,uint64_t> buffer(uint64_t va, UINT size = 0) {
        Res best;
        for (auto& [key,r] : resources) {
            if (!r->address || va < r->address) continue;
            const uint64_t off = va - r->address;
            if (off >= r->desc.Width || size > r->desc.Width - off) continue;
            // A placed resource may share a VA interval with a larger pool.
            if (!best || r->desc.Width < best->desc.Width ||
                (r->desc.Width == best->desc.Width && r->id > best->id)) best = r;
        }
        if (best) return {best,va-best->address};
        return {};
    }
    void execute(const std::shared_ptr<List>& list,const std::shared_ptr<Queue>& queue);
    void present(Queue& queue, const D3D12DDIARG_PRESENT_0001& args);
};
struct Registry {
    Handles<UINT> builds;
    Handles<std::shared_ptr<Device>> devices;
    Handles<std::weak_ptr<Device>> owners;
};
Registry& registry() { static Registry state; return state; }
Device& device(DeviceHandle h) {
    return *registry().devices.at(h.pDrvPrivate);
}
Device& owner(Key h) {
    auto p = registry().owners.at(h).lock();
    if (!p) throw std::out_of_range("expired DDI object");
    return *p;
}
List& list(ListHandle h) { return *owner(h.pDrvPrivate).lists.at(h.pDrvPrivate); }

// Never hold the registry lock across a driver call. Each distinct original
// function gets its own typed thunk; NVIDIA may return different tables for
// different queues. Slots are immutable and shared by identical callbacks.
template<auto Observe, class Fn, bool Before> struct Tap;
template<auto Observe, class R, class... Args, bool Before>
struct Tap<Observe, R(APIENTRY*)(Args...), Before> {
    using Fn = R(APIENTRY*)(Args...);
    static constexpr size_t capacity = 8;
    inline static std::array<Fn,capacity> originals{};
    // Runtime-owned pointers may become inaccessible on a device removal.
    // Only guard observations, never a vendor DDI call.
    template<class... A> static bool observeChecked(A... args) {
        __try {
            Observe(args...);
            return true;
        } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
                    ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
            return false;
        }
    }
    template<class... A> static void notify(A... args) noexcept {
        try {
            std::lock_guard guard(Lock());
            static bool first = true;
            if (first) {
                first = false;
                const char* name = std::strstr(__FUNCTION__,"namespace'::");
                name = name ? std::strstr(name+12,"namespace'::") : nullptr;
                name = name ? name + 12 : __FUNCTION__;
                dcf_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(),3,"ddi12","observing %.*s",
                                  int((std::min)(size_t(72),std::strcspn(name,"("))),name);
            }
            if (!observeChecked(args...)) {
                dcf_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(),1,"ddi12","unreadable DDI data in %s", __FUNCTION__);
                for (auto& item : registry().devices)
                    if (item.second->frame) item.second->frame->fail("unreadable DDI data");
            }
        } catch (...) {
            // A missing observation cannot prevent the application from rendering.
            std::lock_guard guard(Lock());
            for (auto& item : registry().devices)
                if (item.second->frame) item.second->frame->fail("DDI tracking error");
        }
    }
    template<size_t I> static R APIENTRY call(Args... args) {
        if constexpr (Before) notify(args...);
        if constexpr (std::is_void_v<R>) {
            originals[I](args...);
            if constexpr (!Before) notify(args...);
        } else {
            R result = originals[I](args...);
            if constexpr (!Before) notify(result,args...);
            return result;
        }
    }
    template<size_t... I>
    static void bind(Fn& field, std::index_sequence<I...>) {
        if (!field) return;
        constexpr std::array<Fn,capacity> calls{&call<I>...};
        if (std::find(calls.begin(), calls.end(), field) != calls.end()) return;
        for (size_t i = 0; i < capacity; ++i) {
            if (!originals[i] || originals[i] == field) {
                if (!originals[i]) originals[i] = field;
                field = calls[i];
                return;
            }
        }
        throw std::runtime_error("DDI function table capacity");
    }
};
template<auto Observer, bool Before = false, class Fn>
void watch(Fn& fn) {
    using Hook = Tap<Observer,Fn,Before>;
    Hook::bind(fn, std::make_index_sequence<Hook::capacity>{});
}

// No shader, PSO or argument pointers owned by the runtime survive creation.
void Shader(DeviceHandle d, const D3D12DDIARG_CREATE_SHADER_0026* a, D3D12DDI_HSHADER h) {
    auto& code = device(d).shaders[h.pDrvPrivate];
    RecoverShader(*a,code);
}
void Layout(DeviceHandle d, const D3D12DDIARG_CREATEELEMENTLAYOUT_0010* a, D3D12DDI_HELEMENTLAYOUT h) {
    auto& v = device(d).layouts[h.pDrvPrivate];
    v.clear();
    if (a->NumElements) v.assign(a->pVertexElements, a->pVertexElements + a->NumElements);
}
void Blend(DeviceHandle d, const D3D12DDI_BLEND_DESC_0010* a, D3D12DDI_HBLENDSTATE h) {
    auto& b = device(d).blends[h.pDrvPrivate];
    b.AlphaToCoverageEnable = a->AlphaToCoverageEnable;
    b.IndependentBlendEnable = a->IndependentBlendEnable;
    static_assert(sizeof(b.RenderTarget) == sizeof(a->RenderTarget));
    std::memcpy(b.RenderTarget,a->RenderTarget,sizeof(b.RenderTarget));
}
template<class T>
void Raster(DeviceHandle d, const T* a, D3D12DDI_HRASTERIZERSTATE h) {
    auto& r = device(d).rasters[h.pDrvPrivate];
    r.FillMode = D3D12_FILL_MODE(a->FillMode);
    r.CullMode = D3D12_CULL_MODE(a->CullMode);
    r.FrontCounterClockwise = a->FrontCounterClockwise;
    r.DepthBias = INT(a->DepthBias);
    r.DepthBiasClamp = a->DepthBiasClamp;
    r.SlopeScaledDepthBias = a->SlopeScaledDepthBias;
    r.DepthClipEnable = a->DepthClipEnable;
    if constexpr (requires { a->LineRasterizationMode; }) {
        r.MultisampleEnable = a->LineRasterizationMode >= 2;
        r.AntialiasedLineEnable = a->LineRasterizationMode == 1;
    } else {
        r.MultisampleEnable = a->MultisampleEnable;
        r.AntialiasedLineEnable = a->AntialiasedLineEnable;
    }
    r.ForcedSampleCount = a->ForcedSampleCount;
    r.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE(a->ConservativeRasterizationMode);
}
void Depth(DeviceHandle d, const D3D12DDI_DEPTH_STENCIL_DESC_0095* a, D3D12DDI_HDEPTHSTENCILSTATE h) {
    auto& z = device(d).depths[h.pDrvPrivate];
    z.DepthEnable = a->DepthEnable;
    z.DepthWriteMask = D3D12_DEPTH_WRITE_MASK(a->DepthWriteMask);
    z.DepthFunc = D3D12_COMPARISON_FUNC(a->DepthFunc);
    z.StencilEnable = a->StencilEnable;
    z.StencilReadMask = a->FrontFaceStencilReadMask;
    z.StencilWriteMask = a->FrontFaceStencilWriteMask;
    z.FrontFace = std::bit_cast<D3D12_DEPTH_STENCILOP_DESC>(a->FrontFace);
    z.BackFace = std::bit_cast<D3D12_DEPTH_STENCILOP_DESC>(a->BackFace);
}
template<class T>
void Root(HRESULT hr, DeviceHandle d, const T* a, D3D12DDI_HROOTSIGNATURE h) {
    if (FAILED(hr)) return;
    auto r = std::make_shared<Signature>();
    device(d).roots[h.pDrvPrivate] = r;
    Bytes bytes;
    bool ok = false;
    if constexpr (requires { a->pRootSignature_1_2; }) {
        ok = a->pRootSignature_1_2 && SerializeRoot(*a->pRootSignature_1_2,bytes);
        if (ok) r->capture(*a->pRootSignature_1_2);
    } else {
        ok = a->pRootSignature_1_1 && SerializeRoot(*a->pRootSignature_1_1,bytes);
        if (ok) r->capture(*a->pRootSignature_1_1);
    }
    if (ok) WriteRootSignature(r->create,r->id,bytes.data(),bytes.size());
    else r->error = "root signature unavailable";
}

void Pipeline(HRESULT hr, DeviceHandle d, const D3D12DDIARG_CREATE_PIPELINE_STATE_0099* a,
              D3D12DDI_HPIPELINESTATE h, D3D12DDI_HRTPIPELINESTATE) {
    if (FAILED(hr)) return;
    auto& dev = device(d);
    auto p = std::make_shared<Object>();
    dev.pipelines[h.pDrvPrivate] = p;
    p->parent = lookup(dev.roots, a->hRootSignature);
    if (!p->parent || p->parent->error) { p->error = "pipeline root signature missing"; return; }
    auto code = [&](D3D12DDI_HSHADER shader) -> D3D12_SHADER_BYTECODE {
        if (!shader.pDrvPrivate) return {};
        auto it = dev.shaders.find(shader.pDrvPrivate);
        if (it == dev.shaders.end() || it->second.empty()) {
            p->error = "missing original shader container"; return {};
        }
        const auto* header = reinterpret_cast<const UINT*>(it->second.data());
        for (UINT i=0; i<header[7]; ++i)
            if (header[header[8+i]/4] == 0x4c495844) p->usesDxil = true;
        return {it->second.data(),it->second.size()};
    };
    if (a->hComputeShader.pDrvPrivate) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
        cs.CS = code(a->hComputeShader);
        if (!p->error) WriteComputePipeline(p->create,p->id,p->parent->id,cs);
        return;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC g{};
    g.VS = code(a->hVertexShader); g.PS = code(a->hPixelShader);
    g.DS = code(a->hDomainShader); g.HS = code(a->hHullShader); g.GS = code(a->hGeometryShader);
    if (p->error) return;
    if (!g.VS.BytecodeLength || a->NumRenderTargets > 8 || a->ViewInstancingDesc.ViewInstanceCount) {
        p->error = "unsupported graphics pipeline"; return;
    }
    if (!dev.rasters.contains(a->hRasterizerState.pDrvPrivate) ||
        !dev.blends.contains(a->hBlendState.pDrvPrivate) ||
        !dev.depths.contains(a->hDepthStencilState.pDrvPrivate)) {
        p->error = "missing rasterizer, blend or depth state"; return;
    }
    g.RasterizerState = lookup(dev.rasters,a->hRasterizerState);
    g.BlendState = lookup(dev.blends,a->hBlendState);
    g.DepthStencilState = lookup(dev.depths,a->hDepthStencilState);
    g.SampleMask = a->SampleMask;
    g.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE(a->IBStripCutValue);
    g.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE(a->PrimitiveTopologyType);
    g.NumRenderTargets = a->NumRenderTargets;
    std::copy_n(a->RTVFormats,g.NumRenderTargets,g.RTVFormats);
    g.DSVFormat = a->DSVFormat; g.SampleDesc = a->SampleDesc;
    std::vector<DxbcSigParam> sig;
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    if (a->hElementLayout.pDrvPrivate) {
        if (!dev.layouts.contains(a->hElementLayout.pDrvPrivate) ||
            !ParseDxbcInputSignature(g.VS.pShaderBytecode,g.VS.BytecodeLength,sig)) {
            p->error = "vertex input signature missing"; return;
        }
        for (const auto& e : dev.layouts.at(a->hElementLayout.pDrvPrivate)) {
            auto it = std::find_if(sig.begin(),sig.end(),[&](const auto& v){return v.registerNum == e.InputRegister;});
            if (it == sig.end()) { p->error = "vertex semantic unresolved"; return; }
            elements.push_back({it->semanticName.c_str(),it->semanticIndex,e.Format,e.InputSlot,
                e.AlignedByteOffset,D3D12_INPUT_CLASSIFICATION(e.InputSlotClass),e.InstanceDataStepRate});
        }
    }
    g.InputLayout = {elements.data(), UINT(elements.size())};
    WriteGraphicsPipeline(p->create,p->id,p->parent->id,g);
}

D3D12_COMMAND_LIST_TYPE QueueType(D3D12DDI_COMMAND_QUEUE_FLAGS flags) {
    if (flags & D3D12DDI_COMMAND_QUEUE_FLAG_3D) return D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (flags & D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE) return D3D12_COMMAND_LIST_TYPE_COMPUTE;
    if (flags & D3D12DDI_COMMAND_QUEUE_FLAG_COPY) return D3D12_COMMAND_LIST_TYPE_COPY;
    return D3D12_COMMAND_LIST_TYPE_DIRECT;
}
void CreateQueue(HRESULT hr, DeviceHandle d, const D3D12DDIARG_CREATECOMMANDQUEUE_0050* a,
                 QueueHandle h, D3D12DDI_HRTCOMMANDQUEUE) {
    if (FAILED(hr)) return;
    auto q = std::make_shared<Queue>();
    q->type = QueueType(a->QueueFlags);
    WriteQueue(q->create,q->id,{q->type,0,D3D12_COMMAND_QUEUE_FLAG_NONE,0});
    device(d).queues[h.pDrvPrivate] = q;
    registry().owners[h.pDrvPrivate] = registry().devices.at(d.pDrvPrivate);
}
void CreateList(HRESULT hr, DeviceHandle d, const D3D12DDIARG_CREATE_COMMAND_LIST_0040* a,
                ListHandle h, D3D12DDI_HRTCOMMANDLIST) {
    if (FAILED(hr)) return;
    auto l = std::make_shared<List>();
    l->type = QueueType(a->QueueFlags);
    WriteAllocator(l->create,l->allocator,l->type);
    WriteList(l->create,l->id,l->allocator,l->type);
    device(d).lists[h.pDrvPrivate] = l;
    registry().owners[h.pDrvPrivate] = registry().devices.at(d.pDrvPrivate);
}
D3D12_RESOURCE_STATES StateFor(D3D12DDI_BARRIER_LAYOUT layout) {
    switch (layout) {
        case D3D12DDI_BARRIER_LAYOUT_COMPUTE_QUEUE_GENERIC_READ:
        case D3D12DDI_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ:
        case D3D12DDI_BARRIER_LAYOUT_GENERIC_READ: return D3D12_RESOURCE_STATE_GENERIC_READ;
        case D3D12DDI_BARRIER_LAYOUT_RENDER_TARGET: return D3D12_RESOURCE_STATE_RENDER_TARGET;
        case D3D12DDI_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS:
        case D3D12DDI_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS:
        case D3D12DDI_BARRIER_LAYOUT_UNORDERED_ACCESS: return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        case D3D12DDI_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE: return D3D12_RESOURCE_STATE_DEPTH_WRITE;
        case D3D12DDI_BARRIER_LAYOUT_DEPTH_STENCIL_READ: return D3D12_RESOURCE_STATE_DEPTH_READ;
        case D3D12DDI_BARRIER_LAYOUT_LEGACY_PIXEL_SHADER_RESOURCE: return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        case D3D12DDI_BARRIER_LAYOUT_LEGACY_SHADER_RESOURCE:
        case D3D12DDI_BARRIER_LAYOUT_COMPUTE_QUEUE_SHADER_RESOURCE:
        case D3D12DDI_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE:
        case D3D12DDI_BARRIER_LAYOUT_SHADER_RESOURCE: return D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
        case D3D12DDI_BARRIER_LAYOUT_LEGACY_COPY_SOURCE:
        case D3D12DDI_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_SOURCE:
        case D3D12DDI_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_SOURCE:
        case D3D12DDI_BARRIER_LAYOUT_COPY_SOURCE: return D3D12_RESOURCE_STATE_COPY_SOURCE;
        case D3D12DDI_BARRIER_LAYOUT_LEGACY_COPY_DEST:
        case D3D12DDI_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST:
        case D3D12DDI_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST:
        case D3D12DDI_BARRIER_LAYOUT_COPY_DEST: return D3D12_RESOURCE_STATE_COPY_DEST;
        case D3D12DDI_BARRIER_LAYOUT_RESOLVE_SOURCE: return D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
        case D3D12DDI_BARRIER_LAYOUT_RESOLVE_DEST: return D3D12_RESOURCE_STATE_RESOLVE_DEST;
        default: return D3D12_RESOURCE_STATE_COMMON;
    }
}
template<class T>
void Allocation(HRESULT hr, DeviceHandle d, const D3D12DDIARG_CREATEHEAP_0001* a, D3D12DDI_HHEAP heap,
                D3D12DDI_HRTRESOURCE, const T* t, const D3D12DDI_CLEAR_VALUES*,
                D3D12DDI_HPROTECTEDRESOURCESESSION_0030 protectedSession, ResourceHandle h) {
    if (FAILED(hr)) return;
    auto& dev = device(d);
    if (a && heap.pDrvPrivate) {
        auto mem = std::make_shared<Heap>();
        mem->size = a->ByteSize;
        mem->cpu = a->CPUPageProperty;
        dev.heaps[heap.pDrvPrivate] = mem;
    }
    if (!t || !h.pDrvPrivate) return;
    auto r = std::make_shared<Resource>();
    dev.resources[h.pDrvPrivate] = r;
    if (protectedSession.pDrvPrivate || (t->Flags & D3D12DDI_RESOURCE_FLAG_0020_CONTENT_PROTECTION)) {
        r->error = "protected resource"; return;
    }
    r->heap = lookup(dev.heaps,heap);
    auto& rd = r->desc;
    rd.Dimension = D3D12_RESOURCE_DIMENSION(t->ResourceType);
    rd.Width = t->Width; rd.Height = t->Height;
    rd.DepthOrArraySize = t->DepthOrArraySize; rd.MipLevels = t->MipLevels;
    rd.Format = t->Format; rd.SampleDesc = t->SampleDesc;
    rd.Layout = t->ResourceType == D3D12DDI_RT_BUFFER ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (t->Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (t->Flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (t->Flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    r->crossAdapter = (t->Flags & D3D12DDI_RESOURCE_FLAG_0003_CROSS_ADAPTER) != 0;
    r->state = StateFor(t->InitialBarrierLayout);
    if (auto alias = lookup(dev.resources,t->ReuseBufferGPUVA.BaseAddress.UMD.hResource)) {
        r->offset = alias->offset + t->ReuseBufferGPUVA.BaseAddress.UMD.Offset;
        r->heap = alias->heap;
        if (alias->address) r->address = alias->address + t->ReuseBufferGPUVA.BaseAddress.UMD.Offset;
    }
    // Runtime buffer allocations may expose UAV capability to the UMD even
    // for uploads. D3D12 committed upload/readback buffers forbid that flag.
    if (r->heap && r->heap->cpu != D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE &&
        rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        r->state = r->heap->cpu == D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE
            ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST;
    }
}
void Mapped(HRESULT hr, DeviceHandle d, D3D12DDI_HHEAP h, void** ptr) {
    if (SUCCEEDED(hr) && ptr) if (auto mem = lookup(device(d).heaps,h)) mem->mapped = *ptr;
}
constexpr uint64_t maxShadowBytes = 256ull << 20;
constexpr uint64_t maxMirrorBudget = 2ull << 30;
// Count shared storage once, including copies that survive a frame boundary.
// All mirror allocations, snapshots and releases are serialized by Lock().
std::shared_ptr<Bytes> AllocateMirror(size_t size) {
    static uint64_t used = 0;
    if (!size || size > maxShadowBytes || size > maxMirrorBudget-used) return {};
    struct Storage {
        Bytes data;
        explicit Storage(size_t n) : data(n) { used += n; }
        ~Storage() { used -= data.size(); }
    };
    auto storage = std::make_shared<Storage>(size);
    return {storage,&storage->data};
}
// Reading a WRITE_COMBINE mapping with scalar loads can stall each cache line.
// Use aligned streaming loads where supported and never touch allocation padding.
void ReadUpload(uint8_t* dst,const uint8_t* src,size_t size) {
    static const bool fast = [] { int regs[4]; __cpuid(regs,1); return (regs[2] & (1<<19)) != 0; }();
    if (fast && size >= 64 && !(reinterpret_cast<uintptr_t>(src)&15)) {
        while (size >= 64) {
            auto in = reinterpret_cast<__m128i*>(const_cast<uint8_t*>(src));
            auto out = reinterpret_cast<__m128i*>(dst);
            __m128i a = _mm_stream_load_si128(in), b = _mm_stream_load_si128(in+1);
            __m128i c = _mm_stream_load_si128(in+2), d = _mm_stream_load_si128(in+3);
            _mm_storeu_si128(out,a); _mm_storeu_si128(out+1,b);
            _mm_storeu_si128(out+2,c); _mm_storeu_si128(out+3,d);
            src += 64; dst += 64; size -= 64;
        }
        _mm_mfence();
    }
    if (size) std::memcpy(dst,src,size);
}
void Unmap(DeviceHandle d,D3D12DDI_HHEAP h) {
    auto mem = lookup(device(d).heaps,h);
    if (!mem || !mem->mapped) return;
    auto data = static_cast<const uint8_t*>(std::exchange(mem->mapped,nullptr));
    if (mem->cpu != D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE || mem->size > maxShadowBytes) return;
    // A committed heap can have inaccessible padding beyond its last buffer.
    uint64_t used = 0;
    for (auto& [key, r] : device(d).resources)
        if (r->heap == mem && r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            r->offset <= mem->size && r->desc.Width <= mem->size - r->offset)
            used = (std::max)(used,r->offset + r->desc.Width);
    if (mem->saved && mem->saved->size() != used) mem->saved.reset();
    if (!mem->saved) mem->saved = AllocateMirror(size_t(used));
    if (mem->saved) ReadUpload(mem->saved->data(),data,size_t(used));
}
void VirtualAddress(D3D12DDI_GPU_VIRTUAL_ADDRESS address,DeviceHandle d,ResourceHandle h) {
    if (auto r = lookup(device(d).resources,h)) {
        r->address = address;
    }
}
void CreateDescriptors(HRESULT hr, DeviceHandle d, const D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001* a, HeapHandle h) {
    if (FAILED(hr) || UINT(a->Type) >= 4) return;
    auto p = std::make_shared<DescriptorHeap>();
    p->desc = {D3D12_DESCRIPTOR_HEAP_TYPE(a->Type),a->NumDescriptors,(a->Flags & D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) ?
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
    WriteDescriptorHeap(p->create,p->id,p->desc);
    device(d).descriptors[h.pDrvPrivate] = p;
}
void HandleCPU(CpuHandle base, DeviceHandle d, HeapHandle h) {
    if (auto v = lookup(device(d).descriptors,h)) {
        v->cpu = base.ptr;
    }
}
void HandleGPU(GpuHandle base, DeviceHandle d, HeapHandle h) {
    if (auto v = lookup(device(d).descriptors,h)) {
        v->gpu = base.ptr;
    }
}
void Stride(UINT bytes, DeviceHandle d, D3D12DDI_DESCRIPTOR_HEAP_TYPE type) {
    if (UINT(type)<4) device(d).increments[type] = bytes;
}
View* MakeView(DeviceHandle d,CpuHandle dst,const Res& r) {
    auto [heap,idx] = device(d).descriptor(dst.ptr);
    if (!heap) {
        return nullptr;
    }
    auto& v = heap->views[idx];
    v = {};
    v.dest = {heap->id,idx,r ? r->id : 0};
    v.resource = r;
    return &v;
}
void RTV(DeviceHandle d, const D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002* a, CpuHandle dst) {
    auto v = MakeView(d,dst,lookup(device(d).resources,a->hDrvResource));
    if (!v) return;
    auto& desc = v->dest.rtv;
    desc.Format = a->Format;
    if (a->ResourceDimension != D3D12DDI_RD_TEXTURE2D || a->Tex2D.ArraySize > 1) return;
    desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    desc.Texture2D = {a->Tex2D.MipSlice,a->Tex2D.PlaneSlice};
    v->emit = [](ByteStream& s, Descriptor d) { WriteRTV(s,d,d.resource,&d.rtv); };
}
void DSV(DeviceHandle d, const D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW* a, CpuHandle dst) {
    auto v = MakeView(d,dst,lookup(device(d).resources,a->hDrvResource));
    if (!v) return;
    auto& desc = v->dest.dsv;
    desc.Format = a->Format;
    if (a->ResourceDimension != D3D12DDI_RD_TEXTURE2D || a->Tex2D.ArraySize > 1) return;
    desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    desc.Texture2D.MipSlice = a->Tex2D.MipSlice;
    desc.Flags = D3D12_DSV_FLAGS(a->Flags);
    v->emit = [](ByteStream& s, Descriptor d) { WriteDSV(s,d,d.resource,&d.dsv); };
}
void SRV(DeviceHandle d, const D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002* a, CpuHandle dst) {
    auto v = MakeView(d,dst,lookup(device(d).resources,a->hDrvResource));
    if (!v) return;
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = a->Format;
    desc.Shader4ComponentMapping = a->Shader4ComponentMapping;
    const bool array = v->resource && v->resource->desc.DepthOrArraySize > 1;
    if (a->ResourceDimension == D3D12DDI_RD_TEXTURECUBE) {
        auto& c = a->TexCube;
        if (c.NumCubes > 1 || c.First2DArrayFace) {
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
            desc.TextureCubeArray = {c.MostDetailedMip,c.MipLevels,c.First2DArrayFace,c.NumCubes,c.ResourceMinLODClamp};
        } else {
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            desc.TextureCube = {c.MostDetailedMip,c.MipLevels,c.ResourceMinLODClamp};
        }
    } else if (a->ResourceDimension == D3D12DDI_RD_TEXTURE3D) {
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        desc.Texture3D = {a->Tex3D.MostDetailedMip,a->Tex3D.MipLevels,a->Tex3D.ResourceMinLODClamp};
    } else if (a->ResourceDimension == D3D12DDI_RD_TEXTURE1D) {
        auto& t = a->Tex1D;
        if (array || t.ArraySize > 1 || t.FirstArraySlice) {
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
            desc.Texture1DArray = {t.MostDetailedMip,t.MipLevels,t.FirstArraySlice,t.ArraySize,t.ResourceMinLODClamp};
        } else {
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
            desc.Texture1D = {t.MostDetailedMip,t.MipLevels,t.ResourceMinLODClamp};
        }
    } else if (a->ResourceDimension == D3D12DDI_RD_TEXTURE2D && !array && !a->Tex2D.FirstArraySlice && a->Tex2D.ArraySize <= 1) {
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        desc.Texture2D = {a->Tex2D.MostDetailedMip,a->Tex2D.MipLevels,a->Tex2D.PlaneSlice,a->Tex2D.ResourceMinLODClamp};
    } else if (a->ResourceDimension == D3D12DDI_RD_TEXTURE2D) {
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        desc.Texture2DArray = {a->Tex2D.MostDetailedMip,a->Tex2D.MipLevels,a->Tex2D.FirstArraySlice,
                               a->Tex2D.ArraySize,a->Tex2D.PlaneSlice,a->Tex2D.ResourceMinLODClamp};
    } else if (a->ResourceDimension == D3D12DDI_RD_BUFFER) {
        desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        desc.Buffer = {a->Buffer.FirstElement,a->Buffer.NumElements,a->Buffer.StructureByteStride,D3D12_BUFFER_SRV_FLAGS(a->Buffer.Flags)};
    } else return;
    v->emit = [desc](ByteStream& s, Descriptor d) { WriteSRV(s,d,d.resource,&desc); };
}
void UAV(DeviceHandle d, const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002* a,CpuHandle dst) {
    auto v = MakeView(d,dst,lookup(device(d).resources,a->hDrvResource));
    if (!v) return;
    D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
    desc.Format = a->Format;
    if (a->ResourceDimension == D3D12DDI_RD_BUFFER && !a->Buffer.hDrvCounterResource.pDrvPrivate) {
        desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        desc.Buffer = {a->Buffer.FirstElement,a->Buffer.NumElements,a->Buffer.StructureByteStride,
                       a->Buffer.CounterOffsetInBytes,D3D12_BUFFER_UAV_FLAGS(a->Buffer.Flags)};
    } else if (a->ResourceDimension == D3D12DDI_RD_TEXTURE2D && a->Tex2D.ArraySize <= 1) {
        desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        desc.Texture2D = {a->Tex2D.MipSlice,a->Tex2D.PlaneSlice};
    } else return;
    v->dest.uav = desc;
    v->emit = [](ByteStream& s, Descriptor d) { WriteUAV(s,d,d.resource,d.counter,&d.uav); };
}
void CBV(DeviceHandle d,const D3D12DDI_CONSTANT_BUFFER_VIEW_DESC* a,CpuHandle dst) {
    auto [r,offset] = device(d).buffer(a->BufferLocation,a->SizeInBytes);
    if (auto v = MakeView(d,dst,r); v && r)
        v->emit = [offset,size=a->SizeInBytes](ByteStream& s, Descriptor d) { WriteCBV(s,d,d.resource,offset,size); };
}
void Sampler(DeviceHandle d,const D3D12DDIARG_CREATE_SAMPLER_0096* a,CpuHandle dst) {
    auto v = MakeView(d,dst,{});
    if (!v || !a->pSamplerDesc || a->pSamplerDesc->Flags) return;
    D3D12_SAMPLER_DESC desc{};
    static_assert(sizeof(desc) == offsetof(D3D12DDI_SAMPLER_DESC_0096,Flags));
    std::memcpy(&desc,a->pSamplerDesc,sizeof(desc));
    v->emit = [desc](ByteStream& s,Descriptor d) { WriteSampler(s,d,desc); };
}
void CopyDescriptors(DeviceHandle d,UINT nd,const CpuHandle* dst,const UINT* dn,
                     UINT ns,const CpuHandle* src,const UINT* sn,D3D12DDI_DESCRIPTOR_HEAP_TYPE type) {
    auto& dev = device(d);
    UINT i = 0,j = 0,di = 0,sj = 0;
    while (i < nd && j < ns) {
        const UINT dc = dn ? dn[i] : 1, sc = sn ? sn[j] : 1;
        if (di == dc) {++i; di = 0; continue;}
        if (sj == sc) {++j; sj = 0; continue;}
        const UINT n = (std::min)(dc-di,sc-sj);
        auto [to,ti] = dev.descriptor(dst[i].ptr);
        auto [from,fi] = dev.descriptor(src[j].ptr);
        if (!to || UINT(to->desc.Type) != UINT(type) || uint64_t(ti) + di + n > to->desc.NumDescriptors) return;
        for (UINT k=0;k<n;++k) {
            const UINT t = ti+di+k, f = fi+sj+k;
            if (!from || !from->views.contains(f)) {to->views.erase(t); continue;}
            auto value = from->views.at(f);
            value.dest.heap = to->id;
            value.dest.index = t;
            to->views[t] = std::move(value);
        }
        di += n;
        sj += n;
    }
}
void CopySimple(DeviceHandle d,UINT count,CpuHandle dst,CpuHandle src,D3D12DDI_DESCRIPTOR_HEAP_TYPE type) {
    CopyDescriptors(d,1,&dst,&count,1,&src,&count,type);
}
void ClearUint(ListHandle h,GpuHandle gpu,CpuHandle cpu,ResourceHandle resource,
               const UINT* values,UINT count,const RECT* rects) {
    auto& l = list(h);
    auto& dev = owner(h.pDrvPrivate);
    auto [src,si] = dev.descriptor(cpu.ptr);
    auto [dst,di] = dev.descriptor(gpu.ptr,true);
    if (!src || !dst || !src->views.contains(si)) { l.fail("UAV clear descriptor missing"); return; }
    auto& view = src->views.at(si);
    if (!view.emit || !view.resource || view.resource != lookup(dev.resources,resource)) {
        l.fail("UAV clear resource missing"); return;
    }
    l.use(src); l.resource(view.resource);
    l.tables.push_back({dst,di,1,true});
    if (!count) l.markWrite(view.resource->id);
    WriteClearUAVUint(l.commands,l.id,{l.use(dst),di},view.dest,values,{rects,count});
}
Descriptor Target(ListHandle h,CpuHandle handle) {
    auto& l = list(h);
    auto [heap,idx] = owner(h.pDrvPrivate).descriptor(handle.ptr);
    if (heap && heap->views.contains(idx)) {
        const auto& v = heap->views.at(idx);
        if (v.resource && v.emit) {
            l.use(heap); l.resource(v.resource); l.outputs.insert(v.resource->id);
            return v.dest;
        }
    }
    l.fail("render target view unavailable");
    return {};
}
void Reset(ListHandle h, const D3D12DDIARG_RESETCOMMANDLIST_0040*) { list(h).reset(); }
void Close(ListHandle h) { list(h).closed = true; }
void BindPipeline(ListHandle h, D3D12DDI_HPIPELINESTATE p) {
    auto& l = list(h);
    if (!p.pDrvPrivate) return;
    WriteSetPipelineState(l.commands,l.id,l.use(lookup(owner(h.pDrvPrivate).pipelines,p)));
}
void VertexBuffers(ListHandle h, UINT start, UINT n, const D3D12DDI_VERTEX_BUFFER_VIEW* views) {
    auto& l = list(h);
    std::vector<VertexBuffer> buffers(n);
    for (UINT i=0; views && i<n; ++i) {
        if (!views[i].BufferLocation) continue;
        auto [r,off] = owner(h.pDrvPrivate).buffer(views[i].BufferLocation,views[i].SizeInBytes);
        buffers[i] = {l.read(r),off,views[i].SizeInBytes,views[i].StrideInBytes};
    }
    WriteIASetVertexBuffers(l.commands,l.id,start,buffers);
}
void IndexBuffer(ListHandle h, const D3D12DDI_INDEX_BUFFER_VIEW* view) {
    auto& l = list(h);
    if (!view || !view->BufferLocation) { WriteIASetIndexBuffer(l.commands,l.id,0,0,0,DXGI_FORMAT_UNKNOWN); return; }
    auto [r,off] = owner(h.pDrvPrivate).buffer(view->BufferLocation,view->SizeInBytes);
    WriteIASetIndexBuffer(l.commands,l.id,l.read(r),off,view->SizeInBytes,view->Format);
}
void Targets(ListHandle h, UINT n, const CpuHandle* views, BOOL single, const CpuHandle* depth) {
    auto& l = list(h);
    l.boundTargets.clear();
    std::vector<Descriptor> rtvs;
    const auto step = owner(h.pDrvPrivate).increments[D3D12_DESCRIPTOR_HEAP_TYPE_RTV];
    for (UINT i=0;i<n;++i) rtvs.push_back(Target(h,single ? CpuHandle{views->ptr + i*step} : views[i]));
    for (auto& view : rtvs) l.boundTargets.insert(view.resource);
    auto ds = depth && depth->ptr ? Target(h,*depth) : Descriptor{};
    if (ds.resource && !(ds.dsv.Flags & D3D12_DSV_FLAG_READ_ONLY_DEPTH)) l.boundTargets.insert(ds.resource);
    WriteOMSetRenderTargets(l.commands,l.id,rtvs,ds);
}
void ClearRT(ListHandle h,CpuHandle view,const FLOAT* rgba,UINT count,const RECT* rects) {
    auto& l = list(h);
    auto target = Target(h,view);
    if (!count) l.markWrite(target.resource);
    WriteClearRTV(l.commands,l.id,target,rgba,{rects,count});
}
void ClearDepth(ListHandle h,CpuHandle view,UINT flags,FLOAT depth,UINT8 stencil,UINT count,const RECT* rects) {
    auto& l = list(h);
    auto target = Target(h,view);
    if (!count) l.markWrite(target.resource);
    WriteClearDSV(l.commands,l.id,target,D3D12_CLEAR_FLAGS(flags),depth,stencil,{rects,count});
}
void Views(ListHandle h,UINT count,const D3D12DDI_VIEWPORT* views) {
    auto& l = list(h);
    std::vector<D3D12_VIEWPORT> v(count);
    for (UINT i=0;i<count;++i) v[i] = std::bit_cast<D3D12_VIEWPORT>(views[i]);
    WriteSetViewports(l.commands,l.id,v);
}
void Scissors(ListHandle h,UINT count,const RECT* rects) {
    auto& l = list(h);
    WriteSetScissors(l.commands,l.id,{rects,count});
}
template<bool Compute>
void RootBind(ListHandle h,D3D12DDI_HROOTSIGNATURE root) {
    auto& l = list(h);
    l.roots[Compute] = lookup(owner(h.pDrvPrivate).roots,root);
    const Id id = root.pDrvPrivate ? l.use(l.roots[Compute]) : 0;
    (Compute ? WriteSetComputeRootSignature : WriteSetGraphicsRootSignature)(l.commands,l.id,id);
}
void DescriptorHeaps(ListHandle h,UINT n,HeapHandle* heaps) {
    auto& l = list(h);
    std::vector<Id> ids;
    for (UINT i=0;i<n;++i) ids.push_back(l.use(lookup(owner(h.pDrvPrivate).descriptors,heaps[i])));
    WriteSetDescriptorHeaps(l.commands,l.id,ids);
}
template<bool Compute>
void RootTable(ListHandle h,UINT index,GpuHandle handle) {
    auto& l = list(h);
    auto [heap,idx] = owner(h.pDrvPrivate).descriptor(handle.ptr,true);
    if (!heap) {
        l.fail("GPU descriptor table not found");return;
    }
    auto root = l.roots[Compute];
    if (!root || !root->ranges.contains(index)) { l.fail("root descriptor range missing"); return; }
    for (auto& range : root->ranges.at(index)) {
        if (range.offset >= heap->desc.NumDescriptors-idx) { l.fail("descriptor range outside heap"); return; }
        const UINT first = idx+range.offset;
        l.tables.push_back({heap,first,(std::min)(range.count,heap->desc.NumDescriptors-first),false,l.commands.Size()});
    }
    WriteSetRootDescriptorTable(l.commands,l.id,Compute,index,{l.use(heap),idx});
}
template<bool Compute, D3D12_ROOT_PARAMETER_TYPE Type>
void RootView(ListHandle h,UINT index,D3D12DDI_GPU_VIRTUAL_ADDRESS address) {
    auto& l = list(h);
    auto [r,offset] = owner(h.pDrvPrivate).buffer(address);
    if constexpr (Type == D3D12_ROOT_PARAMETER_TYPE_UAV) if (r) l.unorderedAccess.insert(r->id);
    WriteSetRootView(l.commands,l.id,Compute,index,Type,address ? l.read(r) : 0,offset);
}
template<bool Compute>
void Constants(ListHandle h,UINT index,UINT count,const void* data,UINT offset) {
    auto& l = list(h);
    WriteSetRootConstants(l.commands,l.id,Compute,index,offset,{static_cast<const UINT*>(data),count});
}
template<bool Compute>
void Constant(ListHandle h,UINT index,UINT value,UINT offset) { Constants<Compute>(h,index,1,&value,offset); }

void Topology(ListHandle h,D3D12DDI_PRIMITIVE_TOPOLOGY type) {
    auto& l = list(h);
    WriteIASetPrimitiveTopology(l.commands,l.id,D3D12_PRIMITIVE_TOPOLOGY(type));
}
void Draw(ListHandle h,UINT n,UINT count,UINT offset,UINT start) {
    auto& l = list(h);
    l.draw();
    WriteDrawInstanced(l.commands,l.id,n,count,offset,start);
}
void DrawIndexed(ListHandle h,UINT n,UINT count,UINT offset,INT base,UINT start) {
    auto& l = list(h);
    l.draw();
    WriteDrawIndexedInstanced(l.commands,l.id,n,count,offset,base,start);
}
void Dispatch(ListHandle h,UINT x,UINT y,UINT z) {
    auto& l = list(h);
    WriteDispatch(l.commands,l.id,x,y,z);
}
void IndirectSignature(HRESULT hr, DeviceHandle d, const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001* a,
                       D3D12DDI_HCOMMANDSIGNATURE h) {
    if (FAILED(hr)) return;
    auto obj = std::make_shared<Object>();
    auto& dev = device(d);
    dev.indirect[h.pDrvPrivate] = obj;
    obj->parent = lookup(dev.roots,a->hRootSignature);
    std::vector<D3D12_INDIRECT_ARGUMENT_DESC> args(a->NumArgumentDescs);
    for (UINT i=0;i<a->NumArgumentDescs;++i) {
        if (UINT(a->pArgumentDescs[i].Type) > D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW) {
            obj->error = "unsupported command signature"; return;
        }
        args[i] = std::bit_cast<D3D12_INDIRECT_ARGUMENT_DESC>(a->pArgumentDescs[i]);
    }
    WriteIndirectSignature(obj->create,obj->id,obj->parent ? obj->parent->id : 0,
                           {a->ByteStride,a->NumArgumentDescs,args.data(),0});
}
using Placement = D3D12DDIARG_BUFFER_PLACEMENT;
void Indirect(ListHandle h,D3D12DDI_HCOMMANDSIGNATURE sig,UINT max,Placement args,Placement count) {
    auto& l = list(h);
    auto& dev = owner(h.pDrvPrivate);
    auto a = args.BaseAddress.UMD, c = count.BaseAddress.UMD;
    WriteExecuteIndirect(l.commands,l.id,l.use(lookup(dev.indirect,sig)),max,
                         l.read(lookup(dev.resources,a.hResource)),a.Offset,
                         c.hResource.pDrvPrivate ? l.read(lookup(dev.resources,c.hResource)) : 0,c.Offset);
}
void Transitions(ListHandle h, UINT n,const D3D12DDIARG_RESOURCE_BARRIER_0022* barriers) {
    auto& l = list(h);
    auto& dev = owner(h.pDrvPrivate);
    for (UINT i=0;i<n;++i) {
        auto& b = barriers[i];
        if (b.Type == D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION) {
            const auto& t = b.Transition;
            auto r = lookup(dev.resources,t.hResource);
            if (!r) { l.fail("transition resource missing"); continue; }
            if (t.Subresource != UINT_MAX && t.Subresource >= r->subCount()) l.fail("subresource index out of range");
            auto before = D3D12_RESOURCE_STATES(t.StateBefore);
            auto after = D3D12_RESOURCE_STATES(t.StateAfter);
            WriteBarrier(l.commands,l.id,l.resource(r),before,after,t.Subresource,D3D12_RESOURCE_BARRIER_FLAGS(b.Flags));
            l.transitions.push_back({r,t.Subresource,after});
        } else if (b.Type == D3D12DDI_RESOURCE_BARRIER_TYPE_UAV) {
            auto u = b.UAV.hResource;
            WriteUAVBarrier(l.commands,l.id,u.pDrvPrivate ? l.resource(lookup(dev.resources,u)) : 0);
        } else l.fail("aliasing/ranged barrier");
    }
}
void Barriers(ListHandle h,UINT n,const D3D12DDIARG_BARRIER_0094* barriers) {
    auto& l = list(h);
    auto& dev = owner(h.pDrvPrivate);
    for (UINT i=0;i<n;++i) {
        auto& b = barriers[i];
        if (b.Type == D3D12DDI_BARRIER_TYPE_TEXTURE) {
            const auto& t = b.TextureBarrier;
            auto r = lookup(dev.resources,t.hResource);
            if (!r) {
                if (!dev.opened.contains(t.hResource.pDrvPrivate)) l.fail("texture barrier resource missing");
                continue;
            }
            const auto& s = t.Subresources;
            auto before = StateFor(t.LayoutBefore), after = StateFor(t.LayoutAfter);
            auto emit = [&](UINT sub) {
                if (sub != UINT_MAX && sub >= r->subCount()) {l.fail("barrier index out of range"); return;}
                if (before != after) WriteBarrier(l.commands,l.id,l.resource(r),before,after,sub);
                else if (after == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) WriteUAVBarrier(l.commands,l.id,l.resource(r));
                l.transitions.push_back({r,sub,after});
            };
            const UINT mips = r->desc.MipLevels;
            const UINT slices = r->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : r->desc.DepthOrArraySize;
            if (!s.NumMipLevels) emit(s.IndexOrFirstMipLevel);
            else if (s.FirstPlane || s.NumPlanes > 1 || s.IndexOrFirstMipLevel >= mips ||
                     s.NumMipLevels > mips-s.IndexOrFirstMipLevel || s.FirstArraySlice >= slices ||
                     s.NumArraySlices > slices-s.FirstArraySlice) l.fail("unsupported barrier range");
            else if (s.NumMipLevels == mips && s.NumArraySlices == slices) emit(UINT_MAX);
            else for (UINT slice=0;slice<s.NumArraySlices;++slice)
                for (UINT level=0;level<s.NumMipLevels;++level)
                    emit((slice+s.FirstArraySlice)*mips+level+s.IndexOrFirstMipLevel);
        } else if (b.Type == D3D12DDI_BARRIER_TYPE_BUFFER) {
            const auto& t = b.BufferBarrier;
            auto r = lookup(dev.resources,t.hResource);
            if (!r) { l.fail("buffer barrier resource missing"); continue; }
            if (t.AccessBefore & D3D12DDI_BARRIER_ACCESS_UNORDERED_ACCESS)
                WriteUAVBarrier(l.commands,l.id,l.resource(r));
        } else if (b.Type == D3D12DDI_BARRIER_TYPE_GLOBAL) {
            WriteUAVBarrier(l.commands,l.id,0);
        } else l.fail("ranged barrier");
    }
}
void CopyBuffer(ListHandle h,Placement dst,Placement src,UINT64 bytes) {
    auto& l = list(h);
    auto& dev = owner(h.pDrvPrivate);
    ++l.copyCount;
    auto a = dst.BaseAddress.UMD,b = src.BaseAddress.UMD;
    auto to = lookup(dev.resources,a.hResource),from = lookup(dev.resources,b.hResource);
    WriteCopyBufferRegion(l.commands,l.id,l.resource(to),a.Offset,l.read(from),b.Offset,bytes);
    if (to && from) {
        l.copies.push_back({to,from,a.Offset,b.Offset,bytes});
        if (!a.Offset && bytes == to->desc.Width) l.markWrite(to->id);
    }
}
struct TextureShape {
    uint64_t offset{}, total{};
    UINT width{}, height{}, pitch{};
};
bool ShapeFor(const D3D12_RESOURCE_DESC& desc,UINT index,TextureShape& result) {
    const UINT count = UINT(desc.MipLevels)*desc.DepthOrArraySize;
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || index >= count || desc.MipLevels > 16 ||
        desc.SampleDesc.Count != 1 || IsDxgiYuvPlanarFormat(desc.Format)) return false;
    UINT64 offset = 0;
    for (UINT i=0;i<count;++i) {
        UINT level = i % desc.MipLevels;
        UINT width = (std::max)(1u,UINT(desc.Width)>>level);
        UINT height = (std::max)(1u,desc.Height>>level);
        UINT bytes = GetDxgiRowPitch(width,desc.Format,0);
        UINT pitch = (bytes+255u)&~255u;
        UINT rows = IsDxgiBlockFormat(desc.Format) ? (height+3)/4 : height;
        if (!bytes || bytes > pitch) return false;
        if (i == index) result = {offset,0,width,height,pitch};
        offset += (UINT64(rows-1)*pitch+bytes+511)&~UINT64(511);
        if (offset > maxShadowBytes) return false;
    }
    result.total = offset;
    return true;
}
void CopyResource(ListHandle h,ResourceHandle dst,ResourceHandle src) {
    auto& l = list(h);
    auto& dev = owner(h.pDrvPrivate);
    auto to = lookup(dev.resources,dst),from = lookup(dev.resources,src);
    ++l.copyCount;
    // On hybrid systems DXGI hands the rendered image to the display adapter
    // using an internal cross-adapter copy instead of a native Present DDI.
    if (!dev.nativePresent && from && l.type == D3D12_COMMAND_LIST_TYPE_COPY &&
        (from->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) &&
        (dev.opened.contains(dst.pDrvPrivate) || (to && to->crossAdapter))) {
        l.displaySource = src;
        // Delay classifying the candidate until execution, when the source's
        // submission history is known. Preserve ordinary tracked copies.
        if (!to) { l.openedDestination = true; return; }
    }
    WriteCopyResource(l.commands,l.id,l.resource(to),l.read(from));
    if (to && from) {
        TextureShape shape;
        const bool buffer = to->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        if (buffer || ShapeFor(to->desc,0,shape))
            l.copies.push_back({to,from,0,0,buffer ? to->desc.Width : shape.total,shape.total});
        else l.copies.push_back({to,{},0,0,0});
        l.markWrite(to->id);
    }
}
void CopyTexture(ListHandle h,const Placement* dst,D3D12DDIARG_PLACED_RESOURCE dstLayout,
                 UINT x,UINT y,UINT z,const Placement* src,D3D12DDIARG_PLACED_RESOURCE srcLayout,
                 const D3D12DDI_BOX* box) {
    auto& l = list(h);
    auto& dev = owner(h.pDrvPrivate);
    ++l.copyCount;
    if (!dst || !src) { l.fail("missing texture copy location"); return; }
    const auto a = dst->BaseAddress.UMD, b = src->BaseAddress.UMD;
    auto to = lookup(dev.resources,a.hResource), from = lookup(dev.resources,b.hResource);
    if (!to || !from) { l.fail("texture copy resource missing"); return; }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT df{}, sf{};
    auto location = [&](Id id,UINT64 offset,const D3D12DDIARG_PLACED_RESOURCE& layout,
                        D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) -> TextureLocation {
        if (layout.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE) return {id,UINT(offset)};
        fp.Offset = offset;
        if (layout.pLayout && layout.Layout == D3D12DDI_RL_PLACED_VIRTUAL_SUBRESOURCE_PITCHED) {
            auto& u = *static_cast<const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT*>(layout.pLayout);
            fp.Footprint = {u.Format,u.VirtualWidth,u.VirtualHeight,u.VirtualDepth,u.Pitch};
        } else if (layout.pLayout && layout.Layout == D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED) {
            auto& u = *static_cast<const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT*>(layout.pLayout);
            // Physical dimensions in this DDI are already rounded up to a
            // full compression block in texels, including the smallest mips.
            fp.Footprint = {u.Format,u.PhysicalWidth,u.PhysicalHeight,u.PhysicalDepth,u.Pitch};
        } else { l.fail("unknown copy footprint"); return {}; }
        return {id,0,&fp};
    };
    auto dest = location(l.resource(to),a.Offset,dstLayout,df);
    auto source = location(l.read(from),b.Offset,srcLayout,sf);
    if (!dest.resource || !source.resource) return;
    D3D12_BOX region{};
    if (box) region = std::bit_cast<D3D12_BOX>(*box);
    WriteCopyTextureRegion(l.commands,l.id,dest,x,y,z,source,box ? &region : nullptr);

    // Mirror buffer uploads into the same 256-byte rows and 512-byte
    // subresource offsets used when RenderDoc restores initial contents.
    const auto& rd = to->desc;
    TextureShape shape, sourceShape;
    if (dest.layout || z || !ShapeFor(rd,dest.subresource,shape) ||
        (!source.layout && !ShapeFor(from->desc,source.subresource,sourceShape))) {
        l.copies.push_back({to,{},0,0,0});
        return;
    }
    if (!source.layout) {
        sf.Offset = sourceShape.offset;
        sf.Footprint = {from->desc.Format,sourceShape.width,sourceShape.height,1,sourceShape.pitch};
    }
    const UINT block = IsDxgiBlockFormat(rd.Format) ? 4 : 1;
    const UINT bytes = GetDxgiRowPitch(block,rd.Format,0);
    const UINT width = box ? region.right-region.left : sf.Footprint.Width;
    const UINT height = box ? region.bottom-region.top : sf.Footprint.Height;
    if (!width || !height || !bytes || region.front || (x|y|region.left|region.top) % block ||
        (width+block-1)/block > (shape.width+block-1)/block ||
        (height+block-1)/block > (shape.height+block-1)/block) {
        l.copies.push_back({to,{},0,0,0});
        return;
    }
    const UINT rows = (height+block-1)/block;
    const uint64_t row = uint64_t((width+block-1)/block) * bytes;
    const UINT64 start = shape.offset + uint64_t(y/block)*shape.pitch + uint64_t(x/block)*bytes;
    const UINT64 input = sf.Offset + uint64_t(region.top/block)*sf.Footprint.RowPitch + uint64_t(region.left/block)*bytes;
    l.copies.push_back({to,from,start,input,row,shape.total,rows,shape.pitch,sf.Footprint.RowPitch});
    if (!x && !y && width >= shape.width && height >= shape.height && rd.MipLevels == 1 && rd.DepthOrArraySize == 1)
        l.markWrite(to->id);
}

std::shared_ptr<Bytes> Contents(const Res& r) {
    if (r->heap && r->heap->cpu == D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE) {
        const auto& m = *r->heap;
        const auto size = r->desc.Width;
        if (!m.mapped && !m.saved) return {};
        const auto capacity = m.mapped ? m.size : m.saved->size();
        if (r->offset > capacity || size > capacity - r->offset || size > maxShadowBytes) return {};
        auto ptr = (m.mapped ? static_cast<const uint8_t*>(m.mapped) : m.saved->data()) + r->offset;
        auto data = AllocateMirror(size_t(size));
        if (!data) return {};
        ReadUpload(data->data(),ptr,size_t(size));
        return data;
    }
    return r->shadow;
}

void SaveInitial(Frame& f,const Res& r,bool read) {
    if (!r || r->error) { f.fail(r ? r->error : "resource missing"); return; }
    auto& snap = f.resources.try_emplace(r->id,Snapshot{r,r->state,{},r->subStates}).first->second;
    if (!read || f.written.contains(r->id)) return;
    if (f.producer && (r->desc.Width > (8u<<20) ||
        (r->shadow && r->shadow->size() > (8u<<20)))) {
        f.fail("producer input exceeds budget"); return;
    }
    auto data = Contents(r);
    if (!data && !f.producer) {
        if (auto pass = r->producer.lock()) {
            for (auto& obj : pass->definitions) f.add(obj);
            for (auto& [rid,prior] : pass->resources) {
                auto [entry,added] = f.resources.try_emplace(rid,prior);
                if (added) continue;
                auto& current = entry->second;
                if (rid == r->id) {
                    current.state = prior.state;
                    current.subStates = prior.subStates;
                } else if (prior.initial && current.initial && prior.initial != current.initial &&
                           *prior.initial != *current.initial) {
                    f.fail("conflicting producer input");
                    return;
                } else if (!current.initial) current.initial = prior.initial;
            }
            f.prefix.AppendAligned(pass->commands);
            const Id sync = NewId();
            WriteFence(f.objects,sync,0);
            WriteSignal(f.prefix,pass->lastQueue,sync,1);
            f.written.insert(r->id);
            dcf_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(),2,"ddi12",
                "replay prerequisite: offscreen pass for resource #%llu",r->id);
            return;
        }
    }
    if (f.producer && data) {
        f.retained += data->size();
        if (f.retained > (8u<<20)) { f.fail("producer data exceeds budget"); return; }
    }
    if (!data) {
        if (!snap.initial) dcf_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(),2,"ddi12",
            "missing initial data #%llu %llux%u format=%u mip=%u cpu=%u flags=%x history=%s",r->id,r->desc.Width,r->desc.Height,
            UINT(r->desc.Format),UINT(r->desc.MipLevels),r->heap?UINT(r->heap->cpu):0,UINT(r->desc.Flags),r->history);
        f.fail("pre-frame resource contents unavailable"); return;
    }
    if (!snap.initial) snap.initial = data;
    if (r->heap && r->heap->cpu == D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE) {
        auto& previous = f.uploads[r->id];
        if (previous && *previous != *data) {
            f.orderBefore(f.lastQueue);
            WriteMapData(f.commands,r->id,0,data->data(),data->size());
        }
        previous = data;
    }
}

void SimulateCopy(const Copy& copy) {
    // A CPU mirror can only stand in for GPU data with a known upload history.
    copy.dst->producer.reset();
    auto& dst = copy.dst->shadow;
    copy.dst->history = "invalid texture layout";
    if (!copy.src || !copy.rows) { dst.reset(); return; }
    auto& source = *copy.src;
    const uint8_t* input = nullptr;
    uint64_t capacity = 0;
    auto keep = source.shadow;
    if (source.heap && source.heap->cpu == D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE) {
        const auto& mem = *source.heap;
        capacity = mem.mapped ? mem.size : mem.saved ? mem.saved->size() : 0;
        if (source.offset >= capacity) { dst.reset(); return; }
        input = (mem.mapped ? static_cast<const uint8_t*>(mem.mapped) : mem.saved->data()) + source.offset;
        capacity = (std::min)(capacity-source.offset, source.desc.Width);
    } else if (keep) {
        input = keep->data();
        capacity = keep->size();
    }
    copy.dst->history = input ? "copy outside footprint" : "missing copy source";
    const auto size = copy.textureSize ? copy.textureSize : copy.dst->desc.Width;
    auto fits = [&](UINT64 offset,UINT stride,UINT64 limit) {
        const UINT64 extra = UINT64(stride)*(copy.rows-1);
        return offset <= limit && extra <= limit-offset && copy.size <= limit-offset-extra;
    };
    if (!input || size > maxShadowBytes || !fits(copy.from,copy.srcPitch,capacity) ||
        !fits(copy.to,copy.dstPitch,size)) { dst.reset(); return; }
    copy.dst->history = "copied";
    if (!dst || dst->size()!=size) dst = AllocateMirror(size_t(size));
    if (dst.use_count() > 1) {
        auto replacement = AllocateMirror(size_t(size));
        if (replacement) std::memcpy(replacement->data(),dst->data(),size_t(size));
        dst = std::move(replacement);
    }
    if (!dst) {copy.dst->history = "mirror budget exceeded"; return;}
    for (UINT y=0; y<copy.rows; ++y)
        ReadUpload(dst->data()+copy.to+UINT64(y)*copy.dstPitch,
                   input+copy.from+UINT64(y)*copy.srcPitch,size_t(copy.size));
}

void RecordSubmission(Frame& f,List& l,Queue& queue) {
    if (!l.closed) f.fail("executed list was not closed");
    if (l.error) {
        dcf_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(),2,"ddi12","list #%llu rejected: %s",l.id,l.error);
        f.fail(l.error);
    }
    if (l.type != queue.type) f.fail("command list type mismatch");
    if (f.lastQueue != queue.id || !l.tables.empty()) f.orderBefore(queue.id);
    for (auto& [id,obj] : l.objects) f.add(obj);
    for (auto& [id,r] : l.resources) SaveInitial(f,r,l.reads.contains(id));
    // Shader-visible descriptors are read at submission, RTVs/DSVs at recording.
    std::unordered_set<Id> seen = l.reads;
    std::unordered_set<const View*> emitted;
    for (auto& [heap,start,count,clear,position] : l.tables) {
        for (UINT i=0;i<count;++i) {
            auto it = heap->views.find(start+i);
            if (it == heap->views.end()) {
                if (count == 1) f.fail("unresolved descriptor");
                continue; // sparse tables can contain unbound slots
            }
            auto& view = it->second;
            if (!view.emit) {
                if (!f.error) dcf_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(),2,"ddi12",
                    "unsupported descriptor type=%u index=%u resource=%llu",UINT(heap->desc.Type),start+i,view.dest.resource);
                f.fail("unsupported descriptor"); continue;
            }
            if (view.resource && seen.insert(view.resource->id).second) {
                auto written = l.firstWrite.find(view.resource->id);
                SaveInitial(f,view.resource,!clear && (written == l.firstWrite.end() || written->second > position));
            }
            if (emitted.insert(&view).second) view.emit(f.commands,view.dest);
        }
    }
    f.written.insert(l.writes.begin(),l.writes.end());
    const Id baked = NewId();
    WriteReset(f.commands,l.id,baked,l.allocator,0,l.type);
    f.commands.AppendAligned(l.commands);
    WriteClose(f.commands,l.id,baked);
    WriteExecute(f.commands,queue.id,{&baked,1});
    f.lastQueue = queue.id;
}
void Device::execute(const std::shared_ptr<List>& list,const std::shared_ptr<Queue>& queue) {
    auto& l = *list;
    if (frame && !frame->error) {
        frame->add(queue);
        frame->add(list);
        RecordSubmission(*frame,l,*queue);
    }
    // The UMD may get a complete, independent drawing pass for a small
    // offscreen surface only once, long before an application samples it.
    // Freeze the producing submission, including all of its data at execution.
    // Never retain a partial pass, a swap chain or a recursive dependency.
    std::shared_ptr<Frame> producer;
    if (!l.error && l.outputs.size() == 1 && l.writes.size() == 1 &&
        l.resources.size() <= 32 && l.commands.Size() < (1u<<20) &&
        l.type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        auto output = *l.outputs.begin();
        const auto& d = l.resources.at(output)->desc;
        if (l.writes.contains(output) && !l.reads.contains(output) && d.Width <= 256 && d.Height <= 256 &&
            (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
            producer = std::make_shared<Frame>();
            producer->producer = true;
            producer->add(queue);
            producer->add(list);
            RecordSubmission(*producer,l,*queue);
            if (producer->error) producer.reset();
            else {
                producers.push_back(producer);
                if (producers.size() > 8) producers.pop_front();
            }
        }
    }
    for (auto& t : l.transitions) t.resource->transition(t.sub,t.after);
    for (auto& c : l.copies) SimulateCopy(c);
    // A shader may have updated any bound UAV. Drop stale CPU copies even
    // when a shader wrote data that cannot be inspected at the DDI boundary.
    auto invalidate = [](const Res& r) {
        if (!r) return;
        r->shadow.reset();
        r->producer.reset();
        r->history = "GPU unordered access";
    };
    for (auto rid : l.unorderedAccess) if (l.resources.contains(rid)) invalidate(l.resources.at(rid));
    for (auto& binding : l.tables) {
        auto& views = binding.heap->views;
        for (UINT i=0;i<binding.count;++i) {
            auto it = views.find(binding.start+i);
            if (it != views.end() && it->second.dest.uav.ViewDimension != D3D12_UAV_DIMENSION_UNKNOWN)
                invalidate(it->second.resource);
        }
    }
    for (auto id : l.outputs) if (l.writes.contains(id) && l.resources.contains(id)) {
        auto& target = *l.resources[id];
        target.shadow.reset();
        target.history = "rendered";
        target.producer = producer;
    }
}
void Execute(QueueHandle h,UINT n,const ListHandle* handles) {
    auto& dev = owner(h.pDrvPrivate);
    auto q = dev.queues.at(h.pDrvPrivate);
    for (UINT i=0;i<n;++i) {
        auto l = lookup(dev.lists,handles[i]);
        if (!l) {if (dev.frame) dev.frame->fail("untracked command list"); continue;}
        if (!dev.nativePresent && !l->outputs.empty() && q->type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            dev.lastDirect = q;
            dev.rendered.insert(l->outputs.begin(),l->outputs.end());
        }
        if (!dev.nativePresent && l->displaySource.pDrvPrivate &&
            l->closed && !l->error && l->copyCount == 1 && q->type == D3D12_COMMAND_LIST_TYPE_COPY) {
            auto source = lookup(dev.resources,l->displaySource);
            auto direct = dev.lastDirect.lock();
            if (source && direct && dev.rendered.contains(source->id)) {
                D3D12DDI_ARG_PRESENTSURFACE surface{l->displaySource,0};
                D3D12DDIARG_PRESENT_0001 args{};
                args.SurfacesToPresent = 1;
                args.phSurfacesToPresent = &surface;
                dev.rendered.clear();
                dev.present(*direct,args);
                continue;
            }
        }
        if (l->openedDestination && dev.frame)
            dev.frame->fail("ambiguous shared surface copy");
        dev.execute(l,q);
    }
}
void CreateFence(HRESULT hr,DeviceHandle d,D3D12DDI_HFENCE h,const D3D12DDIARG_CREATE_FENCE*) {
    if (SUCCEEDED(hr)) device(d).fences[h.pDrvPrivate] = std::make_shared<Fence>();
}
template<bool Signal>
void FenceOp(QueueHandle h,D3D12DDIARG_FENCE_OPERATION* a) {
    auto& dev = owner(h.pDrvPrivate);
    auto fence = lookup(dev.fences,a->Fence);
    if (!fence) {if (dev.frame) dev.frame->fail("unknown fence"); return;}
    if (dev.frame && !dev.frame->error) {
        auto& f = *dev.frame;
        auto q = dev.queues.at(h.pDrvPrivate);
        f.add(q);
        if (f.ids.insert(fence->id).second) WriteFence(f.objects,fence->id,fence->value);
        (Signal ? WriteSignal : WriteWait)(f.commands,q->id,fence->id,a->Value);
    }
    if (Signal) fence->value = a->Value;
}
bool Flush(Frame& f,Id queue,Id backbuffer,UINT interval) {
    auto& ipc = CaptureIpcClient::Get();
    auto& ring = RingStreamClient::Get();
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    if (!ring.BeginSession(f.number,f.start.QuadPart,double(freq.QuadPart)/1000.0,ipc.GetExeName().c_str(),12))
        return false;
    struct Abort {
        RingStreamClient& ring;
        bool success = false;
        ~Abort() { if (!success) ring.AbortSession(); }
    } guard{ring};
    ByteStream s;
    const auto send = [&](ByteStream& bytes) {
        const bool ok = ring.WriteBytes(bytes.Data(),bytes.Size());
        bytes.Clear();
        return ok;
    };
    WriteDriverInit(s,D3D_FEATURE_LEVEL_11_0,f.usesDxil);
    if (!send(s)) return false;
    std::vector<State> states;
    std::vector<Id> initial;
    for (auto& [id,snapshot] : f.resources) {
        auto& r = *snapshot.res;
        const auto& desc = r.desc;
        const auto count = desc.MipLevels * UINT(desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize);
        if (id == backbuffer) {
            WriteSwapBuffer(s,id,0,desc);
        } else {
            D3D12_HEAP_PROPERTIES props{};
            props.Type = r.heap && r.heap->cpu == D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE
                ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT;
            if (r.heap && r.heap->cpu == D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK &&
                desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) props.Type = D3D12_HEAP_TYPE_READBACK;
            props.CreationNodeMask = props.VisibleNodeMask = 1;
            WriteResource(s,id,desc,props,D3D12_HEAP_FLAG_NONE,snapshot.state,r.address);
        }
        states.push_back({id,snapshot.state,count,snapshot.subStates});
        if (!send(s)) return false;
    }
    if (!send(f.objects)) return false;
    for (auto& [id,snapshot] : f.resources) {
        if (!snapshot.initial) continue;
        auto& data = *snapshot.initial;
        WriteInitialContents(s,id,data.data(),data.size());
        initial.push_back(id);
        if (!send(s)) return false;
    }
    WriteInitialContentsList(s,initial);
    WriteCaptureScope(s,f.number);
    WriteCaptureBegin(s,states);
    if (!send(s) || (!f.prefix.Empty() && !send(f.prefix)) || !send(f.commands)) return false;
    WritePresent(s,queue,backbuffer,interval);
    WriteCaptureEnd(s,backbuffer);
    if (!send(s)) return false;
    std::wstring saved;
    guard.success = ring.EndSession(saved);
    if (guard.success) ipc.RecordCaptureSaved(saved);
    return guard.success;
}

void Device::present(Queue& q, const D3D12DDIARG_PRESENT_0001& args) {
    auto& ipc = CaptureIpcClient::Get();
    const bool trigger = ipc.PollTriggerOnPresent(++frameNo,12);
    if (frame) {
        auto f = std::move(frame);
        auto r = args.SurfacesToPresent && args.phSurfacesToPresent
               ? lookup(resources,args.phSurfacesToPresent[0].hSurface) : nullptr;
        if (!r || !f->resources.contains(r->id) || f->commands.Empty()) f->fail("presented surface not submitted");
        if (args.SurfacesToPresent != 1) f->fail("multiple present surfaces");
        ipc.SetCaptureState(dcf_drv::CAP_FLUSHING);
        try {
            if (!f->error && !Flush(*f,q.id,r->id,UINT(args.FlipInterval))) f->fail("stream write failed");
        } catch (...) {f->fail("frame assembly exception");}
        if (f->error) {
            ipc.SetCaptureState(dcf_drv::CAP_ERROR);
            dcf_drv::DebugLog(ipc.GetLogLevel(),1,"ddi12","frame %u failed: %s",f->number,f->error);
        }
    }
    if (trigger) {
        frame = std::make_unique<Frame>();
        frame->number = UINT(frameNo+1);
        QueryPerformanceCounter(&frame->start);
        frame->ids.insert(q.id);
        frame->objects.AppendAligned(q.create);
        ipc.SetCaptureState(dcf_drv::CAP_RECORDING);
    }
}
void Present(ListHandle,QueueHandle h,const D3D12DDIARG_PRESENT_0001* a,D3D12DDI_PRESENT_0051*,
             D3D12DDI_PRESENT_CONTEXTS_0051*,D3D12DDI_PRESENT_HWQUEUES_0051*) {
    if (!a || !h.pDrvPrivate) return;
    auto& dev = owner(h.pDrvPrivate);
    dev.nativePresent = true;
    dev.rendered.clear();
    dev.present(*dev.queues.at(h.pDrvPrivate),*a);
}

void DestroyDevice(DeviceHandle d) {
    auto& r = registry();
    auto it = r.devices.find(d.pDrvPrivate);
    if (it == r.devices.end()) return;
    for (auto& item : it->second->lists) r.owners.erase(item.first);
    for (auto& item : it->second->queues) r.owners.erase(item.first);
    r.devices.erase(it);
}
void OpenAllocation(HRESULT hr,DeviceHandle d,const D3D12DDIARG_OPENHEAP_0003*,D3D12DDI_HHEAP,
                    D3D12DDI_HRTRESOURCE,D3D12DDI_HPROTECTEDRESOURCESESSION_0030 protectedSession,ResourceHandle r) {
    if (SUCCEEDED(hr) && !protectedSession.pDrvPrivate && r.pDrvPrivate)
        device(d).opened.insert(r.pDrvPrivate);
}
void DestroyAllocation(DeviceHandle d,D3D12DDI_HHEAP heap,ResourceHandle resource) {
    if (resource.pDrvPrivate) {
        auto& dev = device(d);
        if (auto r = lookup(dev.resources,resource)) {
            dev.rendered.erase(r->id);
            r->error = "retired resource";
            r->shadow.reset();
        }
        dev.opened.erase(resource.pDrvPrivate);
        dev.resources.erase(resource.pDrvPrivate);
    }
    if (heap.pDrvPrivate) {
        if (auto mem = lookup(device(d).heaps,heap)) {
            mem->mapped = nullptr;
            mem->saved.reset();
        }
        device(d).heaps.erase(heap.pDrvPrivate);
    }
}
template<auto Member,class H>
void Destroy(DeviceHandle d,H h) {
    (device(d).*Member).erase(h.pDrvPrivate);
    if constexpr (std::is_same_v<H,ListHandle> || std::is_same_v<H,QueueHandle>)
        registry().owners.erase(h.pDrvPrivate);
}

template<class Table> void ObserveDevice(Table& t) {
    watch<CreateQueue>(t.pfnCreateCommandQueue);
    watch<CreateList>(t.pfnCreateCommandList);
    watch<CreateFence>(t.pfnCreateFence);
    watch<Shader>(t.pfnCreateVertexShader);
    watch<Shader>(t.pfnCreatePixelShader);
    watch<Shader>(t.pfnCreateComputeShader);
    watch<Shader>(t.pfnCreateGeometryShader);
    watch<Shader>(t.pfnCreateHullShader);
    watch<Shader>(t.pfnCreateDomainShader);
    watch<Layout>(t.pfnCreateElementLayout);
    watch<Blend>(t.pfnCreateBlendState);
    watch<Depth>(t.pfnCreateDepthStencilState);
    if constexpr (std::is_same_v<decltype(t.pfnCreateRasterizerState),PFND3D12DDI_CREATERASTERIZERSTATE_0102>)
        watch<Raster<D3D12DDI_RASTERIZER_DESC_0102>>(t.pfnCreateRasterizerState);
    else watch<Raster<D3D12DDI_RASTERIZER_DESC_0099>>(t.pfnCreateRasterizerState);
    if constexpr (std::is_same_v<decltype(t.pfnCreateRootSignature),PFND3D12DDI_CREATE_ROOT_SIGNATURE_0100>)
        watch<Root<D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100>>(t.pfnCreateRootSignature);
    else watch<Root<D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013>>(t.pfnCreateRootSignature);
    watch<Pipeline>(t.pfnCreatePipelineState);
    watch<IndirectSignature>(t.pfnCreateCommandSignature);
    if constexpr (std::is_same_v<decltype(t.pfnCreateHeapAndResource),PFND3D12DDI_CREATEHEAPANDRESOURCE_0109>)
        watch<Allocation<D3D12DDIARG_CREATERESOURCE_0109>>(t.pfnCreateHeapAndResource);
    else watch<Allocation<D3D12DDIARG_CREATERESOURCE_0088>>(t.pfnCreateHeapAndResource);
    watch<VirtualAddress>(t.pfnCheckResourceVirtualAddress);
    watch<Mapped>(t.pfnMapHeap);
    watch<Unmap,true>(t.pfnUnmapHeap);
    watch<CreateDescriptors>(t.pfnCreateDescriptorHeap);
    watch<HandleCPU>(t.pfnGetCPUDescriptorHandleForHeapStart);
    watch<HandleGPU>(t.pfnGetGPUDescriptorHandleForHeapStart);
    watch<Stride>(t.pfnGetDescriptorSizeInBytes);
    watch<RTV>(t.pfnCreateRenderTargetView);
    watch<DSV>(t.pfnCreateDepthStencilView);
    watch<Sampler>(t.pfnCreateSampler);
    watch<CopyDescriptors>(t.pfnCopyDescriptors);
    watch<CopySimple>(t.pfnCopyDescriptorsSimple);
    watch<SRV>(t.pfnCreateShaderResourceView);
    watch<CBV>(t.pfnCreateConstantBufferView);
    watch<UAV>(t.pfnCreateUnorderedAccessView);
    watch<OpenAllocation>(t.pfnOpenHeapAndResource);
    watch<DestroyAllocation,true>(t.pfnDestroyHeapAndResource);
    watch<Destroy<&Device::queues,QueueHandle>,true>(t.pfnDestroyCommandQueue);
    watch<Destroy<&Device::lists,ListHandle>,true>(t.pfnDestroyCommandList);
    watch<Destroy<&Device::fences,D3D12DDI_HFENCE>,true>(t.pfnDestroyFence);
    watch<Destroy<&Device::descriptors,HeapHandle>,true>(t.pfnDestroyDescriptorHeap);
    watch<Destroy<&Device::roots,D3D12DDI_HROOTSIGNATURE>,true>(t.pfnDestroyRootSignature);
    watch<Destroy<&Device::pipelines,D3D12DDI_HPIPELINESTATE>,true>(t.pfnDestroyPipelineState);
    watch<Destroy<&Device::indirect,D3D12DDI_HCOMMANDSIGNATURE>,true>(t.pfnDestroyCommandSignature);
    watch<Destroy<&Device::shaders,D3D12DDI_HSHADER>,true>(t.pfnDestroyShader);
    watch<Destroy<&Device::layouts,D3D12DDI_HELEMENTLAYOUT>,true>(t.pfnDestroyElementLayout);
    watch<Destroy<&Device::blends,D3D12DDI_HBLENDSTATE>,true>(t.pfnDestroyBlendState);
    watch<Destroy<&Device::rasters,D3D12DDI_HRASTERIZERSTATE>,true>(t.pfnDestroyRasterizerState);
    watch<Destroy<&Device::depths,D3D12DDI_HDEPTHSTENCILSTATE>,true>(t.pfnDestroyDepthStencilState);
}
inline constexpr auto Unsupported = [](ListHandle h, auto...) { list(h).fail("unsupported list operation"); };
template<class Table> void ObserveList(Table& t) {
    watch<Reset>(t.pfnResetCommandList);
    watch<Close>(t.pfnCloseCommandList);
    watch<Draw>(t.pfnDrawInstanced);
    watch<DrawIndexed>(t.pfnDrawIndexedInstanced);
    watch<Dispatch>(t.pfnDispatch);
    watch<Indirect>(t.pfnExecuteIndirect);
    watch<BindPipeline>(t.pfnSetPipelineState);
    watch<VertexBuffers>(t.pfnIASetVertexBuffers);
    watch<IndexBuffer>(t.pfnIASetIndexBuffer);
    watch<Topology>(t.pfnIaSetTopology);
    watch<Views>(t.pfnRsSetViewports);
    watch<Scissors>(t.pfnRsSetScissorRects);
    watch<Targets>(t.pfnOMSetRenderTargets);
    watch<ClearUint>(t.pfnClearUnorderedAccessViewUint);
    watch<ClearRT>(t.pfnClearRenderTargetView);
    watch<ClearDepth>(t.pfnClearDepthStencilView);
    watch<Transitions>(t.pfnResourceBarrier);
    watch<CopyBuffer>(t.pfnCopyBufferRegion);
    watch<CopyTexture>(t.pfnCopyTextureRegion);
    watch<CopyResource>(t.pfnResourceCopy);
    watch<DescriptorHeaps>(t.pfnSetDescriptorHeaps);
    watch<RootBind<false>>(t.pfnSetGraphicsRootSignature);
    watch<RootBind<true>>(t.pfnSetComputeRootSignature);
    watch<RootTable<false>>(t.pfnSetGraphicsRootDescriptorTable);
    watch<RootTable<true>>(t.pfnSetComputeRootDescriptorTable);
    watch<Constant<false>>(t.pfnSetGraphicsRoot32BitConstant);
    watch<Constant<true>>(t.pfnSetComputeRoot32BitConstant);
    watch<Constants<false>>(t.pfnSetGraphicsRoot32BitConstants);
    watch<Constants<true>>(t.pfnSetComputeRoot32BitConstants);
    watch<RootView<false,D3D12_ROOT_PARAMETER_TYPE_CBV>>(t.pfnSetGraphicsRootConstantBufferView);
    watch<RootView<false,D3D12_ROOT_PARAMETER_TYPE_SRV>>(t.pfnSetGraphicsRootShaderResourceView);
    watch<RootView<false,D3D12_ROOT_PARAMETER_TYPE_UAV>>(t.pfnSetGraphicsRootUnorderedAccessView);
    watch<RootView<true,D3D12_ROOT_PARAMETER_TYPE_CBV>>(t.pfnSetComputeRootConstantBufferView);
    watch<RootView<true,D3D12_ROOT_PARAMETER_TYPE_SRV>>(t.pfnSetComputeRootShaderResourceView);
    watch<RootView<true,D3D12_ROOT_PARAMETER_TYPE_UAV>>(t.pfnSetComputeRootUnorderedAccessView);
    watch<Present>(t.pfnPresent);
    watch<Unsupported>(t.pfnExecuteBundle);
    watch<Barriers>(t.pfnBarrier);
    watch<Unsupported>(t.pfnDispatchMesh);
    watch<Unsupported>(t.pfnDispatchRays);
    watch<Unsupported>(t.pfnResourceResolveSubresource);
    watch<Unsupported>(t.pfnWriteBufferImmediate);
}
void ObserveQueue(D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001& t) {
    watch<Execute,true>(t.pfnExecuteCommandLists);
    watch<FenceOp<true>,true>(t.pfnSignalFence);
    watch<FenceOp<false>,true>(t.pfnWaitForFence);
}

template<class T> void Install(void* data, SIZE_T size) {
    if (size != sizeof(T)) return;
    T copy;
    std::memcpy(&copy,data,sizeof(T));
    if constexpr (requires { copy.pfnCreateCommandList; }) ObserveDevice(copy);
    else if constexpr (requires { copy.pfnDrawInstanced; }) ObserveList(copy);
    else ObserveQueue(copy);
    std::memcpy(data,&copy,sizeof(T));
}
UINT Supported(UINT api, UINT version) {
    const UINT build = version >> 16;
    return api == D3D12DDI_INTERFACE_VERSION_R8 && build >= 99 && build <= 110 ? build : 0;
}
void SelectBuild(SIZE_T,AdapterHandle h,const D3D12DDIARG_CALCPRIVATEDEVICESIZE* args) {
    const UINT build = Supported(args->Interface,args->Version);
    registry().builds[h.pDrvPrivate] = build;
    dcf_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(),2,"ddi12",
                      "interface=%08X version=%08X build=%u",args->Interface,args->Version,build);
}
void Created(HRESULT hr,AdapterHandle h,const D3D12DDIARG_CREATEDEVICE_0003* a) {
    if (FAILED(hr)) return;
    auto& reg = registry();
    if (auto build = Supported(a->Interface,a->Version)) {
        reg.builds[h.pDrvPrivate] = build;
        reg.devices[a->hDrvDevice.pDrvPrivate] = std::make_shared<Device>();
    }
}
void Closed(HRESULT hr,AdapterHandle h) {
    if (SUCCEEDED(hr)) registry().builds.erase(h.pDrvPrivate);
}
void Fill(HRESULT hr,AdapterHandle h,D3D12DDI_TABLE_TYPE type,void* data,SIZE_T size,UINT,
          D3D12DDI_HRTTABLE) {
    if (FAILED(hr) || !data) return;
    const UINT build = lookup(registry().builds,h);
    dcf_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(),3,"ddi12",
                      "FillDDITable type=%u size=%zu build=%u",UINT(type),size,build);
    if (!build) return;
    switch (type) {
    case D3D12DDI_TABLE_TYPE_DEVICE_CORE:
        if (build >= 109) Install<D3D12DDI_DEVICE_FUNCS_CORE_0109>(data,size);
        else if (build >= 108) Install<D3D12DDI_DEVICE_FUNCS_CORE_0108>(data,size);
        else if (build >= 102) Install<D3D12DDI_DEVICE_FUNCS_CORE_0102>(data,size);
        else if (build >= 100) Install<D3D12DDI_DEVICE_FUNCS_CORE_0100>(data,size);
        else Install<D3D12DDI_DEVICE_FUNCS_CORE_0099>(data,size);
        break;
    case D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D:
        if (build >= 108) Install<D3D12DDI_COMMAND_LIST_FUNCS_3D_0108>(data,size);
        else Install<D3D12DDI_COMMAND_LIST_FUNCS_3D_0099>(data,size);
        break;
    case D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D:
        Install<D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001>(data,size);
        break;
    default: break;
    }
}
} // namespace

bool Attach(D3D12DDIARG_OPENADAPTER* args) {
    if (!args || !args->pAdapterFuncs || !args->hAdapter.pDrvPrivate) return false;
    std::lock_guard guard(Lock());
    auto copy = *args->pAdapterFuncs;
    if (!copy.pfnCalcPrivateDeviceSize || !copy.pfnCreateDevice || !copy.pfnFillDDITable) return false;
    watch<SelectBuild>(copy.pfnCalcPrivateDeviceSize);
    watch<Created>(copy.pfnCreateDevice);
    watch<Fill>(copy.pfnFillDDITable);
    watch<DestroyDevice,true>(copy.pfnDestroyDevice);
    watch<Closed>(copy.pfnCloseAdapter);
    CaptureIpcClient::Get().EnsureConnected();
    *args->pAdapterFuncs = copy;
    return true;
}
} // namespace dcf::ddi12

bool dcf::AttachAdapter12(void* args) noexcept {
    try { return ddi12::Attach(static_cast<D3D12DDIARG_OPENADAPTER*>(args)); }
    catch (...) { return false; }
}

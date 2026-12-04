#pragma once

#include "capture/ddi11_headers.h"
#include "capture/dxbc_recover.h"
#include "common/ipc_protocol.h"
#include "rdc/d3d11_chunk_writer.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dcf {

// ============================================================================
// Side-Map Records (keyed by raw NVIDIA pDrvPrivate; pDrvPrivate NEVER replaced)
// ============================================================================

struct SubresourceBytes {
    std::vector<uint8_t> data;
    uint32_t             rowPitch   = 0;
    uint32_t             depthPitch = 0;
};

struct ResourceRecord {
    ResourceId id          = kNullResourceId;
    void*      drvPrivate  = nullptr; // Current raw NVIDIA D3D10DDI_HRESOURCE::pDrvPrivate

    D3D10DDIRESOURCE_TYPE dimension  = D3D10DDIRESOURCE_BUFFER;
    D3D11_USAGE           usage      = D3D11_USAGE_DEFAULT;
    UINT                  ddiUsage   = 0;
    UINT                  ddiBind    = 0;
    UINT                  ddiMap     = 0;
    UINT                  ddiMisc    = 0;
    DXGI_FORMAT           format     = DXGI_FORMAT_UNKNOWN;
    DXGI_SAMPLE_DESC      sampleDesc = { 1, 0 };
    UINT                  mipLevels  = 1;
    UINT                  arraySize  = 1;
    UINT                  byteStride = 0;
    std::vector<D3D10DDI_MIPINFO> mipInfos;

    // Translated D3D11 API descs (only the matching one is populated)
    D3D11_BUFFER_DESC    bufDesc   = {};
    D3D11_TEXTURE1D_DESC tex1DDesc = {};
    D3D11_TEXTURE2D_DESC tex2DDesc = {};
    D3D11_TEXTURE3D_DESC tex3DDesc = {};

    bool isSwapBufferCandidate = false;
    bool isConfirmedSwapBuffer = false;
    uint32_t swapBufferIndex   = 0;

    // Lifecycle & initial-state tracking
    uint64_t createdAtCaptureEpoch = 0; // 0 if created outside active capture, else == activeCaptureEpoch
    bool     hasContents           = false; // true if initialized at creation or ever written
    bool     createdViaOpen        = false; // OpenResource (shared cross-process)

    // Immutable / initial creation CPU data (always populated for IMMUTABLE resources)
    std::vector<uint8_t>          immutableBufferBytes;
    std::vector<SubresourceBytes> immutableTexSubresources;

    // Live CPU shadow copy (used for buffers with initial data & dynamic Map/Unmap diff tracking)
    std::vector<uint8_t>          cpuShadow;
};

enum class ViewKind : uint8_t {
    SRV = 0,
    RTV = 1,
    DSV = 2,
    UAV = 3,
};

struct ViewRecord {
    ResourceId                      id          = kNullResourceId;
    void*                           drvPrivate  = nullptr;
    ViewKind                        kind        = ViewKind::SRV;
    ResourceId                      resourceId  = kNullResourceId;
    std::shared_ptr<ResourceRecord> resource;

    bool usesV1Desc = false;
    D3D11_SHADER_RESOURCE_VIEW_DESC  srvDesc  = {};
    D3D11_SHADER_RESOURCE_VIEW_DESC1 srvDesc1 = {};
    D3D11_RENDER_TARGET_VIEW_DESC    rtvDesc  = {};
    D3D11_RENDER_TARGET_VIEW_DESC1   rtvDesc1 = {};
    D3D11_DEPTH_STENCIL_VIEW_DESC    dsvDesc  = {};
    D3D11_UNORDERED_ACCESS_VIEW_DESC  uavDesc  = {};
    D3D11_UNORDERED_ACCESS_VIEW_DESC1 uavDesc1 = {};

    bool hasUavCounter = false; // Buffer UAV with APPEND or COUNTER flag
};

struct SoDeclOwned {
    uint32_t    stream         = 0;
    std::string semanticName;
    uint32_t    semanticIndex  = 0;
    uint8_t     startComponent = 0;
    uint8_t     componentCount = 0;
    uint8_t     outputSlot     = 0;
};

struct ShaderRecord {
    ResourceId               id         = kNullResourceId;
    void*                    drvPrivate = nullptr;
    ShaderStageKind          stage      = ShaderStageKind::Vertex;
    std::vector<uint8_t>     dxbc;
    bool                     recoveredOriginal = false;
    std::vector<DxbcSigParam> inputSigParams;
    std::vector<DxbcSigParam> outputSigParams;

    // Optional Stream Output metadata (only for CreateGeometryShaderWithStreamOutput)
    bool                     hasStreamOut     = false;
    std::vector<SoDeclOwned> soDecls;
    std::vector<uint32_t>    soBufferStrides;
    uint32_t                 soRasterizedStream = 0;
};

struct InputElementOwned {
    std::string                  semanticName;
    UINT                         semanticIndex        = 0;
    DXGI_FORMAT                  format               = DXGI_FORMAT_UNKNOWN;
    UINT                         inputSlot            = 0;
    UINT                         alignedByteOffset    = 0;
    D3D11_INPUT_CLASSIFICATION   inputSlotClass       = D3D11_INPUT_PER_VERTEX_DATA;
    UINT                         instanceDataStepRate = 0;
    UINT                         ddiInputRegister     = 0;
};

struct InputLayoutRecord {
    ResourceId                     id         = kNullResourceId;
    void*                          drvPrivate = nullptr;
    std::vector<InputElementOwned> elements;
    bool                           resolved   = false;
    std::vector<uint8_t>           signatureDxbc;
};

struct BlendStateRecord {
    ResourceId        id         = kNullResourceId;
    void*             drvPrivate = nullptr;
    bool              usesV1     = false;
    D3D11_BLEND_DESC  desc       = {};
    D3D11_BLEND_DESC1 desc1      = {};
};

struct DepthStencilStateRecord {
    ResourceId               id         = kNullResourceId;
    void*                    drvPrivate = nullptr;
    D3D11_DEPTH_STENCIL_DESC desc       = {};
};

struct RasterizerStateRecord {
    ResourceId             id         = kNullResourceId;
    void*                  drvPrivate = nullptr;
    bool                   usesV2     = false;
    D3D11_RASTERIZER_DESC  desc       = {};
    D3D11_RASTERIZER_DESC2 desc2      = {};
};

struct SamplerRecord {
    ResourceId         id         = kNullResourceId;
    void*              drvPrivate = nullptr;
    D3D11_SAMPLER_DESC desc       = {};
};

struct QueryRecord {
    ResourceId       id          = kNullResourceId;
    void*            drvPrivate  = nullptr;
    bool             isPredicate = false;
    D3D11_QUERY_DESC desc        = {};
};

// Tracks an active CPU Map() call so Unmap() can serialize exact written byte ranges
struct ActiveMapInfo {
    ResourceId           resourceId     = kNullResourceId;
    UINT                 subresource    = 0;
    D3D11_MAP            mapType        = D3D11_MAP_WRITE_DISCARD;
    UINT                 mapFlags       = 0;
    void*                mappedPtr      = nullptr;
    UINT                 rowPitch       = 0;
    UINT                 depthPitch     = 0;
    uint32_t             subresByteSize = 0;
    std::vector<uint8_t> preMapSnapshot; // Used for WRITE_NO_OVERWRITE / WRITE diffing
    bool                 recordedMapChunk = false;
};

// Snapshot of a resource's initial GPU contents at the beginning of the captured frame
struct CapturedInitialResource {
    ResourceId                    resourceId = kNullResourceId;
    bool                          isBuffer   = false;
    std::vector<uint8_t>          bufferBytes;
    std::vector<SubresourceBytes> texSubresources;
    bool                          valid      = false;
};

// Holds everything accumulated for a single in-progress frame capture
struct ActiveFrameCapture {
    uint64_t                   epoch        = 0;
    uint32_t                   frameNumber  = 0;
    uint64_t                   startQpc     = 0;
    ResourceId                 presentSwapBufferId = kNullResourceId;
    uint32_t                   presentSyncInterval = 1;
    uint32_t                   presentFlags        = 0;

    D3D11PipelineStateSnapshot startState;
    ByteStream                 cmdStream;

    // Ordered creation dependency tracking (survives mid-frame Destroy*)
    std::unordered_set<ResourceId>                              referencedIds;
    std::vector<std::shared_ptr<ResourceRecord>>                capturedResources;
    std::vector<std::shared_ptr<ViewRecord>>                    capturedViews;
    std::vector<std::shared_ptr<ShaderRecord>>                  capturedShaders;
    std::vector<std::shared_ptr<InputLayoutRecord>>             capturedInputLayouts;
    std::vector<std::shared_ptr<BlendStateRecord>>              capturedBlendStates;
    std::vector<std::shared_ptr<DepthStencilStateRecord>>       capturedDepthStates;
    std::vector<std::shared_ptr<RasterizerStateRecord>>         capturedRastStates;
    std::vector<std::shared_ptr<SamplerRecord>>                 capturedSamplers;
    std::vector<std::shared_ptr<QueryRecord>>                   capturedQueries;

    // Initial contents captured via Copy-on-First-Write OR at CaptureEnd for read-only resources
    std::unordered_map<ResourceId, CapturedInitialResource>     initialResources;
    std::unordered_map<ResourceId, uint32_t>                    initialUavCounters;
    std::unordered_set<ResourceId>                              snapshottedThisFrame;
    std::unordered_set<ResourceId>                              writtenThisFrame;

    void Reset(uint64_t newEpoch, uint32_t frameNum) {
        epoch = newEpoch;
        frameNumber = frameNum;
        LARGE_INTEGER qpc = {};
        QueryPerformanceCounter(&qpc);
        startQpc = static_cast<uint64_t>(qpc.QuadPart);
        presentSwapBufferId = kNullResourceId;
        presentSyncInterval = 1;
        presentFlags = 0;
        startState.Clear();
        cmdStream.Clear();
        referencedIds.clear();
        capturedResources.clear();
        capturedViews.clear();
        capturedShaders.clear();
        capturedInputLayouts.clear();
        capturedBlendStates.clear();
        capturedDepthStates.clear();
        capturedRastStates.clear();
        capturedSamplers.clear();
        capturedQueries.clear();
        initialResources.clear();
        initialUavCounters.clear();
        snapshottedThisFrame.clear();
        writtenThisFrame.clear();
    }
};

struct AdapterRecord {
    void*                     hDrvAdapter       = nullptr;
    D3D10_2DDI_ADAPTERFUNCS   origAdapterFuncs  = {};
    D3D10_2DDI_ADAPTERFUNCS*  pRuntimeTable     = nullptr;
    HMODULE                   hOrigNvldumd      = nullptr;
};

struct DeviceContext {
    void*                                   hDrvDevice        = nullptr; // Raw NVIDIA pDrvPrivate
    D3D10DDI_HRTDEVICE                      hRTDevice         = { nullptr };
    D3D10DDI_HRTCORELAYER                   hRTCoreLayer      = { nullptr };
    UINT                                    ddiInterface      = 0;
    UINT                                    ddiVersion        = 0;

    // Original NVIDIA function tables & callbacks
    D3DWDDM2_6DDI_DEVICEFUNCS               origFuncs         = {};
    D3DWDDM2_6DDI_DEVICEFUNCS*              pRuntimeFuncs     = nullptr;
    DXGI1_6_1_DDI_BASE_FUNCTIONS            origDxgiFuncs     = {};
    DXGI1_6_1_DDI_BASE_FUNCTIONS*           pRuntimeDxgiFuncs = nullptr;

    D3DWDDM2_6DDI_CORELAYER_DEVICECALLBACKS origUMCallbacks    = {};
    D3DWDDM2_6DDI_CORELAYER_DEVICECALLBACKS wrappedUMCallbacks = {};
    const D3DDDI_DEVICECALLBACKS*           pKTCallbacks       = nullptr;

    // Monotonic RDC resource IDs (immediateContextId allocated on device creation)
    ResourceId                              immediateContextId = kNullResourceId;
    std::atomic<uint64_t>                   nextResourceId{ 100 };

    // Fine-grained object map lock (NEVER held across real NVIDIA calls)
    SRWLOCK objLock = SRWLOCK_INIT;
    std::unordered_map<void*, std::shared_ptr<ResourceRecord>>          resources;
    std::unordered_map<void*, std::shared_ptr<ViewRecord>>              views;
    std::unordered_map<void*, std::shared_ptr<ShaderRecord>>            shaders;
    std::unordered_map<void*, std::shared_ptr<InputLayoutRecord>>       inputLayouts;
    std::unordered_map<void*, std::shared_ptr<BlendStateRecord>>        blendStates;
    std::unordered_map<void*, std::shared_ptr<DepthStencilStateRecord>> depthStates;
    std::unordered_map<void*, std::shared_ptr<RasterizerStateRecord>>   rastStates;
    std::unordered_map<void*, std::shared_ptr<SamplerRecord>>           samplers;
    std::unordered_map<void*, std::shared_ptr<QueryRecord>>             queries;

    // Secondary lookup by ResourceId for live state reference resolution
    std::unordered_map<ResourceId, std::shared_ptr<ResourceRecord>>     resourcesById;
    std::unordered_map<ResourceId, std::shared_ptr<ViewRecord>>         viewsById;
    std::unordered_map<ResourceId, std::shared_ptr<ShaderRecord>>       shadersById;
    std::unordered_map<ResourceId, std::shared_ptr<InputLayoutRecord>>  inputLayoutsById;
    std::unordered_map<ResourceId, std::shared_ptr<BlendStateRecord>>   blendStatesById;
    std::unordered_map<ResourceId, std::shared_ptr<DepthStencilStateRecord>> depthStatesById;
    std::unordered_map<ResourceId, std::shared_ptr<RasterizerStateRecord>>   rastStatesById;
    std::unordered_map<ResourceId, std::shared_ptr<SamplerRecord>>      samplersById;
    std::unordered_map<ResourceId, std::shared_ptr<QueryRecord>>        queriesById;

    // Recursive immediate-context lock for pipeline state, Map tracking & capture recording
    CRITICAL_SECTION ctxLock;

    D3D11PipelineStateSnapshot liveState;
    // Active CPU maps keyed by (drvPrivate_ptr ^ (subresource << 48)) or struct pair
    std::unordered_map<uint64_t, ActiveMapInfo> activeMaps;

    // Frame & Capture state machine
    uint64_t                frameCounter       = 0;
    uint64_t                captureEpoch       = 0;
    dcf_drv::CaptureState    captureState       = dcf_drv::CAP_IDLE;
    uint32_t                nextSwapBufIdx     = 0;
    bool                    seenRealDxgiPresent = false;
    bool                    seenCrossAdapterCopyPresent = false;
    bool                    hasCommandsSincePresent = false;
    bool                    swapCandidateWrittenSincePresent = false;
    std::shared_ptr<ResourceRecord> lastSwapCandidate;
    ActiveFrameCapture      activeCap;

    // Adapter info for DriverInit chunk
    D3D11InitParamsData     initParams;

    DeviceContext();
    ~DeviceContext();

    ResourceId AllocId() { return nextResourceId.fetch_add(1, std::memory_order_relaxed); }

    bool IsRecording() const { return captureState == dcf_drv::CAP_RECORDING; }

    // Reference tracking during active capture (caller holds ctxLock; acquires objLock briefly)
    void MarkReferencedResource(const std::shared_ptr<ResourceRecord>& rec);
    void MarkReferencedView(const std::shared_ptr<ViewRecord>& rec);
    void MarkReferencedShader(const std::shared_ptr<ShaderRecord>& rec);
    void MarkReferencedInputLayout(const std::shared_ptr<InputLayoutRecord>& rec);
    void MarkReferencedBlendState(const std::shared_ptr<BlendStateRecord>& rec);
    void MarkReferencedDepthState(const std::shared_ptr<DepthStencilStateRecord>& rec);
    void MarkReferencedRastState(const std::shared_ptr<RasterizerStateRecord>& rec);
    void MarkReferencedSampler(const std::shared_ptr<SamplerRecord>& rec);
    void MarkReferencedQuery(const std::shared_ptr<QueryRecord>& rec);

    // Resolves every non-null ResourceId in a D3D11PipelineStateSnapshot and marks them referenced
    void MarkSnapshotReferenced(const D3D11PipelineStateSnapshot& st);

    // Ensures bound InputLayout has semantic names resolved against currently bound VS
    void EnsureBoundInputLayoutResolved();

    // Lookup helpers (acquires objLock shared)
    std::shared_ptr<ResourceRecord>          FindResource(void* pDrv);
    std::shared_ptr<ViewRecord>              FindView(void* pDrv);
    std::shared_ptr<ShaderRecord>            FindShader(void* pDrv);
    std::shared_ptr<InputLayoutRecord>       FindInputLayout(void* pDrv);
    std::shared_ptr<BlendStateRecord>        FindBlendState(void* pDrv);
    std::shared_ptr<DepthStencilStateRecord> FindDepthState(void* pDrv);
    std::shared_ptr<RasterizerStateRecord>   FindRastState(void* pDrv);
    std::shared_ptr<SamplerRecord>           FindSampler(void* pDrv);
    std::shared_ptr<QueryRecord>             FindQuery(void* pDrv);
};

// Global concurrent registries for active adapters, devices, and CoreLayer->Device mapping
class DdiRegistry {
public:
    static DdiRegistry& Get();

    void RegisterAdapter(void* hDrvAdapter, std::shared_ptr<AdapterRecord> rec);
    std::shared_ptr<AdapterRecord> FindAdapter(void* hDrvAdapter);
    std::shared_ptr<AdapterRecord> UnregisterAdapter(void* hDrvAdapter);

    void RegisterDevice(void* hDrvDevice, void* hRTCoreLayer, std::shared_ptr<DeviceContext> ctx);
    std::shared_ptr<DeviceContext> FindDevice(void* hDrvDevice);
    std::shared_ptr<DeviceContext> FindDeviceByCoreLayer(void* hRTCoreLayer);
    std::shared_ptr<DeviceContext> UnregisterDevice(void* hDrvDevice);

private:
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::unordered_map<void*, std::shared_ptr<AdapterRecord>> adapters_;
    std::unordered_map<void*, std::shared_ptr<DeviceContext>> devices_;
    std::unordered_map<void*, std::shared_ptr<DeviceContext>> coreLayerToDevice_;
};

// Thread-local guards for internal staging readback calls (suppress SetErrorCb & hook recursion)
extern thread_local bool    tls_inInternalDdiCall;
extern thread_local bool    tls_suppressSetError;
extern thread_local HRESULT tls_lastInternalError;

// Shared SetErrorCb wrapper installed in every hooked device's UMCallbacks
VOID APIENTRY Hook_SetErrorCb(D3D10DDI_HRTCORELAYER hRTCoreLayer, HRESULT hr);

// Helper for activeMaps key
inline uint64_t MakeMapKey(void* drvPrivate, UINT subresource) {
    return reinterpret_cast<uintptr_t>(drvPrivate) ^
           (static_cast<uint64_t>(subresource) * 0x9E3779B97F4A7C15ULL);
}

// Resolves InputLayout elements using a VS's parsed ISGN (or synthesizes fallback VS DXBC)
bool ResolveInputLayoutAgainstVS(InputLayoutRecord& layout, const ShaderRecord* vs);
void EnsureInputLayoutFallbackResolved(InputLayoutRecord& layout);

} // namespace dcf

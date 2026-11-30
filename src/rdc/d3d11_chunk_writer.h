#pragma once

#include "rdc/d3d11_chunks.h"
#include "rdc/rdc_writer.h"

#include <d3d11_3.h>
#include <cstdint>
#include <string>
#include <vector>

namespace rd {

struct D3D11InitParamsData {
    D3D_DRIVER_TYPE    driverType       = D3D_DRIVER_TYPE_HARDWARE;
    uint32_t           flags            = 0;
    uint32_t           sdkVersion       = D3D11_SDK_VERSION;
    uint32_t           numFeatureLevels = 1;
    D3D_FEATURE_LEVEL  featureLevels[16] = { D3D_FEATURE_LEVEL_11_0 };

    std::string        adapterDescription = "NVIDIA GPU (Driver-Native DDI Capture)";
    uint32_t           vendorId = 0x10DEu;
    uint32_t           deviceId = 0;
    uint32_t           subSysId = 0;
    uint32_t           revision = 0;
    uint64_t           dedicatedVideoMemory  = 0;
    uint64_t           dedicatedSystemMemory = 0;
    uint64_t           sharedSystemMemory    = 0;
    LUID               adapterLuid           = { 0, 0 };

    uint32_t           vendorExtensions = 0; // GPUVendor::Unknown
    uint32_t           vendorUav        = 0xFFFFFFFFu;
};

struct InitialContentsNeededEntry {
    ResourceId id      = kNullResourceId;
    bool       written = true;
};

// ID-based mirror of RenderDuck's D3D11RenderState for CaptureBegin serialization
struct D3D11PipelineStateSnapshot {
    static constexpr uint32_t kNumVBs        = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; // 32
    static constexpr uint32_t kNumCBs        = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT; // 14
    static constexpr uint32_t kNumSRVs       = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; // 128
    static constexpr uint32_t kNumSamplers   = D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT; // 16
    static constexpr uint32_t kNumInstances  = D3D11_SHADER_MAX_INTERFACES; // 256
    static constexpr uint32_t kNumUAVs       = D3D11_1_UAV_SLOT_COUNT; // 64
    static constexpr uint32_t kNumSO         = D3D11_SO_BUFFER_SLOT_COUNT; // 4
    static constexpr uint32_t kNumViewports  = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE; // 16
    static constexpr uint32_t kNumRTVs       = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; // 8

    struct IAState {
        ResourceId               layout = kNullResourceId;
        D3D11_PRIMITIVE_TOPOLOGY topo   = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        ResourceId               vbs[kNumVBs]     = {};
        uint32_t                 strides[kNumVBs] = {};
        uint32_t                 offsets[kNumVBs] = {};
        ResourceId               indexBuffer = kNullResourceId;
        DXGI_FORMAT              indexFormat = DXGI_FORMAT_UNKNOWN;
        uint32_t                 indexOffset = 0;
    } ia;

    struct ShaderState {
        ResourceId object = kNullResourceId;
        ResourceId constantBuffers[kNumCBs] = {};
        uint32_t   cbOffsets[kNumCBs]       = {};
        uint32_t   cbCounts[kNumCBs]        = {};
        ResourceId srvs[kNumSRVs]           = {};
        ResourceId samplers[kNumSamplers]   = {};
        ResourceId instances[kNumInstances] = {};
        uint32_t   numInstances             = 0;

        ShaderState() {
            for (uint32_t i = 0; i < kNumCBs; ++i) {
                cbCounts[i] = 4096;
            }
        }
    } vs, hs, ds, gs, ps, cs;

    ResourceId csUavs[kNumUAVs] = {};

    struct SOState {
        ResourceId buffers[kNumSO] = {};
        uint32_t   offsets[kNumSO] = {};
    } so;

    struct RSState {
        uint32_t       numViews    = 0;
        uint32_t       numScissors = 0;
        D3D11_VIEWPORT viewports[kNumViewports] = {};
        RECT           scissors[kNumViewports]  = {};
        ResourceId     state = kNullResourceId;
    } rs;

    struct OMState {
        ResourceId depthStencilState = kNullResourceId;
        uint32_t   stencRef          = 0;
        ResourceId blendState        = kNullResourceId;
        float      blendFactor[4]    = { 1.0f, 1.0f, 1.0f, 1.0f };
        uint32_t   sampleMask        = 0xFFFFFFFFu;
        ResourceId depthView         = kNullResourceId;
        ResourceId renderTargets[kNumRTVs] = {};
        uint32_t   uavStartSlot      = kNumRTVs;
        ResourceId uavs[kNumUAVs]    = {};
    } om;

    ResourceId predicate      = kNullResourceId;
    int32_t    predicateValue = 0;

    void Clear();
};

struct TextureSubresourcePayload {
    const void* data       = nullptr;
    uint32_t    byteLength = 0;
    uint32_t    rowPitch   = 0;
    uint32_t    depthPitch = 0;
};

// Stateless 1:1 D3D11 RDC wire chunk encoders matching RenderDuck v1.44 (section version 0x14).
namespace d3d11_rdc {

// --- System & Device Lifecycle Chunks ---
void WriteDriverInit(ByteStream& out, const D3D11InitParamsData& params);
void WriteDeviceInitialisation(ByteStream& out, ResourceId immediateContextId);
void WriteInitialContentsList(ByteStream& out, const std::vector<InitialContentsNeededEntry>& entries);
void WriteCaptureScope(ByteStream& out, uint32_t frameNumber);
void WriteCaptureBegin(ByteStream& out, const D3D11PipelineStateSnapshot& state);
void WriteCaptureEnd(ByteStream& out, ResourceId contextId);
void WriteSetResourceName(ByteStream& out, ResourceId resourceId, const char* name);

// --- Resource & State Creation Chunks ---
void WriteCreateSwapBuffer(ByteStream& out, uint32_t bufferIndex, ResourceId swapBufferId,
                           const D3D11_TEXTURE2D_DESC& desc);

void WriteCreateBuffer(ByteStream& out, const D3D11_BUFFER_DESC& desc, ResourceId bufferId,
                       const void* initialData, bool hadInitialDataParam = true);

void WriteCreateTexture1D(ByteStream& out, const D3D11_TEXTURE1D_DESC& desc, ResourceId texId,
                          const std::vector<TextureSubresourcePayload>* initialSubresources = nullptr);

void WriteCreateTexture2D(ByteStream& out, const D3D11_TEXTURE2D_DESC& desc, ResourceId texId,
                          const std::vector<TextureSubresourcePayload>* initialSubresources = nullptr);

void WriteCreateTexture2D1(ByteStream& out, const D3D11_TEXTURE2D_DESC1& desc, ResourceId texId,
                           const std::vector<TextureSubresourcePayload>* initialSubresources = nullptr);

void WriteCreateTexture3D(ByteStream& out, const D3D11_TEXTURE3D_DESC& desc, ResourceId texId,
                          const std::vector<TextureSubresourcePayload>* initialSubresources = nullptr);

void WriteCreateTexture3D1(ByteStream& out, const D3D11_TEXTURE3D_DESC1& desc, ResourceId texId,
                           const std::vector<TextureSubresourcePayload>* initialSubresources = nullptr);

void WriteCreateSRV(ByteStream& out, ResourceId resourceId,
                    const D3D11_SHADER_RESOURCE_VIEW_DESC* desc, ResourceId viewId);
void WriteCreateSRV1(ByteStream& out, ResourceId resourceId,
                     const D3D11_SHADER_RESOURCE_VIEW_DESC1* desc, ResourceId viewId);
void WriteCreateRTV(ByteStream& out, ResourceId resourceId,
                    const D3D11_RENDER_TARGET_VIEW_DESC* desc, ResourceId viewId);
void WriteCreateRTV1(ByteStream& out, ResourceId resourceId,
                     const D3D11_RENDER_TARGET_VIEW_DESC1* desc, ResourceId viewId);
void WriteCreateDSV(ByteStream& out, ResourceId resourceId,
                    const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ResourceId viewId);
void WriteCreateUAV(ByteStream& out, ResourceId resourceId,
                    const D3D11_UNORDERED_ACCESS_VIEW_DESC* desc, ResourceId viewId);
void WriteCreateUAV1(ByteStream& out, ResourceId resourceId,
                     const D3D11_UNORDERED_ACCESS_VIEW_DESC1* desc, ResourceId viewId);

void WriteCreateInputLayout(ByteStream& out,
                            const D3D11_INPUT_ELEMENT_DESC* elements, uint32_t numElements,
                            const void* shaderBytecode, size_t bytecodeLength,
                            ResourceId layoutId);

void WriteCreateShader(ByteStream& out, ShaderStageKind stage,
                       const void* shaderBytecode, size_t bytecodeLength,
                       ResourceId shaderId, ResourceId classLinkageId = kNullResourceId);

void WriteCreateGeometryShaderWithStreamOutput(
    ByteStream& out, const void* shaderBytecode, size_t bytecodeLength,
    const D3D11_SO_DECLARATION_ENTRY* soDecl, uint32_t numEntries,
    const uint32_t* bufferStrides, uint32_t numStrides, uint32_t rasterizedStream,
    ResourceId shaderId, ResourceId classLinkageId = kNullResourceId);

void WriteCreateBlendState(ByteStream& out, const D3D11_BLEND_DESC& desc, ResourceId stateId);
void WriteCreateBlendState1(ByteStream& out, const D3D11_BLEND_DESC1& desc, ResourceId stateId);
void WriteCreateDepthStencilState(ByteStream& out, const D3D11_DEPTH_STENCIL_DESC& desc, ResourceId stateId);
void WriteCreateRasterizerState(ByteStream& out, const D3D11_RASTERIZER_DESC& desc, ResourceId stateId);
void WriteCreateRasterizerState1(ByteStream& out, const D3D11_RASTERIZER_DESC1& desc, ResourceId stateId);
void WriteCreateRasterizerState2(ByteStream& out, const D3D11_RASTERIZER_DESC2& desc, ResourceId stateId);
void WriteCreateSamplerState(ByteStream& out, const D3D11_SAMPLER_DESC& desc, ResourceId stateId);
void WriteCreateQuery(ByteStream& out, const D3D11_QUERY_DESC& desc, ResourceId queryId);
void WriteCreateQuery1(ByteStream& out, const D3D11_QUERY_DESC1& desc, ResourceId queryId);
void WriteCreatePredicate(ByteStream& out, const D3D11_QUERY_DESC& desc, ResourceId predicateId);

// --- Initial Contents Chunks (Buffers embed initial contents directly in CreateBuffer!) ---
void WriteInitialStateUAV(ByteStream& out, ResourceId uavId, uint32_t hiddenCounter);
void WriteInitialStateTexture1D(ByteStream& out, ResourceId texId,
                                const std::vector<TextureSubresourcePayload>& subresources);
void WriteInitialStateTexture2D(ByteStream& out, ResourceId texId,
                                const std::vector<TextureSubresourcePayload>& subresources);
void WriteInitialStateTexture3D(ByteStream& out, ResourceId texId,
                                const std::vector<TextureSubresourcePayload>& subresources);

// --- Context State & Command Chunks ---
void WriteIASetInputLayout(ByteStream& out, ResourceId ctxId, ResourceId layoutId);
void WriteIASetPrimitiveTopology(ByteStream& out, ResourceId ctxId, D3D11_PRIMITIVE_TOPOLOGY topo);
void WriteIASetVertexBuffers(ByteStream& out, ResourceId ctxId, uint32_t startSlot,
                             uint32_t numBuffers, const ResourceId* buffers,
                             const uint32_t* strides, const uint32_t* offsets);
void WriteIASetIndexBuffer(ByteStream& out, ResourceId ctxId, ResourceId indexBuffer,
                           DXGI_FORMAT format, uint32_t offset);

void WriteSetShader(ByteStream& out, ResourceId ctxId, ShaderStageKind stage, ResourceId shaderId);
void WriteSetConstantBuffers(ByteStream& out, ResourceId ctxId, ShaderStageKind stage,
                             uint32_t startSlot, uint32_t numBuffers, const ResourceId* buffers);
void WriteSetConstantBuffers1(ByteStream& out, ResourceId ctxId, ShaderStageKind stage,
                              uint32_t startSlot, uint32_t numBuffers, const ResourceId* buffers,
                              const uint32_t* firstConstants, const uint32_t* numConstants);
void WriteSetShaderResources(ByteStream& out, ResourceId ctxId, ShaderStageKind stage,
                             uint32_t startSlot, uint32_t numViews, const ResourceId* views);
void WriteSetSamplers(ByteStream& out, ResourceId ctxId, ShaderStageKind stage,
                      uint32_t startSlot, uint32_t numSamplers, const ResourceId* samplers);
void WriteCSSetUnorderedAccessViews(ByteStream& out, ResourceId ctxId, uint32_t startSlot,
                                    uint32_t numUAVs, const ResourceId* uavs,
                                    const uint32_t* initialCounts);
void WriteSOSetTargets(ByteStream& out, ResourceId ctxId, uint32_t numBuffers,
                       const ResourceId* buffers, const uint32_t* offsets);

void WriteRSSetState(ByteStream& out, ResourceId ctxId, ResourceId rsStateId);
void WriteRSSetViewports(ByteStream& out, ResourceId ctxId, uint32_t numViewports,
                         const D3D11_VIEWPORT* viewports);
void WriteRSSetScissorRects(ByteStream& out, ResourceId ctxId, uint32_t numRects,
                            const RECT* rects);

void WriteOMSetRenderTargets(ByteStream& out, ResourceId ctxId, uint32_t numViews,
                             const ResourceId* rtvs, ResourceId dsvId);
void WriteOMSetRenderTargetsAndUAVs(ByteStream& out, ResourceId ctxId,
                                    uint32_t numRTVs, const ResourceId* rtvs, ResourceId dsvId,
                                    uint32_t uavStartSlot, uint32_t numUAVs,
                                    const ResourceId* uavs, const uint32_t* initialCounts);
void WriteOMSetBlendState(ByteStream& out, ResourceId ctxId, ResourceId blendStateId,
                          const float blendFactor[4], uint32_t sampleMask);
void WriteOMSetDepthStencilState(ByteStream& out, ResourceId ctxId, ResourceId dsStateId,
                                 uint32_t stencilRef);

void WriteDraw(ByteStream& out, ResourceId ctxId, uint32_t vertexCount, uint32_t startVertex);
void WriteDrawIndexed(ByteStream& out, ResourceId ctxId, uint32_t indexCount,
                      uint32_t startIndex, int32_t baseVertex);
void WriteDrawInstanced(ByteStream& out, ResourceId ctxId, uint32_t vertexCountPerInstance,
                        uint32_t instanceCount, uint32_t startVertex, uint32_t startInstance);
void WriteDrawIndexedInstanced(ByteStream& out, ResourceId ctxId, uint32_t indexCountPerInstance,
                               uint32_t instanceCount, uint32_t startIndex,
                               int32_t baseVertex, uint32_t startInstance);
void WriteDrawAuto(ByteStream& out, ResourceId ctxId);
void WriteDrawInstancedIndirect(ByteStream& out, ResourceId ctxId, ResourceId argsBuffer,
                                uint32_t alignedByteOffset);
void WriteDrawIndexedInstancedIndirect(ByteStream& out, ResourceId ctxId, ResourceId argsBuffer,
                                       uint32_t alignedByteOffset);
void WriteDispatch(ByteStream& out, ResourceId ctxId, uint32_t x, uint32_t y, uint32_t z);
void WriteDispatchIndirect(ByteStream& out, ResourceId ctxId, ResourceId argsBuffer,
                           uint32_t alignedByteOffset);

void WriteClearRenderTargetView(ByteStream& out, ResourceId ctxId, ResourceId rtvId,
                                const float colorRGBA[4]);
void WriteClearDepthStencilView(ByteStream& out, ResourceId ctxId, ResourceId dsvId,
                                uint32_t clearFlags, float depth, uint8_t stencil);
void WriteClearUnorderedAccessViewUint(ByteStream& out, ResourceId ctxId, ResourceId uavId,
                                       const uint32_t values[4]);
void WriteClearUnorderedAccessViewFloat(ByteStream& out, ResourceId ctxId, ResourceId uavId,
                                        const float values[4]);
void WriteClearView(ByteStream& out, ResourceId ctxId, ResourceId viewId,
                    const float colorRGBA[4], const RECT* rects, uint32_t numRects);
void WriteClearState(ByteStream& out, ResourceId ctxId);

void WriteCopyResource(ByteStream& out, ResourceId ctxId, ResourceId dstId, ResourceId srcId);
void WriteCopySubresourceRegion(ByteStream& out, ResourceId ctxId, ResourceId dstId,
                                uint32_t dstSubresource, uint32_t dstX, uint32_t dstY, uint32_t dstZ,
                                ResourceId srcId, uint32_t srcSubresource, const D3D11_BOX* srcBox);
void WriteCopySubresourceRegion1(ByteStream& out, ResourceId ctxId, ResourceId dstId,
                                 uint32_t dstSubresource, uint32_t dstX, uint32_t dstY, uint32_t dstZ,
                                 ResourceId srcId, uint32_t srcSubresource, const D3D11_BOX* srcBox,
                                 uint32_t copyFlags);
void WriteCopyStructureCount(ByteStream& out, ResourceId ctxId, ResourceId dstBuffer,
                             uint32_t dstAlignedByteOffset, ResourceId srcUav);
void WriteResolveSubresource(ByteStream& out, ResourceId ctxId, ResourceId dstId,
                             uint32_t dstSubresource, ResourceId srcId, uint32_t srcSubresource,
                             DXGI_FORMAT format);
void WriteGenerateMips(ByteStream& out, ResourceId ctxId, ResourceId srvId);

void WriteUpdateSubresource(ByteStream& out, ResourceId ctxId, ResourceId dstId,
                            uint32_t dstSubresource, const D3D11_BOX* dstBox,
                            const void* srcData, uint32_t srcDataLen,
                            uint32_t srcRowPitch, uint32_t srcDepthPitch);
void WriteUpdateSubresource1(ByteStream& out, ResourceId ctxId, ResourceId dstId,
                             uint32_t dstSubresource, const D3D11_BOX* dstBox,
                             const void* srcData, uint32_t srcDataLen,
                             uint32_t srcRowPitch, uint32_t srcDepthPitch, uint32_t copyFlags);

void WriteMap(ByteStream& out, ResourceId ctxId, ResourceId resourceId, uint32_t subresource,
              D3D11_MAP mapType, uint32_t mapFlags);
void WriteUnmap(ByteStream& out, ResourceId ctxId, ResourceId resourceId, uint32_t subresource,
                D3D11_MAP mapType, uint32_t mapFlags, uint32_t diffStart, uint32_t diffEnd,
                const void* writtenDiffData);

void WriteDiscardResource(ByteStream& out, ResourceId ctxId, ResourceId resourceId);
void WriteDiscardView(ByteStream& out, ResourceId ctxId, ResourceId viewId);
void WriteDiscardView1(ByteStream& out, ResourceId ctxId, ResourceId viewId,
                       const RECT* rects, uint32_t numRects);
void WriteBegin(ByteStream& out, ResourceId ctxId, ResourceId asyncId);
void WriteEnd(ByteStream& out, ResourceId ctxId, ResourceId asyncId);
void WriteSetPredication(ByteStream& out, ResourceId ctxId, ResourceId predicateId, bool predicateValue);
void WriteSetResourceMinLOD(ByteStream& out, ResourceId ctxId, ResourceId resourceId, float minLod);
void WriteFlush(ByteStream& out, ResourceId ctxId);
void WriteSwapchainPresent(ByteStream& out, ResourceId ctxId, uint32_t syncInterval, uint32_t flags);

} // namespace d3d11_rdc
} // namespace rd

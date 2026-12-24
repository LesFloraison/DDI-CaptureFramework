#pragma once

#include "rdc/rdc_writer.h"
#include <d3d12.h>
#include <span>

// RenderDoc 1.47 D3D12 frame stream. IDs are unique across all object types, with
// zero reserved for null. Keep capture IDs below 2^60 to leave room for inline
// shaders. All spans and descriptions are consumed synchronously.
namespace dcf::d3d12_rdc {
using Id = uint64_t;
struct State {
    Id id;
    D3D12_RESOURCE_STATES state;
    UINT count = 1;
    std::span<const D3D12_RESOURCE_STATES> perSubresource{};
};
struct Descriptor {
    Id heap = 0;
    UINT index = 0;
    // OM, RTV/DSV clears and the CPU side of UAV clears consume a snapshot.
    Id resource = 0;
    D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    Id counter = 0;
};
struct VertexBuffer { Id resource; uint64_t offset; UINT size; UINT stride; };
struct TextureLocation {
    Id resource;
    UINT subresource = 0;
    // A non-null layout selects a placed buffer footprint instead of subresource.
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layout = nullptr;
};

// 1. Driver initialisation, then all live objects in dependency order.
void WriteDriverInit(ByteStream& s, D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0,
                     bool usedDXIL = false, UINT sdkVersion = 0);
void WriteQueue(ByteStream& s, Id id, const D3D12_COMMAND_QUEUE_DESC& desc);
void WriteAllocator(ByteStream& s, Id id, D3D12_COMMAND_LIST_TYPE type);
void WriteList(ByteStream& s, Id id, Id allocator, D3D12_COMMAND_LIST_TYPE type);
void WriteSwapBuffer(ByteStream& s, Id id, UINT index, const D3D12_RESOURCE_DESC& desc);
void WriteResource(ByteStream& s, Id id, const D3D12_RESOURCE_DESC& desc,
                   const D3D12_HEAP_PROPERTIES& heap, D3D12_HEAP_FLAGS flags,
                   D3D12_RESOURCE_STATES state, uint64_t gpuVA, const D3D12_CLEAR_VALUE* clear = nullptr);
void WriteRootSignature(ByteStream& s, Id id, const void* data, size_t size);
void WriteGraphicsPipeline(ByteStream& s, Id id, Id root, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc);
void WriteComputePipeline(ByteStream& s, Id id, Id root, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc);
void WriteIndirectSignature(ByteStream& s, Id signature, Id root, const D3D12_COMMAND_SIGNATURE_DESC& desc);
void WriteDescriptorHeap(ByteStream& s, Id id, const D3D12_DESCRIPTOR_HEAP_DESC& desc);
void WriteFence(ByteStream& s, Id id, uint64_t initial, D3D12_FENCE_FLAGS flags = D3D12_FENCE_FLAG_NONE);

// 2. Resource contents at frame start. Texture bytes use D3D12 copyable footprints.
void WriteInitialContents(ByteStream& s, Id id, const void* data, size_t size);
void WriteInitialContentsList(ByteStream& s, std::span<const Id> ids);
void WriteCaptureScope(ByteStream& s, UINT frame);
void WriteCaptureBegin(ByteStream& s, std::span<const State> states);

// 3. Descriptor writes, followed by command list recording. Use the original
// list ID for commands, a fresh baked ID on every reset and for each submission.
void WriteRTV(ByteStream& s, Descriptor dest, Id resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc = nullptr);
void WriteDSV(ByteStream& s, Descriptor dest, Id resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc = nullptr);
void WriteSRV(ByteStream& s, Descriptor dest, Id resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc = nullptr);
void WriteUAV(ByteStream& s, Descriptor dest, Id resource, Id counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc = nullptr);
void WriteCBV(ByteStream& s, Descriptor dest, Id resource, uint64_t offset, UINT size);
void WriteSampler(ByteStream& s, Descriptor dest, const D3D12_SAMPLER_DESC& desc);
// Resolve the source heap and its descriptors before copying. Count refers to
// consecutive slots, independent of the driver's CPU descriptor byte stride.
void WriteCopyDescriptorsSimple(ByteStream& s, UINT count, Descriptor dst, Descriptor src,
                                D3D12_DESCRIPTOR_HEAP_TYPE type);
void WriteReset(ByteStream& s, Id list, Id baked, Id allocator, Id pso, D3D12_COMMAND_LIST_TYPE type);
void WriteBarrier(ByteStream& s, Id list, Id resource, D3D12_RESOURCE_STATES before,
                  D3D12_RESOURCE_STATES after, UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                  D3D12_RESOURCE_BARRIER_FLAGS flags = D3D12_RESOURCE_BARRIER_FLAG_NONE);
void WriteUAVBarrier(ByteStream& s, Id list, Id resource);
void WriteOMSetRenderTargets(ByteStream& s, Id list, std::span<const Descriptor> rtvs, Descriptor dsv = {});
void WriteClearRTV(ByteStream& s, Id list, Descriptor rtv, const float color[4], std::span<const RECT> rects = {});
void WriteClearDSV(ByteStream& s, Id list, Descriptor dsv, D3D12_CLEAR_FLAGS flags, float depth, UINT8 stencil, std::span<const RECT> rects = {});
void WriteClearUAVUint(ByteStream& s, Id list, Descriptor gpu, const Descriptor& cpu,
                       const UINT values[4], std::span<const RECT> rects = {});
void WriteSetViewports(ByteStream& s, Id list, std::span<const D3D12_VIEWPORT> views);
void WriteSetScissors(ByteStream& s, Id list, std::span<const RECT> rects);
void WriteSetGraphicsRootSignature(ByteStream& s, Id list, Id root);
void WriteSetComputeRootSignature(ByteStream& s, Id list, Id root);
void WriteSetDescriptorHeaps(ByteStream& s, Id list, std::span<const Id> heaps);
void WriteSetRootDescriptorTable(ByteStream& s, Id list, bool compute, UINT index, Descriptor table);
void WriteSetRootConstants(ByteStream& s, Id list, bool compute, UINT index, UINT offset, std::span<const UINT> values);
void WriteSetRootView(ByteStream& s, Id list, bool compute, UINT index, D3D12_ROOT_PARAMETER_TYPE type, Id resource, uint64_t offset);
void WriteSetPipelineState(ByteStream& s, Id list, Id pso);
void WriteIASetVertexBuffers(ByteStream& s, Id list, UINT startSlot, std::span<const VertexBuffer> buffers);
void WriteIASetIndexBuffer(ByteStream& s, Id list, Id resource, uint64_t offset, UINT size, DXGI_FORMAT format);
void WriteIASetPrimitiveTopology(ByteStream& s, Id list, D3D12_PRIMITIVE_TOPOLOGY topology);
void WriteDrawInstanced(ByteStream& s, Id list, UINT vertices, UINT instances, UINT startVertex, UINT startInstance);
void WriteDrawIndexedInstanced(ByteStream& s, Id list, UINT indices, UINT instances, UINT startIndex, INT baseVertex, UINT startInstance);
void WriteDispatch(ByteStream& s, Id list, UINT x, UINT y, UINT z);
void WriteExecuteIndirect(ByteStream& s, Id list, Id signature, UINT maxCount, Id args,
                          uint64_t argOffset, Id count, uint64_t countOffset);
void WriteMapData(ByteStream& s, Id resource, uint64_t offset, const void* data, size_t size);
void WriteCopyBufferRegion(ByteStream& s, Id list, Id dst, uint64_t dstOffset, Id src, uint64_t srcOffset, uint64_t bytes);
void WriteCopyResource(ByteStream& s, Id list, Id dst, Id src);
void WriteCopyTextureRegion(ByteStream& s, Id list, TextureLocation dst, UINT x, UINT y, UINT z,
                            TextureLocation src, const D3D12_BOX* box = nullptr);
void WriteUploadTexture(ByteStream& s, Id list, Id dst, UINT subresource, Id src,
                        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& layout);
void WriteClose(ByteStream& s, Id list, Id baked);
void WriteExecute(ByteStream& s, Id queue, std::span<const Id> bakedLists);
void WriteSignal(ByteStream& s, Id queue, Id fence, uint64_t value);
void WriteWait(ByteStream& s, Id queue, Id fence, uint64_t value);

// 4. End the frame with the actual presented backbuffer.
void WritePresent(ByteStream& s, Id queue, Id backbuffer, UINT syncInterval = 0, UINT flags = 0);
void WriteCaptureEnd(ByteStream& s, Id backbuffer);
} // namespace dcf::d3d12_rdc

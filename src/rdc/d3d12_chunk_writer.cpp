#include "rdc/d3d12_chunk_writer.h"

namespace dcf::d3d12_rdc {
namespace {

// IDs in RenderDoc v1.47, D3D12 section 0x20 (driver/d3d12/d3d12_common.h).
// Some values between these are other D3D12 operations, never renumber the gaps.
enum Chunk : uint32_t {
    DriverInit = 1, ContentsList = 2, Contents = 3, CaptureBegin = 4, Scope = 5, CaptureEnd = 6,
    SwapBuffer = 1005, Queue = 1006, Allocator = 1007, List = 1008, GraphicsPipeline = 1009,
    ComputePipeline = 1010, DescriptorHeap = 1011, RootSignature = 1012, CommandSignature = 1013,
    CommittedResource = 1015, Fence = 1018, CBV = 1020, SRV = 1021, UAV = 1022,
    RTV = 1023, DSV = 1024, Sampler = 1025, CopyDescriptorsSimple = 1027,
    Execute = 1028, Signal = 1029, Wait = 1030,
    Close = 1033, Reset = 1034, Barrier = 1035, DrawIndexed = 1040, Draw = 1041,
    Dispatch = 1042, ExecuteIndirect = 1043, CopyBuffer = 1045, CopyTexture = 1046,
    CopyResource = 1047, ClearRTV = 1049, ClearDSV = 1050, ClearUAVUint = 1051,
    Topology = 1054, IB = 1055,
    VBs = 1056, Viewports = 1058, Scissors = 1059, Pipeline = 1060, Heaps = 1061, Targets = 1062,
    GraphicsTable = 1065, GraphicsRoot = 1066, GraphicsConstants = 1068, GraphicsCBV = 1069,
    GraphicsSRV = 1070, GraphicsUAV = 1071, ComputeTable = 1072, ComputeRoot = 1073,
    ComputeConstants = 1075, ComputeCBV = 1076, ComputeSRV = 1077, ComputeUAV = 1078,
    Present = 1105, CoherentMapWrite = 1113,
};

// No pointers, compiler padding or process-local handles go on the wire.
template<class... T>
void fields(ByteStream& s, const T&... values) {
    static_assert((!std::is_pointer_v<T> && ...));
    (s.Write(values), ...);
}

template<class... T>
void command(ByteStream& s, Chunk op, const T&... values) {
    ScopedRdcChunk chunk(s, op);
    fields(s, values...);
}

template<class T>
void countedArray(ByteStream& s, std::span<const T> a) {
    s.Write<UINT>(static_cast<UINT>(a.size()));
    s.WriteScalarArray(a.data(), a.size());
}

void iid(ByteStream& s, const GUID& guid) {
    fields(s, guid.Data1, guid.Data2, guid.Data3);
    s.WriteScalarArray(guid.Data4, 8);
}

template<class Interface>
void object(ByteStream& s, Id id) {
    iid(s, __uuidof(Interface));
    s.Write(id);
}

void description(ByteStream& s, const D3D12_RESOURCE_DESC& d) {
    fields(s, d.Dimension, d.Alignment, d.Width, d.Height, d.DepthOrArraySize,
           d.MipLevels, d.Format, d.SampleDesc.Count, d.SampleDesc.Quality, d.Layout, d.Flags);
}

void blob(ByteStream& s, const void* data, size_t length) {
    // RenderDoc records the buffer length twice, once for the aligned byte
    // buffer and again for the 64-bit length member in its parent structure.
    s.WriteByteBuffer(data, length);
    s.Write<uint64_t>(data ? length : 0);
}

// Reserve the upper half of the ID space for the PSO's inline shader objects.
// Capture IDs supplied to the writer must be positive and below 2^60.
Id shaderId(Id pso, UINT stage, const D3D12_SHADER_BYTECODE& shader) {
    if (!shader.pShaderBytecode || !shader.BytecodeLength) return 0;
    return (Id{1} << 63) | (pso << 3) | stage;
}

void streamOutput(ByteStream& s, const D3D12_STREAM_OUTPUT_DESC& so) {
    s.Write<uint64_t>(so.NumEntries);
    for (UINT i = 0; i < so.NumEntries; ++i) {
        const auto& a = so.pSODeclaration[i];
        s.Write(a.Stream);
        s.WriteCStr(a.SemanticName);
        fields(s, a.SemanticIndex, a.StartComponent, a.ComponentCount, a.OutputSlot);
    }
    s.Write(so.NumEntries);
    s.WriteScalarArray(so.pBufferStrides, so.NumEntries ? so.NumStrides : 0);
    fields(s, so.NumStrides, so.RasterizedStream);
}

void pipelineState(ByteStream& s, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) {
    fields(s, d.BlendState.AlphaToCoverageEnable, d.BlendState.IndependentBlendEnable, uint64_t{8});
    for (const auto& rt : d.BlendState.RenderTarget) {
        s.WriteBool(rt.BlendEnable != FALSE);
        s.WriteBool(rt.LogicOpEnable != FALSE);
        fields(s, rt.SrcBlend, rt.DestBlend, rt.BlendOp, rt.SrcBlendAlpha, rt.DestBlendAlpha,
               rt.BlendOpAlpha, rt.LogicOp, uint32_t{rt.RenderTargetWriteMask});
    }
    const auto& r = d.RasterizerState;
    fields(s, d.SampleMask, r.FillMode, r.CullMode, r.FrontCounterClockwise, r.DepthBias,
           r.DepthBiasClamp, r.SlopeScaledDepthBias, r.DepthClipEnable, r.MultisampleEnable,
           r.AntialiasedLineEnable, r.ForcedSampleCount, r.ConservativeRaster);
    const auto& z = d.DepthStencilState;
    fields(s, z.DepthEnable, z.DepthWriteMask, z.DepthFunc, z.StencilEnable, z.StencilReadMask,
           z.StencilWriteMask, z.FrontFace, z.BackFace);
    s.Write<uint64_t>(d.InputLayout.NumElements);
    for (UINT i = 0; i < d.InputLayout.NumElements; ++i) {
        const auto& e = d.InputLayout.pInputElementDescs[i];
        s.WriteCStr(e.SemanticName);
        fields(s, e.SemanticIndex, e.Format, e.InputSlot, e.AlignedByteOffset,
               e.InputSlotClass, e.InstanceDataStepRate);
    }
    fields(s, d.InputLayout.NumElements, d.IBStripCutValue, d.PrimitiveTopologyType,
           d.NumRenderTargets);
    s.WriteScalarArray(d.RTVFormats, 8);
    fields(s, d.DSVFormat, d.SampleDesc.Count, d.SampleDesc.Quality, d.NodeMask);
}

// Resource references in descriptor tables use heap and index only. Immediate
// consumption by clear/OM calls also needs an immutable snapshot of the view.
void handle(ByteStream& s, const Descriptor& h) {
    fields(s, h.heap, h.index);
}

void renderTarget(ByteStream& s, const Descriptor& h) {
    const auto& d = h.rtv;
    fields(s, 0x1003u, h.heap, h.index, h.resource, d.Format, d.ViewDimension);
    switch (d.ViewDimension) {
    case D3D12_RTV_DIMENSION_BUFFER: fields(s, d.Buffer.FirstElement, d.Buffer.NumElements); break;
    case D3D12_RTV_DIMENSION_TEXTURE1D: s.Write(d.Texture1D); break;
    case D3D12_RTV_DIMENSION_TEXTURE1DARRAY: s.Write(d.Texture1DArray); break;
    case D3D12_RTV_DIMENSION_TEXTURE2D: s.Write(d.Texture2D); break;
    case D3D12_RTV_DIMENSION_TEXTURE2DARRAY: s.Write(d.Texture2DArray); break;
    case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY: s.Write(d.Texture2DMSArray); break;
    case D3D12_RTV_DIMENSION_TEXTURE3D: s.Write(d.Texture3D); break;
    default: break; // default/null description and Texture2DMS carry no payload
    }
}

void depthStencil(ByteStream& s, const Descriptor& h) {
    const auto& d = h.dsv;
    fields(s, 0x1004u, h.heap, h.index, h.resource, d.Format, d.Flags, d.ViewDimension);
    switch (d.ViewDimension) {
    case D3D12_DSV_DIMENSION_TEXTURE1D: s.Write(d.Texture1D); break;
    case D3D12_DSV_DIMENSION_TEXTURE1DARRAY: s.Write(d.Texture1DArray); break;
    case D3D12_DSV_DIMENSION_TEXTURE2D: s.Write(d.Texture2D); break;
    case D3D12_DSV_DIMENSION_TEXTURE2DARRAY: s.Write(d.Texture2DArray); break;
    case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY: s.Write(d.Texture2DMSArray); break;
    default: break;
    }
}

} // namespace

void WriteDriverInit(ByteStream& s, D3D_FEATURE_LEVEL level, bool usedDXIL, UINT sdkVersion) {
    ScopedRdcChunk chunk(s, DriverInit);
    // No adapter identity is required to replay on a compatible local GPU.
    s.Write(level);
    s.WriteRdcStr("");
    fields(s, 0u, 0u, 0u, 0u, uint64_t{}, uint64_t{}, uint64_t{}, 0u, 0u);
    s.WriteBool(usedDXIL);
    fields(s, 0u, ~0u, ~0u, sdkVersion); // no vendor UAV extension
}

void WriteQueue(ByteStream& s, Id id, const D3D12_COMMAND_QUEUE_DESC& d) {
    ScopedRdcChunk chunk(s, Queue);
    fields(s, d.Type, d.Priority, d.Flags, d.NodeMask);
    object<ID3D12CommandQueue>(s, id);
}

void WriteAllocator(ByteStream& s, Id id, D3D12_COMMAND_LIST_TYPE type) {
    ScopedRdcChunk chunk(s, Allocator);
    s.Write(type);
    object<ID3D12CommandAllocator>(s, id);
}

void WriteList(ByteStream& s, Id id, Id allocator, D3D12_COMMAND_LIST_TYPE type) {
    ScopedRdcChunk chunk(s, List);
    fields(s, 0u, type, allocator, Id{});
    object<ID3D12GraphicsCommandList>(s, id);
}

void WriteSwapBuffer(ByteStream& s, Id id, UINT index, const D3D12_RESOURCE_DESC& desc) {
    ScopedRdcChunk chunk(s, SwapBuffer);
    fields(s, index, id);
    description(s, desc);
}

void WriteResource(ByteStream& s, Id id, const D3D12_RESOURCE_DESC& desc,
                   const D3D12_HEAP_PROPERTIES& heap, D3D12_HEAP_FLAGS flags,
                   D3D12_RESOURCE_STATES state, uint64_t gpuVA, const D3D12_CLEAR_VALUE* clear) {
    ScopedRdcChunk chunk(s, CommittedResource);
    fields(s, heap.Type, heap.CPUPageProperty, heap.MemoryPoolPreference,
           heap.CreationNodeMask, heap.VisibleNodeMask, flags);
    description(s, desc);
    s.Write(state);
    s.WriteBool(clear != nullptr);
    if (clear) {
        s.Write(clear->Format);
        switch (clear->Format) {
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            fields(s, clear->DepthStencil.Depth, clear->DepthStencil.Stencil);
            break;
        default: s.WriteScalarArray(clear->Color, 4); break;
        }
    }
    object<ID3D12Resource>(s, id);
    s.Write(gpuVA);
}

void WriteRootSignature(ByteStream& s, Id id, const void* data, size_t size) {
    ScopedRdcChunk chunk(s, RootSignature);
    s.Write(0u);
    blob(s, data, size);
    object<ID3D12RootSignature>(s, id);
}

void WriteGraphicsPipeline(ByteStream& s, Id id, Id root, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) {
    ScopedRdcChunk chunk(s, GraphicsPipeline);
    s.Write(root);
    for (const auto* sh : {&d.VS, &d.PS, &d.DS, &d.HS, &d.GS})
        blob(s, sh->pShaderBytecode, sh->BytecodeLength);
    streamOutput(s, d.StreamOutput);
    pipelineState(s, d);
    blob(s, nullptr, 0); // cached driver binaries aren't portable
    s.Write(d.Flags);
    object<ID3D12PipelineState>(s, id);
    s.Write<uint64_t>(5);
    UINT stage = 0;
    for (const auto* sh : {&d.VS, &d.HS, &d.DS, &d.GS, &d.PS})
        s.Write(shaderId(id, stage++, *sh));
}

void WriteComputePipeline(ByteStream& s, Id id, Id root, const D3D12_COMPUTE_PIPELINE_STATE_DESC& d) {
    ScopedRdcChunk chunk(s, ComputePipeline);
    s.Write(root);
    blob(s, d.CS.pShaderBytecode, d.CS.BytecodeLength);
    s.Write(d.NodeMask);
    blob(s, nullptr, 0);
    s.Write(d.Flags);
    object<ID3D12PipelineState>(s, id);
    s.Write(shaderId(id, 5, d.CS));
}

void WriteIndirectSignature(ByteStream& s, Id id, Id root, const D3D12_COMMAND_SIGNATURE_DESC& d) {
    ScopedRdcChunk chunk(s, CommandSignature);
    fields(s, d.ByteStride, d.NumArgumentDescs, uint64_t{d.NumArgumentDescs});
    for (UINT i = 0; i < d.NumArgumentDescs; ++i) {
        const auto& arg = d.pArgumentDescs[i];
        s.Write(arg.Type);
        switch (arg.Type) {
        case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: s.Write(arg.VertexBuffer.Slot); break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT: s.Write(arg.Constant); break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW: s.Write(arg.ConstantBufferView); break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW: s.Write(arg.ShaderResourceView); break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: s.Write(arg.UnorderedAccessView); break;
        default: break;
        }
    }
    fields(s, d.NodeMask, root);
    object<ID3D12CommandSignature>(s, id);
}

void WriteDescriptorHeap(ByteStream& s, Id id, const D3D12_DESCRIPTOR_HEAP_DESC& d) {
    ScopedRdcChunk chunk(s, DescriptorHeap);
    fields(s, d.Type, d.NumDescriptors, d.Flags, d.NodeMask);
    object<ID3D12DescriptorHeap>(s, id);
    s.Write<uint64_t>(0); // no captured GPU base address used for table lookups
}

void WriteFence(ByteStream& s, Id id, uint64_t initial, D3D12_FENCE_FLAGS flags) {
    ScopedRdcChunk chunk(s, Fence);
    fields(s, initial, flags);
    object<ID3D12Fence>(s, id);
}

void WriteInitialContents(ByteStream& s, Id id, const void* data, size_t size) {
    ScopedRdcChunk chunk(s, Contents, 0, 0, 0, false, size >= 0xffffff00ULL);
    fields(s, id, 10u, uint64_t{1}, ~0u); // Resource_Resource, all subresources
    s.WriteBool(false); // no sparse tile mapping
    s.Write<uint64_t>(size);
    s.WriteByteBuffer(data, size);
}

void WriteInitialContentsList(ByteStream& s, std::span<const Id> ids) {
    ScopedRdcChunk chunk(s, ContentsList);
    s.Write<uint64_t>(ids.size());
    for (Id id : ids) {
        s.Write(id);
        s.WriteBool(true);
    }
}

void WriteCaptureScope(ByteStream& s, UINT frame) {
    command(s, Scope, frame);
}

void WriteCaptureBegin(ByteStream& s, std::span<const State> states) {
    ScopedRdcChunk chunk(s, CaptureBegin);
    s.Write<UINT>(static_cast<UINT>(states.size()));
    for (const State& st : states) {
        fields(s, st.id, uint64_t{st.count});
        for (UINT i = 0; i < st.count; ++i) s.Write(i < st.perSubresource.size() ? st.perSubresource[i] : st.state);
    }
    s.Write(0u); // annotation count
}

void WriteRTV(ByteStream& s, Descriptor dest, Id resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc) {
    ScopedRdcChunk chunk(s, RTV);
    dest.resource = resource;
    dest.rtv = desc ? *desc : D3D12_RENDER_TARGET_VIEW_DESC{};
    renderTarget(s, dest);
    handle(s, dest);
}

void WriteDSV(ByteStream& s, Descriptor dest, Id resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc) {
    ScopedRdcChunk chunk(s, DSV);
    dest.resource = resource;
    dest.dsv = desc ? *desc : D3D12_DEPTH_STENCIL_VIEW_DESC{};
    depthStencil(s, dest);
    handle(s, dest);
}

void WriteSRV(ByteStream& s, Descriptor dest, Id resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc) {
    ScopedRdcChunk chunk(s, SRV);
    const auto& d = desc ? *desc : D3D12_SHADER_RESOURCE_VIEW_DESC{};
    fields(s, 0x1001u, dest.heap, dest.index, resource, d.Format, d.ViewDimension,
           d.Shader4ComponentMapping);
    switch (d.ViewDimension) {
    case D3D12_SRV_DIMENSION_BUFFER:
        fields(s, d.Buffer.FirstElement, d.Buffer.NumElements, d.Buffer.StructureByteStride,
               d.Buffer.Flags);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1D: s.Write(d.Texture1D); break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: s.Write(d.Texture1DArray); break;
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        fields(s, d.Texture2D.MostDetailedMip, d.Texture2D.MipLevels,
               d.Texture2D.PlaneSlice, d.Texture2D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        fields(s, d.Texture2DArray.MostDetailedMip, d.Texture2DArray.MipLevels,
               d.Texture2DArray.FirstArraySlice, d.Texture2DArray.ArraySize,
               d.Texture2DArray.PlaneSlice, d.Texture2DArray.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: s.Write(d.Texture2DMSArray); break;
    case D3D12_SRV_DIMENSION_TEXTURE3D: s.Write(d.Texture3D); break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE: s.Write(d.TextureCube); break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: s.Write(d.TextureCubeArray); break;
    default: break;
    }
    handle(s, dest);
}

static void unorderedAccess(ByteStream& s, const Descriptor& dest) {
    const auto& d = dest.uav;
    fields(s, 0x1002u, dest.heap, dest.index, dest.resource, dest.counter, d.Format, d.ViewDimension);
    switch (d.ViewDimension) {
    case D3D12_UAV_DIMENSION_BUFFER:
        fields(s, d.Buffer.FirstElement, d.Buffer.NumElements, d.Buffer.StructureByteStride,
               d.Buffer.CounterOffsetInBytes, d.Buffer.Flags);
        break;
    case D3D12_UAV_DIMENSION_TEXTURE1D: s.Write(d.Texture1D); break;
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: s.Write(d.Texture1DArray); break;
    case D3D12_UAV_DIMENSION_TEXTURE2D: s.Write(d.Texture2D); break;
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: s.Write(d.Texture2DArray); break;
    case D3D12_UAV_DIMENSION_TEXTURE3D: s.Write(d.Texture3D); break;
    default: break;
    }
}

void WriteUAV(ByteStream& s, Descriptor dest, Id resource, Id counter,
              const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc) {
    ScopedRdcChunk chunk(s, UAV);
    dest.resource = resource;
    dest.counter = counter;
    dest.uav = desc ? *desc : D3D12_UNORDERED_ACCESS_VIEW_DESC{};
    unorderedAccess(s, dest);
    handle(s, dest);
}

void WriteCBV(ByteStream& s, Descriptor dest, Id resource, uint64_t offset, UINT size) {
    ScopedRdcChunk chunk(s, CBV);
    fields(s, 0x1000u, dest.heap, dest.index, resource, offset, size);
    handle(s, dest);
}

void WriteSampler(ByteStream& s, Descriptor dest, const D3D12_SAMPLER_DESC& d) {
    ScopedRdcChunk chunk(s, Sampler);
    fields(s, 0u, dest.heap, dest.index, d.Filter, d.AddressU, d.AddressV, d.AddressW,
           d.MipLODBias, d.MaxAnisotropy, d.ComparisonFunc);
    s.WriteScalarArray(d.BorderColor, 4);
    fields(s, d.MinLOD, d.MaxLOD, 0u); // D3D12_SAMPLER_FLAG_NONE
    handle(s, dest);
}

void WriteCopyDescriptorsSimple(ByteStream& s, UINT count, Descriptor dst, Descriptor src,
                                D3D12_DESCRIPTOR_HEAP_TYPE type) {
    ScopedRdcChunk chunk(s, CopyDescriptorsSimple);
    // Both CopyDescriptors and CopyDescriptorsSimple use an array of individual
    // copies in the capture, with portable handles in destination/source order.
    s.Write<uint64_t>(count);
    for (UINT i = 0; i < count; ++i)
        fields(s, type, dst.heap, dst.index + i, src.heap, src.index + i);
}

void WriteReset(ByteStream& s, Id list, Id baked, Id allocator, Id pso, D3D12_COMMAND_LIST_TYPE type) {
    ScopedRdcChunk chunk(s, Reset);
    iid(s, __uuidof(ID3D12GraphicsCommandList));
    fields(s, 0u, type, baked, list, allocator, pso);
}

void WriteBarrier(ByteStream& s, Id list, Id resource, D3D12_RESOURCE_STATES before,
                  D3D12_RESOURCE_STATES after, UINT subresource, D3D12_RESOURCE_BARRIER_FLAGS flags) {
    command(s, Barrier, list, 1u, uint64_t{1}, D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            flags, resource, subresource, before, after);
}

void WriteUAVBarrier(ByteStream& s, Id list, Id resource) {
    command(s, Barrier, list, 1u, uint64_t{1}, D3D12_RESOURCE_BARRIER_TYPE_UAV,
            D3D12_RESOURCE_BARRIER_FLAG_NONE, resource);
}

void WriteOMSetRenderTargets(ByteStream& s, Id list, std::span<const Descriptor> rtvs, Descriptor dsv) {
    ScopedRdcChunk chunk(s, Targets);
    fields(s, list, static_cast<UINT>(rtvs.size()), uint64_t{rtvs.size()});
    for (const auto& rtv : rtvs) renderTarget(s, rtv);
    const bool hasDepth = dsv.heap || dsv.resource;
    s.WriteBool(hasDepth);
    if (hasDepth) depthStencil(s, dsv);
}

void WriteClearRTV(ByteStream& s, Id list, Descriptor rtv, const float color[4],
                   std::span<const RECT> rects) {
    ScopedRdcChunk chunk(s, ClearRTV);
    s.Write(list);
    renderTarget(s, rtv);
    s.WriteScalarArray(color, 4);
    countedArray(s, rects);
}

void WriteClearDSV(ByteStream& s, Id list, Descriptor dsv, D3D12_CLEAR_FLAGS flags,
                   float depth, UINT8 stencil, std::span<const RECT> rects) {
    ScopedRdcChunk chunk(s, ClearDSV);
    s.Write(list);
    depthStencil(s, dsv);
    fields(s, flags, depth, stencil);
    countedArray(s, rects);
}

void WriteClearUAVUint(ByteStream& s, Id list, Descriptor gpu, const Descriptor& cpu,
                       const UINT values[4], std::span<const RECT> rects) {
    ScopedRdcChunk chunk(s, ClearUAVUint);
    s.Write(list);
    handle(s, gpu);
    unorderedAccess(s, cpu);
    s.Write(cpu.resource);
    s.WriteScalarArray(values, 4);
    countedArray(s, rects);
}

void WriteSetViewports(ByteStream& s, Id list, std::span<const D3D12_VIEWPORT> views) {
    ScopedRdcChunk chunk(s, Viewports);
    s.Write(list);
    countedArray(s, views);
}

void WriteSetScissors(ByteStream& s, Id list, std::span<const RECT> rects) {
    ScopedRdcChunk chunk(s, Scissors);
    s.Write(list);
    countedArray(s, rects);
}

void WriteSetGraphicsRootSignature(ByteStream& s, Id list, Id root) {
    command(s, GraphicsRoot, list, root);
}
void WriteSetComputeRootSignature(ByteStream& s, Id list, Id root) {
    command(s, ComputeRoot, list, root);
}
void WriteSetDescriptorHeaps(ByteStream& s, Id list, std::span<const Id> heaps) {
    ScopedRdcChunk chunk(s, Heaps);
    s.Write(list);
    countedArray(s, heaps);
}
void WriteSetRootDescriptorTable(ByteStream& s, Id list, bool compute, UINT index, Descriptor table) {
    command(s, compute ? ComputeTable : GraphicsTable, list, index, table.heap, table.index);
}
void WriteSetRootConstants(ByteStream& s, Id list, bool compute, UINT index, UINT offset,
                           std::span<const UINT> values) {
    ScopedRdcChunk chunk(s, compute ? ComputeConstants : GraphicsConstants);
    fields(s, list, index);
    countedArray(s, values);
    s.Write(offset);
}
void WriteSetRootView(ByteStream& s, Id list, bool compute, UINT index, D3D12_ROOT_PARAMETER_TYPE type,
                      Id resource, uint64_t offset) {
    Chunk op;
    switch (type) {
    case D3D12_ROOT_PARAMETER_TYPE_CBV: op = compute ? ComputeCBV : GraphicsCBV; break;
    case D3D12_ROOT_PARAMETER_TYPE_SRV: op = compute ? ComputeSRV : GraphicsSRV; break;
    case D3D12_ROOT_PARAMETER_TYPE_UAV: op = compute ? ComputeUAV : GraphicsUAV; break;
    default: return;
    }
    command(s, op, list, index, resource, offset);
}

void WriteSetPipelineState(ByteStream& s, Id list, Id pso) {
    command(s, Pipeline, list, pso);
}

void WriteIASetVertexBuffers(ByteStream& s, Id list, UINT startSlot, std::span<const VertexBuffer> buffers) {
    ScopedRdcChunk chunk(s, VBs);
    fields(s, list, startSlot, static_cast<UINT>(buffers.size()), uint64_t{buffers.size()});
    for (const auto& v : buffers) fields(s, v.resource, v.offset, v.size, v.stride);
}

void WriteIASetIndexBuffer(ByteStream& s, Id list, Id resource, uint64_t offset, UINT size, DXGI_FORMAT format) {
    ScopedRdcChunk chunk(s, IB);
    s.Write(list);
    s.WriteBool(resource != 0);
    if (resource) fields(s, resource, offset, size, format);
}

void WriteIASetPrimitiveTopology(ByteStream& s, Id list, D3D12_PRIMITIVE_TOPOLOGY topology) {
    command(s, Topology, list, topology);
}

void WriteDrawInstanced(ByteStream& s, Id list, UINT vertices, UINT instances,
                        UINT startVertex, UINT startInstance) {
    command(s, Draw, list, vertices, instances, startVertex, startInstance);
}
void WriteDrawIndexedInstanced(ByteStream& s, Id list, UINT indices, UINT instances,
                               UINT startIndex, INT baseVertex, UINT startInstance) {
    command(s, DrawIndexed, list, indices, instances, startIndex, baseVertex, startInstance);
}
void WriteDispatch(ByteStream& s, Id list, UINT x, UINT y, UINT z) {
    command(s, Dispatch, list, x, y, z);
}

void WriteExecuteIndirect(ByteStream& s, Id list, Id signature, UINT maxCount, Id args,
                          uint64_t argOffset, Id count, uint64_t countOffset) {
    command(s, ExecuteIndirect, list, signature, maxCount, args, argOffset, count, countOffset);
}

void WriteMapData(ByteStream& s, Id resource, uint64_t offset, const void* data, size_t size) {
    ScopedRdcChunk chunk(s, CoherentMapWrite, 0, 0, 0, false, size >= 0xffffff00ULL);
    fields(s, resource, 0u);
    s.WriteByteBuffer(data, size);
    fields(s, offset, offset + size);
}

void WriteCopyBufferRegion(ByteStream& s, Id list, Id dst, uint64_t dstOffset, Id src,
                           uint64_t srcOffset, uint64_t bytes) {
    command(s, CopyBuffer, list, dst, dstOffset, src, srcOffset, bytes);
}

void WriteCopyResource(ByteStream& s, Id list, Id dst, Id src) {
    command(s, CopyResource, list, dst, src);
}

void WriteCopyTextureRegion(ByteStream& s, Id list, TextureLocation dst, UINT x, UINT y, UINT z,
                            TextureLocation src, const D3D12_BOX* box) {
    ScopedRdcChunk chunk(s, CopyTexture);
    auto writeLocation = [&](TextureLocation loc) {
        if (loc.layout) {
            const auto& f = loc.layout->Footprint;
            fields(s, loc.resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, loc.layout->Offset,
                   f.Format, f.Width, f.Height, f.Depth, f.RowPitch);
        } else {
            fields(s, loc.resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, loc.subresource);
        }
    };
    s.Write(list);
    writeLocation(dst);
    fields(s, x, y, z);
    writeLocation(src);
    s.WriteBool(box != nullptr);
    if (box) fields(s, box->left, box->top, box->front, box->right, box->bottom, box->back);
}

void WriteUploadTexture(ByteStream& s, Id list, Id dst, UINT subresource, Id src,
                        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& layout) {
    WriteCopyTextureRegion(s, list, {dst, subresource}, 0, 0, 0, {src, 0, &layout});
}

void WriteClose(ByteStream& s, Id list, Id baked) {
    command(s, Close, list, baked);
}

void WriteExecute(ByteStream& s, Id queue, std::span<const Id> bakedLists) {
    ScopedRdcChunk chunk(s, Execute);
    s.Write(queue);
    countedArray(s, bakedLists);
    s.Write<uint64_t>(0); // debug messages
}

void WriteSignal(ByteStream& s, Id queue, Id fence, uint64_t value) {
    command(s, Signal, queue, fence, value);
}

void WriteWait(ByteStream& s, Id queue, Id fence, uint64_t value) {
    command(s, Wait, queue, fence, value);
}

void WritePresent(ByteStream& s, Id /*queue*/, Id backbuffer, UINT syncInterval, UINT flags) {
    command(s, Present, backbuffer, syncInterval, flags);
}

void WriteCaptureEnd(ByteStream& s, Id backbuffer) {
    command(s, CaptureEnd, backbuffer);
}
} // namespace dcf::d3d12_rdc

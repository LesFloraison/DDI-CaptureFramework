#include "rdc/d3d11_chunk_writer.h"

#include <algorithm>
#include <cstring>

namespace dcf {

void D3D11PipelineStateSnapshot::Clear() {
    ia = IAState{};
    vs = ShaderState{};
    hs = ShaderState{};
    ds = ShaderState{};
    gs = ShaderState{};
    ps = ShaderState{};
    cs = ShaderState{};
    std::memset(csUavs, 0, sizeof(csUavs));
    so = SOState{};
    rs = RSState{};
    om = OMState{};
    predicate = kNullResourceId;
    predicateValue = 0;
}

namespace d3d11_rdc {
namespace {

// ============================================================================
// Low-level struct serializers matching RenderDoc d3d11_serialise.cpp 1:1
// ============================================================================
void SerSampleDesc(ByteStream& s, const DXGI_SAMPLE_DESC& el) {
    s.Write<uint32_t>(el.Count);
    s.Write<uint32_t>(el.Quality);
}

void SerRect(ByteStream& s, const RECT& el) {
    s.Write<int32_t>(el.left);
    s.Write<int32_t>(el.top);
    s.Write<int32_t>(el.right);
    s.Write<int32_t>(el.bottom);
}

void SerViewport(ByteStream& s, const D3D11_VIEWPORT& el) {
    s.Write<float>(el.TopLeftX);
    s.Write<float>(el.TopLeftY);
    s.Write<float>(el.Width);
    s.Write<float>(el.Height);
    s.Write<float>(el.MinDepth);
    s.Write<float>(el.MaxDepth);
}

void SerBox(ByteStream& s, const D3D11_BOX& el) {
    s.Write<uint32_t>(el.left);
    s.Write<uint32_t>(el.top);
    s.Write<uint32_t>(el.front);
    s.Write<uint32_t>(el.right);
    s.Write<uint32_t>(el.bottom);
    s.Write<uint32_t>(el.back);
}

void SerSubresourceDataDesc(ByteStream& s, uint32_t rowPitch, uint32_t slicePitch) {
    // D3D11_SUBRESOURCE_DATA::pSysMem uses SERIALISE_MEMBER_ARRAY_EMPTY(pSysMem),
    // which calls Serialise(..., dummy=NULL, dummycount=0) -> uint64_t(0) + AlignTo<64>()!
    s.WriteByteBuffer(nullptr, 0);
    s.Write<uint32_t>(rowPitch);
    s.Write<uint32_t>(slicePitch);
}

void SerBufferDesc(ByteStream& s, const D3D11_BUFFER_DESC& el) {
    s.Write<uint32_t>(el.ByteWidth);
    s.Write<uint32_t>(el.Usage);
    s.Write<uint32_t>(el.BindFlags);
    s.Write<uint32_t>(el.CPUAccessFlags);
    s.Write<uint32_t>(el.MiscFlags);
    s.Write<uint32_t>(el.StructureByteStride);
}

void SerTex1DDesc(ByteStream& s, const D3D11_TEXTURE1D_DESC& el) {
    s.Write<uint32_t>(el.Width);
    s.Write<uint32_t>(el.MipLevels);
    s.Write<uint32_t>(el.ArraySize);
    s.Write<uint32_t>(el.Format);
    s.Write<uint32_t>(el.Usage);
    s.Write<uint32_t>(el.BindFlags);
    s.Write<uint32_t>(el.CPUAccessFlags);
    s.Write<uint32_t>(el.MiscFlags);
}

void SerTex2DDesc(ByteStream& s, const D3D11_TEXTURE2D_DESC& el) {
    s.Write<uint32_t>(el.Width);
    s.Write<uint32_t>(el.Height);
    s.Write<uint32_t>(el.MipLevels);
    s.Write<uint32_t>(el.ArraySize);
    s.Write<uint32_t>(el.Format);
    SerSampleDesc(s, el.SampleDesc);
    s.Write<uint32_t>(el.Usage);
    s.Write<uint32_t>(el.BindFlags);
    s.Write<uint32_t>(el.CPUAccessFlags);
    s.Write<uint32_t>(el.MiscFlags);
}

void SerTex2DDesc1(ByteStream& s, const D3D11_TEXTURE2D_DESC1& el) {
    s.Write<uint32_t>(el.Width);
    s.Write<uint32_t>(el.Height);
    s.Write<uint32_t>(el.MipLevels);
    s.Write<uint32_t>(el.ArraySize);
    s.Write<uint32_t>(el.Format);
    SerSampleDesc(s, el.SampleDesc);
    s.Write<uint32_t>(el.Usage);
    s.Write<uint32_t>(el.BindFlags);
    s.Write<uint32_t>(el.CPUAccessFlags);
    s.Write<uint32_t>(el.MiscFlags);
    s.Write<uint32_t>(el.TextureLayout);
}

void SerTex3DDesc(ByteStream& s, const D3D11_TEXTURE3D_DESC& el) {
    s.Write<uint32_t>(el.Width);
    s.Write<uint32_t>(el.Height);
    s.Write<uint32_t>(el.Depth);
    s.Write<uint32_t>(el.MipLevels);
    s.Write<uint32_t>(el.Format);
    s.Write<uint32_t>(el.Usage);
    s.Write<uint32_t>(el.BindFlags);
    s.Write<uint32_t>(el.CPUAccessFlags);
    s.Write<uint32_t>(el.MiscFlags);
}

void SerTex3DDesc1(ByteStream& s, const D3D11_TEXTURE3D_DESC1& el) {
    s.Write<uint32_t>(el.Width);
    s.Write<uint32_t>(el.Height);
    s.Write<uint32_t>(el.Depth);
    s.Write<uint32_t>(el.MipLevels);
    s.Write<uint32_t>(el.Format);
    s.Write<uint32_t>(el.Usage);
    s.Write<uint32_t>(el.BindFlags);
    s.Write<uint32_t>(el.CPUAccessFlags);
    s.Write<uint32_t>(el.MiscFlags);
    s.Write<uint32_t>(el.TextureLayout);
}

void SerSRVDesc(ByteStream& s, const D3D11_SHADER_RESOURCE_VIEW_DESC& el) {
    s.Write<uint32_t>(el.Format);
    s.Write<uint32_t>(el.ViewDimension);
    switch (el.ViewDimension) {
        case D3D11_SRV_DIMENSION_BUFFER:
            s.Write<uint32_t>(el.Buffer.FirstElement);
            s.Write<uint32_t>(el.Buffer.NumElements);
            break;
        case D3D11_SRV_DIMENSION_TEXTURE1D:
            s.Write<uint32_t>(el.Texture1D.MostDetailedMip);
            s.Write<uint32_t>(el.Texture1D.MipLevels);
            break;
        case D3D11_SRV_DIMENSION_TEXTURE1DARRAY:
            s.Write<uint32_t>(el.Texture1DArray.MostDetailedMip);
            s.Write<uint32_t>(el.Texture1DArray.MipLevels);
            s.Write<uint32_t>(el.Texture1DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture1DArray.ArraySize);
            break;
        case D3D11_SRV_DIMENSION_TEXTURE2D:
            s.Write<uint32_t>(el.Texture2D.MostDetailedMip);
            s.Write<uint32_t>(el.Texture2D.MipLevels);
            break;
        case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
            s.Write<uint32_t>(el.Texture2DArray.MostDetailedMip);
            s.Write<uint32_t>(el.Texture2DArray.MipLevels);
            s.Write<uint32_t>(el.Texture2DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture2DArray.ArraySize);
            break;
        case D3D11_SRV_DIMENSION_TEXTURE2DMS:
            break;
        case D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY:
            s.Write<uint32_t>(el.Texture2DMSArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture2DMSArray.ArraySize);
            break;
        case D3D11_SRV_DIMENSION_TEXTURE3D:
            s.Write<uint32_t>(el.Texture3D.MostDetailedMip);
            s.Write<uint32_t>(el.Texture3D.MipLevels);
            break;
        case D3D11_SRV_DIMENSION_TEXTURECUBE:
            s.Write<uint32_t>(el.TextureCube.MostDetailedMip);
            s.Write<uint32_t>(el.TextureCube.MipLevels);
            break;
        case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
            s.Write<uint32_t>(el.TextureCubeArray.MostDetailedMip);
            s.Write<uint32_t>(el.TextureCubeArray.MipLevels);
            s.Write<uint32_t>(el.TextureCubeArray.First2DArrayFace);
            s.Write<uint32_t>(el.TextureCubeArray.NumCubes);
            break;
        case D3D11_SRV_DIMENSION_BUFFEREX:
            s.Write<uint32_t>(el.BufferEx.FirstElement);
            s.Write<uint32_t>(el.BufferEx.NumElements);
            s.Write<uint32_t>(el.BufferEx.Flags);
            break;
        default:
            break;
    }
}

void SerSRVDesc1(ByteStream& s, const D3D11_SHADER_RESOURCE_VIEW_DESC1& el) {
    s.Write<uint32_t>(el.Format);
    s.Write<uint32_t>(el.ViewDimension);
    switch (el.ViewDimension) {
        case D3D11_SRV_DIMENSION_BUFFER:
            s.Write<uint32_t>(el.Buffer.FirstElement);
            s.Write<uint32_t>(el.Buffer.NumElements);
            break;
        case D3D11_SRV_DIMENSION_TEXTURE1D:
            s.Write<uint32_t>(el.Texture1D.MostDetailedMip);
            s.Write<uint32_t>(el.Texture1D.MipLevels);
            break;
        case D3D11_SRV_DIMENSION_TEXTURE1DARRAY:
            s.Write<uint32_t>(el.Texture1DArray.MostDetailedMip);
            s.Write<uint32_t>(el.Texture1DArray.MipLevels);
            s.Write<uint32_t>(el.Texture1DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture1DArray.ArraySize);
            break;
        case D3D11_SRV_DIMENSION_TEXTURE2D:
            s.Write<uint32_t>(el.Texture2D.MostDetailedMip);
            s.Write<uint32_t>(el.Texture2D.MipLevels);
            s.Write<uint32_t>(el.Texture2D.PlaneSlice);
            break;
        case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
            s.Write<uint32_t>(el.Texture2DArray.MostDetailedMip);
            s.Write<uint32_t>(el.Texture2DArray.MipLevels);
            s.Write<uint32_t>(el.Texture2DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture2DArray.ArraySize);
            s.Write<uint32_t>(el.Texture2DArray.PlaneSlice);
            break;
        case D3D11_SRV_DIMENSION_TEXTURE2DMS:
            break;
        case D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY:
            s.Write<uint32_t>(el.Texture2DMSArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture2DMSArray.ArraySize);
            break;
        case D3D11_SRV_DIMENSION_TEXTURE3D:
            s.Write<uint32_t>(el.Texture3D.MostDetailedMip);
            s.Write<uint32_t>(el.Texture3D.MipLevels);
            break;
        case D3D11_SRV_DIMENSION_TEXTURECUBE:
            s.Write<uint32_t>(el.TextureCube.MostDetailedMip);
            s.Write<uint32_t>(el.TextureCube.MipLevels);
            break;
        case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
            s.Write<uint32_t>(el.TextureCubeArray.MostDetailedMip);
            s.Write<uint32_t>(el.TextureCubeArray.MipLevels);
            s.Write<uint32_t>(el.TextureCubeArray.First2DArrayFace);
            s.Write<uint32_t>(el.TextureCubeArray.NumCubes);
            break;
        case D3D11_SRV_DIMENSION_BUFFEREX:
            s.Write<uint32_t>(el.BufferEx.FirstElement);
            s.Write<uint32_t>(el.BufferEx.NumElements);
            s.Write<uint32_t>(el.BufferEx.Flags);
            break;
        default:
            break;
    }
}

void SerRTVDesc(ByteStream& s, const D3D11_RENDER_TARGET_VIEW_DESC& el) {
    s.Write<uint32_t>(el.Format);
    s.Write<uint32_t>(el.ViewDimension);
    switch (el.ViewDimension) {
        case D3D11_RTV_DIMENSION_BUFFER:
            s.Write<uint32_t>(el.Buffer.FirstElement);
            s.Write<uint32_t>(el.Buffer.NumElements);
            break;
        case D3D11_RTV_DIMENSION_TEXTURE1D:
            s.Write<uint32_t>(el.Texture1D.MipSlice);
            break;
        case D3D11_RTV_DIMENSION_TEXTURE1DARRAY:
            s.Write<uint32_t>(el.Texture1DArray.MipSlice);
            s.Write<uint32_t>(el.Texture1DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture1DArray.ArraySize);
            break;
        case D3D11_RTV_DIMENSION_TEXTURE2D:
            s.Write<uint32_t>(el.Texture2D.MipSlice);
            break;
        case D3D11_RTV_DIMENSION_TEXTURE2DARRAY:
            s.Write<uint32_t>(el.Texture2DArray.MipSlice);
            s.Write<uint32_t>(el.Texture2DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture2DArray.ArraySize);
            break;
        case D3D11_RTV_DIMENSION_TEXTURE2DMS:
            break;
        case D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY:
            s.Write<uint32_t>(el.Texture2DMSArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture2DMSArray.ArraySize);
            break;
        case D3D11_RTV_DIMENSION_TEXTURE3D:
            s.Write<uint32_t>(el.Texture3D.MipSlice);
            s.Write<uint32_t>(el.Texture3D.FirstWSlice);
            s.Write<uint32_t>(el.Texture3D.WSize);
            break;
        default:
            break;
    }
}

void SerRTVDesc1(ByteStream& s, const D3D11_RENDER_TARGET_VIEW_DESC1& el) {
    s.Write<uint32_t>(el.Format);
    s.Write<uint32_t>(el.ViewDimension);
    switch (el.ViewDimension) {
        case D3D11_RTV_DIMENSION_BUFFER:
            s.Write<uint32_t>(el.Buffer.FirstElement);
            s.Write<uint32_t>(el.Buffer.NumElements);
            break;
        case D3D11_RTV_DIMENSION_TEXTURE1D:
            s.Write<uint32_t>(el.Texture1D.MipSlice);
            break;
        case D3D11_RTV_DIMENSION_TEXTURE1DARRAY:
            s.Write<uint32_t>(el.Texture1DArray.MipSlice);
            s.Write<uint32_t>(el.Texture1DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture1DArray.ArraySize);
            break;
        case D3D11_RTV_DIMENSION_TEXTURE2D:
            s.Write<uint32_t>(el.Texture2D.MipSlice);
            s.Write<uint32_t>(el.Texture2D.PlaneSlice);
            break;
        case D3D11_RTV_DIMENSION_TEXTURE2DARRAY:
            s.Write<uint32_t>(el.Texture2DArray.MipSlice);
            s.Write<uint32_t>(el.Texture2DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture2DArray.ArraySize);
            s.Write<uint32_t>(el.Texture2DArray.PlaneSlice);
            break;
        case D3D11_RTV_DIMENSION_TEXTURE2DMS:
            break;
        case D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY:
            s.Write<uint32_t>(el.Texture2DMSArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture2DMSArray.ArraySize);
            break;
        case D3D11_RTV_DIMENSION_TEXTURE3D:
            s.Write<uint32_t>(el.Texture3D.MipSlice);
            s.Write<uint32_t>(el.Texture3D.FirstWSlice);
            s.Write<uint32_t>(el.Texture3D.WSize);
            break;
        default:
            break;
    }
}

void SerDSVDesc(ByteStream& s, const D3D11_DEPTH_STENCIL_VIEW_DESC& el) {
    s.Write<uint32_t>(el.Format);
    s.Write<uint32_t>(el.ViewDimension);
    s.Write<uint32_t>(el.Flags);
    switch (el.ViewDimension) {
        case D3D11_DSV_DIMENSION_TEXTURE1D:
            s.Write<uint32_t>(el.Texture1D.MipSlice);
            break;
        case D3D11_DSV_DIMENSION_TEXTURE1DARRAY:
            s.Write<uint32_t>(el.Texture1DArray.MipSlice);
            s.Write<uint32_t>(el.Texture1DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture1DArray.ArraySize);
            break;
        case D3D11_DSV_DIMENSION_TEXTURE2D:
            s.Write<uint32_t>(el.Texture2D.MipSlice);
            break;
        case D3D11_DSV_DIMENSION_TEXTURE2DARRAY:
            s.Write<uint32_t>(el.Texture2DArray.MipSlice);
            s.Write<uint32_t>(el.Texture2DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture2DArray.ArraySize);
            break;
        case D3D11_DSV_DIMENSION_TEXTURE2DMS:
            break;
        case D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY:
            s.Write<uint32_t>(el.Texture2DMSArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture2DMSArray.ArraySize);
            break;
        default:
            break;
    }
}

void SerUAVDesc(ByteStream& s, const D3D11_UNORDERED_ACCESS_VIEW_DESC& el) {
    s.Write<uint32_t>(el.Format);
    s.Write<uint32_t>(el.ViewDimension);
    switch (el.ViewDimension) {
        case D3D11_UAV_DIMENSION_BUFFER:
            s.Write<uint32_t>(el.Buffer.FirstElement);
            s.Write<uint32_t>(el.Buffer.NumElements);
            s.Write<uint32_t>(el.Buffer.Flags);
            break;
        case D3D11_UAV_DIMENSION_TEXTURE1D:
            s.Write<uint32_t>(el.Texture1D.MipSlice);
            break;
        case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
            s.Write<uint32_t>(el.Texture1DArray.MipSlice);
            s.Write<uint32_t>(el.Texture1DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture1DArray.ArraySize);
            break;
        case D3D11_UAV_DIMENSION_TEXTURE2D:
            s.Write<uint32_t>(el.Texture2D.MipSlice);
            break;
        case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
            s.Write<uint32_t>(el.Texture2DArray.MipSlice);
            s.Write<uint32_t>(el.Texture2DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture2DArray.ArraySize);
            break;
        case D3D11_UAV_DIMENSION_TEXTURE3D:
            s.Write<uint32_t>(el.Texture3D.MipSlice);
            s.Write<uint32_t>(el.Texture3D.FirstWSlice);
            s.Write<uint32_t>(el.Texture3D.WSize);
            break;
        default:
            break;
    }
}

void SerUAVDesc1(ByteStream& s, const D3D11_UNORDERED_ACCESS_VIEW_DESC1& el) {
    s.Write<uint32_t>(el.Format);
    s.Write<uint32_t>(el.ViewDimension);
    switch (el.ViewDimension) {
        case D3D11_UAV_DIMENSION_BUFFER:
            s.Write<uint32_t>(el.Buffer.FirstElement);
            s.Write<uint32_t>(el.Buffer.NumElements);
            s.Write<uint32_t>(el.Buffer.Flags);
            break;
        case D3D11_UAV_DIMENSION_TEXTURE1D:
            s.Write<uint32_t>(el.Texture1D.MipSlice);
            break;
        case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
            s.Write<uint32_t>(el.Texture1DArray.MipSlice);
            s.Write<uint32_t>(el.Texture1DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture1DArray.ArraySize);
            break;
        case D3D11_UAV_DIMENSION_TEXTURE2D:
            s.Write<uint32_t>(el.Texture2D.MipSlice);
            s.Write<uint32_t>(el.Texture2D.PlaneSlice);
            break;
        case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
            s.Write<uint32_t>(el.Texture2DArray.MipSlice);
            s.Write<uint32_t>(el.Texture2DArray.FirstArraySlice);
            s.Write<uint32_t>(el.Texture2DArray.ArraySize);
            s.Write<uint32_t>(el.Texture2DArray.PlaneSlice);
            break;
        case D3D11_UAV_DIMENSION_TEXTURE3D:
            s.Write<uint32_t>(el.Texture3D.MipSlice);
            s.Write<uint32_t>(el.Texture3D.FirstWSlice);
            s.Write<uint32_t>(el.Texture3D.WSize);
            break;
        default:
            break;
    }
}

void SerBlendDesc(ByteStream& s, const D3D11_BLEND_DESC& el) {
    s.WriteBool(el.AlphaToCoverageEnable != FALSE);
    s.WriteBool(el.IndependentBlendEnable != FALSE);
    s.Write<uint64_t>(8); // fixed array RenderTarget[8]
    for (int i = 0; i < 8; ++i) {
        const auto& rt = el.RenderTarget[i];
        s.WriteBool(rt.BlendEnable != FALSE);
        s.Write<uint32_t>(rt.SrcBlend);
        s.Write<uint32_t>(rt.DestBlend);
        s.Write<uint32_t>(rt.BlendOp);
        s.Write<uint32_t>(rt.SrcBlendAlpha);
        s.Write<uint32_t>(rt.DestBlendAlpha);
        s.Write<uint32_t>(rt.BlendOpAlpha);
        s.Write<uint32_t>(rt.RenderTargetWriteMask);
    }
}

void SerBlendDesc1(ByteStream& s, const D3D11_BLEND_DESC1& el) {
    s.WriteBool(el.AlphaToCoverageEnable != FALSE);
    s.WriteBool(el.IndependentBlendEnable != FALSE);
    s.Write<uint64_t>(8); // fixed array RenderTarget[8]
    for (int i = 0; i < 8; ++i) {
        const auto& rt = el.RenderTarget[i];
        s.WriteBool(rt.BlendEnable != FALSE);
        s.WriteBool(rt.LogicOpEnable != FALSE);
        s.Write<uint32_t>(rt.SrcBlend);
        s.Write<uint32_t>(rt.DestBlend);
        s.Write<uint32_t>(rt.BlendOp);
        s.Write<uint32_t>(rt.SrcBlendAlpha);
        s.Write<uint32_t>(rt.DestBlendAlpha);
        s.Write<uint32_t>(rt.BlendOpAlpha);
        s.Write<uint32_t>(rt.LogicOp);
        s.Write<uint32_t>(rt.RenderTargetWriteMask);
    }
}

void SerDepthStencilOp(ByteStream& s, const D3D11_DEPTH_STENCILOP_DESC& op) {
    s.Write<uint32_t>(op.StencilFailOp);
    s.Write<uint32_t>(op.StencilDepthFailOp);
    s.Write<uint32_t>(op.StencilPassOp);
    s.Write<uint32_t>(op.StencilFunc);
}

void SerDepthStencilDesc(ByteStream& s, const D3D11_DEPTH_STENCIL_DESC& el) {
    s.WriteBool(el.DepthEnable != FALSE);
    s.Write<uint32_t>(el.DepthWriteMask);
    s.Write<uint32_t>(el.DepthFunc);
    s.WriteBool(el.StencilEnable != FALSE);
    s.Write<uint8_t>(el.StencilReadMask);
    s.Write<uint8_t>(el.StencilWriteMask);
    SerDepthStencilOp(s, el.FrontFace);
    SerDepthStencilOp(s, el.BackFace);
}

void SerRasterizerDesc(ByteStream& s, const D3D11_RASTERIZER_DESC& el) {
    s.Write<uint32_t>(el.FillMode);
    s.Write<uint32_t>(el.CullMode);
    s.WriteBool(el.FrontCounterClockwise != FALSE);
    s.Write<int32_t>(el.DepthBias);
    s.Write<float>(el.DepthBiasClamp);
    s.Write<float>(el.SlopeScaledDepthBias);
    s.WriteBool(el.DepthClipEnable != FALSE);
    s.WriteBool(el.ScissorEnable != FALSE);
    s.WriteBool(el.MultisampleEnable != FALSE);
    s.WriteBool(el.AntialiasedLineEnable != FALSE);
}

void SerRasterizerDesc1(ByteStream& s, const D3D11_RASTERIZER_DESC1& el) {
    s.Write<uint32_t>(el.FillMode);
    s.Write<uint32_t>(el.CullMode);
    s.WriteBool(el.FrontCounterClockwise != FALSE);
    s.Write<int32_t>(el.DepthBias);
    s.Write<float>(el.DepthBiasClamp);
    s.Write<float>(el.SlopeScaledDepthBias);
    s.WriteBool(el.DepthClipEnable != FALSE);
    s.WriteBool(el.ScissorEnable != FALSE);
    s.WriteBool(el.MultisampleEnable != FALSE);
    s.WriteBool(el.AntialiasedLineEnable != FALSE);
    s.Write<uint32_t>(el.ForcedSampleCount);
}

void SerRasterizerDesc2(ByteStream& s, const D3D11_RASTERIZER_DESC2& el) {
    s.Write<uint32_t>(el.FillMode);
    s.Write<uint32_t>(el.CullMode);
    s.WriteBool(el.FrontCounterClockwise != FALSE);
    s.Write<int32_t>(el.DepthBias);
    s.Write<float>(el.DepthBiasClamp);
    s.Write<float>(el.SlopeScaledDepthBias);
    s.WriteBool(el.DepthClipEnable != FALSE);
    s.WriteBool(el.ScissorEnable != FALSE);
    s.WriteBool(el.MultisampleEnable != FALSE);
    s.WriteBool(el.AntialiasedLineEnable != FALSE);
    s.Write<uint32_t>(el.ForcedSampleCount);
    s.Write<uint32_t>(el.ConservativeRaster);
}

void SerSamplerDesc(ByteStream& s, const D3D11_SAMPLER_DESC& el) {
    s.Write<uint32_t>(el.Filter);
    s.Write<uint32_t>(el.AddressU);
    s.Write<uint32_t>(el.AddressV);
    s.Write<uint32_t>(el.AddressW);
    s.Write<float>(el.MipLODBias);
    s.Write<uint32_t>(el.MaxAnisotropy);
    s.Write<uint32_t>(el.ComparisonFunc);
    s.WriteScalarArray<float>(el.BorderColor, 4); // fixed array float[4]
    s.Write<float>(el.MinLOD);
    s.Write<float>(el.MaxLOD);
}

void SerShaderState(ByteStream& s, const D3D11PipelineStateSnapshot::ShaderState& sh) {
    s.Write<ResourceId>(sh.object);
    s.WriteScalarArray<ResourceId>(sh.constantBuffers, D3D11PipelineStateSnapshot::kNumCBs);
    s.WriteScalarArray<uint32_t>(sh.cbOffsets, D3D11PipelineStateSnapshot::kNumCBs);
    s.WriteScalarArray<uint32_t>(sh.cbCounts, D3D11PipelineStateSnapshot::kNumCBs);
    s.WriteScalarArray<ResourceId>(sh.srvs, D3D11PipelineStateSnapshot::kNumSRVs);
    s.WriteScalarArray<ResourceId>(sh.samplers, D3D11PipelineStateSnapshot::kNumSamplers);
    s.WriteScalarArray<ResourceId>(sh.instances, D3D11PipelineStateSnapshot::kNumInstances);
    s.Write<uint32_t>(sh.numInstances);
}

void SerEmptyDebugMessages(ByteStream& s) {
    // Serialise_DebugMessages serializes rdcarray<DebugMessage> (empty => uint64_t count = 0)
    s.Write<uint64_t>(0);
}

void SerCreateTextureSubresources(ByteStream& s, uint32_t numSubresources,
                                  const std::vector<TextureSubresourcePayload>* initialSubs) {
    if (!initialSubs || initialSubs->empty()) {
        return;
    }
    const uint32_t count = std::min<uint32_t>(numSubresources,
                                              static_cast<uint32_t>(initialSubs->size()));
    for (uint32_t i = 0; i < count; ++i) {
        const auto& sub = (*initialSubs)[i];
        s.WriteByteBuffer(sub.data, sub.byteLength);
        s.Write<uint32_t>(sub.byteLength);
    }
}

void SerCreateTextureInitialDataArray(ByteStream& s, uint32_t numSubresources,
                                      const std::vector<TextureSubresourcePayload>* initialSubs) {
    if (!initialSubs || initialSubs->empty()) {
        s.Write<uint64_t>(0);
        return;
    }
    const uint32_t count = std::min<uint32_t>(numSubresources,
                                              static_cast<uint32_t>(initialSubs->size()));
    s.Write<uint64_t>(count);
    for (uint32_t i = 0; i < count; ++i) {
        SerSubresourceDataDesc(s, (*initialSubs)[i].rowPitch, (*initialSubs)[i].depthPitch);
    }
}

D3D11Chunk ChunkForCreateShader(ShaderStageKind stage) {
    switch (stage) {
        case ShaderStageKind::Vertex:   return D3D11Chunk::CreateVertexShader;
        case ShaderStageKind::Hull:     return D3D11Chunk::CreateHullShader;
        case ShaderStageKind::Domain:   return D3D11Chunk::CreateDomainShader;
        case ShaderStageKind::Geometry: return D3D11Chunk::CreateGeometryShader;
        case ShaderStageKind::Pixel:    return D3D11Chunk::CreatePixelShader;
        case ShaderStageKind::Compute:  return D3D11Chunk::CreateComputeShader;
    }
    return D3D11Chunk::CreateVertexShader;
}

D3D11Chunk ChunkForSetShader(ShaderStageKind stage) {
    switch (stage) {
        case ShaderStageKind::Vertex:   return D3D11Chunk::VSSetShader;
        case ShaderStageKind::Hull:     return D3D11Chunk::HSSetShader;
        case ShaderStageKind::Domain:   return D3D11Chunk::DSSetShader;
        case ShaderStageKind::Geometry: return D3D11Chunk::GSSetShader;
        case ShaderStageKind::Pixel:    return D3D11Chunk::PSSetShader;
        case ShaderStageKind::Compute:  return D3D11Chunk::CSSetShader;
    }
    return D3D11Chunk::VSSetShader;
}

D3D11Chunk ChunkForSetCBs(ShaderStageKind stage) {
    switch (stage) {
        case ShaderStageKind::Vertex:   return D3D11Chunk::VSSetConstantBuffers;
        case ShaderStageKind::Hull:     return D3D11Chunk::HSSetConstantBuffers;
        case ShaderStageKind::Domain:   return D3D11Chunk::DSSetConstantBuffers;
        case ShaderStageKind::Geometry: return D3D11Chunk::GSSetConstantBuffers;
        case ShaderStageKind::Pixel:    return D3D11Chunk::PSSetConstantBuffers;
        case ShaderStageKind::Compute:  return D3D11Chunk::CSSetConstantBuffers;
    }
    return D3D11Chunk::VSSetConstantBuffers;
}

D3D11Chunk ChunkForSetCBs1(ShaderStageKind stage) {
    switch (stage) {
        case ShaderStageKind::Vertex:   return D3D11Chunk::VSSetConstantBuffers1;
        case ShaderStageKind::Hull:     return D3D11Chunk::HSSetConstantBuffers1;
        case ShaderStageKind::Domain:   return D3D11Chunk::DSSetConstantBuffers1;
        case ShaderStageKind::Geometry: return D3D11Chunk::GSSetConstantBuffers1;
        case ShaderStageKind::Pixel:    return D3D11Chunk::PSSetConstantBuffers1;
        case ShaderStageKind::Compute:  return D3D11Chunk::CSSetConstantBuffers1;
    }
    return D3D11Chunk::VSSetConstantBuffers1;
}

D3D11Chunk ChunkForSetSRVs(ShaderStageKind stage) {
    switch (stage) {
        case ShaderStageKind::Vertex:   return D3D11Chunk::VSSetShaderResources;
        case ShaderStageKind::Hull:     return D3D11Chunk::HSSetShaderResources;
        case ShaderStageKind::Domain:   return D3D11Chunk::DSSetShaderResources;
        case ShaderStageKind::Geometry: return D3D11Chunk::GSSetShaderResources;
        case ShaderStageKind::Pixel:    return D3D11Chunk::PSSetShaderResources;
        case ShaderStageKind::Compute:  return D3D11Chunk::CSSetShaderResources;
    }
    return D3D11Chunk::VSSetShaderResources;
}

D3D11Chunk ChunkForSetSamplers(ShaderStageKind stage) {
    switch (stage) {
        case ShaderStageKind::Vertex:   return D3D11Chunk::VSSetSamplers;
        case ShaderStageKind::Hull:     return D3D11Chunk::HSSetSamplers;
        case ShaderStageKind::Domain:   return D3D11Chunk::DSSetSamplers;
        case ShaderStageKind::Geometry: return D3D11Chunk::GSSetSamplers;
        case ShaderStageKind::Pixel:    return D3D11Chunk::PSSetSamplers;
        case ShaderStageKind::Compute:  return D3D11Chunk::CSSetSamplers;
    }
    return D3D11Chunk::VSSetSamplers;
}

} // namespace

// ============================================================================
// System & Device Lifecycle Chunks
// ============================================================================

void WriteDriverInit(ByteStream& out, const D3D11InitParamsData& p) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(SystemChunk::DriverInit));
    out.Write<uint32_t>(static_cast<uint32_t>(p.driverType));
    out.Write<uint32_t>(p.flags);
    out.Write<uint32_t>(p.sdkVersion);
    out.Write<uint32_t>(p.numFeatureLevels);
    out.Write<uint64_t>(16); // fixed array FeatureLevels[16]
    for (int i = 0; i < 16; ++i) {
        out.Write<uint32_t>(static_cast<uint32_t>(p.featureLevels[i]));
    }
    // Version >= 0x11: DXGI_ADAPTER_DESC
    out.WriteRdcStr(p.adapterDescription);
    out.Write<uint32_t>(p.vendorId);
    out.Write<uint32_t>(p.deviceId);
    out.Write<uint32_t>(p.subSysId);
    out.Write<uint32_t>(p.revision);
    out.Write<uint64_t>(p.dedicatedVideoMemory);
    out.Write<uint64_t>(p.dedicatedSystemMemory);
    out.Write<uint64_t>(p.sharedSystemMemory);
    out.Write<uint32_t>(p.adapterLuid.LowPart);
    out.Write<int32_t>(p.adapterLuid.HighPart);
    // Version >= 0x12: VendorExtensions + VendorUAV
    out.Write<uint32_t>(p.vendorExtensions);
    out.Write<uint32_t>(p.vendorUav);
}

void WriteDeviceInitialisation(ByteStream& out, ResourceId immediateContextId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::DeviceInitialisation));
    out.Write<ResourceId>(immediateContextId);
}

void WriteInitialContentsList(ByteStream& out, const std::vector<InitialContentsNeededEntry>& entries) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(SystemChunk::InitialContentsList));
    out.Write<uint64_t>(static_cast<uint64_t>(entries.size()));
    for (const auto& e : entries) {
        out.Write<ResourceId>(e.id);
        out.WriteBool(e.written);
    }
}

void WriteCaptureScope(ByteStream& out, uint32_t frameNumber) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(SystemChunk::CaptureScope));
    out.Write<uint32_t>(frameNumber);
}

void WriteCaptureBegin(ByteStream& out, const D3D11PipelineStateSnapshot& st) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(SystemChunk::CaptureBegin));

    // 1. D3D11RenderState
    // IA
    out.Write<ResourceId>(st.ia.layout);
    out.Write<uint32_t>(static_cast<uint32_t>(st.ia.topo));
    out.WriteScalarArray<ResourceId>(st.ia.vbs, D3D11PipelineStateSnapshot::kNumVBs);
    out.WriteScalarArray<uint32_t>(st.ia.strides, D3D11PipelineStateSnapshot::kNumVBs);
    out.WriteScalarArray<uint32_t>(st.ia.offsets, D3D11PipelineStateSnapshot::kNumVBs);
    out.Write<ResourceId>(st.ia.indexBuffer);
    out.Write<uint32_t>(static_cast<uint32_t>(st.ia.indexFormat));
    out.Write<uint32_t>(st.ia.indexOffset);

    // Shaders: VS, HS, DS, GS, PS, CS
    SerShaderState(out, st.vs);
    SerShaderState(out, st.hs);
    SerShaderState(out, st.ds);
    SerShaderState(out, st.gs);
    SerShaderState(out, st.ps);
    SerShaderState(out, st.cs);

    // CSUAVs[64]
    out.WriteScalarArray<ResourceId>(st.csUavs, D3D11PipelineStateSnapshot::kNumUAVs);

    // SO
    out.WriteScalarArray<ResourceId>(st.so.buffers, D3D11PipelineStateSnapshot::kNumSO);
    out.WriteScalarArray<uint32_t>(st.so.offsets, D3D11PipelineStateSnapshot::kNumSO);

    // RS
    out.Write<uint32_t>(st.rs.numViews);
    out.Write<uint32_t>(st.rs.numScissors);
    out.Write<uint64_t>(D3D11PipelineStateSnapshot::kNumViewports);
    for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumViewports; ++i) {
        SerViewport(out, st.rs.viewports[i]);
    }
    out.Write<uint64_t>(D3D11PipelineStateSnapshot::kNumViewports);
    for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumViewports; ++i) {
        SerRect(out, st.rs.scissors[i]);
    }
    out.Write<ResourceId>(st.rs.state);

    // OM
    out.Write<ResourceId>(st.om.depthStencilState);
    out.Write<uint32_t>(st.om.stencRef);
    out.Write<ResourceId>(st.om.blendState);
    out.WriteScalarArray<float>(st.om.blendFactor, 4);
    out.Write<uint32_t>(st.om.sampleMask);
    out.Write<ResourceId>(st.om.depthView);
    out.WriteScalarArray<ResourceId>(st.om.renderTargets, D3D11PipelineStateSnapshot::kNumRTVs);
    out.Write<uint32_t>(st.om.uavStartSlot);
    out.WriteScalarArray<ResourceId>(st.om.uavs, D3D11PipelineStateSnapshot::kNumUAVs);

    // Predicate + PredicateValue (BOOL = int32_t)
    out.Write<ResourceId>(st.predicate);
    out.Write<int32_t>(st.predicateValue);

    // 2. HiddenStreamOutCounters (empty rdcarray<HiddenCounter>)
    out.Write<uint64_t>(0);

    // 3. Version >= 0x14: numAnnotations (uint32_t = 0)
    out.Write<uint32_t>(0);
}

void WriteCaptureEnd(ByteStream& out, ResourceId contextId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(SystemChunk::CaptureEnd));
    out.Write<ResourceId>(contextId);
}

void WriteSetResourceName(ByteStream& out, ResourceId resourceId, const char* name) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::SetResourceName));
    out.Write<ResourceId>(resourceId);
    out.WriteCStr(name);
}

// ============================================================================
// Resource & State Creation Chunks
// ============================================================================

void WriteCreateSwapBuffer(ByteStream& out, uint32_t bufferIndex, ResourceId swapBufferId,
                           const D3D11_TEXTURE2D_DESC& desc) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateSwapBuffer));
    out.Write<uint32_t>(bufferIndex);
    out.Write<ResourceId>(swapBufferId);
    SerTex2DDesc(out, desc);
}

void WriteCreateBuffer(ByteStream& out, const D3D11_BUFFER_DESC& desc, ResourceId bufferId,
                       const void* initialData, bool hadInitialDataParam) {
    const bool use64 = (desc.ByteWidth > 0x7FFFFFFFu);
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateBuffer),
                         0, 0, 0, false, use64);
    SerBufferDesc(out, desc);

    // SERIALISE_ELEMENT_OPT(pInitialData)
    out.WriteBool(hadInitialDataParam);
    if (hadInitialDataParam) {
        SerSubresourceDataDesc(out, desc.ByteWidth, desc.ByteWidth);
    }

    out.Write<ResourceId>(bufferId);

    // RenderDoc always embeds ByteWidth bytes of buffer contents directly in CreateBuffer!
    if (initialData) {
        out.WriteByteBuffer(initialData, desc.ByteWidth);
    } else {
        std::vector<uint8_t> zeros(desc.ByteWidth, 0);
        out.WriteByteBuffer(zeros.data(), desc.ByteWidth);
    }
    out.Write<uint64_t>(desc.ByteWidth);
}

void WriteCreateTexture1D(ByteStream& out, const D3D11_TEXTURE1D_DESC& desc, ResourceId texId,
                          const std::vector<TextureSubresourcePayload>* initialSubresources) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateTexture1D));
    SerTex1DDesc(out, desc);
    const uint32_t mips = desc.MipLevels ? desc.MipLevels : CalcMipLevels(desc.Width, 1, 1);
    const uint32_t numSubs = mips * std::max<uint32_t>(desc.ArraySize, 1u);
    SerCreateTextureInitialDataArray(out, numSubs, initialSubresources);
    out.Write<ResourceId>(texId);
    SerCreateTextureSubresources(out, numSubs, initialSubresources);
}

void WriteCreateTexture2D(ByteStream& out, const D3D11_TEXTURE2D_DESC& desc, ResourceId texId,
                          const std::vector<TextureSubresourcePayload>* initialSubresources) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateTexture2D));
    SerTex2DDesc(out, desc);
    const uint32_t mips = desc.MipLevels ? desc.MipLevels : CalcMipLevels(desc.Width, desc.Height, 1);
    const uint32_t numSubs = mips * std::max<uint32_t>(desc.ArraySize, 1u);
    SerCreateTextureInitialDataArray(out, numSubs, initialSubresources);
    out.Write<ResourceId>(texId);
    SerCreateTextureSubresources(out, numSubs, initialSubresources);
}

void WriteCreateTexture2D1(ByteStream& out, const D3D11_TEXTURE2D_DESC1& desc, ResourceId texId,
                           const std::vector<TextureSubresourcePayload>* initialSubresources) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateTexture2D1));
    SerTex2DDesc1(out, desc);
    const uint32_t mips = desc.MipLevels ? desc.MipLevels : CalcMipLevels(desc.Width, desc.Height, 1);
    const uint32_t numSubs = mips * std::max<uint32_t>(desc.ArraySize, 1u);
    SerCreateTextureInitialDataArray(out, numSubs, initialSubresources);
    out.Write<ResourceId>(texId);
    SerCreateTextureSubresources(out, numSubs, initialSubresources);
}

void WriteCreateTexture3D(ByteStream& out, const D3D11_TEXTURE3D_DESC& desc, ResourceId texId,
                          const std::vector<TextureSubresourcePayload>* initialSubresources) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateTexture3D));
    SerTex3DDesc(out, desc);
    const uint32_t numSubs =
        desc.MipLevels ? desc.MipLevels : CalcMipLevels(desc.Width, desc.Height, desc.Depth);
    SerCreateTextureInitialDataArray(out, numSubs, initialSubresources);
    out.Write<ResourceId>(texId);
    SerCreateTextureSubresources(out, numSubs, initialSubresources);
}

void WriteCreateTexture3D1(ByteStream& out, const D3D11_TEXTURE3D_DESC1& desc, ResourceId texId,
                           const std::vector<TextureSubresourcePayload>* initialSubresources) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateTexture3D1));
    SerTex3DDesc1(out, desc);
    const uint32_t numSubs =
        desc.MipLevels ? desc.MipLevels : CalcMipLevels(desc.Width, desc.Height, desc.Depth);
    SerCreateTextureInitialDataArray(out, numSubs, initialSubresources);
    out.Write<ResourceId>(texId);
    SerCreateTextureSubresources(out, numSubs, initialSubresources);
}

void WriteCreateSRV(ByteStream& out, ResourceId resourceId,
                    const D3D11_SHADER_RESOURCE_VIEW_DESC* desc, ResourceId viewId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateShaderResourceView));
    out.Write<ResourceId>(resourceId);
    out.WriteBool(desc != nullptr);
    if (desc) {
        SerSRVDesc(out, *desc);
    }
    out.Write<ResourceId>(viewId);
}

void WriteCreateSRV1(ByteStream& out, ResourceId resourceId,
                     const D3D11_SHADER_RESOURCE_VIEW_DESC1* desc, ResourceId viewId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateShaderResourceView1));
    out.Write<ResourceId>(resourceId);
    out.WriteBool(desc != nullptr);
    if (desc) {
        SerSRVDesc1(out, *desc);
    }
    out.Write<ResourceId>(viewId);
}

void WriteCreateRTV(ByteStream& out, ResourceId resourceId,
                    const D3D11_RENDER_TARGET_VIEW_DESC* desc, ResourceId viewId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateRenderTargetView));
    out.Write<ResourceId>(resourceId);
    out.WriteBool(desc != nullptr);
    if (desc) {
        SerRTVDesc(out, *desc);
    }
    out.Write<ResourceId>(viewId);
}

void WriteCreateRTV1(ByteStream& out, ResourceId resourceId,
                     const D3D11_RENDER_TARGET_VIEW_DESC1* desc, ResourceId viewId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateRenderTargetView1));
    out.Write<ResourceId>(resourceId);
    out.WriteBool(desc != nullptr);
    if (desc) {
        SerRTVDesc1(out, *desc);
    }
    out.Write<ResourceId>(viewId);
}

void WriteCreateDSV(ByteStream& out, ResourceId resourceId,
                    const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ResourceId viewId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateDepthStencilView));
    out.Write<ResourceId>(resourceId);
    out.WriteBool(desc != nullptr);
    if (desc) {
        SerDSVDesc(out, *desc);
    }
    out.Write<ResourceId>(viewId);
}

void WriteCreateUAV(ByteStream& out, ResourceId resourceId,
                    const D3D11_UNORDERED_ACCESS_VIEW_DESC* desc, ResourceId viewId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateUnorderedAccessView));
    out.Write<ResourceId>(resourceId);
    out.WriteBool(desc != nullptr);
    if (desc) {
        SerUAVDesc(out, *desc);
    }
    out.Write<ResourceId>(viewId);
}

void WriteCreateUAV1(ByteStream& out, ResourceId resourceId,
                     const D3D11_UNORDERED_ACCESS_VIEW_DESC1* desc, ResourceId viewId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateUnorderedAccessView1));
    out.Write<ResourceId>(resourceId);
    out.WriteBool(desc != nullptr);
    if (desc) {
        SerUAVDesc1(out, *desc);
    }
    out.Write<ResourceId>(viewId);
}

void WriteCreateInputLayout(ByteStream& out,
                            const D3D11_INPUT_ELEMENT_DESC* elements, uint32_t numElements,
                            const void* shaderBytecode, size_t bytecodeLength,
                            ResourceId layoutId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateInputLayout));
    const uint32_t count = elements ? numElements : 0u;
    out.Write<uint64_t>(count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto& e = elements[i];
        out.WriteCStr(e.SemanticName);
        out.Write<uint32_t>(e.SemanticIndex);
        out.Write<uint32_t>(e.Format);
        out.Write<uint32_t>(e.InputSlot);
        out.Write<uint32_t>(e.AlignedByteOffset);
        out.Write<uint32_t>(e.InputSlotClass);
        out.Write<uint32_t>(e.InstanceDataStepRate);
    }
    out.Write<uint32_t>(count);
    out.WriteByteBuffer(shaderBytecode, static_cast<uint64_t>(bytecodeLength));
    out.Write<uint64_t>(static_cast<uint64_t>(bytecodeLength));
    out.Write<ResourceId>(layoutId);
}

void WriteCreateShader(ByteStream& out, ShaderStageKind stage,
                       const void* shaderBytecode, size_t bytecodeLength,
                       ResourceId shaderId, ResourceId classLinkageId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(ChunkForCreateShader(stage)));
    out.WriteByteBuffer(shaderBytecode, static_cast<uint64_t>(bytecodeLength));
    out.Write<uint64_t>(static_cast<uint64_t>(bytecodeLength));
    out.Write<ResourceId>(classLinkageId);
    out.Write<ResourceId>(shaderId);
}

void WriteCreateGeometryShaderWithStreamOutput(
    ByteStream& out, const void* shaderBytecode, size_t bytecodeLength,
    const D3D11_SO_DECLARATION_ENTRY* soDecl, uint32_t numEntries,
    const uint32_t* bufferStrides, uint32_t numStrides, uint32_t rasterizedStream,
    ResourceId shaderId, ResourceId classLinkageId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateGeometryShaderWithStreamOutput));
    out.WriteByteBuffer(shaderBytecode, static_cast<uint64_t>(bytecodeLength));
    out.Write<uint64_t>(static_cast<uint64_t>(bytecodeLength));

    const uint32_t entriesCount = soDecl ? numEntries : 0u;
    out.Write<uint64_t>(entriesCount);
    for (uint32_t i = 0; i < entriesCount; ++i) {
        const auto& e = soDecl[i];
        out.Write<uint32_t>(e.Stream);
        out.WriteCStr(e.SemanticName);
        out.Write<uint32_t>(e.SemanticIndex);
        out.Write<uint8_t>(e.StartComponent);
        out.Write<uint8_t>(e.ComponentCount);
        out.Write<uint8_t>(e.OutputSlot);
    }
    out.Write<uint32_t>(entriesCount);
    out.WriteScalarArray<uint32_t>(bufferStrides, bufferStrides ? numStrides : 0u);
    out.Write<uint32_t>(bufferStrides ? numStrides : 0u);
    out.Write<uint32_t>(rasterizedStream);
    out.Write<ResourceId>(classLinkageId);
    out.Write<ResourceId>(shaderId);
}

void WriteCreateBlendState(ByteStream& out, const D3D11_BLEND_DESC& desc, ResourceId stateId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateBlendState));
    SerBlendDesc(out, desc);
    out.Write<ResourceId>(stateId);
}

void WriteCreateBlendState1(ByteStream& out, const D3D11_BLEND_DESC1& desc, ResourceId stateId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateBlendState1));
    SerBlendDesc1(out, desc);
    out.Write<ResourceId>(stateId);
}

void WriteCreateDepthStencilState(ByteStream& out, const D3D11_DEPTH_STENCIL_DESC& desc, ResourceId stateId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateDepthStencilState));
    SerDepthStencilDesc(out, desc);
    out.Write<ResourceId>(stateId);
}

void WriteCreateRasterizerState(ByteStream& out, const D3D11_RASTERIZER_DESC& desc, ResourceId stateId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateRasterizerState));
    SerRasterizerDesc(out, desc);
    out.Write<ResourceId>(stateId);
}

void WriteCreateRasterizerState1(ByteStream& out, const D3D11_RASTERIZER_DESC1& desc, ResourceId stateId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateRasterizerState1));
    SerRasterizerDesc1(out, desc);
    out.Write<ResourceId>(stateId);
}

void WriteCreateRasterizerState2(ByteStream& out, const D3D11_RASTERIZER_DESC2& desc, ResourceId stateId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateRasterizerState2));
    SerRasterizerDesc2(out, desc);
    out.Write<ResourceId>(stateId);
}

void WriteCreateSamplerState(ByteStream& out, const D3D11_SAMPLER_DESC& desc, ResourceId stateId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateSamplerState));
    SerSamplerDesc(out, desc);
    out.Write<ResourceId>(stateId);
}

void WriteCreateQuery(ByteStream& out, const D3D11_QUERY_DESC& desc, ResourceId queryId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateQuery));
    out.Write<uint32_t>(desc.Query);
    out.Write<uint32_t>(desc.MiscFlags);
    out.Write<ResourceId>(queryId);
}

void WriteCreateQuery1(ByteStream& out, const D3D11_QUERY_DESC1& desc, ResourceId queryId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreateQuery1));
    out.Write<uint32_t>(desc.Query);
    out.Write<uint32_t>(desc.MiscFlags);
    out.Write<uint32_t>(desc.ContextType);
    out.Write<ResourceId>(queryId);
}

void WriteCreatePredicate(ByteStream& out, const D3D11_QUERY_DESC& desc, ResourceId predicateId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CreatePredicate));
    out.Write<uint32_t>(desc.Query);
    out.Write<uint32_t>(desc.MiscFlags);
    out.Write<ResourceId>(predicateId);
}

// ============================================================================
// Initial Contents Chunks (matching d3d11_initstate.cpp)
// ============================================================================

void WriteInitialStateUAV(ByteStream& out, ResourceId uavId, uint32_t hiddenCounter) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(SystemChunk::InitialContents));
    out.Write<uint32_t>(static_cast<uint32_t>(D3D11ResourceType::UnorderedAccessView));
    out.Write<ResourceId>(uavId);
    out.Write<uint32_t>(hiddenCounter);
}

void WriteInitialStateTexture1D(ByteStream& out, ResourceId texId,
                                const std::vector<TextureSubresourcePayload>& subresources) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(SystemChunk::InitialContents));
    out.Write<uint32_t>(static_cast<uint32_t>(D3D11ResourceType::Texture1D));
    out.Write<ResourceId>(texId);
    out.Write<uint32_t>(static_cast<uint32_t>(subresources.size()));
    for (const auto& sub : subresources) {
        out.WriteByteBuffer(sub.data, sub.byteLength);
        out.Write<uint32_t>(sub.byteLength);
    }
}

void WriteInitialStateTexture2D(ByteStream& out, ResourceId texId,
                                const std::vector<TextureSubresourcePayload>& subresources) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(SystemChunk::InitialContents));
    out.Write<uint32_t>(static_cast<uint32_t>(D3D11ResourceType::Texture2D));
    out.Write<ResourceId>(texId);
    out.Write<uint32_t>(static_cast<uint32_t>(subresources.size()));
    out.WriteBool(false); // OmittedContents = false
    for (const auto& sub : subresources) {
        out.Write<uint32_t>(sub.rowPitch);
        out.WriteByteBuffer(sub.data, sub.byteLength);
    }
}

void WriteInitialStateTexture3D(ByteStream& out, ResourceId texId,
                                const std::vector<TextureSubresourcePayload>& subresources) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(SystemChunk::InitialContents));
    out.Write<uint32_t>(static_cast<uint32_t>(D3D11ResourceType::Texture3D));
    out.Write<ResourceId>(texId);
    out.Write<uint32_t>(static_cast<uint32_t>(subresources.size()));
    for (const auto& sub : subresources) {
        out.Write<uint32_t>(sub.rowPitch);
        out.Write<uint32_t>(sub.depthPitch);
        out.WriteByteBuffer(sub.data, sub.byteLength);
        out.Write<uint32_t>(sub.byteLength);
    }
}

// ============================================================================
// Context State & Command Chunks
// ============================================================================

void WriteIASetInputLayout(ByteStream& out, ResourceId ctxId, ResourceId layoutId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::IASetInputLayout));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(layoutId);
}

void WriteIASetPrimitiveTopology(ByteStream& out, ResourceId ctxId, D3D11_PRIMITIVE_TOPOLOGY topo) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::IASetPrimitiveTopology));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(static_cast<uint32_t>(topo));
}

void WriteIASetVertexBuffers(ByteStream& out, ResourceId ctxId, uint32_t startSlot,
                             uint32_t numBuffers, const ResourceId* buffers,
                             const uint32_t* strides, const uint32_t* offsets) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::IASetVertexBuffers));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(startSlot);
    out.Write<uint32_t>(numBuffers);
    out.WriteScalarArray<ResourceId>(buffers, numBuffers);
    out.WriteScalarArray<uint32_t>(strides, numBuffers);
    out.WriteScalarArray<uint32_t>(offsets, numBuffers);
}

void WriteIASetIndexBuffer(ByteStream& out, ResourceId ctxId, ResourceId indexBuffer,
                           DXGI_FORMAT format, uint32_t offset) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::IASetIndexBuffer));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(indexBuffer);
    out.Write<uint32_t>(static_cast<uint32_t>(format));
    out.Write<uint32_t>(offset);
}

void WriteSetShader(ByteStream& out, ResourceId ctxId, ShaderStageKind stage, ResourceId shaderId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(ChunkForSetShader(stage)));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(shaderId);
    out.Write<uint64_t>(0); // ppClassInstances (empty)
    out.Write<uint32_t>(0); // NumClassInstances
}

void WriteSetConstantBuffers(ByteStream& out, ResourceId ctxId, ShaderStageKind stage,
                             uint32_t startSlot, uint32_t numBuffers, const ResourceId* buffers) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(ChunkForSetCBs(stage)));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(startSlot);
    out.Write<uint32_t>(numBuffers);
    out.WriteScalarArray<ResourceId>(buffers, numBuffers);
}

void WriteSetConstantBuffers1(ByteStream& out, ResourceId ctxId, ShaderStageKind stage,
                              uint32_t startSlot, uint32_t numBuffers, const ResourceId* buffers,
                              const uint32_t* firstConstants, const uint32_t* numConstants) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(ChunkForSetCBs1(stage)));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(startSlot);
    out.Write<uint32_t>(numBuffers);
    out.WriteScalarArray<ResourceId>(buffers, numBuffers);
    out.WriteScalarArray<uint32_t>(firstConstants, firstConstants ? numBuffers : 0u);
    out.WriteScalarArray<uint32_t>(numConstants, numConstants ? numBuffers : 0u);
}

void WriteSetShaderResources(ByteStream& out, ResourceId ctxId, ShaderStageKind stage,
                             uint32_t startSlot, uint32_t numViews, const ResourceId* views) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(ChunkForSetSRVs(stage)));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(startSlot);
    out.Write<uint32_t>(numViews);
    out.WriteScalarArray<ResourceId>(views, numViews);
}

void WriteSetSamplers(ByteStream& out, ResourceId ctxId, ShaderStageKind stage,
                      uint32_t startSlot, uint32_t numSamplers, const ResourceId* samplers) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(ChunkForSetSamplers(stage)));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(startSlot);
    out.Write<uint32_t>(numSamplers);
    out.WriteScalarArray<ResourceId>(samplers, numSamplers);
}

void WriteCSSetUnorderedAccessViews(ByteStream& out, ResourceId ctxId, uint32_t startSlot,
                                    uint32_t numUAVs, const ResourceId* uavs,
                                    const uint32_t* initialCounts) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CSSetUnorderedAccessViews));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(startSlot);
    out.Write<uint32_t>(numUAVs);
    out.WriteScalarArray<ResourceId>(uavs, numUAVs);
    out.WriteScalarArray<uint32_t>(initialCounts, initialCounts ? numUAVs : 0u);
}

void WriteSOSetTargets(ByteStream& out, ResourceId ctxId, uint32_t numBuffers,
                       const ResourceId* buffers, const uint32_t* offsets) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::SOSetTargets));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(numBuffers);
    out.WriteScalarArray<ResourceId>(buffers, numBuffers);
    out.WriteScalarArray<uint32_t>(offsets, offsets ? numBuffers : 0u);
}

void WriteRSSetState(ByteStream& out, ResourceId ctxId, ResourceId rsStateId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::RSSetState));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(rsStateId);
}

void WriteRSSetViewports(ByteStream& out, ResourceId ctxId, uint32_t numViewports,
                         const D3D11_VIEWPORT* viewports) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::RSSetViewports));
    out.Write<ResourceId>(ctxId);
    const uint32_t count = viewports ? numViewports : 0u;
    out.Write<uint32_t>(count);
    out.Write<uint64_t>(count);
    for (uint32_t i = 0; i < count; ++i) {
        SerViewport(out, viewports[i]);
    }
}

void WriteRSSetScissorRects(ByteStream& out, ResourceId ctxId, uint32_t numRects,
                            const RECT* rects) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::RSSetScissorRects));
    out.Write<ResourceId>(ctxId);
    const uint32_t count = rects ? numRects : 0u;
    out.Write<uint32_t>(count);
    out.Write<uint64_t>(count);
    for (uint32_t i = 0; i < count; ++i) {
        SerRect(out, rects[i]);
    }
}

void WriteOMSetRenderTargets(ByteStream& out, ResourceId ctxId, uint32_t numViews,
                             const ResourceId* rtvs, ResourceId dsvId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::OMSetRenderTargets));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(numViews);
    out.WriteScalarArray<ResourceId>(rtvs, numViews);
    out.Write<ResourceId>(dsvId);
}

void WriteOMSetRenderTargetsAndUAVs(ByteStream& out, ResourceId ctxId,
                                    uint32_t numRTVs, const ResourceId* rtvs, ResourceId dsvId,
                                    uint32_t uavStartSlot, uint32_t numUAVs,
                                    const ResourceId* uavs, const uint32_t* initialCounts) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::OMSetRenderTargetsAndUnorderedAccessViews));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(numRTVs);
    const uint32_t rtvArrayCount =
        (numRTVs == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) ? 0u : numRTVs;
    out.WriteScalarArray<ResourceId>(rtvs, rtvArrayCount);
    out.Write<ResourceId>(dsvId);
    out.Write<uint32_t>(uavStartSlot);
    out.Write<uint32_t>(numUAVs);
    const uint32_t uavArrayCount =
        (numUAVs == D3D11_KEEP_UNORDERED_ACCESS_VIEWS) ? 0u : numUAVs;
    out.WriteScalarArray<ResourceId>(uavs, uavArrayCount);
    out.WriteScalarArray<uint32_t>(initialCounts, initialCounts ? uavArrayCount : 0u);
}

void WriteOMSetBlendState(ByteStream& out, ResourceId ctxId, ResourceId blendStateId,
                          const float blendFactor[4], uint32_t sampleMask) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::OMSetBlendState));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(blendStateId);
    static constexpr float kDefaultFactor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    out.WriteScalarArray<float>(blendFactor ? blendFactor : kDefaultFactor, 4);
    out.Write<uint32_t>(sampleMask);
}

void WriteOMSetDepthStencilState(ByteStream& out, ResourceId ctxId, ResourceId dsStateId,
                                 uint32_t stencilRef) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::OMSetDepthStencilState));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(dsStateId);
    out.Write<uint32_t>(stencilRef);
}

void WriteDraw(ByteStream& out, ResourceId ctxId, uint32_t vertexCount, uint32_t startVertex) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::Draw));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(vertexCount);
    out.Write<uint32_t>(startVertex);
    SerEmptyDebugMessages(out);
}

void WriteDrawIndexed(ByteStream& out, ResourceId ctxId, uint32_t indexCount,
                      uint32_t startIndex, int32_t baseVertex) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::DrawIndexed));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(indexCount);
    out.Write<uint32_t>(startIndex);
    out.Write<int32_t>(baseVertex);
    SerEmptyDebugMessages(out);
}

void WriteDrawInstanced(ByteStream& out, ResourceId ctxId, uint32_t vertexCountPerInstance,
                        uint32_t instanceCount, uint32_t startVertex, uint32_t startInstance) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::DrawInstanced));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(vertexCountPerInstance);
    out.Write<uint32_t>(instanceCount);
    out.Write<uint32_t>(startVertex);
    out.Write<uint32_t>(startInstance);
    SerEmptyDebugMessages(out);
}

void WriteDrawIndexedInstanced(ByteStream& out, ResourceId ctxId, uint32_t indexCountPerInstance,
                               uint32_t instanceCount, uint32_t startIndex,
                               int32_t baseVertex, uint32_t startInstance) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::DrawIndexedInstanced));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(indexCountPerInstance);
    out.Write<uint32_t>(instanceCount);
    out.Write<uint32_t>(startIndex);
    out.Write<int32_t>(baseVertex);
    out.Write<uint32_t>(startInstance);
    SerEmptyDebugMessages(out);
}

void WriteDrawAuto(ByteStream& out, ResourceId ctxId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::DrawAuto));
    out.Write<ResourceId>(ctxId);
    SerEmptyDebugMessages(out);
}

void WriteDrawInstancedIndirect(ByteStream& out, ResourceId ctxId, ResourceId argsBuffer,
                                uint32_t alignedByteOffset) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::DrawInstancedIndirect));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(argsBuffer);
    out.Write<uint32_t>(alignedByteOffset);
    SerEmptyDebugMessages(out);
}

void WriteDrawIndexedInstancedIndirect(ByteStream& out, ResourceId ctxId, ResourceId argsBuffer,
                                       uint32_t alignedByteOffset) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::DrawIndexedInstancedIndirect));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(argsBuffer);
    out.Write<uint32_t>(alignedByteOffset);
    SerEmptyDebugMessages(out);
}

void WriteDispatch(ByteStream& out, ResourceId ctxId, uint32_t x, uint32_t y, uint32_t z) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::Dispatch));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(x);
    out.Write<uint32_t>(y);
    out.Write<uint32_t>(z);
    SerEmptyDebugMessages(out);
}

void WriteDispatchIndirect(ByteStream& out, ResourceId ctxId, ResourceId argsBuffer,
                           uint32_t alignedByteOffset) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::DispatchIndirect));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(argsBuffer);
    out.Write<uint32_t>(alignedByteOffset);
    SerEmptyDebugMessages(out);
}

void WriteClearRenderTargetView(ByteStream& out, ResourceId ctxId, ResourceId rtvId,
                                const float colorRGBA[4]) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::ClearRenderTargetView));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(rtvId);
    out.WriteScalarArray<float>(colorRGBA, 4);
    SerEmptyDebugMessages(out);
}

void WriteClearDepthStencilView(ByteStream& out, ResourceId ctxId, ResourceId dsvId,
                                uint32_t clearFlags, float depth, uint8_t stencil) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::ClearDepthStencilView));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(dsvId);
    out.Write<uint32_t>(clearFlags);
    out.Write<float>(depth);
    out.Write<uint8_t>(stencil);
    SerEmptyDebugMessages(out);
}

void WriteClearUnorderedAccessViewUint(ByteStream& out, ResourceId ctxId, ResourceId uavId,
                                       const uint32_t values[4]) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::ClearUnorderedAccessViewUint));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(uavId);
    out.WriteScalarArray<uint32_t>(values, 4);
    SerEmptyDebugMessages(out);
}

void WriteClearUnorderedAccessViewFloat(ByteStream& out, ResourceId ctxId, ResourceId uavId,
                                        const float values[4]) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::ClearUnorderedAccessViewFloat));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(uavId);
    out.WriteScalarArray<float>(values, 4);
    SerEmptyDebugMessages(out);
}

void WriteClearView(ByteStream& out, ResourceId ctxId, ResourceId viewId,
                    const float colorRGBA[4], const RECT* rects, uint32_t numRects) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::ClearView));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(viewId);
    out.WriteScalarArray<float>(colorRGBA, 4);
    const uint32_t count = rects ? numRects : 0u;
    out.Write<uint64_t>(count);
    for (uint32_t i = 0; i < count; ++i) {
        SerRect(out, rects[i]);
    }
    out.Write<uint32_t>(count);
    SerEmptyDebugMessages(out);
}

void WriteClearState(ByteStream& out, ResourceId ctxId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::ClearState));
    out.Write<ResourceId>(ctxId);
}

void WriteCopyResource(ByteStream& out, ResourceId ctxId, ResourceId dstId, ResourceId srcId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CopyResource));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(dstId);
    out.Write<ResourceId>(srcId);
    SerEmptyDebugMessages(out);
}

void WriteCopySubresourceRegion(ByteStream& out, ResourceId ctxId, ResourceId dstId,
                                uint32_t dstSubresource, uint32_t dstX, uint32_t dstY, uint32_t dstZ,
                                ResourceId srcId, uint32_t srcSubresource, const D3D11_BOX* srcBox) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CopySubresourceRegion));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(dstId);
    out.Write<uint32_t>(dstSubresource);
    out.Write<uint32_t>(dstX);
    out.Write<uint32_t>(dstY);
    out.Write<uint32_t>(dstZ);
    out.Write<ResourceId>(srcId);
    out.Write<uint32_t>(srcSubresource);
    out.WriteBool(srcBox != nullptr);
    if (srcBox) {
        SerBox(out, *srcBox);
    }
    SerEmptyDebugMessages(out);
}

void WriteCopySubresourceRegion1(ByteStream& out, ResourceId ctxId, ResourceId dstId,
                                 uint32_t dstSubresource, uint32_t dstX, uint32_t dstY, uint32_t dstZ,
                                 ResourceId srcId, uint32_t srcSubresource, const D3D11_BOX* srcBox,
                                 uint32_t copyFlags) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CopySubresourceRegion1));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(dstId);
    out.Write<uint32_t>(dstSubresource);
    out.Write<uint32_t>(dstX);
    out.Write<uint32_t>(dstY);
    out.Write<uint32_t>(dstZ);
    out.Write<ResourceId>(srcId);
    out.Write<uint32_t>(srcSubresource);
    out.WriteBool(srcBox != nullptr);
    if (srcBox) {
        SerBox(out, *srcBox);
    }
    out.Write<uint32_t>(copyFlags);
}

void WriteCopyStructureCount(ByteStream& out, ResourceId ctxId, ResourceId dstBuffer,
                             uint32_t dstAlignedByteOffset, ResourceId srcUav) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::CopyStructureCount));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(dstBuffer);
    out.Write<uint32_t>(dstAlignedByteOffset);
    out.Write<ResourceId>(srcUav);
}

void WriteResolveSubresource(ByteStream& out, ResourceId ctxId, ResourceId dstId,
                             uint32_t dstSubresource, ResourceId srcId, uint32_t srcSubresource,
                             DXGI_FORMAT format) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::ResolveSubresource));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(dstId);
    out.Write<uint32_t>(dstSubresource);
    out.Write<ResourceId>(srcId);
    out.Write<uint32_t>(srcSubresource);
    out.Write<uint32_t>(static_cast<uint32_t>(format));
    SerEmptyDebugMessages(out);
}

void WriteGenerateMips(ByteStream& out, ResourceId ctxId, ResourceId srvId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::GenerateMips));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(srvId);
    SerEmptyDebugMessages(out);
}

void WriteUpdateSubresource(ByteStream& out, ResourceId ctxId, ResourceId dstId,
                            uint32_t dstSubresource, const D3D11_BOX* dstBox,
                            const void* srcData, uint32_t srcDataLen,
                            uint32_t srcRowPitch, uint32_t srcDepthPitch) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::UpdateSubresource));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(dstId);
    out.Write<uint32_t>(dstSubresource);
    out.WriteBool(dstBox != nullptr);
    if (dstBox) {
        SerBox(out, *dstBox);
    }
    out.Write<uint32_t>(srcRowPitch);
    out.Write<uint32_t>(srcDepthPitch);
    out.Write<uint32_t>(0xFFFFFFFFu); // ~0U sentinel for UpdateSubresource (vs UpdateSubresource1)
    out.WriteBool(true);              // IsUpdate = true
    out.WriteByteBuffer(srcData, srcDataLen);
    out.Write<uint32_t>(srcDataLen);
}

void WriteUpdateSubresource1(ByteStream& out, ResourceId ctxId, ResourceId dstId,
                             uint32_t dstSubresource, const D3D11_BOX* dstBox,
                             const void* srcData, uint32_t srcDataLen,
                             uint32_t srcRowPitch, uint32_t srcDepthPitch, uint32_t copyFlags) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::UpdateSubresource1));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(dstId);
    out.Write<uint32_t>(dstSubresource);
    out.WriteBool(dstBox != nullptr);
    if (dstBox) {
        SerBox(out, *dstBox);
    }
    out.Write<uint32_t>(srcRowPitch);
    out.Write<uint32_t>(srcDepthPitch);
    out.Write<uint32_t>(copyFlags);
    out.WriteBool(true); // IsUpdate = true
    out.WriteByteBuffer(srcData, srcDataLen);
    out.Write<uint32_t>(srcDataLen);
}

void WriteMap(ByteStream& out, ResourceId ctxId, ResourceId resourceId, uint32_t subresource,
              D3D11_MAP mapType, uint32_t mapFlags) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::Map));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(resourceId);
    out.Write<uint32_t>(subresource);
    out.Write<uint32_t>(static_cast<uint32_t>(mapType));
    out.Write<uint32_t>(mapFlags);
}

void WriteUnmap(ByteStream& out, ResourceId ctxId, ResourceId resourceId, uint32_t subresource,
                D3D11_MAP mapType, uint32_t mapFlags, uint32_t diffStart, uint32_t diffEnd,
                const void* writtenDiffData) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::Unmap));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(resourceId);
    out.Write<uint32_t>(subresource);
    out.Write<uint32_t>(static_cast<uint32_t>(mapType));
    out.Write<uint32_t>(mapFlags);
    out.Write<uint32_t>(diffStart);
    out.Write<uint32_t>(diffEnd);
    const uint64_t diffLen = (diffEnd > diffStart) ? static_cast<uint64_t>(diffEnd - diffStart) : 0ULL;
    out.WriteByteBuffer(writtenDiffData, diffLen);
}

void WriteDiscardResource(ByteStream& out, ResourceId ctxId, ResourceId resourceId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::DiscardResource));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(resourceId);
    SerEmptyDebugMessages(out);
}

void WriteDiscardView(ByteStream& out, ResourceId ctxId, ResourceId viewId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::DiscardView));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(viewId);
    SerEmptyDebugMessages(out);
}

void WriteDiscardView1(ByteStream& out, ResourceId ctxId, ResourceId viewId,
                       const RECT* rects, uint32_t numRects) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::DiscardView1));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(viewId);
    const uint32_t count = rects ? numRects : 0u;
    out.Write<uint64_t>(count);
    for (uint32_t i = 0; i < count; ++i) {
        SerRect(out, rects[i]);
    }
    out.Write<uint32_t>(count);
    SerEmptyDebugMessages(out);
}

void WriteBegin(ByteStream& out, ResourceId ctxId, ResourceId asyncId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::Begin));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(asyncId);
}

void WriteEnd(ByteStream& out, ResourceId ctxId, ResourceId asyncId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::End));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(asyncId);
}

void WriteSetPredication(ByteStream& out, ResourceId ctxId, ResourceId predicateId, bool predicateValue) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::SetPredication));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(predicateId);
    out.WriteBool(predicateValue);
}

void WriteSetResourceMinLOD(ByteStream& out, ResourceId ctxId, ResourceId resourceId, float minLod) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::SetResourceMinLOD));
    out.Write<ResourceId>(ctxId);
    out.Write<ResourceId>(resourceId);
    out.Write<float>(minLod);
}

void WriteFlush(ByteStream& out, ResourceId ctxId) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::Flush));
    out.Write<ResourceId>(ctxId);
}

void WriteSwapchainPresent(ByteStream& out, ResourceId ctxId, uint32_t syncInterval, uint32_t flags) {
    ScopedRdcChunk chunk(out, static_cast<uint32_t>(D3D11Chunk::SwapchainPresent));
    out.Write<ResourceId>(ctxId);
    out.Write<uint32_t>(syncInterval);
    out.Write<uint32_t>(flags);
}

} // namespace d3d11_rdc
} // namespace dcf

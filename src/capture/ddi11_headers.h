#pragma once

#include <windows.h>
#include <winternl.h>
#include <d3d9types.h>
#include <d3d11_3.h>
#include <dxgi1_6.h>

// Enable WDDM 2.6 D3D11 DDI and DXGI 1.6.1 DDI definitions in WDK 10.0.26100 headers
#ifndef D3D10DDI_MINOR_HEADER_VERSION
#define D3D10DDI_MINOR_HEADER_VERSION 2
#endif
#ifndef D3D11DDI_MINOR_HEADER_VERSION
#define D3D11DDI_MINOR_HEADER_VERSION 15
#endif
#ifndef D3D_UMD_INTERFACE_VERSION
#define D3D_UMD_INTERFACE_VERSION D3D_UMD_INTERFACE_VERSION_WDDM2_6
#endif

#pragma warning(push, 3)
#pragma warning(disable : 4201 4324 4100 4127 4200 4505)
#include <d3dkmthk.h>
#include <d3dumddi.h>
#include <dxgiddi.h>
#include <d3d10umddi.h>
#pragma warning(pop)

#include <cstdint>
#include <cstring>

namespace dcf {
namespace ddi_conv {

inline D3D11_USAGE ToD3D11Usage(UINT ddiUsage) {
    switch (ddiUsage) {
        case D3D10_DDI_USAGE_DEFAULT:   return D3D11_USAGE_DEFAULT;
        case D3D10_DDI_USAGE_IMMUTABLE: return D3D11_USAGE_IMMUTABLE;
        case D3D10_DDI_USAGE_DYNAMIC:   return D3D11_USAGE_DYNAMIC;
        case D3D10_DDI_USAGE_STAGING:   return D3D11_USAGE_STAGING;
        default:                        return D3D11_USAGE_DEFAULT;
    }
}

// CRITICAL: DDI D3D10_DDI_BIND_PRESENT (0x80) collides numerically with API D3D11_BIND_UNORDERED_ACCESS (0x80),
// while DDI D3D11_DDI_BIND_UNORDERED_ACCESS is 0x100! Always translate bit-by-bit.
inline UINT ToD3D11BindFlags(UINT ddiBind) {
    UINT out = ddiBind & 0x7Fu; // VB(0x1), IB(0x2), CB(0x4), SRV(0x8), SO(0x10), RTV(0x20), DSV(0x40)
    if (ddiBind & D3D11_DDI_BIND_UNORDERED_ACCESS) {
        out |= D3D11_BIND_UNORDERED_ACCESS;
    }
    return out;
}

// CRITICAL: DDI CPU_ACCESS_WRITE=0x1 / READ=0x2 vs API WRITE=0x10000 / READ=0x20000!
inline UINT ToD3D11CpuAccessFlags(UINT ddiMapFlags) {
    UINT out = 0;
    if (ddiMapFlags & D3D10_DDI_CPU_ACCESS_WRITE) out |= D3D11_CPU_ACCESS_WRITE;
    if (ddiMapFlags & D3D10_DDI_CPU_ACCESS_READ)  out |= D3D11_CPU_ACCESS_READ;
    return out;
}

// Strip cross-process/display/protected misc flags so standalone replay succeeds cleanly.
inline UINT ToD3D11MiscFlags(UINT ddiMisc, D3D10DDIRESOURCE_TYPE dim) {
    UINT out = 0;
    if (ddiMisc & D3D10_DDI_RESOURCE_AUTO_GEN_MIP_MAP)            out |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (dim == D3D10DDIRESOURCE_TEXTURECUBE)                      out |= D3D11_RESOURCE_MISC_TEXTURECUBE;
    if (ddiMisc & D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS)      out |= D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    if (ddiMisc & D3D11_DDI_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS) out |= D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (ddiMisc & D3D11_DDI_RESOURCE_MISC_BUFFER_STRUCTURED)      out |= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    if (ddiMisc & D3D11_DDI_RESOURCE_MISC_RESOURCE_CLAMP)         out |= D3D11_RESOURCE_MISC_RESOURCE_CLAMP;
    return out;
}

inline D3D11_MAP ToD3D11Map(D3D10_DDI_MAP m) {
    switch (m) {
        case D3D10_DDI_MAP_READ:              return D3D11_MAP_READ;
        case D3D10_DDI_MAP_WRITE:             return D3D11_MAP_WRITE;
        case D3D10_DDI_MAP_READWRITE:         return D3D11_MAP_READ_WRITE;
        case D3D10_DDI_MAP_WRITE_DISCARD:     return D3D11_MAP_WRITE_DISCARD;
        case D3D10_DDI_MAP_WRITE_NOOVERWRITE: return D3D11_MAP_WRITE_NO_OVERWRITE;
        default:                              return D3D11_MAP_WRITE_DISCARD;
    }
}

inline D3D11_BOX ToD3D11Box(const D3D10_DDI_BOX& b) {
    D3D11_BOX out = {};
    out.left   = static_cast<UINT>(b.left);
    out.top    = static_cast<UINT>(b.top);
    out.front  = static_cast<UINT>(b.front);
    out.right  = static_cast<UINT>(b.right);
    out.bottom = static_cast<UINT>(b.bottom);
    out.back   = static_cast<UINT>(b.back);
    return out;
}

inline D3D11_VIEWPORT ToD3D11Viewport(const D3D10_DDI_VIEWPORT& vp) {
    D3D11_VIEWPORT out = {};
    out.TopLeftX = vp.TopLeftX;
    out.TopLeftY = vp.TopLeftY;
    out.Width    = vp.Width;
    out.Height   = vp.Height;
    out.MinDepth = vp.MinDepth;
    out.MaxDepth = vp.MaxDepth;
    return out;
}

inline D3D11_BLEND ToD3D11Blend(D3D10_DDI_BLEND b) {
    if (b == D3D10_DDI_BLEND_ALPHA_FACTOR)    return D3D11_BLEND_BLEND_FACTOR;
    if (b == D3D10_DDI_BLEND_INVALPHA_FACTOR) return D3D11_BLEND_INV_BLEND_FACTOR;
    return static_cast<D3D11_BLEND>(b);
}

inline D3D11_BLEND_DESC1 ToD3D11BlendDesc1(const D3D11_1_DDI_BLEND_DESC& src) {
    D3D11_BLEND_DESC1 out = {};
    out.AlphaToCoverageEnable  = src.AlphaToCoverageEnable;
    out.IndependentBlendEnable = src.IndependentBlendEnable;
    for (UINT i = 0; i < 8; ++i) {
        const auto& s = src.RenderTarget[i];
        auto& d = out.RenderTarget[i];
        d.BlendEnable           = s.BlendEnable;
        d.LogicOpEnable         = s.LogicOpEnable;
        d.SrcBlend              = ToD3D11Blend(s.SrcBlend);
        d.DestBlend             = ToD3D11Blend(s.DestBlend);
        d.BlendOp               = static_cast<D3D11_BLEND_OP>(s.BlendOp);
        d.SrcBlendAlpha         = ToD3D11Blend(s.SrcBlendAlpha);
        d.DestBlendAlpha        = ToD3D11Blend(s.DestBlendAlpha);
        d.BlendOpAlpha          = static_cast<D3D11_BLEND_OP>(s.BlendOpAlpha);
        d.LogicOp               = static_cast<D3D11_LOGIC_OP>(s.LogicOp);
        d.RenderTargetWriteMask = s.RenderTargetWriteMask;
    }
    return out;
}

inline D3D11_BLEND_DESC ToD3D11BlendDesc(const D3D11_1_DDI_BLEND_DESC& src) {
    D3D11_BLEND_DESC out = {};
    out.AlphaToCoverageEnable  = src.AlphaToCoverageEnable;
    out.IndependentBlendEnable = src.IndependentBlendEnable;
    for (UINT i = 0; i < 8; ++i) {
        const auto& s = src.RenderTarget[i];
        auto& d = out.RenderTarget[i];
        d.BlendEnable           = s.BlendEnable;
        d.SrcBlend              = ToD3D11Blend(s.SrcBlend);
        d.DestBlend             = ToD3D11Blend(s.DestBlend);
        d.BlendOp               = static_cast<D3D11_BLEND_OP>(s.BlendOp);
        d.SrcBlendAlpha         = ToD3D11Blend(s.SrcBlendAlpha);
        d.DestBlendAlpha        = ToD3D11Blend(s.DestBlendAlpha);
        d.BlendOpAlpha          = static_cast<D3D11_BLEND_OP>(s.BlendOpAlpha);
        d.RenderTargetWriteMask = s.RenderTargetWriteMask;
    }
    return out;
}

inline bool BlendDescNeedsV1(const D3D11_1_DDI_BLEND_DESC& src) {
    for (UINT i = 0; i < 8; ++i) {
        if (src.RenderTarget[i].LogicOpEnable) return true;
    }
    return false;
}

inline D3D11_DEPTH_STENCIL_DESC ToD3D11DepthStencilDesc(const D3D10_DDI_DEPTH_STENCIL_DESC& src) {
    D3D11_DEPTH_STENCIL_DESC out = {};
    out.DepthEnable      = src.DepthEnable;
    out.DepthWriteMask   = static_cast<D3D11_DEPTH_WRITE_MASK>(src.DepthWriteMask);
    out.DepthFunc        = static_cast<D3D11_COMPARISON_FUNC>(src.DepthFunc);
    out.StencilEnable    = src.StencilEnable;
    out.StencilReadMask  = src.StencilReadMask;
    out.StencilWriteMask = src.StencilWriteMask;

    out.FrontFace.StencilFailOp      = static_cast<D3D11_STENCIL_OP>(src.FrontFace.StencilFailOp);
    out.FrontFace.StencilDepthFailOp = static_cast<D3D11_STENCIL_OP>(src.FrontFace.StencilDepthFailOp);
    out.FrontFace.StencilPassOp      = static_cast<D3D11_STENCIL_OP>(src.FrontFace.StencilPassOp);
    out.FrontFace.StencilFunc        = static_cast<D3D11_COMPARISON_FUNC>(src.FrontFace.StencilFunc);

    out.BackFace.StencilFailOp       = static_cast<D3D11_STENCIL_OP>(src.BackFace.StencilFailOp);
    out.BackFace.StencilDepthFailOp  = static_cast<D3D11_STENCIL_OP>(src.BackFace.StencilDepthFailOp);
    out.BackFace.StencilPassOp       = static_cast<D3D11_STENCIL_OP>(src.BackFace.StencilPassOp);
    out.BackFace.StencilFunc         = static_cast<D3D11_COMPARISON_FUNC>(src.BackFace.StencilFunc);
    return out;
}

inline D3D11_RASTERIZER_DESC2 ToD3D11RasterizerDesc2(const D3DWDDM2_0DDI_RASTERIZER_DESC& src) {
    D3D11_RASTERIZER_DESC2 out = {};
    out.FillMode              = static_cast<D3D11_FILL_MODE>(src.FillMode);
    out.CullMode              = static_cast<D3D11_CULL_MODE>(src.CullMode);
    out.FrontCounterClockwise = src.FrontCounterClockwise;
    out.DepthBias             = src.DepthBias;
    out.DepthBiasClamp        = src.DepthBiasClamp;
    out.SlopeScaledDepthBias  = src.SlopeScaledDepthBias;
    out.DepthClipEnable       = src.DepthClipEnable;
    out.ScissorEnable         = src.ScissorEnable;
    out.MultisampleEnable     = src.MultisampleEnable;
    out.AntialiasedLineEnable = src.AntialiasedLineEnable;
    out.ForcedSampleCount     = src.ForcedSampleCount;
    out.ConservativeRaster    = static_cast<D3D11_CONSERVATIVE_RASTERIZATION_MODE>(src.ConservativeRasterizationMode);
    return out;
}

inline D3D11_RASTERIZER_DESC ToD3D11RasterizerDesc(const D3DWDDM2_0DDI_RASTERIZER_DESC& src) {
    D3D11_RASTERIZER_DESC out = {};
    out.FillMode              = static_cast<D3D11_FILL_MODE>(src.FillMode);
    out.CullMode              = static_cast<D3D11_CULL_MODE>(src.CullMode);
    out.FrontCounterClockwise = src.FrontCounterClockwise;
    out.DepthBias             = src.DepthBias;
    out.DepthBiasClamp        = src.DepthBiasClamp;
    out.SlopeScaledDepthBias  = src.SlopeScaledDepthBias;
    out.DepthClipEnable       = src.DepthClipEnable;
    out.ScissorEnable         = src.ScissorEnable;
    out.MultisampleEnable     = src.MultisampleEnable;
    out.AntialiasedLineEnable = src.AntialiasedLineEnable;
    return out;
}

inline D3D11_SAMPLER_DESC ToD3D11SamplerDesc(const D3D10_DDI_SAMPLER_DESC& src) {
    D3D11_SAMPLER_DESC out = {};
    out.Filter         = static_cast<D3D11_FILTER>(src.Filter);
    out.AddressU       = static_cast<D3D11_TEXTURE_ADDRESS_MODE>(src.AddressU);
    out.AddressV       = static_cast<D3D11_TEXTURE_ADDRESS_MODE>(src.AddressV);
    out.AddressW       = static_cast<D3D11_TEXTURE_ADDRESS_MODE>(src.AddressW);
    out.MipLODBias     = src.MipLODBias;
    out.MaxAnisotropy  = src.MaxAnisotropy;
    out.ComparisonFunc = static_cast<D3D11_COMPARISON_FUNC>(src.ComparisonFunc);
    std::memcpy(out.BorderColor, src.BorderColor, sizeof(out.BorderColor));
    out.MinLOD         = src.MinLOD;
    out.MaxLOD         = src.MaxLOD;
    return out;
}

// CRITICAL: D3D10DDI_QUERY enum values diverge from D3D11_QUERY after index 7!
inline bool ToD3D11Query(D3D10DDI_QUERY q, D3D11_QUERY& outQuery, bool& outIsPredicate) {
    outIsPredicate = false;
    switch (q) {
        case D3D10DDI_QUERY_EVENT:                             outQuery = D3D11_QUERY_EVENT; return true;
        case D3D10DDI_QUERY_OCCLUSION:                         outQuery = D3D11_QUERY_OCCLUSION; return true;
        case D3D10DDI_QUERY_TIMESTAMP:                         outQuery = D3D11_QUERY_TIMESTAMP; return true;
        case D3D10DDI_QUERY_TIMESTAMPDISJOINT:                 outQuery = D3D11_QUERY_TIMESTAMP_DISJOINT; return true;
        case D3D10DDI_QUERY_PIPELINESTATS:
        case D3D11DDI_QUERY_PIPELINESTATS:                     outQuery = D3D11_QUERY_PIPELINE_STATISTICS; return true;
        case D3D10DDI_QUERY_OCCLUSIONPREDICATE:                outQuery = D3D11_QUERY_OCCLUSION_PREDICATE; outIsPredicate = true; return true;
        case D3D10DDI_QUERY_STREAMOUTPUTSTATS:                 outQuery = D3D11_QUERY_SO_STATISTICS; return true;
        case D3D10DDI_QUERY_STREAMOVERFLOWPREDICATE:           outQuery = D3D11_QUERY_SO_OVERFLOW_PREDICATE; outIsPredicate = true; return true;
        case D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM0:         outQuery = D3D11_QUERY_SO_STATISTICS_STREAM0; return true;
        case D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM1:         outQuery = D3D11_QUERY_SO_STATISTICS_STREAM1; return true;
        case D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM2:         outQuery = D3D11_QUERY_SO_STATISTICS_STREAM2; return true;
        case D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM3:         outQuery = D3D11_QUERY_SO_STATISTICS_STREAM3; return true;
        case D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM0:   outQuery = D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0; outIsPredicate = true; return true;
        case D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM1:   outQuery = D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM1; outIsPredicate = true; return true;
        case D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM2:   outQuery = D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM2; outIsPredicate = true; return true;
        case D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM3:   outQuery = D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM3; outIsPredicate = true; return true;
        default:
            return false; // NVAPI private queries (>= 0x40000000) or hardware counters (>= 0x1000)
    }
}

inline uint32_t FlipIntervalToSyncInterval(DXGI_DDI_FLIP_INTERVAL_TYPE fi) {
    switch (fi) {
        case DXGI_DDI_FLIP_INTERVAL_IMMEDIATE: return 0;
        case DXGI_DDI_FLIP_INTERVAL_ONE:       return 1;
        case DXGI_DDI_FLIP_INTERVAL_TWO:       return 2;
        case DXGI_DDI_FLIP_INTERVAL_THREE:     return 3;
        case DXGI_DDI_FLIP_INTERVAL_FOUR:      return 4;
        default:                               return 1;
    }
}

inline DXGI_FORMAT ToTypelessFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
            return DXGI_FORMAT_R32G32B32A32_TYPELESS;
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R32G32B32_SINT:
            return DXGI_FORMAT_R32G32B32_TYPELESS;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT:
            return DXGI_FORMAT_R16G16B16A16_TYPELESS;
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32G32_SINT:
            return DXGI_FORMAT_R32G32_TYPELESS;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UINT:
            return DXGI_FORMAT_R10G10B10A2_TYPELESS;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8X8_TYPELESS;
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R16G16_SINT:
            return DXGI_FORMAT_R16G16_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R32_SINT:
            return DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
            return DXGI_FORMAT_R24G8_TYPELESS;
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8G8_SNORM:
        case DXGI_FORMAT_R8G8_SINT:
            return DXGI_FORMAT_R8G8_TYPELESS;
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_SINT:
            return DXGI_FORMAT_R16_TYPELESS;
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_SINT:
            return DXGI_FORMAT_R8_TYPELESS;
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
            return DXGI_FORMAT_BC1_TYPELESS;
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
            return DXGI_FORMAT_BC2_TYPELESS;
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
            return DXGI_FORMAT_BC3_TYPELESS;
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
            return DXGI_FORMAT_BC4_TYPELESS;
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
            return DXGI_FORMAT_BC5_TYPELESS;
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
            return DXGI_FORMAT_BC6H_TYPELESS;
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            return DXGI_FORMAT_BC7_TYPELESS;
        default:
            return fmt;
    }
}

} // namespace ddi_conv
} // namespace dcf

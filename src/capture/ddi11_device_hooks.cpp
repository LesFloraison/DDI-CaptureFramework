#include "capture/ddi11_device_hooks.h"

#include "capture/ddi11_frame_builder.h"
#include "capture/ddi11_initstate.h"
#include "capture/dxbc_recover.h"
#include "capture/ipc_client.h"
#include "common/logging.h"
#include "rdc/d3d11_chunk_writer.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace rd {
namespace {

struct ScopedCtxLock {
    CRITICAL_SECTION* cs;
    explicit ScopedCtxLock(CRITICAL_SECTION* c) : cs(c) { EnterCriticalSection(cs); }
    ~ScopedCtxLock() { LeaveCriticalSection(cs); }
};

bool IsCalledFromDxgiDll();
void OnBeforeRealPresent(DeviceContext& dev, void* hSurfaceDrv,
                         DXGI_DDI_FLIP_INTERVAL_TYPE flipInterval, UINT presentFlags);
void OnAfterRealPresent(DeviceContext& dev);

void InheritOpenedResourceDesc(ResourceRecord& opened, const ResourceRecord& peer) {
    if (!opened.createdViaOpen || opened.tex2DDesc.Width != 0 || peer.tex2DDesc.Width == 0) {
        return;
    }
    opened.dimension   = peer.dimension;
    opened.format      = peer.format;
    opened.usage       = D3D11_USAGE_DEFAULT;
    opened.mipLevels   = peer.mipLevels;
    opened.arraySize   = peer.arraySize;
    opened.sampleDesc  = peer.sampleDesc;
    opened.mipInfos    = peer.mipInfos;
    opened.bufDesc     = peer.bufDesc;
    opened.tex1DDesc   = peer.tex1DDesc;
    opened.tex2DDesc   = peer.tex2DDesc;
    opened.tex3DDesc   = peer.tex3DDesc;
    opened.tex1DDesc.Usage = D3D11_USAGE_DEFAULT;
    opened.tex1DDesc.CPUAccessFlags = 0;
    opened.tex1DDesc.MiscFlags = 0;
    opened.tex2DDesc.Usage = D3D11_USAGE_DEFAULT;
    opened.tex2DDesc.CPUAccessFlags = 0;
    opened.tex2DDesc.MiscFlags = 0;
    opened.tex3DDesc.Usage = D3D11_USAGE_DEFAULT;
    opened.tex3DDesc.CPUAccessFlags = 0;
    opened.tex3DDesc.MiscFlags = 0;
}

inline D3D11PipelineStateSnapshot::ShaderState& GetStageState(D3D11PipelineStateSnapshot& st,
                                                              ShaderStageKind stage) {
    switch (stage) {
        case ShaderStageKind::Vertex:   return st.vs;
        case ShaderStageKind::Hull:     return st.hs;
        case ShaderStageKind::Domain:   return st.ds;
        case ShaderStageKind::Geometry: return st.gs;
        case ShaderStageKind::Pixel:    return st.ps;
        case ShaderStageKind::Compute:  return st.cs;
    }
    return st.vs;
}

bool SafeMemcpy(void* dst, const void* src, size_t len) {
    if (len == 0) return true;
    __try {
        std::memcpy(dst, src, len);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void BuildDxbcSigEntries(const D3D11_1DDIARG_SIGNATURE_ENTRY2* entries, UINT count,
                         std::vector<DxbcSigEntry>& out) {
    out.clear();
    if (!entries || count == 0) return;
    out.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        DxbcSigEntry e = {};
        e.systemValue   = static_cast<uint32_t>(entries[i].SystemValue);
        e.registerNum   = entries[i].Register;
        e.mask          = entries[i].Mask & 0xFu;
        e.rwMask        = entries[i].Mask & 0xFu;
        e.componentType = static_cast<uint32_t>(entries[i].RegisterComponentType);
        e.stream        = entries[i].Stream;
        e.minPrecision  = static_cast<uint32_t>(entries[i].MinPrecision);
        out.push_back(std::move(e));
    }
}

void DecodeMaskToStartAndCount(uint8_t mask, uint8_t& outStart, uint8_t& outCount) {
    mask &= 0xFu;
    if (mask == 0) {
        outStart = 0;
        outCount = 0;
        return;
    }
    uint8_t first = 0;
    while (first < 4 && ((mask >> first) & 1u) == 0) {
        ++first;
    }
    uint8_t count = 0;
    while (first + count < 4 && ((mask >> (first + count)) & 1u) != 0) {
        ++count;
    }
    outStart = first;
    outCount = count;
}

// Packs UpdateSubresource source data for a box or full subresource into tight rows.
bool PackUpdateSubresourceData(const ResourceRecord& res, UINT subresource,
                               const D3D10_DDI_BOX* pDstBox,
                               const void* pSysMemUP, UINT rowPitch, UINT depthPitch,
                               std::vector<uint8_t>& outBuf,
                               uint32_t& outTightRowPitch, uint32_t& outTightDepthPitch) {
    if (!pSysMemUP) return false;

    const bool isBuffer =
        (res.dimension == D3D10DDIRESOURCE_BUFFER || res.dimension == D3D11DDIRESOURCE_BUFFEREX);

    if (isBuffer) {
        uint32_t byteLen = res.bufDesc.ByteWidth;
        if (pDstBox && pDstBox->right > pDstBox->left) {
            byteLen = static_cast<uint32_t>(pDstBox->right - pDstBox->left);
        }
        outBuf.resize(byteLen);
        outTightRowPitch   = byteLen;
        outTightDepthPitch = byteLen;
        return SafeMemcpy(outBuf.data(), pSysMemUP, byteLen);
    }

    const uint32_t mips = std::max<uint32_t>(res.mipLevels, 1u);
    const uint32_t mip  = subresource % mips;

    uint32_t w = 1, h = 1, d = 1;
    if (pDstBox) {
        w = (pDstBox->right > pDstBox->left)   ? static_cast<uint32_t>(pDstBox->right - pDstBox->left) : 1u;
        h = (pDstBox->bottom > pDstBox->top)   ? static_cast<uint32_t>(pDstBox->bottom - pDstBox->top) : 1u;
        d = (pDstBox->back > pDstBox->front)   ? static_cast<uint32_t>(pDstBox->back - pDstBox->front) : 1u;
    } else if (!res.mipInfos.empty()) {
        const size_t idx = std::min<size_t>(mip, res.mipInfos.size() - 1);
        w = std::max<uint32_t>(res.mipInfos[idx].TexelWidth, 1u);
        h = std::max<uint32_t>(res.mipInfos[idx].TexelHeight, 1u);
        d = std::max<uint32_t>(res.mipInfos[idx].TexelDepth, 1u);
    }

    const uint32_t tightRow = GetDxgiRowPitch(w, res.format, 0);
    uint32_t numRows = h;
    if (IsDxgiBlockFormat(res.format)) {
        numRows = std::max<uint32_t>((h + 3u) / 4u, 1u);
    } else if (IsDxgiYuvPlanarFormat(res.format)) {
        numRows = GetDxgiYuvNumRows(res.format, h);
    }
    const uint32_t tightSlice = tightRow * numRows;
    const uint32_t totalBytes = tightSlice * d;

    outBuf.resize(totalBytes);
    outTightRowPitch   = tightRow;
    outTightDepthPitch = tightSlice;

    const uint32_t srcRow   = (rowPitch >= tightRow) ? rowPitch : tightRow;
    const uint32_t srcSlice = (depthPitch >= srcRow * numRows) ? depthPitch : (srcRow * numRows);

    const auto* srcBase = static_cast<const uint8_t*>(pSysMemUP);
    uint8_t* dstBase    = outBuf.data();

    for (uint32_t z = 0; z < d; ++z) {
        const uint8_t* sSlice = srcBase + static_cast<size_t>(z) * srcSlice;
        uint8_t* dSlice       = dstBase + static_cast<size_t>(z) * tightSlice;
        if (srcRow == tightRow) {
            if (!SafeMemcpy(dSlice, sSlice, tightSlice)) return false;
        } else {
            for (uint32_t y = 0; y < numRows; ++y) {
                if (!SafeMemcpy(dSlice + static_cast<size_t>(y) * tightRow,
                                sSlice + static_cast<size_t>(y) * srcRow,
                                tightRow)) {
                    return false;
                }
            }
        }
    }
    return true;
}

// ============================================================================
// Resource / View / Shader / State Creation & Destruction Hooks
// ============================================================================

VOID APIENTRY Hook_CreateResource(D3D10DDI_HDEVICE hDev,
                                  const D3D11DDIARG_CREATERESOURCE* pCreate,
                                  D3D10DDI_HRESOURCE hRes,
                                  D3D10DDI_HRTRESOURCE hRTRes) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    dev->origFuncs.pfnCreateResource(hDev, pCreate, hRes, hRTRes);
    if (tls_inInternalDdiCall || !pCreate || !hRes.pDrvPrivate) return;

    auto rec = std::make_shared<ResourceRecord>();
    rec->id         = dev->AllocId();
    rec->drvPrivate = hRes.pDrvPrivate;
    rec->dimension  = pCreate->ResourceDimension;
    rec->ddiUsage   = pCreate->Usage;
    rec->ddiBind    = pCreate->BindFlags;
    rec->ddiMap     = pCreate->MapFlags;
    rec->ddiMisc    = pCreate->MiscFlags;
    rec->usage      = ddi_conv::ToD3D11Usage(pCreate->Usage);
    rec->format     = pCreate->Format;
    rec->sampleDesc = pCreate->SampleDesc;
    if (rec->sampleDesc.Count == 0) rec->sampleDesc.Count = 1;
    rec->mipLevels  = std::max<UINT>(pCreate->MipLevels, 1u);
    rec->arraySize  = std::max<UINT>(pCreate->ArraySize, 1u);
    rec->byteStride = pCreate->ByteStride;

    if (pCreate->pMipInfoList && rec->mipLevels > 0) {
        rec->mipInfos.assign(pCreate->pMipInfoList, pCreate->pMipInfoList + rec->mipLevels);
    }

    rec->isSwapBufferCandidate =
        (pCreate->pPrimaryDesc != nullptr) ||
        ((pCreate->BindFlags & D3D10_DDI_BIND_PRESENT) != 0) ||
        ((pCreate->MiscFlags & D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE) != 0);

    const UINT apiBind = ddi_conv::ToD3D11BindFlags(pCreate->BindFlags);
    const UINT apiCpu  = ddi_conv::ToD3D11CpuAccessFlags(pCreate->MapFlags);
    const UINT apiMisc = ddi_conv::ToD3D11MiscFlags(pCreate->MiscFlags, pCreate->ResourceDimension);

    const UINT w = !rec->mipInfos.empty() ? std::max<UINT>(rec->mipInfos[0].TexelWidth, 1u) : 1u;
    const UINT h = !rec->mipInfos.empty() ? std::max<UINT>(rec->mipInfos[0].TexelHeight, 1u) : 1u;
    const UINT d = !rec->mipInfos.empty() ? std::max<UINT>(rec->mipInfos[0].TexelDepth, 1u) : 1u;

    switch (pCreate->ResourceDimension) {
        case D3D10DDIRESOURCE_BUFFER:
        case D3D11DDIRESOURCE_BUFFEREX:
            rec->bufDesc.ByteWidth           = w;
            rec->bufDesc.Usage               = rec->usage;
            rec->bufDesc.BindFlags           = apiBind;
            rec->bufDesc.CPUAccessFlags      = apiCpu;
            rec->bufDesc.MiscFlags           = apiMisc;
            rec->bufDesc.StructureByteStride =
                (apiMisc & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) ? pCreate->ByteStride : 0u;
            break;

        case D3D10DDIRESOURCE_TEXTURE1D:
            rec->tex1DDesc.Width          = w;
            rec->tex1DDesc.MipLevels      = rec->mipLevels;
            rec->tex1DDesc.ArraySize      = rec->arraySize;
            rec->tex1DDesc.Format         = rec->format;
            rec->tex1DDesc.Usage          = rec->usage;
            rec->tex1DDesc.BindFlags      = apiBind;
            rec->tex1DDesc.CPUAccessFlags = apiCpu;
            rec->tex1DDesc.MiscFlags      = apiMisc;
            break;

        case D3D10DDIRESOURCE_TEXTURE2D:
        case D3D10DDIRESOURCE_TEXTURECUBE:
            rec->tex2DDesc.Width          = w;
            rec->tex2DDesc.Height         = h;
            rec->tex2DDesc.MipLevels      = rec->mipLevels;
            rec->tex2DDesc.ArraySize      = rec->arraySize;
            rec->tex2DDesc.Format         = rec->format;
            rec->tex2DDesc.SampleDesc     = rec->sampleDesc;
            rec->tex2DDesc.Usage          = rec->usage;
            rec->tex2DDesc.BindFlags      = apiBind;
            rec->tex2DDesc.CPUAccessFlags = apiCpu;
            rec->tex2DDesc.MiscFlags      = apiMisc;
            break;

        case D3D10DDIRESOURCE_TEXTURE3D:
            rec->tex3DDesc.Width          = w;
            rec->tex3DDesc.Height         = h;
            rec->tex3DDesc.Depth          = d;
            rec->tex3DDesc.MipLevels      = rec->mipLevels;
            rec->tex3DDesc.Format         = rec->format;
            rec->tex3DDesc.Usage          = rec->usage;
            rec->tex3DDesc.BindFlags      = apiBind;
            rec->tex3DDesc.CPUAccessFlags = apiCpu;
            rec->tex3DDesc.MiscFlags      = apiMisc;
            break;

        default:
            break;
    }

    if (pCreate->pInitialDataUP != nullptr) {
        rec->hasContents = true;
        if (rec->dimension == D3D10DDIRESOURCE_BUFFER || rec->dimension == D3D11DDIRESOURCE_BUFFEREX) {
            if (pCreate->pInitialDataUP[0].pSysMem && rec->bufDesc.ByteWidth > 0) {
                std::vector<uint8_t> initBytes(rec->bufDesc.ByteWidth);
                if (SafeMemcpy(initBytes.data(), pCreate->pInitialDataUP[0].pSysMem, rec->bufDesc.ByteWidth)) {
                    if (rec->usage == D3D11_USAGE_IMMUTABLE) {
                        rec->immutableBufferBytes = initBytes;
                    }
                    rec->cpuShadow = std::move(initBytes);
                }
            }
        } else if (rec->usage == D3D11_USAGE_IMMUTABLE) {
            const uint32_t numSubs = rec->mipLevels * rec->arraySize;
            rec->immutableTexSubresources.resize(numSubs);
            for (uint32_t sub = 0; sub < numSubs; ++sub) {
                const auto& up = pCreate->pInitialDataUP[sub];
                CopySubresourceUpTightly(*rec, sub, up.pSysMem, up.SysMemPitch, up.SysMemSlicePitch,
                                         rec->immutableTexSubresources[sub]);
            }
        }
    }

    // Track if created mid-capture-frame
    if (dev->captureState == rd_drv::CAP_RECORDING) {
        rec->createdAtCaptureEpoch = dev->captureEpoch;
        // If a non-immutable texture was created with pInitialDataUP mid-frame, save its initial subresources
        if (pCreate->pInitialDataUP != nullptr && rec->usage != D3D11_USAGE_IMMUTABLE &&
            rec->dimension != D3D10DDIRESOURCE_BUFFER && rec->dimension != D3D11DDIRESOURCE_BUFFEREX) {
            const uint32_t numSubs = rec->mipLevels * rec->arraySize;
            rec->immutableTexSubresources.resize(numSubs);
            for (uint32_t sub = 0; sub < numSubs; ++sub) {
                const auto& up = pCreate->pInitialDataUP[sub];
                CopySubresourceUpTightly(*rec, sub, up.pSysMem, up.SysMemPitch, up.SysMemSlicePitch,
                                         rec->immutableTexSubresources[sub]);
            }
        }
    }

    if (rec->isSwapBufferCandidate) {
        ScopedCtxLock lock(&dev->ctxLock);
        dev->lastSwapCandidate = rec;
    }

    AcquireSRWLockExclusive(&dev->objLock);
    dev->resources[hRes.pDrvPrivate] = rec;
    dev->resourcesById[rec->id]      = rec;
    ReleaseSRWLockExclusive(&dev->objLock);
}

VOID APIENTRY Hook_OpenResource(D3D10DDI_HDEVICE hDev,
                                const D3D10DDIARG_OPENRESOURCE* pOpen,
                                D3D10DDI_HRESOURCE hRes,
                                D3D10DDI_HRTRESOURCE hRTRes) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    dev->origFuncs.pfnOpenResource(hDev, pOpen, hRes, hRTRes);
    if (tls_inInternalDdiCall || !hRes.pDrvPrivate) return;

    // Register a placeholder record so views/copies referencing a shared opened resource work cleanly
    auto rec = std::make_shared<ResourceRecord>();
    rec->id               = dev->AllocId();
    rec->drvPrivate       = hRes.pDrvPrivate;
    rec->dimension        = D3D10DDIRESOURCE_TEXTURE2D;
    rec->mipLevels        = 1;
    rec->arraySize        = 1;
    rec->sampleDesc.Count = 1;
    rec->createdViaOpen   = true;
    rec->hasContents      = true;

    AcquireSRWLockExclusive(&dev->objLock);
    dev->resources[hRes.pDrvPrivate] = rec;
    dev->resourcesById[rec->id]      = rec;
    ReleaseSRWLockExclusive(&dev->objLock);
}

VOID APIENTRY Hook_DestroyResource(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall && hRes.pDrvPrivate) {
        AcquireSRWLockExclusive(&dev->objLock);
        auto it = dev->resources.find(hRes.pDrvPrivate);
        if (it != dev->resources.end()) {
            if (it->second) {
                it->second->drvPrivate = nullptr;
                dev->resourcesById.erase(it->second->id);
            }
            dev->resources.erase(it);
        }
        ReleaseSRWLockExclusive(&dev->objLock);
    }

    dev->origFuncs.pfnDestroyResource(hDev, hRes);
}

VOID APIENTRY Hook_CreateSRV(D3D10DDI_HDEVICE hDev,
                             const D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW* pCreate,
                             D3D10DDI_HSHADERRESOURCEVIEW hView,
                             D3D10DDI_HRTSHADERRESOURCEVIEW hRTView) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    dev->origFuncs.pfnCreateShaderResourceView(hDev, pCreate, hView, hRTView);
    if (tls_inInternalDdiCall || !pCreate || !hView.pDrvPrivate) return;

    auto parent = dev->FindResource(pCreate->hDrvResource.pDrvPrivate);
    auto rec = std::make_shared<ViewRecord>();
    rec->id         = dev->AllocId();
    rec->drvPrivate = hView.pDrvPrivate;
    rec->kind       = ViewKind::SRV;
    rec->resource   = parent;
    rec->resourceId = parent ? parent->id : kNullResourceId;

    const bool isMs    = parent && parent->sampleDesc.Count > 1;
    const bool isArray = parent && parent->arraySize > 1;

    D3D11_SHADER_RESOURCE_VIEW_DESC& d = rec->srvDesc;
    d.Format = pCreate->Format;

    switch (pCreate->ResourceDimension) {
        case D3D10DDIRESOURCE_BUFFER:
            d.ViewDimension        = D3D11_SRV_DIMENSION_BUFFER;
            d.Buffer.FirstElement  = pCreate->Buffer.FirstElement;
            d.Buffer.NumElements   = pCreate->Buffer.NumElements;
            break;

        case D3D11DDIRESOURCE_BUFFEREX:
            d.ViewDimension         = D3D11_SRV_DIMENSION_BUFFEREX;
            d.BufferEx.FirstElement = pCreate->BufferEx.FirstElement;
            d.BufferEx.NumElements  = pCreate->BufferEx.NumElements;
            d.BufferEx.Flags        = pCreate->BufferEx.Flags;
            break;

        case D3D10DDIRESOURCE_TEXTURE1D:
            if (isArray || pCreate->Tex1D.ArraySize > 1 || pCreate->Tex1D.FirstArraySlice > 0) {
                d.ViewDimension                  = D3D11_SRV_DIMENSION_TEXTURE1DARRAY;
                d.Texture1DArray.MostDetailedMip = pCreate->Tex1D.MostDetailedMip;
                d.Texture1DArray.MipLevels       = pCreate->Tex1D.MipLevels;
                d.Texture1DArray.FirstArraySlice = pCreate->Tex1D.FirstArraySlice;
                d.Texture1DArray.ArraySize       = pCreate->Tex1D.ArraySize;
            } else {
                d.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE1D;
                d.Texture1D.MostDetailedMip = pCreate->Tex1D.MostDetailedMip;
                d.Texture1D.MipLevels       = pCreate->Tex1D.MipLevels;
            }
            break;

        case D3D10DDIRESOURCE_TEXTURE2D:
            if (isMs) {
                if (isArray || pCreate->Tex2D.ArraySize > 1 || pCreate->Tex2D.FirstArraySlice > 0) {
                    d.ViewDimension                    = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
                    d.Texture2DMSArray.FirstArraySlice = pCreate->Tex2D.FirstArraySlice;
                    d.Texture2DMSArray.ArraySize       = pCreate->Tex2D.ArraySize;
                } else {
                    d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
                }
            } else if (isArray || pCreate->Tex2D.ArraySize > 1 || pCreate->Tex2D.FirstArraySlice > 0) {
                if (pCreate->Tex2D.PlaneSlice != 0) {
                    rec->usesV1Desc = true;
                    rec->srvDesc1.Format                         = pCreate->Format;
                    rec->srvDesc1.ViewDimension                  = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
                    rec->srvDesc1.Texture2DArray.MostDetailedMip = pCreate->Tex2D.MostDetailedMip;
                    rec->srvDesc1.Texture2DArray.MipLevels       = pCreate->Tex2D.MipLevels;
                    rec->srvDesc1.Texture2DArray.FirstArraySlice = pCreate->Tex2D.FirstArraySlice;
                    rec->srvDesc1.Texture2DArray.ArraySize       = pCreate->Tex2D.ArraySize;
                    rec->srvDesc1.Texture2DArray.PlaneSlice      = pCreate->Tex2D.PlaneSlice;
                } else {
                    d.ViewDimension                  = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
                    d.Texture2DArray.MostDetailedMip = pCreate->Tex2D.MostDetailedMip;
                    d.Texture2DArray.MipLevels       = pCreate->Tex2D.MipLevels;
                    d.Texture2DArray.FirstArraySlice = pCreate->Tex2D.FirstArraySlice;
                    d.Texture2DArray.ArraySize       = pCreate->Tex2D.ArraySize;
                }
            } else {
                if (pCreate->Tex2D.PlaneSlice != 0) {
                    rec->usesV1Desc = true;
                    rec->srvDesc1.Format                    = pCreate->Format;
                    rec->srvDesc1.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
                    rec->srvDesc1.Texture2D.MostDetailedMip = pCreate->Tex2D.MostDetailedMip;
                    rec->srvDesc1.Texture2D.MipLevels       = pCreate->Tex2D.MipLevels;
                    rec->srvDesc1.Texture2D.PlaneSlice      = pCreate->Tex2D.PlaneSlice;
                } else {
                    d.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
                    d.Texture2D.MostDetailedMip = pCreate->Tex2D.MostDetailedMip;
                    d.Texture2D.MipLevels       = pCreate->Tex2D.MipLevels;
                }
            }
            break;

        case D3D10DDIRESOURCE_TEXTURE3D:
            d.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE3D;
            d.Texture3D.MostDetailedMip = pCreate->Tex3D.MostDetailedMip;
            d.Texture3D.MipLevels       = pCreate->Tex3D.MipLevels;
            break;

        case D3D10DDIRESOURCE_TEXTURECUBE:
            if ((parent && parent->arraySize > 6) ||
                pCreate->TexCube.NumCubes > 1 || pCreate->TexCube.First2DArrayFace > 0) {
                d.ViewDimension                      = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
                d.TextureCubeArray.MostDetailedMip   = pCreate->TexCube.MostDetailedMip;
                d.TextureCubeArray.MipLevels         = pCreate->TexCube.MipLevels;
                d.TextureCubeArray.First2DArrayFace  = pCreate->TexCube.First2DArrayFace;
                d.TextureCubeArray.NumCubes          = pCreate->TexCube.NumCubes;
            } else {
                d.ViewDimension               = D3D11_SRV_DIMENSION_TEXTURECUBE;
                d.TextureCube.MostDetailedMip = pCreate->TexCube.MostDetailedMip;
                d.TextureCube.MipLevels       = pCreate->TexCube.MipLevels;
            }
            break;

        default:
            break;
    }

    AcquireSRWLockExclusive(&dev->objLock);
    dev->views[hView.pDrvPrivate] = rec;
    dev->viewsById[rec->id]       = rec;
    ReleaseSRWLockExclusive(&dev->objLock);
}

VOID APIENTRY Hook_DestroySRV(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADERRESOURCEVIEW hView) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall && hView.pDrvPrivate) {
        AcquireSRWLockExclusive(&dev->objLock);
        auto it = dev->views.find(hView.pDrvPrivate);
        if (it != dev->views.end()) {
            if (it->second) {
                it->second->drvPrivate = nullptr;
                dev->viewsById.erase(it->second->id);
            }
            dev->views.erase(it);
        }
        ReleaseSRWLockExclusive(&dev->objLock);
    }

    dev->origFuncs.pfnDestroyShaderResourceView(hDev, hView);
}

VOID APIENTRY Hook_CreateRTV(D3D10DDI_HDEVICE hDev,
                             const D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW* pCreate,
                             D3D10DDI_HRENDERTARGETVIEW hView,
                             D3D10DDI_HRTRENDERTARGETVIEW hRTView) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    dev->origFuncs.pfnCreateRenderTargetView(hDev, pCreate, hView, hRTView);
    if (tls_inInternalDdiCall || !pCreate || !hView.pDrvPrivate) return;

    auto parent = dev->FindResource(pCreate->hDrvResource.pDrvPrivate);
    auto rec = std::make_shared<ViewRecord>();
    rec->id         = dev->AllocId();
    rec->drvPrivate = hView.pDrvPrivate;
    rec->kind       = ViewKind::RTV;
    rec->resource   = parent;
    rec->resourceId = parent ? parent->id : kNullResourceId;

    const bool isMs    = parent && parent->sampleDesc.Count > 1;
    const bool isArray = parent && parent->arraySize > 1;

    D3D11_RENDER_TARGET_VIEW_DESC& d = rec->rtvDesc;
    d.Format = pCreate->Format;

    switch (pCreate->ResourceDimension) {
        case D3D10DDIRESOURCE_BUFFER:
        case D3D11DDIRESOURCE_BUFFEREX:
            d.ViewDimension       = D3D11_RTV_DIMENSION_BUFFER;
            d.Buffer.FirstElement = pCreate->Buffer.FirstElement;
            d.Buffer.NumElements  = pCreate->Buffer.NumElements;
            break;

        case D3D10DDIRESOURCE_TEXTURE1D:
            if (isArray || pCreate->Tex1D.ArraySize > 1 || pCreate->Tex1D.FirstArraySlice > 0) {
                d.ViewDimension                  = D3D11_RTV_DIMENSION_TEXTURE1DARRAY;
                d.Texture1DArray.MipSlice        = pCreate->Tex1D.MipSlice;
                d.Texture1DArray.FirstArraySlice = pCreate->Tex1D.FirstArraySlice;
                d.Texture1DArray.ArraySize       = pCreate->Tex1D.ArraySize;
            } else {
                d.ViewDimension      = D3D11_RTV_DIMENSION_TEXTURE1D;
                d.Texture1D.MipSlice = pCreate->Tex1D.MipSlice;
            }
            break;

        case D3D10DDIRESOURCE_TEXTURE2D:
            if (isMs) {
                if (isArray || pCreate->Tex2D.ArraySize > 1 || pCreate->Tex2D.FirstArraySlice > 0) {
                    d.ViewDimension                    = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
                    d.Texture2DMSArray.FirstArraySlice = pCreate->Tex2D.FirstArraySlice;
                    d.Texture2DMSArray.ArraySize       = pCreate->Tex2D.ArraySize;
                } else {
                    d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
                }
            } else if (isArray || pCreate->Tex2D.ArraySize > 1 || pCreate->Tex2D.FirstArraySlice > 0) {
                if (pCreate->Tex2D.PlaneSlice != 0) {
                    rec->usesV1Desc = true;
                    rec->rtvDesc1.Format                         = pCreate->Format;
                    rec->rtvDesc1.ViewDimension                  = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
                    rec->rtvDesc1.Texture2DArray.MipSlice        = pCreate->Tex2D.MipSlice;
                    rec->rtvDesc1.Texture2DArray.FirstArraySlice = pCreate->Tex2D.FirstArraySlice;
                    rec->rtvDesc1.Texture2DArray.ArraySize       = pCreate->Tex2D.ArraySize;
                    rec->rtvDesc1.Texture2DArray.PlaneSlice      = pCreate->Tex2D.PlaneSlice;
                } else {
                    d.ViewDimension                  = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
                    d.Texture2DArray.MipSlice        = pCreate->Tex2D.MipSlice;
                    d.Texture2DArray.FirstArraySlice = pCreate->Tex2D.FirstArraySlice;
                    d.Texture2DArray.ArraySize       = pCreate->Tex2D.ArraySize;
                }
            } else {
                if (pCreate->Tex2D.PlaneSlice != 0) {
                    rec->usesV1Desc = true;
                    rec->rtvDesc1.Format               = pCreate->Format;
                    rec->rtvDesc1.ViewDimension        = D3D11_RTV_DIMENSION_TEXTURE2D;
                    rec->rtvDesc1.Texture2D.MipSlice   = pCreate->Tex2D.MipSlice;
                    rec->rtvDesc1.Texture2D.PlaneSlice = pCreate->Tex2D.PlaneSlice;
                } else {
                    d.ViewDimension      = D3D11_RTV_DIMENSION_TEXTURE2D;
                    d.Texture2D.MipSlice = pCreate->Tex2D.MipSlice;
                }
            }
            break;

        case D3D10DDIRESOURCE_TEXTURECUBE:
            d.ViewDimension                  = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray.MipSlice        = pCreate->TexCube.MipSlice;
            d.Texture2DArray.FirstArraySlice = pCreate->TexCube.FirstArraySlice;
            d.Texture2DArray.ArraySize       = pCreate->TexCube.ArraySize;
            break;

        case D3D10DDIRESOURCE_TEXTURE3D:
            d.ViewDimension         = D3D11_RTV_DIMENSION_TEXTURE3D;
            d.Texture3D.MipSlice    = pCreate->Tex3D.MipSlice;
            d.Texture3D.FirstWSlice = pCreate->Tex3D.FirstW;
            d.Texture3D.WSize       = pCreate->Tex3D.WSize;
            break;

        default:
            break;
    }

    AcquireSRWLockExclusive(&dev->objLock);
    dev->views[hView.pDrvPrivate] = rec;
    dev->viewsById[rec->id]       = rec;
    ReleaseSRWLockExclusive(&dev->objLock);
}

VOID APIENTRY Hook_DestroyRTV(D3D10DDI_HDEVICE hDev, D3D10DDI_HRENDERTARGETVIEW hView) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall && hView.pDrvPrivate) {
        AcquireSRWLockExclusive(&dev->objLock);
        auto it = dev->views.find(hView.pDrvPrivate);
        if (it != dev->views.end()) {
            if (it->second) {
                it->second->drvPrivate = nullptr;
                dev->viewsById.erase(it->second->id);
            }
            dev->views.erase(it);
        }
        ReleaseSRWLockExclusive(&dev->objLock);
    }

    dev->origFuncs.pfnDestroyRenderTargetView(hDev, hView);
}

VOID APIENTRY Hook_CreateDSV(D3D10DDI_HDEVICE hDev,
                             const D3D11DDIARG_CREATEDEPTHSTENCILVIEW* pCreate,
                             D3D10DDI_HDEPTHSTENCILVIEW hView,
                             D3D10DDI_HRTDEPTHSTENCILVIEW hRTView) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    dev->origFuncs.pfnCreateDepthStencilView(hDev, pCreate, hView, hRTView);
    if (tls_inInternalDdiCall || !pCreate || !hView.pDrvPrivate) return;

    auto parent = dev->FindResource(pCreate->hDrvResource.pDrvPrivate);
    auto rec = std::make_shared<ViewRecord>();
    rec->id         = dev->AllocId();
    rec->drvPrivate = hView.pDrvPrivate;
    rec->kind       = ViewKind::DSV;
    rec->resource   = parent;
    rec->resourceId = parent ? parent->id : kNullResourceId;

    const bool isMs    = parent && parent->sampleDesc.Count > 1;
    const bool isArray = parent && parent->arraySize > 1;

    D3D11_DEPTH_STENCIL_VIEW_DESC& d = rec->dsvDesc;
    d.Format = pCreate->Format;
    d.Flags  = pCreate->Flags;

    switch (pCreate->ResourceDimension) {
        case D3D10DDIRESOURCE_TEXTURE1D:
            if (isArray || pCreate->Tex1D.ArraySize > 1 || pCreate->Tex1D.FirstArraySlice > 0) {
                d.ViewDimension                  = D3D11_DSV_DIMENSION_TEXTURE1DARRAY;
                d.Texture1DArray.MipSlice        = pCreate->Tex1D.MipSlice;
                d.Texture1DArray.FirstArraySlice = pCreate->Tex1D.FirstArraySlice;
                d.Texture1DArray.ArraySize       = pCreate->Tex1D.ArraySize;
            } else {
                d.ViewDimension      = D3D11_DSV_DIMENSION_TEXTURE1D;
                d.Texture1D.MipSlice = pCreate->Tex1D.MipSlice;
            }
            break;

        case D3D10DDIRESOURCE_TEXTURE2D:
            if (isMs) {
                if (isArray || pCreate->Tex2D.ArraySize > 1 || pCreate->Tex2D.FirstArraySlice > 0) {
                    d.ViewDimension                    = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
                    d.Texture2DMSArray.FirstArraySlice = pCreate->Tex2D.FirstArraySlice;
                    d.Texture2DMSArray.ArraySize       = pCreate->Tex2D.ArraySize;
                } else {
                    d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
                }
            } else if (isArray || pCreate->Tex2D.ArraySize > 1 || pCreate->Tex2D.FirstArraySlice > 0) {
                d.ViewDimension                  = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
                d.Texture2DArray.MipSlice        = pCreate->Tex2D.MipSlice;
                d.Texture2DArray.FirstArraySlice = pCreate->Tex2D.FirstArraySlice;
                d.Texture2DArray.ArraySize       = pCreate->Tex2D.ArraySize;
            } else {
                d.ViewDimension      = D3D11_DSV_DIMENSION_TEXTURE2D;
                d.Texture2D.MipSlice = pCreate->Tex2D.MipSlice;
            }
            break;

        case D3D10DDIRESOURCE_TEXTURECUBE:
            d.ViewDimension                  = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray.MipSlice        = pCreate->TexCube.MipSlice;
            d.Texture2DArray.FirstArraySlice = pCreate->TexCube.FirstArraySlice;
            d.Texture2DArray.ArraySize       = pCreate->TexCube.ArraySize;
            break;

        default:
            break;
    }

    AcquireSRWLockExclusive(&dev->objLock);
    dev->views[hView.pDrvPrivate] = rec;
    dev->viewsById[rec->id]       = rec;
    ReleaseSRWLockExclusive(&dev->objLock);
}

VOID APIENTRY Hook_DestroyDSV(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILVIEW hView) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall && hView.pDrvPrivate) {
        AcquireSRWLockExclusive(&dev->objLock);
        auto it = dev->views.find(hView.pDrvPrivate);
        if (it != dev->views.end()) {
            if (it->second) {
                it->second->drvPrivate = nullptr;
                dev->viewsById.erase(it->second->id);
            }
            dev->views.erase(it);
        }
        ReleaseSRWLockExclusive(&dev->objLock);
    }

    dev->origFuncs.pfnDestroyDepthStencilView(hDev, hView);
}

VOID APIENTRY Hook_CreateUAV(D3D10DDI_HDEVICE hDev,
                             const D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW* pCreate,
                             D3D11DDI_HUNORDEREDACCESSVIEW hView,
                             D3D11DDI_HRTUNORDEREDACCESSVIEW hRTView) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    dev->origFuncs.pfnCreateUnorderedAccessView(hDev, pCreate, hView, hRTView);
    if (tls_inInternalDdiCall || !pCreate || !hView.pDrvPrivate) return;

    auto parent = dev->FindResource(pCreate->hDrvResource.pDrvPrivate);
    auto rec = std::make_shared<ViewRecord>();
    rec->id         = dev->AllocId();
    rec->drvPrivate = hView.pDrvPrivate;
    rec->kind       = ViewKind::UAV;
    rec->resource   = parent;
    rec->resourceId = parent ? parent->id : kNullResourceId;

    const bool isArray = parent && parent->arraySize > 1;
    D3D11_UNORDERED_ACCESS_VIEW_DESC& d = rec->uavDesc;
    d.Format = pCreate->Format;

    switch (pCreate->ResourceDimension) {
        case D3D10DDIRESOURCE_BUFFER:
        case D3D11DDIRESOURCE_BUFFEREX:
            d.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
            d.Buffer.FirstElement = pCreate->Buffer.FirstElement;
            d.Buffer.NumElements  = pCreate->Buffer.NumElements;
            d.Buffer.Flags        = pCreate->Buffer.Flags;
            rec->hasUavCounter =
                ((pCreate->Buffer.Flags & (D3D11_DDI_BUFFER_UAV_FLAG_APPEND | D3D11_DDI_BUFFER_UAV_FLAG_COUNTER)) != 0);
            break;

        case D3D10DDIRESOURCE_TEXTURE1D:
            if (isArray || pCreate->Tex1D.ArraySize > 1 || pCreate->Tex1D.FirstArraySlice > 0) {
                d.ViewDimension                  = D3D11_UAV_DIMENSION_TEXTURE1DARRAY;
                d.Texture1DArray.MipSlice        = pCreate->Tex1D.MipSlice;
                d.Texture1DArray.FirstArraySlice = pCreate->Tex1D.FirstArraySlice;
                d.Texture1DArray.ArraySize       = pCreate->Tex1D.ArraySize;
            } else {
                d.ViewDimension      = D3D11_UAV_DIMENSION_TEXTURE1D;
                d.Texture1D.MipSlice = pCreate->Tex1D.MipSlice;
            }
            break;

        case D3D10DDIRESOURCE_TEXTURE2D:
        case D3D10DDIRESOURCE_TEXTURECUBE:
            if (isArray || pCreate->Tex2D.ArraySize > 1 || pCreate->Tex2D.FirstArraySlice > 0) {
                if (pCreate->Tex2D.PlaneSlice != 0) {
                    rec->usesV1Desc = true;
                    rec->uavDesc1.Format                         = pCreate->Format;
                    rec->uavDesc1.ViewDimension                  = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
                    rec->uavDesc1.Texture2DArray.MipSlice        = pCreate->Tex2D.MipSlice;
                    rec->uavDesc1.Texture2DArray.FirstArraySlice = pCreate->Tex2D.FirstArraySlice;
                    rec->uavDesc1.Texture2DArray.ArraySize       = pCreate->Tex2D.ArraySize;
                    rec->uavDesc1.Texture2DArray.PlaneSlice      = pCreate->Tex2D.PlaneSlice;
                } else {
                    d.ViewDimension                  = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
                    d.Texture2DArray.MipSlice        = pCreate->Tex2D.MipSlice;
                    d.Texture2DArray.FirstArraySlice = pCreate->Tex2D.FirstArraySlice;
                    d.Texture2DArray.ArraySize       = pCreate->Tex2D.ArraySize;
                }
            } else {
                if (pCreate->Tex2D.PlaneSlice != 0) {
                    rec->usesV1Desc = true;
                    rec->uavDesc1.Format               = pCreate->Format;
                    rec->uavDesc1.ViewDimension        = D3D11_UAV_DIMENSION_TEXTURE2D;
                    rec->uavDesc1.Texture2D.MipSlice   = pCreate->Tex2D.MipSlice;
                    rec->uavDesc1.Texture2D.PlaneSlice = pCreate->Tex2D.PlaneSlice;
                } else {
                    d.ViewDimension      = D3D11_UAV_DIMENSION_TEXTURE2D;
                    d.Texture2D.MipSlice = pCreate->Tex2D.MipSlice;
                }
            }
            break;

        case D3D10DDIRESOURCE_TEXTURE3D:
            d.ViewDimension         = D3D11_UAV_DIMENSION_TEXTURE3D;
            d.Texture3D.MipSlice    = pCreate->Tex3D.MipSlice;
            d.Texture3D.FirstWSlice = pCreate->Tex3D.FirstW;
            d.Texture3D.WSize       = pCreate->Tex3D.WSize;
            break;

        default:
            break;
    }

    AcquireSRWLockExclusive(&dev->objLock);
    dev->views[hView.pDrvPrivate] = rec;
    dev->viewsById[rec->id]       = rec;
    ReleaseSRWLockExclusive(&dev->objLock);
}

VOID APIENTRY Hook_DestroyUAV(D3D10DDI_HDEVICE hDev, D3D11DDI_HUNORDEREDACCESSVIEW hView) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall && hView.pDrvPrivate) {
        AcquireSRWLockExclusive(&dev->objLock);
        auto it = dev->views.find(hView.pDrvPrivate);
        if (it != dev->views.end()) {
            if (it->second) {
                it->second->drvPrivate = nullptr;
                dev->viewsById.erase(it->second->id);
            }
            dev->views.erase(it);
        }
        ReleaseSRWLockExclusive(&dev->objLock);
    }

    dev->origFuncs.pfnDestroyUnorderedAccessView(hDev, hView);
}

void RegisterShaderCommon(DeviceContext& dev, ShaderStageKind stage,
                          const UINT* pCode, void* hShaderDrv,
                          const D3D11_1DDIARG_SIGNATURE_ENTRY2* pIn, UINT numIn,
                          const D3D11_1DDIARG_SIGNATURE_ENTRY2* pOut, UINT numOut,
                          const D3D11_1DDIARG_SIGNATURE_ENTRY2* pPatch, UINT numPatch,
                          const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT* pGsSo = nullptr) {
    if (!pCode || !hShaderDrv) return;

    std::vector<DxbcSigEntry> inEntries, outEntries, patchEntries;
    BuildDxbcSigEntries(pIn, numIn, inEntries);
    BuildDxbcSigEntries(pOut, numOut, outEntries);
    BuildDxbcSigEntries(pPatch, numPatch, patchEntries);

    DxbcRecoverResult recovered = RecoverOrSynthesizeDxbc(
        pCode,
        inEntries.empty() ? nullptr : inEntries.data(), static_cast<uint32_t>(inEntries.size()),
        outEntries.empty() ? nullptr : outEntries.data(), static_cast<uint32_t>(outEntries.size()),
        patchEntries.empty() ? nullptr : patchEntries.data(), static_cast<uint32_t>(patchEntries.size()));

    auto rec = std::make_shared<ShaderRecord>();
    rec->id                = dev.AllocId();
    rec->drvPrivate        = hShaderDrv;
    rec->stage             = stage;
    rec->dxbc              = std::move(recovered.bytecode);
    rec->recoveredOriginal = recovered.recoveredOriginal;

    if (!rec->dxbc.empty()) {
        if (stage == ShaderStageKind::Vertex) {
            ParseDxbcInputSignature(rec->dxbc.data(), rec->dxbc.size(), rec->inputSigParams);
        }
        if (pGsSo != nullptr) {
            ParseDxbcOutputSignature(rec->dxbc.data(), rec->dxbc.size(), rec->outputSigParams);
            rec->hasStreamOut = true;
            rec->soRasterizedStream = pGsSo->RasterizedStream;
            if (pGsSo->BufferStridesInBytes && pGsSo->NumStrides > 0) {
                rec->soBufferStrides.assign(pGsSo->BufferStridesInBytes,
                                            pGsSo->BufferStridesInBytes + pGsSo->NumStrides);
            }
            if (pGsSo->pOutputStreamDecl && pGsSo->NumEntries > 0) {
                rec->soDecls.reserve(pGsSo->NumEntries);
                for (UINT i = 0; i < pGsSo->NumEntries; ++i) {
                    const auto& e = pGsSo->pOutputStreamDecl[i];
                    SoDeclOwned owned = {};
                    owned.stream     = e.Stream;
                    owned.outputSlot = static_cast<uint8_t>(e.OutputSlot);
                    DecodeMaskToStartAndCount(e.RegisterMask, owned.startComponent, owned.componentCount);
                    if (e.RegisterIndex != 0xFFFFFFFFu) {
                        for (const auto& op : rec->outputSigParams) {
                            if (op.registerNum == e.RegisterIndex && op.stream == e.Stream) {
                                owned.semanticName  = op.semanticName;
                                owned.semanticIndex = op.semanticIndex;
                                break;
                            }
                        }
                        if (owned.semanticName.empty()) {
                            owned.semanticName  = "TEXCOORD";
                            owned.semanticIndex = e.RegisterIndex;
                        }
                    }
                    rec->soDecls.push_back(std::move(owned));
                }
            }
        }
    }

    AcquireSRWLockExclusive(&dev.objLock);
    dev.shaders[hShaderDrv] = rec;
    dev.shadersById[rec->id] = rec;
    ReleaseSRWLockExclusive(&dev.objLock);
}

VOID APIENTRY Hook_CreateVertexShader(D3D10DDI_HDEVICE hDev, const UINT* pCode,
                                      D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT,
                                      const D3D11_1DDIARG_STAGE_IO_SIGNATURES* pSigs) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnCreateVertexShader(hDev, pCode, hSh, hRT, pSigs);
    if (!tls_inInternalDdiCall) {
        RegisterShaderCommon(*dev, ShaderStageKind::Vertex, pCode, hSh.pDrvPrivate,
                             pSigs ? pSigs->pInputSignature : nullptr, pSigs ? pSigs->NumInputSignatureEntries : 0,
                             pSigs ? pSigs->pOutputSignature : nullptr, pSigs ? pSigs->NumOutputSignatureEntries : 0,
                             nullptr, 0);
    }
}

VOID APIENTRY Hook_CreatePixelShader(D3D10DDI_HDEVICE hDev, const UINT* pCode,
                                     D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT,
                                     const D3D11_1DDIARG_STAGE_IO_SIGNATURES* pSigs) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnCreatePixelShader(hDev, pCode, hSh, hRT, pSigs);
    if (!tls_inInternalDdiCall) {
        RegisterShaderCommon(*dev, ShaderStageKind::Pixel, pCode, hSh.pDrvPrivate,
                             pSigs ? pSigs->pInputSignature : nullptr, pSigs ? pSigs->NumInputSignatureEntries : 0,
                             pSigs ? pSigs->pOutputSignature : nullptr, pSigs ? pSigs->NumOutputSignatureEntries : 0,
                             nullptr, 0);
    }
}

VOID APIENTRY Hook_CreateGeometryShader(D3D10DDI_HDEVICE hDev, const UINT* pCode,
                                        D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT,
                                        const D3D11_1DDIARG_STAGE_IO_SIGNATURES* pSigs) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnCreateGeometryShader(hDev, pCode, hSh, hRT, pSigs);
    if (!tls_inInternalDdiCall) {
        RegisterShaderCommon(*dev, ShaderStageKind::Geometry, pCode, hSh.pDrvPrivate,
                             pSigs ? pSigs->pInputSignature : nullptr, pSigs ? pSigs->NumInputSignatureEntries : 0,
                             pSigs ? pSigs->pOutputSignature : nullptr, pSigs ? pSigs->NumOutputSignatureEntries : 0,
                             nullptr, 0);
    }
}

VOID APIENTRY Hook_CreateGeometryShaderWithSO(D3D10DDI_HDEVICE hDev,
                                              const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT* pCreate,
                                              D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT,
                                              const D3D11_1DDIARG_STAGE_IO_SIGNATURES* pSigs) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnCreateGeometryShaderWithStreamOutput(hDev, pCreate, hSh, hRT, pSigs);
    if (!tls_inInternalDdiCall && pCreate) {
        RegisterShaderCommon(*dev, ShaderStageKind::Geometry, pCreate->pShaderCode, hSh.pDrvPrivate,
                             pSigs ? pSigs->pInputSignature : nullptr, pSigs ? pSigs->NumInputSignatureEntries : 0,
                             pSigs ? pSigs->pOutputSignature : nullptr, pSigs ? pSigs->NumOutputSignatureEntries : 0,
                             nullptr, 0, pCreate);
    }
}

VOID APIENTRY Hook_CreateHullShader(D3D10DDI_HDEVICE hDev, const UINT* pCode,
                                    D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT,
                                    const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES* pSigs) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnCreateHullShader(hDev, pCode, hSh, hRT, pSigs);
    if (!tls_inInternalDdiCall) {
        RegisterShaderCommon(*dev, ShaderStageKind::Hull, pCode, hSh.pDrvPrivate,
                             pSigs ? pSigs->pInputSignature : nullptr, pSigs ? pSigs->NumInputSignatureEntries : 0,
                             pSigs ? pSigs->pOutputSignature : nullptr, pSigs ? pSigs->NumOutputSignatureEntries : 0,
                             pSigs ? pSigs->pPatchConstantSignature : nullptr,
                             pSigs ? pSigs->NumPatchConstantSignatureEntries : 0);
    }
}

VOID APIENTRY Hook_CreateDomainShader(D3D10DDI_HDEVICE hDev, const UINT* pCode,
                                      D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT,
                                      const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES* pSigs) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnCreateDomainShader(hDev, pCode, hSh, hRT, pSigs);
    if (!tls_inInternalDdiCall) {
        RegisterShaderCommon(*dev, ShaderStageKind::Domain, pCode, hSh.pDrvPrivate,
                             pSigs ? pSigs->pInputSignature : nullptr, pSigs ? pSigs->NumInputSignatureEntries : 0,
                             pSigs ? pSigs->pOutputSignature : nullptr, pSigs ? pSigs->NumOutputSignatureEntries : 0,
                             pSigs ? pSigs->pPatchConstantSignature : nullptr,
                             pSigs ? pSigs->NumPatchConstantSignatureEntries : 0);
    }
}

VOID APIENTRY Hook_CreateComputeShader(D3D10DDI_HDEVICE hDev, const UINT* pCode,
                                       D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnCreateComputeShader(hDev, pCode, hSh, hRT);
    if (!tls_inInternalDdiCall) {
        RegisterShaderCommon(*dev, ShaderStageKind::Compute, pCode, hSh.pDrvPrivate,
                             nullptr, 0, nullptr, 0, nullptr, 0);
    }
}

VOID APIENTRY Hook_DestroyShader(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall && hSh.pDrvPrivate) {
        AcquireSRWLockExclusive(&dev->objLock);
        auto it = dev->shaders.find(hSh.pDrvPrivate);
        if (it != dev->shaders.end()) {
            if (it->second) {
                it->second->drvPrivate = nullptr;
                dev->shadersById.erase(it->second->id);
            }
            dev->shaders.erase(it);
        }
        ReleaseSRWLockExclusive(&dev->objLock);
    }

    dev->origFuncs.pfnDestroyShader(hDev, hSh);
}

VOID APIENTRY Hook_CreateElementLayout(D3D10DDI_HDEVICE hDev,
                                       const D3D10DDIARG_CREATEELEMENTLAYOUT* pCreate,
                                       D3D10DDI_HELEMENTLAYOUT hLayout,
                                       D3D10DDI_HRTELEMENTLAYOUT hRTLayout) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnCreateElementLayout(hDev, pCreate, hLayout, hRTLayout);
    if (tls_inInternalDdiCall || !pCreate || !hLayout.pDrvPrivate) return;

    auto rec = std::make_shared<InputLayoutRecord>();
    rec->id         = dev->AllocId();
    rec->drvPrivate = hLayout.pDrvPrivate;
    rec->elements.reserve(pCreate->NumElements);
    for (UINT i = 0; i < pCreate->NumElements; ++i) {
        const auto& e = pCreate->pVertexElements[i];
        InputElementOwned el = {};
        el.format               = e.Format;
        el.inputSlot            = e.InputSlot;
        el.alignedByteOffset    = e.AlignedByteOffset;
        el.inputSlotClass       = static_cast<D3D11_INPUT_CLASSIFICATION>(e.InputSlotClass);
        el.instanceDataStepRate = e.InstanceDataStepRate;
        el.ddiInputRegister     = e.InputRegister;
        rec->elements.push_back(std::move(el));
    }

    AcquireSRWLockExclusive(&dev->objLock);
    dev->inputLayouts[hLayout.pDrvPrivate] = rec;
    dev->inputLayoutsById[rec->id]         = rec;
    ReleaseSRWLockExclusive(&dev->objLock);
}

VOID APIENTRY Hook_DestroyElementLayout(D3D10DDI_HDEVICE hDev, D3D10DDI_HELEMENTLAYOUT hLayout) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall && hLayout.pDrvPrivate) {
        AcquireSRWLockExclusive(&dev->objLock);
        auto it = dev->inputLayouts.find(hLayout.pDrvPrivate);
        if (it != dev->inputLayouts.end()) {
            if (it->second) {
                it->second->drvPrivate = nullptr;
                dev->inputLayoutsById.erase(it->second->id);
            }
            dev->inputLayouts.erase(it);
        }
        ReleaseSRWLockExclusive(&dev->objLock);
    }

    dev->origFuncs.pfnDestroyElementLayout(hDev, hLayout);
}

VOID APIENTRY Hook_CreateBlendState(D3D10DDI_HDEVICE hDev,
                                    const D3D11_1_DDI_BLEND_DESC* pDesc,
                                    D3D10DDI_HBLENDSTATE hState,
                                    D3D10DDI_HRTBLENDSTATE hRT) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnCreateBlendState(hDev, pDesc, hState, hRT);
    if (tls_inInternalDdiCall || !pDesc || !hState.pDrvPrivate) return;

    auto rec = std::make_shared<BlendStateRecord>();
    rec->id         = dev->AllocId();
    rec->drvPrivate = hState.pDrvPrivate;
    rec->usesV1     = ddi_conv::BlendDescNeedsV1(*pDesc);
    rec->desc       = ddi_conv::ToD3D11BlendDesc(*pDesc);
    rec->desc1      = ddi_conv::ToD3D11BlendDesc1(*pDesc);

    AcquireSRWLockExclusive(&dev->objLock);
    dev->blendStates[hState.pDrvPrivate] = rec;
    dev->blendStatesById[rec->id]        = rec;
    ReleaseSRWLockExclusive(&dev->objLock);
}

VOID APIENTRY Hook_DestroyBlendState(D3D10DDI_HDEVICE hDev, D3D10DDI_HBLENDSTATE hState) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    if (!tls_inInternalDdiCall && hState.pDrvPrivate) {
        AcquireSRWLockExclusive(&dev->objLock);
        auto it = dev->blendStates.find(hState.pDrvPrivate);
        if (it != dev->blendStates.end()) {
            if (it->second) dev->blendStatesById.erase(it->second->id);
            dev->blendStates.erase(it);
        }
        ReleaseSRWLockExclusive(&dev->objLock);
    }
    dev->origFuncs.pfnDestroyBlendState(hDev, hState);
}

VOID APIENTRY Hook_CreateDepthStencilState(D3D10DDI_HDEVICE hDev,
                                           const D3D10_DDI_DEPTH_STENCIL_DESC* pDesc,
                                           D3D10DDI_HDEPTHSTENCILSTATE hState,
                                           D3D10DDI_HRTDEPTHSTENCILSTATE hRT) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnCreateDepthStencilState(hDev, pDesc, hState, hRT);
    if (tls_inInternalDdiCall || !pDesc || !hState.pDrvPrivate) return;

    auto rec = std::make_shared<DepthStencilStateRecord>();
    rec->id         = dev->AllocId();
    rec->drvPrivate = hState.pDrvPrivate;
    rec->desc       = ddi_conv::ToD3D11DepthStencilDesc(*pDesc);

    AcquireSRWLockExclusive(&dev->objLock);
    dev->depthStates[hState.pDrvPrivate] = rec;
    dev->depthStatesById[rec->id]        = rec;
    ReleaseSRWLockExclusive(&dev->objLock);
}

VOID APIENTRY Hook_DestroyDepthStencilState(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILSTATE hState) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    if (!tls_inInternalDdiCall && hState.pDrvPrivate) {
        AcquireSRWLockExclusive(&dev->objLock);
        auto it = dev->depthStates.find(hState.pDrvPrivate);
        if (it != dev->depthStates.end()) {
            if (it->second) dev->depthStatesById.erase(it->second->id);
            dev->depthStates.erase(it);
        }
        ReleaseSRWLockExclusive(&dev->objLock);
    }
    dev->origFuncs.pfnDestroyDepthStencilState(hDev, hState);
}

VOID APIENTRY Hook_CreateRasterizerState(D3D10DDI_HDEVICE hDev,
                                         const D3DWDDM2_0DDI_RASTERIZER_DESC* pDesc,
                                         D3D10DDI_HRASTERIZERSTATE hState,
                                         D3D10DDI_HRTRASTERIZERSTATE hRT) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnCreateRasterizerState(hDev, pDesc, hState, hRT);
    if (tls_inInternalDdiCall || !pDesc || !hState.pDrvPrivate) return;

    auto rec = std::make_shared<RasterizerStateRecord>();
    rec->id         = dev->AllocId();
    rec->drvPrivate = hState.pDrvPrivate;
    rec->usesV2     = (pDesc->ForcedSampleCount != 0 ||
                       pDesc->ConservativeRasterizationMode != D3DWDDM2_0DDI_CONSERVATIVE_RASTERIZATION_OFF);
    rec->desc       = ddi_conv::ToD3D11RasterizerDesc(*pDesc);
    rec->desc2      = ddi_conv::ToD3D11RasterizerDesc2(*pDesc);

    AcquireSRWLockExclusive(&dev->objLock);
    dev->rastStates[hState.pDrvPrivate] = rec;
    dev->rastStatesById[rec->id]        = rec;
    ReleaseSRWLockExclusive(&dev->objLock);
}

VOID APIENTRY Hook_DestroyRasterizerState(D3D10DDI_HDEVICE hDev, D3D10DDI_HRASTERIZERSTATE hState) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    if (!tls_inInternalDdiCall && hState.pDrvPrivate) {
        AcquireSRWLockExclusive(&dev->objLock);
        auto it = dev->rastStates.find(hState.pDrvPrivate);
        if (it != dev->rastStates.end()) {
            if (it->second) dev->rastStatesById.erase(it->second->id);
            dev->rastStates.erase(it);
        }
        ReleaseSRWLockExclusive(&dev->objLock);
    }
    dev->origFuncs.pfnDestroyRasterizerState(hDev, hState);
}

VOID APIENTRY Hook_CreateSampler(D3D10DDI_HDEVICE hDev,
                                 const D3D10_DDI_SAMPLER_DESC* pDesc,
                                 D3D10DDI_HSAMPLER hSampler,
                                 D3D10DDI_HRTSAMPLER hRT) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnCreateSampler(hDev, pDesc, hSampler, hRT);
    if (tls_inInternalDdiCall || !pDesc || !hSampler.pDrvPrivate) return;

    auto rec = std::make_shared<SamplerRecord>();
    rec->id         = dev->AllocId();
    rec->drvPrivate = hSampler.pDrvPrivate;
    rec->desc       = ddi_conv::ToD3D11SamplerDesc(*pDesc);

    AcquireSRWLockExclusive(&dev->objLock);
    dev->samplers[hSampler.pDrvPrivate] = rec;
    dev->samplersById[rec->id]          = rec;
    ReleaseSRWLockExclusive(&dev->objLock);
}

VOID APIENTRY Hook_DestroySampler(D3D10DDI_HDEVICE hDev, D3D10DDI_HSAMPLER hSampler) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    if (!tls_inInternalDdiCall && hSampler.pDrvPrivate) {
        AcquireSRWLockExclusive(&dev->objLock);
        auto it = dev->samplers.find(hSampler.pDrvPrivate);
        if (it != dev->samplers.end()) {
            if (it->second) dev->samplersById.erase(it->second->id);
            dev->samplers.erase(it);
        }
        ReleaseSRWLockExclusive(&dev->objLock);
    }
    dev->origFuncs.pfnDestroySampler(hDev, hSampler);
}

VOID APIENTRY Hook_CreateQuery(D3D10DDI_HDEVICE hDev,
                               const D3DWDDM2_0DDIARG_CREATEQUERY* pCreate,
                               D3D10DDI_HQUERY hQuery,
                               D3D10DDI_HRTQUERY hRT) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnCreateQuery(hDev, pCreate, hQuery, hRT);
    if (tls_inInternalDdiCall || !pCreate || !hQuery.pDrvPrivate) return;

    // Filter out NVAPI private queries (>= 0x40000000) and vendor hardware counters (>= 0x1000)
    D3D11_QUERY apiQuery = D3D11_QUERY_EVENT;
    bool isPred = false;
    if (!ddi_conv::ToD3D11Query(pCreate->Query, apiQuery, isPred)) {
        return;
    }

    auto rec = std::make_shared<QueryRecord>();
    rec->id             = dev->AllocId();
    rec->drvPrivate     = hQuery.pDrvPrivate;
    rec->isPredicate    = isPred;
    rec->desc.Query     = apiQuery;
    rec->desc.MiscFlags = pCreate->MiscFlags;

    AcquireSRWLockExclusive(&dev->objLock);
    dev->queries[hQuery.pDrvPrivate] = rec;
    dev->queriesById[rec->id]        = rec;
    ReleaseSRWLockExclusive(&dev->objLock);
}

VOID APIENTRY Hook_DestroyQuery(D3D10DDI_HDEVICE hDev, D3D10DDI_HQUERY hQuery) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    if (!tls_inInternalDdiCall && hQuery.pDrvPrivate) {
        AcquireSRWLockExclusive(&dev->objLock);
        auto it = dev->queries.find(hQuery.pDrvPrivate);
        if (it != dev->queries.end()) {
            if (it->second) dev->queriesById.erase(it->second->id);
            dev->queries.erase(it);
        }
        ReleaseSRWLockExclusive(&dev->objLock);
    }
    dev->origFuncs.pfnDestroyQuery(hDev, hQuery);
}

// ============================================================================
// Pipeline State Binding Hooks
// ============================================================================

VOID APIENTRY Hook_IaSetInputLayout(D3D10DDI_HDEVICE hDev, D3D10DDI_HELEMENTLAYOUT hLayout) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto rec = dev->FindInputLayout(hLayout.pDrvPrivate);
        ResourceId id = rec ? rec->id : kNullResourceId;
        ScopedCtxLock lock(&dev->ctxLock);
        dev->liveState.ia.layout = id;
        if (dev->IsRecording()) {
            if (rec) dev->MarkReferencedInputLayout(rec);
            d3d11_rdc::WriteIASetInputLayout(dev->activeCap.cmdStream, dev->immediateContextId, id);
        }
    }

    dev->origFuncs.pfnIaSetInputLayout(hDev, hLayout);
}

VOID APIENTRY Hook_IaSetTopology(D3D10DDI_HDEVICE hDev, D3D10_DDI_PRIMITIVE_TOPOLOGY topo) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        const auto apiTopo = static_cast<D3D11_PRIMITIVE_TOPOLOGY>(topo);
        ScopedCtxLock lock(&dev->ctxLock);
        dev->liveState.ia.topo = apiTopo;
        if (dev->IsRecording()) {
            d3d11_rdc::WriteIASetPrimitiveTopology(dev->activeCap.cmdStream, dev->immediateContextId, apiTopo);
        }
    }

    dev->origFuncs.pfnIaSetTopology(hDev, topo);
}

VOID APIENTRY Hook_IaSetVertexBuffers(D3D10DDI_HDEVICE hDev, UINT startSlot, UINT numBuffers,
                                      const D3D10DDI_HRESOURCE* phBuffers,
                                      const UINT* pStrides, const UINT* pOffsets) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall && numBuffers > 0) {
        ResourceId ids[D3D11PipelineStateSnapshot::kNumVBs] = {};
        uint32_t strides[D3D11PipelineStateSnapshot::kNumVBs] = {};
        uint32_t offsets[D3D11PipelineStateSnapshot::kNumVBs] = {};
        const UINT count = std::min<UINT>(numBuffers, D3D11PipelineStateSnapshot::kNumVBs - startSlot);

        ScopedCtxLock lock(&dev->ctxLock);
        for (UINT i = 0; i < count; ++i) {
            auto rec = phBuffers ? dev->FindResource(phBuffers[i].pDrvPrivate) : nullptr;
            ids[i]     = rec ? rec->id : kNullResourceId;
            strides[i] = pStrides ? pStrides[i] : 0u;
            offsets[i] = pOffsets ? pOffsets[i] : 0u;
            dev->liveState.ia.vbs[startSlot + i]     = ids[i];
            dev->liveState.ia.strides[startSlot + i] = strides[i];
            dev->liveState.ia.offsets[startSlot + i] = offsets[i];
            if (dev->IsRecording() && rec) {
                dev->MarkReferencedResource(rec);
            }
        }
        if (dev->IsRecording()) {
            d3d11_rdc::WriteIASetVertexBuffers(dev->activeCap.cmdStream, dev->immediateContextId,
                                               startSlot, count, ids, strides, offsets);
        }
    }

    dev->origFuncs.pfnIaSetVertexBuffers(hDev, startSlot, numBuffers, phBuffers, pStrides, pOffsets);
}

VOID APIENTRY Hook_IaSetIndexBuffer(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hBuf,
                                    DXGI_FORMAT fmt, UINT offset) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto rec = dev->FindResource(hBuf.pDrvPrivate);
        ResourceId id = rec ? rec->id : kNullResourceId;
        ScopedCtxLock lock(&dev->ctxLock);
        dev->liveState.ia.indexBuffer = id;
        dev->liveState.ia.indexFormat = fmt;
        dev->liveState.ia.indexOffset = offset;
        if (dev->IsRecording()) {
            if (rec) dev->MarkReferencedResource(rec);
            d3d11_rdc::WriteIASetIndexBuffer(dev->activeCap.cmdStream, dev->immediateContextId,
                                             id, fmt, offset);
        }
    }

    dev->origFuncs.pfnIaSetIndexBuffer(hDev, hBuf, fmt, offset);
}

// Generic shader / CB / SRV / Sampler binding helpers
void HandleSetShader(DeviceContext& dev, ShaderStageKind stage, D3D10DDI_HSHADER hSh) {
    if (tls_inInternalDdiCall) return;
    auto rec = dev.FindShader(hSh.pDrvPrivate);
    ResourceId id = rec ? rec->id : kNullResourceId;
    ScopedCtxLock lock(&dev.ctxLock);
    GetStageState(dev.liveState, stage).object = id;
    if (dev.IsRecording()) {
        if (rec) dev.MarkReferencedShader(rec);
        d3d11_rdc::WriteSetShader(dev.activeCap.cmdStream, dev.immediateContextId, stage, id);
    }
}

void HandleSetConstantBuffers(DeviceContext& dev, ShaderStageKind stage,
                              UINT startSlot, UINT numBuffers,
                              const D3D10DDI_HRESOURCE* phBuffers,
                              const UINT* pFirstConst, const UINT* pNumConst) {
    if (tls_inInternalDdiCall || numBuffers == 0) return;
    const UINT count = std::min<UINT>(numBuffers, D3D11PipelineStateSnapshot::kNumCBs - startSlot);
    ResourceId ids[D3D11PipelineStateSnapshot::kNumCBs] = {};
    bool hasOffsets = (pFirstConst != nullptr && pNumConst != nullptr);

    ScopedCtxLock lock(&dev.ctxLock);
    auto& st = GetStageState(dev.liveState, stage);
    for (UINT i = 0; i < count; ++i) {
        auto rec = phBuffers ? dev.FindResource(phBuffers[i].pDrvPrivate) : nullptr;
        ids[i] = rec ? rec->id : kNullResourceId;
        st.constantBuffers[startSlot + i] = ids[i];
        st.cbOffsets[startSlot + i] = hasOffsets ? pFirstConst[i] : 0u;
        st.cbCounts[startSlot + i]  = hasOffsets ? pNumConst[i]   : 4096u;
        if (dev.IsRecording() && rec) {
            dev.MarkReferencedResource(rec);
        }
    }

    if (dev.IsRecording()) {
        if (hasOffsets) {
            d3d11_rdc::WriteSetConstantBuffers1(dev.activeCap.cmdStream, dev.immediateContextId,
                                                stage, startSlot, count, ids, pFirstConst, pNumConst);
        } else {
            d3d11_rdc::WriteSetConstantBuffers(dev.activeCap.cmdStream, dev.immediateContextId,
                                               stage, startSlot, count, ids);
        }
    }
}

void HandleSetShaderResources(DeviceContext& dev, ShaderStageKind stage,
                              UINT startSlot, UINT numViews,
                              const D3D10DDI_HSHADERRESOURCEVIEW* phViews) {
    if (tls_inInternalDdiCall || numViews == 0) return;
    const UINT count = std::min<UINT>(numViews, D3D11PipelineStateSnapshot::kNumSRVs - startSlot);
    ResourceId ids[D3D11PipelineStateSnapshot::kNumSRVs] = {};

    ScopedCtxLock lock(&dev.ctxLock);
    auto& st = GetStageState(dev.liveState, stage);
    for (UINT i = 0; i < count; ++i) {
        auto rec = phViews ? dev.FindView(phViews[i].pDrvPrivate) : nullptr;
        ids[i] = rec ? rec->id : kNullResourceId;
        st.srvs[startSlot + i] = ids[i];
        if (dev.IsRecording() && rec) {
            dev.MarkReferencedView(rec);
        }
    }

    if (dev.IsRecording()) {
        d3d11_rdc::WriteSetShaderResources(dev.activeCap.cmdStream, dev.immediateContextId,
                                           stage, startSlot, count, ids);
    }
}

void HandleSetSamplers(DeviceContext& dev, ShaderStageKind stage,
                       UINT startSlot, UINT numSamplers,
                       const D3D10DDI_HSAMPLER* phSamplers) {
    if (tls_inInternalDdiCall || numSamplers == 0) return;
    const UINT count = std::min<UINT>(numSamplers, D3D11PipelineStateSnapshot::kNumSamplers - startSlot);
    ResourceId ids[D3D11PipelineStateSnapshot::kNumSamplers] = {};

    ScopedCtxLock lock(&dev.ctxLock);
    auto& st = GetStageState(dev.liveState, stage);
    for (UINT i = 0; i < count; ++i) {
        auto rec = phSamplers ? dev.FindSampler(phSamplers[i].pDrvPrivate) : nullptr;
        ids[i] = rec ? rec->id : kNullResourceId;
        st.samplers[startSlot + i] = ids[i];
        if (dev.IsRecording() && rec) {
            dev.MarkReferencedSampler(rec);
        }
    }

    if (dev.IsRecording()) {
        d3d11_rdc::WriteSetSamplers(dev.activeCap.cmdStream, dev.immediateContextId,
                                    stage, startSlot, count, ids);
    }
}

#define DEFINE_STAGE_HOOKS(Prefix, StageEnum, pfnSh, pfnShIface, pfnCb, pfnSrv, pfnSmp) \
VOID APIENTRY Hook_##Prefix##SetShader(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh) { \
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate); \
    if (!dev) return; \
    HandleSetShader(*dev, ShaderStageKind::StageEnum, hSh); \
    dev->origFuncs.pfnSh(hDev, hSh); \
} \
VOID APIENTRY Hook_##Prefix##SetShaderWithIfaces(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh, \
        UINT numIfaces, const UINT* pIfaces, const D3D11DDIARG_POINTERDATA* pPtrs) { \
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate); \
    if (!dev) return; \
    HandleSetShader(*dev, ShaderStageKind::StageEnum, hSh); \
    dev->origFuncs.pfnShIface(hDev, hSh, numIfaces, pIfaces, pPtrs); \
} \
VOID APIENTRY Hook_##Prefix##SetConstantBuffers(D3D10DDI_HDEVICE hDev, UINT startSlot, UINT numBufs, \
        const D3D10DDI_HRESOURCE* phBufs, const UINT* pFirst, const UINT* pNum) { \
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate); \
    if (!dev) return; \
    HandleSetConstantBuffers(*dev, ShaderStageKind::StageEnum, startSlot, numBufs, phBufs, pFirst, pNum); \
    dev->origFuncs.pfnCb(hDev, startSlot, numBufs, phBufs, pFirst, pNum); \
} \
VOID APIENTRY Hook_##Prefix##SetShaderResources(D3D10DDI_HDEVICE hDev, UINT startSlot, UINT numViews, \
        const D3D10DDI_HSHADERRESOURCEVIEW* phViews) { \
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate); \
    if (!dev) return; \
    HandleSetShaderResources(*dev, ShaderStageKind::StageEnum, startSlot, numViews, phViews); \
    dev->origFuncs.pfnSrv(hDev, startSlot, numViews, phViews); \
} \
VOID APIENTRY Hook_##Prefix##SetSamplers(D3D10DDI_HDEVICE hDev, UINT startSlot, UINT numSmps, \
        const D3D10DDI_HSAMPLER* phSmps) { \
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate); \
    if (!dev) return; \
    HandleSetSamplers(*dev, ShaderStageKind::StageEnum, startSlot, numSmps, phSmps); \
    dev->origFuncs.pfnSmp(hDev, startSlot, numSmps, phSmps); \
}

DEFINE_STAGE_HOOKS(Vs, Vertex,   pfnVsSetShader, pfnVsSetShaderWithIfaces, pfnVsSetConstantBuffers, pfnVsSetShaderResources, pfnVsSetSamplers)
DEFINE_STAGE_HOOKS(Hs, Hull,     pfnHsSetShader, pfnHsSetShaderWithIfaces, pfnHsSetConstantBuffers, pfnHsSetShaderResources, pfnHsSetSamplers)
DEFINE_STAGE_HOOKS(Ds, Domain,   pfnDsSetShader, pfnDsSetShaderWithIfaces, pfnDsSetConstantBuffers, pfnDsSetShaderResources, pfnDsSetSamplers)
DEFINE_STAGE_HOOKS(Gs, Geometry, pfnGsSetShader, pfnGsSetShaderWithIfaces, pfnGsSetConstantBuffers, pfnGsSetShaderResources, pfnGsSetSamplers)
DEFINE_STAGE_HOOKS(Ps, Pixel,    pfnPsSetShader, pfnPsSetShaderWithIfaces, pfnPsSetConstantBuffers, pfnPsSetShaderResources, pfnPsSetSamplers)
DEFINE_STAGE_HOOKS(Cs, Compute,  pfnCsSetShader, pfnCsSetShaderWithIfaces, pfnCsSetConstantBuffers, pfnCsSetShaderResources, pfnCsSetSamplers)

#undef DEFINE_STAGE_HOOKS

VOID APIENTRY Hook_CsSetUnorderedAccessViews(D3D10DDI_HDEVICE hDev, UINT startSlot, UINT numViews,
                                             const D3D11DDI_HUNORDEREDACCESSVIEW* phUavs,
                                             const UINT* pInitialCounts) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall && numViews > 0) {
        const UINT count = std::min<UINT>(numViews, D3D11PipelineStateSnapshot::kNumUAVs - startSlot);
        ResourceId ids[D3D11PipelineStateSnapshot::kNumUAVs] = {};

        ScopedCtxLock lock(&dev->ctxLock);
        for (UINT i = 0; i < count; ++i) {
            auto rec = phUavs ? dev->FindView(phUavs[i].pDrvPrivate) : nullptr;
            ids[i] = rec ? rec->id : kNullResourceId;
            dev->liveState.csUavs[startSlot + i] = ids[i];
            if (rec && rec->resource) rec->resource->hasContents = true;
            if (dev->IsRecording() && rec) {
                dev->MarkReferencedView(rec);
                if (rec->hasUavCounter && pInitialCounts && pInitialCounts[i] != 0xFFFFFFFFu) {
                    SnapshotUavCounterInitialState(*dev, rec);
                }
            }
        }
        if (dev->IsRecording()) {
            d3d11_rdc::WriteCSSetUnorderedAccessViews(dev->activeCap.cmdStream, dev->immediateContextId,
                                                      startSlot, count, ids, pInitialCounts);
        }
    }

    dev->origFuncs.pfnCsSetUnorderedAccessViews(hDev, startSlot, numViews, phUavs, pInitialCounts);
}

VOID APIENTRY Hook_SoSetTargets(D3D10DDI_HDEVICE hDev, UINT numBuffers, UINT clearTargets,
                                const D3D10DDI_HRESOURCE* phBuffers, const UINT* pOffsets) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        const UINT count = std::min<UINT>(numBuffers, D3D11PipelineStateSnapshot::kNumSO);
        ResourceId ids[D3D11PipelineStateSnapshot::kNumSO] = {};
        uint32_t offsets[D3D11PipelineStateSnapshot::kNumSO] = {};

        ScopedCtxLock lock(&dev->ctxLock);
        for (UINT i = 0; i < count; ++i) {
            auto rec = phBuffers ? dev->FindResource(phBuffers[i].pDrvPrivate) : nullptr;
            ids[i]     = rec ? rec->id : kNullResourceId;
            offsets[i] = pOffsets ? pOffsets[i] : 0u;
            dev->liveState.so.buffers[i] = ids[i];
            dev->liveState.so.offsets[i] = offsets[i];
            if (rec) rec->hasContents = true;
            if (dev->IsRecording() && rec) dev->MarkReferencedResource(rec);
        }
        for (UINT i = count; i < std::min<UINT>(count + clearTargets, D3D11PipelineStateSnapshot::kNumSO); ++i) {
            dev->liveState.so.buffers[i] = kNullResourceId;
            dev->liveState.so.offsets[i] = 0;
        }
        if (dev->IsRecording()) {
            d3d11_rdc::WriteSOSetTargets(dev->activeCap.cmdStream, dev->immediateContextId,
                                         count, ids, offsets);
        }
    }

    dev->origFuncs.pfnSoSetTargets(hDev, numBuffers, clearTargets, phBuffers, pOffsets);
}

VOID APIENTRY Hook_SetRenderTargets(D3D10DDI_HDEVICE hDev,
                                    const D3D10DDI_HRENDERTARGETVIEW* phRtvs,
                                    UINT numRtvs, UINT clearSlots,
                                    D3D10DDI_HDEPTHSTENCILVIEW hDsv,
                                    const D3D11DDI_HUNORDEREDACCESSVIEW* phUavs,
                                    const UINT* pUavInitialCounts,
                                    UINT uavStartSlot, UINT numUavs,
                                    UINT uavRangeStart, UINT uavRangeSize) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        const UINT rtvCount = std::min<UINT>(numRtvs, D3D11PipelineStateSnapshot::kNumRTVs);
        ResourceId rtvIds[D3D11PipelineStateSnapshot::kNumRTVs] = {};
        ResourceId uavIds[D3D11PipelineStateSnapshot::kNumUAVs] = {};

        auto dsvRec = dev->FindView(hDsv.pDrvPrivate);
        ResourceId dsvId = dsvRec ? dsvRec->id : kNullResourceId;

        ScopedCtxLock lock(&dev->ctxLock);
        for (UINT i = 0; i < rtvCount; ++i) {
            auto rec = phRtvs ? dev->FindView(phRtvs[i].pDrvPrivate) : nullptr;
            rtvIds[i] = rec ? rec->id : kNullResourceId;
            dev->liveState.om.renderTargets[i] = rtvIds[i];
            if (rec && rec->resource) {
                rec->resource->hasContents = true;
                if (rec->resource->isSwapBufferCandidate) {
                    dev->lastSwapCandidate = rec->resource;
                }
            }
            if (dev->IsRecording() && rec) dev->MarkReferencedView(rec);
        }
        for (UINT i = rtvCount; i < std::min<UINT>(rtvCount + clearSlots, D3D11PipelineStateSnapshot::kNumRTVs); ++i) {
            dev->liveState.om.renderTargets[i] = kNullResourceId;
        }
        dev->liveState.om.depthView = dsvId;
        if (dsvRec && dsvRec->resource) dsvRec->resource->hasContents = true;
        if (dev->IsRecording() && dsvRec) dev->MarkReferencedView(dsvRec);

        const bool hasUavUpdate = (numUavs > 0 || uavRangeSize > 0);
        if (hasUavUpdate) {
            const UINT rangeEnd = std::min<UINT>(uavRangeStart + uavRangeSize, D3D11PipelineStateSnapshot::kNumUAVs);
            for (UINT i = uavRangeStart; i < rangeEnd; ++i) {
                dev->liveState.om.uavs[i] = kNullResourceId;
            }
            const UINT uavCount = std::min<UINT>(numUavs, D3D11PipelineStateSnapshot::kNumUAVs - uavStartSlot);
            for (UINT i = 0; i < uavCount; ++i) {
                auto rec = phUavs ? dev->FindView(phUavs[i].pDrvPrivate) : nullptr;
                uavIds[i] = rec ? rec->id : kNullResourceId;
                dev->liveState.om.uavs[uavStartSlot + i] = uavIds[i];
                if (rec && rec->resource) rec->resource->hasContents = true;
                if (dev->IsRecording() && rec) {
                    dev->MarkReferencedView(rec);
                    if (rec->hasUavCounter && pUavInitialCounts && pUavInitialCounts[i] != 0xFFFFFFFFu) {
                        SnapshotUavCounterInitialState(*dev, rec);
                    }
                }
            }
            dev->liveState.om.uavStartSlot = (numUavs > 0) ? uavStartSlot : D3D11PipelineStateSnapshot::kNumRTVs;

            if (dev->IsRecording()) {
                d3d11_rdc::WriteOMSetRenderTargetsAndUAVs(
                    dev->activeCap.cmdStream, dev->immediateContextId,
                    rtvCount, rtvIds, dsvId,
                    uavStartSlot, uavCount, uavIds, pUavInitialCounts);
            }
        } else {
            dev->liveState.om.uavStartSlot = D3D11PipelineStateSnapshot::kNumRTVs;
            if (dev->IsRecording()) {
                d3d11_rdc::WriteOMSetRenderTargets(
                    dev->activeCap.cmdStream, dev->immediateContextId,
                    rtvCount, rtvIds, dsvId);
            }
        }
    }

    dev->origFuncs.pfnSetRenderTargets(hDev, phRtvs, numRtvs, clearSlots, hDsv,
                                       phUavs, pUavInitialCounts,
                                       uavStartSlot, numUavs, uavRangeStart, uavRangeSize);
}

VOID APIENTRY Hook_SetBlendState(D3D10DDI_HDEVICE hDev, D3D10DDI_HBLENDSTATE hState,
                                 const FLOAT blendFactor[4], UINT sampleMask) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto rec = dev->FindBlendState(hState.pDrvPrivate);
        ResourceId id = rec ? rec->id : kNullResourceId;
        static constexpr float kDefaultFactor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        const float* bf = blendFactor ? blendFactor : kDefaultFactor;

        ScopedCtxLock lock(&dev->ctxLock);
        dev->liveState.om.blendState = id;
        std::memcpy(dev->liveState.om.blendFactor, bf, sizeof(dev->liveState.om.blendFactor));
        dev->liveState.om.sampleMask = sampleMask;
        if (dev->IsRecording()) {
            if (rec) dev->MarkReferencedBlendState(rec);
            d3d11_rdc::WriteOMSetBlendState(dev->activeCap.cmdStream, dev->immediateContextId,
                                            id, bf, sampleMask);
        }
    }

    dev->origFuncs.pfnSetBlendState(hDev, hState, blendFactor, sampleMask);
}

VOID APIENTRY Hook_SetDepthStencilState(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILSTATE hState,
                                        UINT stencilRef) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto rec = dev->FindDepthState(hState.pDrvPrivate);
        ResourceId id = rec ? rec->id : kNullResourceId;
        ScopedCtxLock lock(&dev->ctxLock);
        dev->liveState.om.depthStencilState = id;
        dev->liveState.om.stencRef          = stencilRef;
        if (dev->IsRecording()) {
            if (rec) dev->MarkReferencedDepthState(rec);
            d3d11_rdc::WriteOMSetDepthStencilState(dev->activeCap.cmdStream, dev->immediateContextId,
                                                   id, stencilRef);
        }
    }

    dev->origFuncs.pfnSetDepthStencilState(hDev, hState, stencilRef);
}

VOID APIENTRY Hook_SetRasterizerState(D3D10DDI_HDEVICE hDev, D3D10DDI_HRASTERIZERSTATE hState) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto rec = dev->FindRastState(hState.pDrvPrivate);
        ResourceId id = rec ? rec->id : kNullResourceId;
        ScopedCtxLock lock(&dev->ctxLock);
        dev->liveState.rs.state = id;
        if (dev->IsRecording()) {
            if (rec) dev->MarkReferencedRastState(rec);
            d3d11_rdc::WriteRSSetState(dev->activeCap.cmdStream, dev->immediateContextId, id);
        }
    }

    dev->origFuncs.pfnSetRasterizerState(hDev, hState);
}

VOID APIENTRY Hook_SetViewports(D3D10DDI_HDEVICE hDev, UINT numViewports, UINT clearViewports,
                                const D3D10_DDI_VIEWPORT* pViewports) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        const UINT count = std::min<UINT>(numViewports, D3D11PipelineStateSnapshot::kNumViewports);
        D3D11_VIEWPORT vps[D3D11PipelineStateSnapshot::kNumViewports] = {};
        for (UINT i = 0; i < count; ++i) {
            vps[i] = ddi_conv::ToD3D11Viewport(pViewports[i]);
        }
        ScopedCtxLock lock(&dev->ctxLock);
        dev->liveState.rs.numViews = count;
        for (UINT i = 0; i < count; ++i) dev->liveState.rs.viewports[i] = vps[i];
        for (UINT i = count; i < std::min<UINT>(count + clearViewports, D3D11PipelineStateSnapshot::kNumViewports); ++i) {
            dev->liveState.rs.viewports[i] = {};
        }
        if (dev->IsRecording()) {
            d3d11_rdc::WriteRSSetViewports(dev->activeCap.cmdStream, dev->immediateContextId, count, vps);
        }
    }

    dev->origFuncs.pfnSetViewports(hDev, numViewports, clearViewports, pViewports);
}

VOID APIENTRY Hook_SetScissorRects(D3D10DDI_HDEVICE hDev, UINT numRects, UINT clearRects,
                                   const D3D10_DDI_RECT* pRects) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        const UINT count = std::min<UINT>(numRects, D3D11PipelineStateSnapshot::kNumViewports);
        ScopedCtxLock lock(&dev->ctxLock);
        dev->liveState.rs.numScissors = count;
        for (UINT i = 0; i < count; ++i) dev->liveState.rs.scissors[i] = pRects[i];
        for (UINT i = count; i < std::min<UINT>(count + clearRects, D3D11PipelineStateSnapshot::kNumViewports); ++i) {
            dev->liveState.rs.scissors[i] = {};
        }
        if (dev->IsRecording()) {
            d3d11_rdc::WriteRSSetScissorRects(dev->activeCap.cmdStream, dev->immediateContextId, count, pRects);
        }
    }

    dev->origFuncs.pfnSetScissorRects(hDev, numRects, clearRects, pRects);
}

// ============================================================================
// Draw & Dispatch Hooks
// ============================================================================

void PrepareBeforeDraw(DeviceContext& dev) {
    dev.hasCommandsSincePresent = true;
    // Detect if any currently bound RTV belongs to a SwapChain backbuffer candidate
    if (!dev.swapCandidateWrittenSincePresent) {
        AcquireSRWLockShared(&dev.objLock);
        for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumRTVs; ++i) {
            ResourceId rtvId = dev.liveState.om.renderTargets[i];
            if (rtvId == kNullResourceId) continue;
            auto it = dev.viewsById.find(rtvId);
            if (it != dev.viewsById.end() && it->second && it->second->resource &&
                it->second->resource->isSwapBufferCandidate) {
                dev.lastSwapCandidate = it->second->resource;
                dev.swapCandidateWrittenSincePresent = true;
                break;
            }
        }
        ReleaseSRWLockShared(&dev.objLock);
    }
    dev.EnsureBoundInputLayoutResolved();
    if (dev.IsRecording()) {
        EnsureBoundWriteTargetsSnapshotted(dev, false);
    }
}

VOID APIENTRY Hook_Draw(D3D10DDI_HDEVICE hDev, UINT vertexCount, UINT startVertex) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        ScopedCtxLock lock(&dev->ctxLock);
        PrepareBeforeDraw(*dev);
        if (dev->IsRecording()) {
            d3d11_rdc::WriteDraw(dev->activeCap.cmdStream, dev->immediateContextId, vertexCount, startVertex);
        }
    }

    dev->origFuncs.pfnDraw(hDev, vertexCount, startVertex);
}

VOID APIENTRY Hook_DrawIndexed(D3D10DDI_HDEVICE hDev, UINT indexCount, UINT startIndex, INT baseVertex) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        ScopedCtxLock lock(&dev->ctxLock);
        PrepareBeforeDraw(*dev);
        if (dev->IsRecording()) {
            d3d11_rdc::WriteDrawIndexed(dev->activeCap.cmdStream, dev->immediateContextId,
                                        indexCount, startIndex, baseVertex);
        }
    }

    dev->origFuncs.pfnDrawIndexed(hDev, indexCount, startIndex, baseVertex);
}

VOID APIENTRY Hook_DrawInstanced(D3D10DDI_HDEVICE hDev, UINT vtxPerInst, UINT instCount,
                                 UINT startVtx, UINT startInst) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        ScopedCtxLock lock(&dev->ctxLock);
        PrepareBeforeDraw(*dev);
        if (dev->IsRecording()) {
            d3d11_rdc::WriteDrawInstanced(dev->activeCap.cmdStream, dev->immediateContextId,
                                          vtxPerInst, instCount, startVtx, startInst);
        }
    }

    dev->origFuncs.pfnDrawInstanced(hDev, vtxPerInst, instCount, startVtx, startInst);
}

VOID APIENTRY Hook_DrawIndexedInstanced(D3D10DDI_HDEVICE hDev, UINT idxPerInst, UINT instCount,
                                        UINT startIdx, INT baseVtx, UINT startInst) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        ScopedCtxLock lock(&dev->ctxLock);
        PrepareBeforeDraw(*dev);
        if (dev->IsRecording()) {
            d3d11_rdc::WriteDrawIndexedInstanced(dev->activeCap.cmdStream, dev->immediateContextId,
                                                 idxPerInst, instCount, startIdx, baseVtx, startInst);
        }
    }

    dev->origFuncs.pfnDrawIndexedInstanced(hDev, idxPerInst, instCount, startIdx, baseVtx, startInst);
}

VOID APIENTRY Hook_DrawAuto(D3D10DDI_HDEVICE hDev) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        ScopedCtxLock lock(&dev->ctxLock);
        PrepareBeforeDraw(*dev);
        if (dev->IsRecording()) {
            d3d11_rdc::WriteDrawAuto(dev->activeCap.cmdStream, dev->immediateContextId);
        }
    }

    dev->origFuncs.pfnDrawAuto(hDev);
}

VOID APIENTRY Hook_DrawInstancedIndirect(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hArgs, UINT offset) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto argsRec = dev->FindResource(hArgs.pDrvPrivate);
        ScopedCtxLock lock(&dev->ctxLock);
        PrepareBeforeDraw(*dev);
        if (dev->IsRecording() && argsRec) {
            dev->MarkReferencedResource(argsRec);
            d3d11_rdc::WriteDrawInstancedIndirect(dev->activeCap.cmdStream, dev->immediateContextId,
                                                  argsRec->id, offset);
        }
    }

    dev->origFuncs.pfnDrawInstancedIndirect(hDev, hArgs, offset);
}

VOID APIENTRY Hook_DrawIndexedInstancedIndirect(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hArgs, UINT offset) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto argsRec = dev->FindResource(hArgs.pDrvPrivate);
        ScopedCtxLock lock(&dev->ctxLock);
        PrepareBeforeDraw(*dev);
        if (dev->IsRecording() && argsRec) {
            dev->MarkReferencedResource(argsRec);
            d3d11_rdc::WriteDrawIndexedInstancedIndirect(dev->activeCap.cmdStream, dev->immediateContextId,
                                                         argsRec->id, offset);
        }
    }

    dev->origFuncs.pfnDrawIndexedInstancedIndirect(hDev, hArgs, offset);
}

VOID APIENTRY Hook_Dispatch(D3D10DDI_HDEVICE hDev, UINT x, UINT y, UINT z) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        ScopedCtxLock lock(&dev->ctxLock);
        dev->hasCommandsSincePresent = true;
        if (dev->IsRecording()) {
            EnsureBoundWriteTargetsSnapshotted(*dev, true);
            d3d11_rdc::WriteDispatch(dev->activeCap.cmdStream, dev->immediateContextId, x, y, z);
        }
    }

    dev->origFuncs.pfnDispatch(hDev, x, y, z);
}

VOID APIENTRY Hook_DispatchIndirect(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hArgs, UINT offset) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto argsRec = dev->FindResource(hArgs.pDrvPrivate);
        ScopedCtxLock lock(&dev->ctxLock);
        if (dev->IsRecording() && argsRec) {
            EnsureBoundWriteTargetsSnapshotted(*dev, true);
            dev->MarkReferencedResource(argsRec);
            d3d11_rdc::WriteDispatchIndirect(dev->activeCap.cmdStream, dev->immediateContextId,
                                             argsRec->id, offset);
        }
    }

    dev->origFuncs.pfnDispatchIndirect(hDev, hArgs, offset);
}

// ============================================================================
// Clear, Copy, Resolve, GenMips, UpdateSubresource, Discard Hooks
// ============================================================================

VOID APIENTRY Hook_ClearRenderTargetView(D3D10DDI_HDEVICE hDev, D3D10DDI_HRENDERTARGETVIEW hRtv,
                                         FLOAT color[4]) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto rec = dev->FindView(hRtv.pDrvPrivate);
        if (rec && rec->resource) rec->resource->hasContents = true;
        ScopedCtxLock lock(&dev->ctxLock);
        dev->hasCommandsSincePresent = true;
        if (rec && rec->resource && rec->resource->isSwapBufferCandidate) {
            dev->lastSwapCandidate = rec->resource;
            dev->swapCandidateWrittenSincePresent = true;
        }
        if (dev->IsRecording() && rec) {
            EnsurePreWriteSnapshot(*dev, rec->resource);
            dev->MarkReferencedView(rec);
            d3d11_rdc::WriteClearRenderTargetView(dev->activeCap.cmdStream, dev->immediateContextId,
                                                  rec->id, color);
        }
    }

    dev->origFuncs.pfnClearRenderTargetView(hDev, hRtv, color);
}

VOID APIENTRY Hook_ClearDepthStencilView(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILVIEW hDsv,
                                         UINT clearFlags, FLOAT depth, UINT8 stencil) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto rec = dev->FindView(hDsv.pDrvPrivate);
        if (rec && rec->resource) rec->resource->hasContents = true;
        ScopedCtxLock lock(&dev->ctxLock);
        if (dev->IsRecording() && rec) {
            EnsurePreWriteSnapshot(*dev, rec->resource);
            dev->MarkReferencedView(rec);
            d3d11_rdc::WriteClearDepthStencilView(dev->activeCap.cmdStream, dev->immediateContextId,
                                                  rec->id, clearFlags, depth, stencil);
        }
    }

    dev->origFuncs.pfnClearDepthStencilView(hDev, hDsv, clearFlags, depth, stencil);
}

VOID APIENTRY Hook_ClearUavUint(D3D10DDI_HDEVICE hDev, D3D11DDI_HUNORDEREDACCESSVIEW hUav,
                                const UINT values[4]) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto rec = dev->FindView(hUav.pDrvPrivate);
        if (rec && rec->resource) rec->resource->hasContents = true;
        ScopedCtxLock lock(&dev->ctxLock);
        if (dev->IsRecording() && rec) {
            EnsurePreWriteSnapshot(*dev, rec->resource);
            dev->MarkReferencedView(rec);
            d3d11_rdc::WriteClearUnorderedAccessViewUint(dev->activeCap.cmdStream, dev->immediateContextId,
                                                         rec->id, values);
        }
    }

    dev->origFuncs.pfnClearUnorderedAccessViewUint(hDev, hUav, values);
}

VOID APIENTRY Hook_ClearUavFloat(D3D10DDI_HDEVICE hDev, D3D11DDI_HUNORDEREDACCESSVIEW hUav,
                                 const FLOAT values[4]) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto rec = dev->FindView(hUav.pDrvPrivate);
        if (rec && rec->resource) rec->resource->hasContents = true;
        ScopedCtxLock lock(&dev->ctxLock);
        if (dev->IsRecording() && rec) {
            EnsurePreWriteSnapshot(*dev, rec->resource);
            dev->MarkReferencedView(rec);
            d3d11_rdc::WriteClearUnorderedAccessViewFloat(dev->activeCap.cmdStream, dev->immediateContextId,
                                                          rec->id, values);
        }
    }

    dev->origFuncs.pfnClearUnorderedAccessViewFloat(hDev, hUav, values);
}

VOID APIENTRY Hook_ClearView(D3D10DDI_HDEVICE hDev, D3D11DDI_HANDLETYPE viewType, VOID* hView,
                             const FLOAT color[4], const D3D10_DDI_RECT* pRects, UINT numRects) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall && hView) {
        auto rec = dev->FindView(hView);
        if (rec && rec->resource) rec->resource->hasContents = true;
        ScopedCtxLock lock(&dev->ctxLock);
        if (dev->IsRecording() && rec) {
            EnsurePreWriteSnapshot(*dev, rec->resource);
            dev->MarkReferencedView(rec);
            d3d11_rdc::WriteClearView(dev->activeCap.cmdStream, dev->immediateContextId,
                                      rec->id, color, pRects, numRects);
        }
    }

    dev->origFuncs.pfnClearView(hDev, viewType, hView, color, pRects, numRects);
}

VOID APIENTRY Hook_ResourceCopy(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hDst, D3D10DDI_HRESOURCE hSrc) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto dst = dev->FindResource(hDst.pDrvPrivate);
        auto src = dev->FindResource(hSrc.pDrvPrivate);

        // Windows 11 MSHybrid FlipEx: dxgi.dll copies dGPU BIND_PRESENT backbuffer -> cross-adapter OpenResource
        if (!dev->seenRealDxgiPresent && dst && src &&
            dst->createdViaOpen && src->isSwapBufferCandidate && !src->createdViaOpen &&
            IsCalledFromDxgiDll()) {
            if (!dev->seenCrossAdapterCopyPresent) {
                dev->seenCrossAdapterCopyPresent = true;
                rd_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(), 2, "ddi11cap",
                                 "MSHybrid cross-adapter Present detected via ResourceCopy (src=%llu -> dst=%llu)",
                                 static_cast<unsigned long long>(src->id),
                                 static_cast<unsigned long long>(dst->id));
            }
            OnBeforeRealPresent(*dev, src->drvPrivate, DXGI_DDI_FLIP_INTERVAL_ONE, 0);
            dev->origFuncs.pfnResourceCopy(hDev, hDst, hSrc);
            OnAfterRealPresent(*dev);
            return;
        }

        if (dst) dst->hasContents = true;
        if (dst && src) {
            InheritOpenedResourceDesc(*dst, *src);
            InheritOpenedResourceDesc(*src, *dst);
        }
        ScopedCtxLock lock(&dev->ctxLock);
        dev->hasCommandsSincePresent = true;
        if (dst && dst->isSwapBufferCandidate && !dst->createdViaOpen) {
            dev->lastSwapCandidate = dst;
            dev->swapCandidateWrittenSincePresent = true;
        }
        if (dev->IsRecording() && dst && src) {
            EnsurePreWriteSnapshot(*dev, dst);
            dev->MarkReferencedResource(dst);
            dev->MarkReferencedResource(src);
            d3d11_rdc::WriteCopyResource(dev->activeCap.cmdStream, dev->immediateContextId, dst->id, src->id);
        }
    }

    dev->origFuncs.pfnResourceCopy(hDev, hDst, hSrc);
}

VOID APIENTRY Hook_ResourceCopyRegion(D3D10DDI_HDEVICE hDev,
                                      D3D10DDI_HRESOURCE hDst, UINT dstSub,
                                      UINT dstX, UINT dstY, UINT dstZ,
                                      D3D10DDI_HRESOURCE hSrc, UINT srcSub,
                                      const D3D10_DDI_BOX* pSrcBox, UINT copyFlags) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto dst = dev->FindResource(hDst.pDrvPrivate);
        auto src = dev->FindResource(hSrc.pDrvPrivate);

        // Windows 11 MSHybrid FlipEx: dxgi.dll copies dGPU BIND_PRESENT backbuffer -> cross-adapter OpenResource
        if (!dev->seenRealDxgiPresent && dst && src &&
            dst->createdViaOpen && src->isSwapBufferCandidate && !src->createdViaOpen &&
            IsCalledFromDxgiDll()) {
            if (!dev->seenCrossAdapterCopyPresent) {
                dev->seenCrossAdapterCopyPresent = true;
                rd_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(), 2, "ddi11cap",
                                 "MSHybrid cross-adapter Present detected via ResourceCopyRegion (src=%llu -> dst=%llu)",
                                 static_cast<unsigned long long>(src->id),
                                 static_cast<unsigned long long>(dst->id));
            }
            OnBeforeRealPresent(*dev, src->drvPrivate, DXGI_DDI_FLIP_INTERVAL_ONE, 0);
            dev->origFuncs.pfnResourceCopyRegion(hDev, hDst, dstSub, dstX, dstY, dstZ,
                                                 hSrc, srcSub, pSrcBox, copyFlags);
            OnAfterRealPresent(*dev);
            return;
        }

        if (dst) dst->hasContents = true;
        if (dst && src) {
            InheritOpenedResourceDesc(*dst, *src);
            InheritOpenedResourceDesc(*src, *dst);
        }
        ScopedCtxLock lock(&dev->ctxLock);
        dev->hasCommandsSincePresent = true;
        if (dst && dst->isSwapBufferCandidate && !dst->createdViaOpen) {
            dev->lastSwapCandidate = dst;
            dev->swapCandidateWrittenSincePresent = true;
        }
        if (dev->IsRecording() && dst && src) {
            EnsurePreWriteSnapshot(*dev, dst);
            dev->MarkReferencedResource(dst);
            dev->MarkReferencedResource(src);
            D3D11_BOX box = {};
            const D3D11_BOX* pBox = nullptr;
            if (pSrcBox) {
                box  = ddi_conv::ToD3D11Box(*pSrcBox);
                pBox = &box;
            }
            if (copyFlags != 0) {
                d3d11_rdc::WriteCopySubresourceRegion1(dev->activeCap.cmdStream, dev->immediateContextId,
                                                       dst->id, dstSub, dstX, dstY, dstZ,
                                                       src->id, srcSub, pBox, copyFlags);
            } else {
                d3d11_rdc::WriteCopySubresourceRegion(dev->activeCap.cmdStream, dev->immediateContextId,
                                                      dst->id, dstSub, dstX, dstY, dstZ,
                                                      src->id, srcSub, pBox);
            }
        }
    }

    dev->origFuncs.pfnResourceCopyRegion(hDev, hDst, dstSub, dstX, dstY, dstZ,
                                         hSrc, srcSub, pSrcBox, copyFlags);
}

VOID APIENTRY Hook_CopyStructureCount(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hDstBuf,
                                      UINT dstOffset, D3D11DDI_HUNORDEREDACCESSVIEW hSrcUav) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto dst = dev->FindResource(hDstBuf.pDrvPrivate);
        auto uav = dev->FindView(hSrcUav.pDrvPrivate);
        if (dst) dst->hasContents = true;
        ScopedCtxLock lock(&dev->ctxLock);
        if (dev->IsRecording() && dst && uav) {
            EnsurePreWriteSnapshot(*dev, dst);
            SnapshotUavCounterInitialState(*dev, uav);
            dev->MarkReferencedResource(dst);
            dev->MarkReferencedView(uav);
            d3d11_rdc::WriteCopyStructureCount(dev->activeCap.cmdStream, dev->immediateContextId,
                                               dst->id, dstOffset, uav->id);
        }
    }

    dev->origFuncs.pfnCopyStructureCount(hDev, hDstBuf, dstOffset, hSrcUav);
}

VOID APIENTRY Hook_ResourceResolveSubresource(D3D10DDI_HDEVICE hDev,
                                              D3D10DDI_HRESOURCE hDst, UINT dstSub,
                                              D3D10DDI_HRESOURCE hSrc, UINT srcSub,
                                              DXGI_FORMAT fmt) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto dst = dev->FindResource(hDst.pDrvPrivate);
        auto src = dev->FindResource(hSrc.pDrvPrivate);
        if (dst) dst->hasContents = true;
        ScopedCtxLock lock(&dev->ctxLock);
        dev->hasCommandsSincePresent = true;
        if (dst && dst->isSwapBufferCandidate) {
            dev->lastSwapCandidate = dst;
            dev->swapCandidateWrittenSincePresent = true;
        }
        if (dev->IsRecording() && dst && src) {
            EnsurePreWriteSnapshot(*dev, dst);
            dev->MarkReferencedResource(dst);
            dev->MarkReferencedResource(src);
            d3d11_rdc::WriteResolveSubresource(dev->activeCap.cmdStream, dev->immediateContextId,
                                               dst->id, dstSub, src->id, srcSub, fmt);
        }
    }

    dev->origFuncs.pfnResourceResolveSubresource(hDev, hDst, dstSub, hSrc, srcSub, fmt);
}

VOID APIENTRY Hook_GenMips(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADERRESOURCEVIEW hSrv) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto srv = dev->FindView(hSrv.pDrvPrivate);
        if (srv && srv->resource) srv->resource->hasContents = true;
        ScopedCtxLock lock(&dev->ctxLock);
        if (dev->IsRecording() && srv) {
            EnsurePreWriteSnapshot(*dev, srv->resource);
            dev->MarkReferencedView(srv);
            d3d11_rdc::WriteGenerateMips(dev->activeCap.cmdStream, dev->immediateContextId, srv->id);
        }
    }

    dev->origFuncs.pfnGenMips(hDev, hSrv);
}

void HandleUpdateSubresourceCommon(DeviceContext& dev,
                                   PFND3D11_1DDI_RESOURCEUPDATESUBRESOURCEUP origPfn,
                                   D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hDst,
                                   UINT dstSub, const D3D10_DDI_BOX* pDstBox,
                                   const VOID* pSysMemUP, UINT rowPitch, UINT depthPitch,
                                   UINT copyFlags) {
    if (!tls_inInternalDdiCall) {
        auto dst = dev.FindResource(hDst.pDrvPrivate);
        if (dst) {
            dst->hasContents = true;
            ScopedCtxLock lock(&dev.ctxLock);
            if (dev.IsRecording()) {
                EnsurePreWriteSnapshot(dev, dst);
                dev.MarkReferencedResource(dst);

                std::vector<uint8_t> packed;
                uint32_t tightRow = 0, tightSlice = 0;
                if (PackUpdateSubresourceData(*dst, dstSub, pDstBox, pSysMemUP, rowPitch, depthPitch,
                                              packed, tightRow, tightSlice)) {
                    D3D11_BOX box = {};
                    const D3D11_BOX* pBox = nullptr;
                    if (pDstBox) {
                        box  = ddi_conv::ToD3D11Box(*pDstBox);
                        pBox = &box;
                    }
                    if (copyFlags != 0) {
                        d3d11_rdc::WriteUpdateSubresource1(dev.activeCap.cmdStream, dev.immediateContextId,
                                                           dst->id, dstSub, pBox,
                                                           packed.data(), static_cast<uint32_t>(packed.size()),
                                                           tightRow, tightSlice, copyFlags);
                    } else {
                        d3d11_rdc::WriteUpdateSubresource(dev.activeCap.cmdStream, dev.immediateContextId,
                                                          dst->id, dstSub, pBox,
                                                          packed.data(), static_cast<uint32_t>(packed.size()),
                                                          tightRow, tightSlice);
                    }
                }
            }
        }
    }

    origPfn(hDev, hDst, dstSub, pDstBox, pSysMemUP, rowPitch, depthPitch, copyFlags);
}

VOID APIENTRY Hook_ResourceUpdateSubresourceUP(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hDst,
                                               UINT dstSub, const D3D10_DDI_BOX* pDstBox,
                                               const VOID* pSysMemUP, UINT rowPitch, UINT depthPitch,
                                               UINT copyFlags) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    HandleUpdateSubresourceCommon(*dev, dev->origFuncs.pfnResourceUpdateSubresourceUP,
                                  hDev, hDst, dstSub, pDstBox, pSysMemUP, rowPitch, depthPitch, copyFlags);
}

VOID APIENTRY Hook_DefaultCBUpdateSubresourceUP(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hDst,
                                                UINT dstSub, const D3D10_DDI_BOX* pDstBox,
                                                const VOID* pSysMemUP, UINT rowPitch, UINT depthPitch,
                                                UINT copyFlags) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    HandleUpdateSubresourceCommon(*dev, dev->origFuncs.pfnDefaultConstantBufferUpdateSubresourceUP,
                                  hDev, hDst, dstSub, pDstBox, pSysMemUP, rowPitch, depthPitch, copyFlags);
}

VOID APIENTRY Hook_Discard(D3D10DDI_HDEVICE hDev, D3D11DDI_HANDLETYPE handleType, VOID* hObj,
                           const D3D10_DDI_RECT* pRects, UINT numRects) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall && hObj) {
        ScopedCtxLock lock(&dev->ctxLock);
        if (dev->IsRecording()) {
            if (handleType == D3D10DDI_HT_RESOURCE) {
                auto res = dev->FindResource(hObj);
                if (res) {
                    EnsurePreWriteSnapshot(*dev, res);
                    dev->MarkReferencedResource(res);
                    d3d11_rdc::WriteDiscardResource(dev->activeCap.cmdStream, dev->immediateContextId, res->id);
                }
            } else {
                auto v = dev->FindView(hObj);
                if (v) {
                    EnsurePreWriteSnapshot(*dev, v->resource);
                    dev->MarkReferencedView(v);
                    if (pRects && numRects > 0) {
                        d3d11_rdc::WriteDiscardView1(dev->activeCap.cmdStream, dev->immediateContextId,
                                                     v->id, pRects, numRects);
                    } else {
                        d3d11_rdc::WriteDiscardView(dev->activeCap.cmdStream, dev->immediateContextId, v->id);
                    }
                }
            }
        }
    }

    dev->origFuncs.pfnDiscard(hDev, handleType, hObj, pRects, numRects);
}

// ============================================================================
// Dynamic / Staging Map & Unmap Hooks (Shadow-Buffer Diffing During Capture)
// ============================================================================

uint32_t ComputeMappedSubresourceSize(const ResourceRecord& res, UINT subresource,
                                      const D3D10DDI_MAPPED_SUBRESOURCE& mapped) {
    if (res.dimension == D3D10DDIRESOURCE_BUFFER || res.dimension == D3D11DDIRESOURCE_BUFFEREX) {
        return res.bufDesc.ByteWidth;
    }

    const uint32_t mips = std::max<uint32_t>(res.mipLevels, 1u);
    const uint32_t mip  = subresource % mips;
    uint32_t h = 1, d = 1;
    if (!res.mipInfos.empty()) {
        const size_t idx = std::min<size_t>(mip, res.mipInfos.size() - 1);
        h = std::max<uint32_t>(res.mipInfos[idx].TexelHeight, 1u);
        d = std::max<uint32_t>(res.mipInfos[idx].TexelDepth, 1u);
    }

    uint32_t numRows = h;
    if (IsDxgiBlockFormat(res.format)) {
        numRows = std::max<uint32_t>((h + 3u) / 4u, 1u);
    } else if (IsDxgiYuvPlanarFormat(res.format)) {
        numRows = GetDxgiYuvNumRows(res.format, h);
    }

    if (res.dimension == D3D10DDIRESOURCE_TEXTURE1D) {
        return GetDxgiRowPitch(res.tex1DDesc.Width >> mip, res.format, 0);
    }
    if (res.dimension == D3D10DDIRESOURCE_TEXTURE3D) {
        return mapped.DepthPitch * d;
    }
    return mapped.RowPitch * numRows;
}

void HandleMapCommon(DeviceContext& dev, PFND3D10DDI_RESOURCEMAP origMap,
                     D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, UINT subresource,
                     D3D10_DDI_MAP mapType, UINT mapFlags, D3D10DDI_MAPPED_SUBRESOURCE* pMapped) {
    if (tls_inInternalDdiCall) {
        origMap(hDev, hRes, subresource, mapType, mapFlags, pMapped);
        return;
    }

    auto res = dev.FindResource(hRes.pDrvPrivate);
    const bool isWrite = (mapType != D3D10_DDI_MAP_READ);

    if (res && isWrite) {
        res->hasContents = true;
        ScopedCtxLock lock(&dev.ctxLock);
        if (dev.IsRecording()) {
            // Snapshot pre-frame GPU contents BEFORE Map modifies the buffer/texture!
            EnsurePreWriteSnapshot(dev, res);
        }
    }

    origMap(hDev, hRes, subresource, mapType, mapFlags, pMapped);

    if (!res || !pMapped || !pMapped->pData || !isWrite) {
        return;
    }

    ScopedCtxLock lock(&dev.ctxLock);
    if (!dev.IsRecording()) {
        return;
    }

    dev.MarkReferencedResource(res);
    const D3D11_MAP apiMap = ddi_conv::ToD3D11Map(mapType);
    const uint32_t mapSize = ComputeMappedSubresourceSize(*res, subresource, *pMapped);

    ActiveMapInfo info = {};
    info.resourceId     = res->id;
    info.subresource    = subresource;
    info.mapType        = apiMap;
    info.mapFlags       = mapFlags;
    info.mappedPtr      = pMapped->pData; // Real NVIDIA GPU/staging CPU VA
    info.rowPitch       = pMapped->RowPitch;
    info.depthPitch     = pMapped->DepthPitch;
    info.subresByteSize = mapSize;

    const bool isBuffer =
        (res->dimension == D3D10DDIRESOURCE_BUFFER || res->dimension == D3D11DDIRESOURCE_BUFFEREX);

    // Use a fast cached system-memory shadow buffer for CPU-write maps during the captured frame.
    // This completely avoids write-combined read stalls and guarantees exact WRITE_NO_OVERWRITE diffs.
    if (mapSize > 0 && mapSize <= (128u * 1024u * 1024u)) {
        info.preMapSnapshot.resize(mapSize, 0);

        if (apiMap == D3D11_MAP_WRITE_NO_OVERWRITE || apiMap == D3D11_MAP_WRITE || apiMap == D3D11_MAP_READ_WRITE) {
            if (isBuffer) {
                if (res->cpuShadow.size() == mapSize) {
                    std::memcpy(info.preMapSnapshot.data(), res->cpuShadow.data(), mapSize);
                } else {
                    auto itInit = dev.activeCap.initialResources.find(res->id);
                    if (itInit != dev.activeCap.initialResources.end() &&
                        itInit->second.valid && itInit->second.bufferBytes.size() == mapSize) {
                        std::memcpy(info.preMapSnapshot.data(), itInit->second.bufferBytes.data(), mapSize);
                        res->cpuShadow = info.preMapSnapshot;
                    } else if (res->usage == D3D11_USAGE_STAGING) {
                        SafeMemcpy(info.preMapSnapshot.data(), pMapped->pData, mapSize);
                    }
                }
            } else if (res->usage == D3D11_USAGE_STAGING) {
                SafeMemcpy(info.preMapSnapshot.data(), pMapped->pData, mapSize);
            }
        }

        // Allocate the shadow buffer the app will write into (stored in res->cpuShadow for buffers,
        // or inside ActiveMapInfo via swap — store app write buffer separately to diff cleanly!).
        // Keep preMapSnapshot as the BEFORE image; give the app a fresh buffer initialized from preMapSnapshot.
        if (isBuffer) {
            res->cpuShadow = info.preMapSnapshot;
            pMapped->pData = res->cpuShadow.data();
        }
    }

    d3d11_rdc::WriteMap(dev.activeCap.cmdStream, dev.immediateContextId,
                        res->id, subresource, apiMap, mapFlags);
    info.recordedMapChunk = true;

    dev.activeMaps[MakeMapKey(hRes.pDrvPrivate, subresource)] = std::move(info);
}

void HandleUnmapCommon(DeviceContext& dev, PFND3D10DDI_RESOURCEUNMAP origUnmap,
                       D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, UINT subresource) {
    if (tls_inInternalDdiCall) {
        origUnmap(hDev, hRes, subresource);
        return;
    }

    auto res = dev.FindResource(hRes.pDrvPrivate);
    {
        ScopedCtxLock lock(&dev.ctxLock);
        const uint64_t key = MakeMapKey(hRes.pDrvPrivate, subresource);
        auto it = dev.activeMaps.find(key);
        if (it != dev.activeMaps.end()) {
            ActiveMapInfo info = std::move(it->second);
            dev.activeMaps.erase(it);

            const bool isBuffer =
                res && (res->dimension == D3D10DDIRESOURCE_BUFFER || res->dimension == D3D11DDIRESOURCE_BUFFEREX);

            if (isBuffer && info.mappedPtr && info.subresByteSize > 0 &&
                res->cpuShadow.size() == info.subresByteSize) {
                uint32_t diffStart = 0;
                uint32_t diffEnd   = info.subresByteSize;

                if (info.mapType == D3D11_MAP_WRITE_NO_OVERWRITE ||
                    info.mapType == D3D11_MAP_WRITE ||
                    info.mapType == D3D11_MAP_READ_WRITE) {
                    const uint8_t* prev = info.preMapSnapshot.data();
                    const uint8_t* cur  = res->cpuShadow.data();
                    uint32_t first = 0;
                    while (first < info.subresByteSize && prev[first] == cur[first]) {
                        ++first;
                    }
                    uint32_t last = info.subresByteSize;
                    while (last > first && prev[last - 1] == cur[last - 1]) {
                        --last;
                    }
                    diffStart = first;
                    diffEnd   = last;
                }

                // Commit exact written bytes to real NVIDIA mapped GPU buffer BEFORE real Unmap!
                if (diffEnd > diffStart) {
                    SafeMemcpy(static_cast<uint8_t*>(info.mappedPtr) + diffStart,
                               res->cpuShadow.data() + diffStart,
                               diffEnd - diffStart);
                }

                if (dev.IsRecording() && info.recordedMapChunk) {
                    const void* dataPtr = (diffEnd > diffStart) ? (res->cpuShadow.data() + diffStart) : nullptr;
                    d3d11_rdc::WriteUnmap(dev.activeCap.cmdStream, dev.immediateContextId,
                                          info.resourceId, info.subresource,
                                          info.mapType, info.mapFlags,
                                          diffStart, diffEnd, dataPtr);
                }
            } else if (dev.IsRecording() && info.recordedMapChunk && res && info.mappedPtr && info.subresByteSize > 0) {
                // Non-buffer (dynamic/staging texture) map: RenderDuck's MapIntercept::CopyToD3D
                // expects tightly packed rows (app.RowPitch) and re-expands to replay d3d.RowPitch.
                std::vector<uint8_t> tightBuf;
                uint32_t tightRow = 0, tightSlice = 0;
                if (PackUpdateSubresourceData(*res, info.subresource, nullptr,
                                              info.mappedPtr, info.rowPitch, info.depthPitch,
                                              tightBuf, tightRow, tightSlice) && !tightBuf.empty()) {
                    d3d11_rdc::WriteUnmap(dev.activeCap.cmdStream, dev.immediateContextId,
                                          info.resourceId, info.subresource,
                                          info.mapType, info.mapFlags,
                                          0, static_cast<uint32_t>(tightBuf.size()), tightBuf.data());
                } else {
                    d3d11_rdc::WriteUnmap(dev.activeCap.cmdStream, dev.immediateContextId,
                                          info.resourceId, info.subresource,
                                          info.mapType, info.mapFlags,
                                          0, 0, nullptr);
                }
            } else if (dev.IsRecording() && info.recordedMapChunk) {
                d3d11_rdc::WriteUnmap(dev.activeCap.cmdStream, dev.immediateContextId,
                                      info.resourceId, info.subresource,
                                      info.mapType, info.mapFlags,
                                      0, 0, nullptr);
            }
        }
    }

    origUnmap(hDev, hRes, subresource);
}

#define DEFINE_MAP_HOOK(Name, Field) \
VOID APIENTRY Hook_##Name(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, UINT sub, \
                          D3D10_DDI_MAP mapType, UINT mapFlags, D3D10DDI_MAPPED_SUBRESOURCE* pMapped) { \
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate); \
    if (!dev) return; \
    HandleMapCommon(*dev, dev->origFuncs.Field, hDev, hRes, sub, mapType, mapFlags, pMapped); \
}

#define DEFINE_UNMAP_HOOK(Name, Field) \
VOID APIENTRY Hook_##Name(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, UINT sub) { \
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate); \
    if (!dev) return; \
    HandleUnmapCommon(*dev, dev->origFuncs.Field, hDev, hRes, sub); \
}

DEFINE_MAP_HOOK(ResourceMap,                     pfnResourceMap)
DEFINE_MAP_HOOK(DynamicResourceMapDiscard,       pfnDynamicResourceMapDiscard)
DEFINE_MAP_HOOK(DynamicIABufferMapDiscard,       pfnDynamicIABufferMapDiscard)
DEFINE_MAP_HOOK(DynamicIABufferMapNoOverwrite,   pfnDynamicIABufferMapNoOverwrite)
DEFINE_MAP_HOOK(DynamicCBMapDiscard,             pfnDynamicConstantBufferMapDiscard)
DEFINE_MAP_HOOK(DynamicCBMapNoOverwrite,         pfnDynamicConstantBufferMapNoOverwrite)
DEFINE_MAP_HOOK(StagingResourceMap,              pfnStagingResourceMap)

DEFINE_UNMAP_HOOK(ResourceUnmap,                 pfnResourceUnmap)
DEFINE_UNMAP_HOOK(DynamicResourceUnmap,          pfnDynamicResourceUnmap)
DEFINE_UNMAP_HOOK(DynamicIABufferUnmap,          pfnDynamicIABufferUnmap)
DEFINE_UNMAP_HOOK(DynamicCBUnmap,                pfnDynamicConstantBufferUnmap)
DEFINE_UNMAP_HOOK(StagingResourceUnmap,          pfnStagingResourceUnmap)

#undef DEFINE_MAP_HOOK
#undef DEFINE_UNMAP_HOOK

// ============================================================================
// Query, Predication, MinLOD, Flush, Relocation, DestroyDevice Hooks
// ============================================================================

VOID APIENTRY Hook_QueryBegin(D3D10DDI_HDEVICE hDev, D3D10DDI_HQUERY hQuery) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto rec = dev->FindQuery(hQuery.pDrvPrivate);
        if (rec) {
            ScopedCtxLock lock(&dev->ctxLock);
            if (dev->IsRecording()) {
                dev->MarkReferencedQuery(rec);
                d3d11_rdc::WriteBegin(dev->activeCap.cmdStream, dev->immediateContextId, rec->id);
            }
        }
    }

    dev->origFuncs.pfnQueryBegin(hDev, hQuery);
}

VOID APIENTRY Hook_QueryEnd(D3D10DDI_HDEVICE hDev, D3D10DDI_HQUERY hQuery) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto rec = dev->FindQuery(hQuery.pDrvPrivate);
        if (rec) {
            ScopedCtxLock lock(&dev->ctxLock);
            if (dev->IsRecording()) {
                dev->MarkReferencedQuery(rec);
                d3d11_rdc::WriteEnd(dev->activeCap.cmdStream, dev->immediateContextId, rec->id);
            }
        }
    }

    dev->origFuncs.pfnQueryEnd(hDev, hQuery);
}

VOID APIENTRY Hook_SetPredication(D3D10DDI_HDEVICE hDev, D3D10DDI_HQUERY hQuery, BOOL predValue) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto rec = dev->FindQuery(hQuery.pDrvPrivate);
        ResourceId id = rec ? rec->id : kNullResourceId;
        ScopedCtxLock lock(&dev->ctxLock);
        dev->liveState.predicate      = id;
        dev->liveState.predicateValue = predValue ? 1 : 0;
        if (dev->IsRecording()) {
            if (rec) dev->MarkReferencedQuery(rec);
            d3d11_rdc::WriteSetPredication(dev->activeCap.cmdStream, dev->immediateContextId,
                                           id, predValue != FALSE);
        }
    }

    dev->origFuncs.pfnSetPredication(hDev, hQuery, predValue);
}

VOID APIENTRY Hook_SetResourceMinLOD(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, FLOAT minLod) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (!tls_inInternalDdiCall) {
        auto rec = dev->FindResource(hRes.pDrvPrivate);
        ScopedCtxLock lock(&dev->ctxLock);
        if (dev->IsRecording() && rec) {
            dev->MarkReferencedResource(rec);
            d3d11_rdc::WriteSetResourceMinLOD(dev->activeCap.cmdStream, dev->immediateContextId,
                                              rec->id, minLod);
        }
    }

    dev->origFuncs.pfnSetResourceMinLOD(hDev, hRes, minLod);
}

// Fast lock-free check whether the current DDI Flush call originated inside dxgi.dll
// (used on Windows 11 MSHybrid/Optimus where dxgi.dll presents cross-adapter via Flush(0, 1)).
bool IsCalledFromDxgiDll() {
    static std::atomic<uintptr_t> sDxgiBase{ 0 };
    static std::atomic<uintptr_t> sDxgiEnd{ 0 };

    uintptr_t base = sDxgiBase.load(std::memory_order_acquire);
    uintptr_t end  = sDxgiEnd.load(std::memory_order_acquire);
    if (base == 0) {
        HMODULE hDxgi = GetModuleHandleW(L"dxgi.dll");
        if (!hDxgi) return false;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(hDxgi);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
            reinterpret_cast<const uint8_t*>(hDxgi) + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
        base = reinterpret_cast<uintptr_t>(hDxgi);
        end  = base + nt->OptionalHeader.SizeOfImage;
        sDxgiEnd.store(end, std::memory_order_relaxed);
        sDxgiBase.store(base, std::memory_order_release);
    }

    void* frames[16] = {};
    USHORT count = RtlCaptureStackBackTrace(0, 16, frames, nullptr);
    for (USHORT i = 0; i < count; ++i) {
        uintptr_t pc = reinterpret_cast<uintptr_t>(frames[i]);
        if (pc >= base && pc < end) {
            return true;
        }
    }
    return false;
}

BOOL APIENTRY Hook_Flush(D3D10DDI_HDEVICE hDev, UINT contextType, UINT flushFlags) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return TRUE;

    bool isDxgiHybridPresent = false;
    void* hybridSurfDrv = nullptr;
    if (!tls_inInternalDdiCall && !dev->seenRealDxgiPresent && !dev->seenCrossAdapterCopyPresent) {
        const bool fromDxgi = IsCalledFromDxgiDll();
        ScopedCtxLock lock(&dev->ctxLock);
        const bool swapFlushed =
            ((flushFlags & D3D11_1DDI_FLUSH_UNLESS_NO_COMMANDS) != 0) &&
            dev->swapCandidateWrittenSincePresent;
        if ((fromDxgi && (dev->hasCommandsSincePresent || dev->IsRecording())) || swapFlushed) {
            isDxgiHybridPresent = true;
            if (dev->lastSwapCandidate && !dev->lastSwapCandidate->createdViaOpen) {
                hybridSurfDrv = dev->lastSwapCandidate->drvPrivate;
            }
        }
    }

    if (isDxgiHybridPresent) {
        OnBeforeRealPresent(*dev, hybridSurfDrv, DXGI_DDI_FLIP_INTERVAL_ONE, 0);
        BOOL ret = dev->origFuncs.pfnFlush(hDev, contextType, flushFlags);
        OnAfterRealPresent(*dev);
        return ret;
    }

    if (!tls_inInternalDdiCall) {
        ScopedCtxLock lock(&dev->ctxLock);
        if (dev->IsRecording()) {
            d3d11_rdc::WriteFlush(dev->activeCap.cmdStream, dev->immediateContextId);
        }
    }

    return dev->origFuncs.pfnFlush(hDev, contextType, flushFlags);
}

VOID APIENTRY Hook_AcquireResource(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, HANDLE hSyncToken) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnAcquireResource(hDev, hRes, hSyncToken);
}

VOID APIENTRY Hook_ReleaseResource(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, HANDLE hSyncToken) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;
    dev->origFuncs.pfnReleaseResource(hDev, hRes, hSyncToken);
}

VOID APIENTRY Hook_RelocateDeviceFuncs(D3D10DDI_HDEVICE hDev, D3DWDDM2_6DDI_DEVICEFUNCS* pNewFuncs) {
    auto dev = DdiRegistry::Get().FindDevice(hDev.pDrvPrivate);
    if (!dev) return;

    // Give NVIDIA our persistent origFuncs table so NVIDIA never overwrites our runtime hooks
    if (dev->origFuncs.pfnRelocateDeviceFuncs) {
        dev->origFuncs.pfnRelocateDeviceFuncs(hDev, &dev->origFuncs);
    }
    if (pNewFuncs) {
        dev->pRuntimeFuncs = pNewFuncs;
        InstallDeviceHooks(*dev, pNewFuncs);
    }
}

VOID APIENTRY Hook_DestroyDevice(D3D10DDI_HDEVICE hDev) {
    auto dev = DdiRegistry::Get().UnregisterDevice(hDev.pDrvPrivate);
    if (!dev) return;

    if (dev->origFuncs.pfnDestroyDevice) {
        dev->origFuncs.pfnDestroyDevice(hDev);
    }
}

// ============================================================================
// DXGI 1.6.1 DDI Present & SwapChain Boundary Hooks
// ============================================================================

void OnBeforeRealPresent(DeviceContext& dev, void* hSurfaceDrv,
                         DXGI_DDI_FLIP_INTERVAL_TYPE flipInterval, UINT presentFlags) {
    auto presRes = hSurfaceDrv ? dev.FindResource(hSurfaceDrv) : nullptr;
    if (presRes && presRes->createdViaOpen && presRes->tex2DDesc.Width == 0) {
        presRes = nullptr;
    }
    {
        ScopedCtxLock lock(&dev.ctxLock);
        if (!presRes && dev.lastSwapCandidate && !dev.lastSwapCandidate->createdViaOpen) {
            presRes = dev.lastSwapCandidate;
        }
        if (presRes && !presRes->createdViaOpen) {
            presRes->isConfirmedSwapBuffer = true;
            dev.lastSwapCandidate = presRes;
        }
        dev.hasCommandsSincePresent = false;
        dev.swapCandidateWrittenSincePresent = false;

        if (dev.captureState != rd_drv::CAP_RECORDING) {
            return;
        }

        // Complete the captured frame BEFORE real Present discards/rotates backbuffer
        if (presRes) {
            dev.MarkReferencedResource(presRes);
            dev.activeCap.presentSwapBufferId = presRes->id;
        }
        dev.activeCap.presentSyncInterval = ddi_conv::FlipIntervalToSyncInterval(flipInterval);
        dev.activeCap.presentFlags        = presentFlags;

        SnapshotReadOnlyReferencedAtCaptureEnd(dev);

        dev.captureState = rd_drv::CAP_FLUSHING;
        CaptureIpcClient::Get().SetCaptureState(rd_drv::CAP_FLUSHING);

        const std::wstring outPath = CaptureIpcClient::Get().BuildCaptureFilePath(dev.activeCap.frameNumber);
        const bool ok = AssembleAndWriteRdcCapture(dev, outPath);

        dev.activeCap.Reset(0, 0);
        dev.captureState = rd_drv::CAP_IDLE;

        if (ok) {
            CaptureIpcClient::Get().RecordCaptureSaved(outPath);
        } else {
            CaptureIpcClient::Get().SetCaptureState(rd_drv::CAP_ERROR);
        }
    }
}

void OnAfterRealPresent(DeviceContext& dev) {
    ScopedCtxLock lock(&dev.ctxLock);
    ++dev.frameCounter;

    if (dev.captureState != rd_drv::CAP_IDLE) {
        return;
    }

    if (CaptureIpcClient::Get().PollTriggerOnPresent(dev.frameCounter)) {
        ++dev.captureEpoch;
        dev.activeCap.Reset(dev.captureEpoch, static_cast<uint32_t>(dev.frameCounter + 1));
        dev.activeCap.startState = dev.liveState;
        dev.MarkSnapshotReferenced(dev.activeCap.startState);

        dev.captureState = rd_drv::CAP_RECORDING;
        CaptureIpcClient::Get().SetCaptureState(rd_drv::CAP_RECORDING);

        // Immediately snapshot any write targets already bound across the Present boundary
        EnsureBoundWriteTargetsSnapshotted(dev, false);
        EnsureBoundWriteTargetsSnapshotted(dev, true);

        rd_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(), 2, "ddi11cap",
                         "Started capturing frame #%u (device=%p)",
                         dev.activeCap.frameNumber, dev.hDrvDevice);
    }
}

HRESULT APIENTRY Hook_DxgiPresent(DXGI_DDI_ARG_PRESENT* pArgs) {
    if (!pArgs) return E_INVALIDARG;
    auto dev = DdiRegistry::Get().FindDevice(reinterpret_cast<void*>(pArgs->hDevice));
    if (!dev || !dev->origDxgiFuncs.pfnPresent) return E_FAIL;

    dev->seenRealDxgiPresent = true;
    void* hSurf = reinterpret_cast<void*>(pArgs->hSurfaceToPresent);
    OnBeforeRealPresent(*dev, hSurf, pArgs->FlipInterval, pArgs->Flags.Value);
    HRESULT hr = dev->origDxgiFuncs.pfnPresent(pArgs);
    if (SUCCEEDED(hr)) {
        OnAfterRealPresent(*dev);
    }
    return hr;
}

HRESULT APIENTRY Hook_DxgiPresent1(DXGI1_6_1_DDI_ARG_PRESENT* pArgs) {
    if (!pArgs) return E_INVALIDARG;
    auto dev = DdiRegistry::Get().FindDevice(reinterpret_cast<void*>(pArgs->hDevice));
    if (!dev || !dev->origDxgiFuncs.pfnPresent1) return E_FAIL;

    dev->seenRealDxgiPresent = true;
    void* hSurf = (pArgs->SurfacesToPresent > 0 && pArgs->phSurfacesToPresent)
                      ? reinterpret_cast<void*>(pArgs->phSurfacesToPresent[0].hSurface)
                      : nullptr;
    OnBeforeRealPresent(*dev, hSurf, pArgs->FlipInterval, pArgs->Flags.Value);
    HRESULT hr = dev->origDxgiFuncs.pfnPresent1(pArgs);
    if (SUCCEEDED(hr)) {
        OnAfterRealPresent(*dev);
    }
    return hr;
}

HRESULT APIENTRY Hook_DxgiPresentMpo(DXGI_DDI_ARG_PRESENTMULTIPLANEOVERLAY* pArgs) {
    if (!pArgs) return E_INVALIDARG;
    auto dev = DdiRegistry::Get().FindDevice(reinterpret_cast<void*>(pArgs->hDevice));
    if (!dev || !dev->origDxgiFuncs.pfnPresentMultiplaneOverlay) return E_FAIL;

    dev->seenRealDxgiPresent = true;
    void* hSurf = nullptr;
    if (pArgs->PresentPlaneCount > 0 && pArgs->pPresentPlanes) {
        for (UINT i = 0; i < pArgs->PresentPlaneCount; ++i) {
            if (pArgs->pPresentPlanes[i].Enabled && pArgs->pPresentPlanes[i].hResource) {
                hSurf = reinterpret_cast<void*>(pArgs->pPresentPlanes[i].hResource);
                break;
            }
        }
    }
    OnBeforeRealPresent(*dev, hSurf, pArgs->FlipInterval, pArgs->Flags.Value);
    HRESULT hr = dev->origDxgiFuncs.pfnPresentMultiplaneOverlay(pArgs);
    if (SUCCEEDED(hr)) {
        OnAfterRealPresent(*dev);
    }
    return hr;
}

HRESULT APIENTRY Hook_DxgiPresentMpo1(DXGI1_6_1_DDI_ARG_PRESENTMULTIPLANEOVERLAY* pArgs) {
    if (!pArgs) return E_INVALIDARG;
    auto dev = DdiRegistry::Get().FindDevice(reinterpret_cast<void*>(pArgs->hDevice));
    if (!dev || !dev->origDxgiFuncs.pfnPresentMultiplaneOverlay1) return E_FAIL;

    dev->seenRealDxgiPresent = true;
    void* hSurf = nullptr;
    if (pArgs->PresentPlaneCount > 0 && pArgs->pPresentPlanes) {
        for (UINT i = 0; i < pArgs->PresentPlaneCount; ++i) {
            if (pArgs->pPresentPlanes[i].Enabled && pArgs->pPresentPlanes[i].hResource) {
                hSurf = reinterpret_cast<void*>(pArgs->pPresentPlanes[i].hResource);
                break;
            }
        }
    }
    OnBeforeRealPresent(*dev, hSurf, pArgs->FlipInterval, pArgs->Flags.Value);
    HRESULT hr = dev->origDxgiFuncs.pfnPresentMultiplaneOverlay1(pArgs);
    if (SUCCEEDED(hr)) {
        OnAfterRealPresent(*dev);
    }
    return hr;
}

HRESULT APIENTRY Hook_DxgiBlt(DXGI_DDI_ARG_BLT* pArgs) {
    if (!pArgs) return E_INVALIDARG;
    auto dev = DdiRegistry::Get().FindDevice(reinterpret_cast<void*>(pArgs->hDevice));
    if (!dev || !dev->origDxgiFuncs.pfnBlt) return E_FAIL;

    const bool isPresent = (pArgs->Flags.Present != 0);
    if (isPresent) {
        dev->seenRealDxgiPresent = true;
        OnBeforeRealPresent(*dev, reinterpret_cast<void*>(pArgs->hSrcResource),
                            DXGI_DDI_FLIP_INTERVAL_ONE, 0);
    }
    HRESULT hr = dev->origDxgiFuncs.pfnBlt(pArgs);
    if (isPresent && SUCCEEDED(hr)) {
        OnAfterRealPresent(*dev);
    }
    return hr;
}

HRESULT APIENTRY Hook_DxgiBlt1(DXGI_DDI_ARG_BLT1* pArgs) {
    if (!pArgs) return E_INVALIDARG;
    auto dev = DdiRegistry::Get().FindDevice(reinterpret_cast<void*>(pArgs->hDevice));
    if (!dev || !dev->origDxgiFuncs.pfnBlt1) return E_FAIL;

    const bool isPresent = (pArgs->Flags.Present != 0);
    if (isPresent) {
        dev->seenRealDxgiPresent = true;
        OnBeforeRealPresent(*dev, reinterpret_cast<void*>(pArgs->hSrcResource),
                            DXGI_DDI_FLIP_INTERVAL_ONE, 0);
    }
    HRESULT hr = dev->origDxgiFuncs.pfnBlt1(pArgs);
    if (isPresent && SUCCEEDED(hr)) {
        OnAfterRealPresent(*dev);
    }
    return hr;
}

HRESULT APIENTRY Hook_DxgiResolveSharedResource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE* pArgs) {
    if (!pArgs) return E_INVALIDARG;
    auto dev = DdiRegistry::Get().FindDevice(reinterpret_cast<void*>(pArgs->hDevice));
    if (!dev || !dev->origDxgiFuncs.pfnResolveSharedResource) return E_FAIL;
    return dev->origDxgiFuncs.pfnResolveSharedResource(pArgs);
}

HRESULT APIENTRY Hook_DxgiRotateResourceIdentities(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES* pArgs) {
    if (!pArgs) return E_INVALIDARG;
    auto dev = DdiRegistry::Get().FindDevice(reinterpret_cast<void*>(pArgs->hDevice));
    if (!dev || !dev->origDxgiFuncs.pfnRotateResourceIdentities) return E_FAIL;

    for (UINT i = 0; i < pArgs->Resources && pArgs->pResources; ++i) {
        auto rec = dev->FindResource(reinterpret_cast<void*>(pArgs->pResources[i]));
        if (rec) {
            if (!rec->createdViaOpen) {
                rec->isSwapBufferCandidate = true;
            }
            rec->hasContents = true;
        }
    }
    return dev->origDxgiFuncs.pfnRotateResourceIdentities(pArgs);
}

} // namespace

void InstallDeviceHooks(DeviceContext& dev, D3DWDDM2_6DDI_DEVICEFUNCS* f) {
    if (!f) return;

#define HOOK_FN(Field, HookFn) \
    if (dev.origFuncs.Field) { f->Field = HookFn; }

    // Creation & destruction
    HOOK_FN(pfnCreateResource,                      Hook_CreateResource);
    HOOK_FN(pfnOpenResource,                        Hook_OpenResource);
    HOOK_FN(pfnDestroyResource,                     Hook_DestroyResource);
    HOOK_FN(pfnCreateShaderResourceView,            Hook_CreateSRV);
    HOOK_FN(pfnDestroyShaderResourceView,           Hook_DestroySRV);
    HOOK_FN(pfnCreateRenderTargetView,              Hook_CreateRTV);
    HOOK_FN(pfnDestroyRenderTargetView,             Hook_DestroyRTV);
    HOOK_FN(pfnCreateDepthStencilView,              Hook_CreateDSV);
    HOOK_FN(pfnDestroyDepthStencilView,             Hook_DestroyDSV);
    HOOK_FN(pfnCreateUnorderedAccessView,           Hook_CreateUAV);
    HOOK_FN(pfnDestroyUnorderedAccessView,          Hook_DestroyUAV);
    HOOK_FN(pfnCreateVertexShader,                  Hook_CreateVertexShader);
    HOOK_FN(pfnCreatePixelShader,                   Hook_CreatePixelShader);
    HOOK_FN(pfnCreateGeometryShader,                Hook_CreateGeometryShader);
    HOOK_FN(pfnCreateGeometryShaderWithStreamOutput, Hook_CreateGeometryShaderWithSO);
    HOOK_FN(pfnCreateHullShader,                    Hook_CreateHullShader);
    HOOK_FN(pfnCreateDomainShader,                  Hook_CreateDomainShader);
    HOOK_FN(pfnCreateComputeShader,                 Hook_CreateComputeShader);
    HOOK_FN(pfnDestroyShader,                       Hook_DestroyShader);
    HOOK_FN(pfnCreateElementLayout,                 Hook_CreateElementLayout);
    HOOK_FN(pfnDestroyElementLayout,                Hook_DestroyElementLayout);
    HOOK_FN(pfnCreateBlendState,                    Hook_CreateBlendState);
    HOOK_FN(pfnDestroyBlendState,                   Hook_DestroyBlendState);
    HOOK_FN(pfnCreateDepthStencilState,             Hook_CreateDepthStencilState);
    HOOK_FN(pfnDestroyDepthStencilState,            Hook_DestroyDepthStencilState);
    HOOK_FN(pfnCreateRasterizerState,               Hook_CreateRasterizerState);
    HOOK_FN(pfnDestroyRasterizerState,              Hook_DestroyRasterizerState);
    HOOK_FN(pfnCreateSampler,                       Hook_CreateSampler);
    HOOK_FN(pfnDestroySampler,                      Hook_DestroySampler);
    HOOK_FN(pfnCreateQuery,                         Hook_CreateQuery);
    HOOK_FN(pfnDestroyQuery,                        Hook_DestroyQuery);

    // IA / SO / RS / OM state bindings
    HOOK_FN(pfnIaSetInputLayout,                    Hook_IaSetInputLayout);
    HOOK_FN(pfnIaSetTopology,                       Hook_IaSetTopology);
    HOOK_FN(pfnIaSetVertexBuffers,                  Hook_IaSetVertexBuffers);
    HOOK_FN(pfnIaSetIndexBuffer,                    Hook_IaSetIndexBuffer);
    HOOK_FN(pfnSoSetTargets,                        Hook_SoSetTargets);
    HOOK_FN(pfnSetRenderTargets,                    Hook_SetRenderTargets);
    HOOK_FN(pfnSetBlendState,                       Hook_SetBlendState);
    HOOK_FN(pfnSetDepthStencilState,                Hook_SetDepthStencilState);
    HOOK_FN(pfnSetRasterizerState,                  Hook_SetRasterizerState);
    HOOK_FN(pfnSetViewports,                        Hook_SetViewports);
    HOOK_FN(pfnSetScissorRects,                     Hook_SetScissorRects);

    // Shader stage bindings
    HOOK_FN(pfnVsSetShader,                         Hook_VsSetShader);
    HOOK_FN(pfnVsSetShaderWithIfaces,               Hook_VsSetShaderWithIfaces);
    HOOK_FN(pfnVsSetConstantBuffers,                Hook_VsSetConstantBuffers);
    HOOK_FN(pfnVsSetShaderResources,                Hook_VsSetShaderResources);
    HOOK_FN(pfnVsSetSamplers,                       Hook_VsSetSamplers);

    HOOK_FN(pfnHsSetShader,                         Hook_HsSetShader);
    HOOK_FN(pfnHsSetShaderWithIfaces,               Hook_HsSetShaderWithIfaces);
    HOOK_FN(pfnHsSetConstantBuffers,                Hook_HsSetConstantBuffers);
    HOOK_FN(pfnHsSetShaderResources,                Hook_HsSetShaderResources);
    HOOK_FN(pfnHsSetSamplers,                       Hook_HsSetSamplers);

    HOOK_FN(pfnDsSetShader,                         Hook_DsSetShader);
    HOOK_FN(pfnDsSetShaderWithIfaces,               Hook_DsSetShaderWithIfaces);
    HOOK_FN(pfnDsSetConstantBuffers,                Hook_DsSetConstantBuffers);
    HOOK_FN(pfnDsSetShaderResources,                Hook_DsSetShaderResources);
    HOOK_FN(pfnDsSetSamplers,                       Hook_DsSetSamplers);

    HOOK_FN(pfnGsSetShader,                         Hook_GsSetShader);
    HOOK_FN(pfnGsSetShaderWithIfaces,               Hook_GsSetShaderWithIfaces);
    HOOK_FN(pfnGsSetConstantBuffers,                Hook_GsSetConstantBuffers);
    HOOK_FN(pfnGsSetShaderResources,                Hook_GsSetShaderResources);
    HOOK_FN(pfnGsSetSamplers,                       Hook_GsSetSamplers);

    HOOK_FN(pfnPsSetShader,                         Hook_PsSetShader);
    HOOK_FN(pfnPsSetShaderWithIfaces,               Hook_PsSetShaderWithIfaces);
    HOOK_FN(pfnPsSetConstantBuffers,                Hook_PsSetConstantBuffers);
    HOOK_FN(pfnPsSetShaderResources,                Hook_PsSetShaderResources);
    HOOK_FN(pfnPsSetSamplers,                       Hook_PsSetSamplers);

    HOOK_FN(pfnCsSetShader,                         Hook_CsSetShader);
    HOOK_FN(pfnCsSetShaderWithIfaces,               Hook_CsSetShaderWithIfaces);
    HOOK_FN(pfnCsSetConstantBuffers,                Hook_CsSetConstantBuffers);
    HOOK_FN(pfnCsSetShaderResources,                Hook_CsSetShaderResources);
    HOOK_FN(pfnCsSetSamplers,                       Hook_CsSetSamplers);
    HOOK_FN(pfnCsSetUnorderedAccessViews,           Hook_CsSetUnorderedAccessViews);

    // Draw & Dispatch
    HOOK_FN(pfnDraw,                                Hook_Draw);
    HOOK_FN(pfnDrawIndexed,                         Hook_DrawIndexed);
    HOOK_FN(pfnDrawInstanced,                       Hook_DrawInstanced);
    HOOK_FN(pfnDrawIndexedInstanced,                Hook_DrawIndexedInstanced);
    HOOK_FN(pfnDrawAuto,                            Hook_DrawAuto);
    HOOK_FN(pfnDrawInstancedIndirect,               Hook_DrawInstancedIndirect);
    HOOK_FN(pfnDrawIndexedInstancedIndirect,        Hook_DrawIndexedInstancedIndirect);
    HOOK_FN(pfnDispatch,                            Hook_Dispatch);
    HOOK_FN(pfnDispatchIndirect,                    Hook_DispatchIndirect);

    // Clears, Copies, Resolves, Updates, Discards
    HOOK_FN(pfnClearRenderTargetView,               Hook_ClearRenderTargetView);
    HOOK_FN(pfnClearDepthStencilView,               Hook_ClearDepthStencilView);
    HOOK_FN(pfnClearUnorderedAccessViewUint,        Hook_ClearUavUint);
    HOOK_FN(pfnClearUnorderedAccessViewFloat,       Hook_ClearUavFloat);
    HOOK_FN(pfnClearView,                           Hook_ClearView);
    HOOK_FN(pfnResourceCopy,                        Hook_ResourceCopy);
    HOOK_FN(pfnResourceCopyRegion,                  Hook_ResourceCopyRegion);
    HOOK_FN(pfnCopyStructureCount,                  Hook_CopyStructureCount);
    HOOK_FN(pfnResourceResolveSubresource,          Hook_ResourceResolveSubresource);
    HOOK_FN(pfnGenMips,                             Hook_GenMips);
    HOOK_FN(pfnResourceUpdateSubresourceUP,         Hook_ResourceUpdateSubresourceUP);
    HOOK_FN(pfnDefaultConstantBufferUpdateSubresourceUP, Hook_DefaultCBUpdateSubresourceUP);
    HOOK_FN(pfnDiscard,                             Hook_Discard);

    // Map / Unmap
    HOOK_FN(pfnResourceMap,                         Hook_ResourceMap);
    HOOK_FN(pfnResourceUnmap,                       Hook_ResourceUnmap);
    HOOK_FN(pfnDynamicResourceMapDiscard,           Hook_DynamicResourceMapDiscard);
    HOOK_FN(pfnDynamicResourceUnmap,                Hook_DynamicResourceUnmap);
    HOOK_FN(pfnDynamicIABufferMapDiscard,           Hook_DynamicIABufferMapDiscard);
    HOOK_FN(pfnDynamicIABufferMapNoOverwrite,       Hook_DynamicIABufferMapNoOverwrite);
    HOOK_FN(pfnDynamicIABufferUnmap,                Hook_DynamicIABufferUnmap);
    HOOK_FN(pfnDynamicConstantBufferMapDiscard,     Hook_DynamicCBMapDiscard);
    HOOK_FN(pfnDynamicConstantBufferMapNoOverwrite, Hook_DynamicCBMapNoOverwrite);
    HOOK_FN(pfnDynamicConstantBufferUnmap,          Hook_DynamicCBUnmap);
    HOOK_FN(pfnStagingResourceMap,                  Hook_StagingResourceMap);
    HOOK_FN(pfnStagingResourceUnmap,                Hook_StagingResourceUnmap);

    // Queries, Predication, MinLOD, Flush, Lifecycle
    HOOK_FN(pfnQueryBegin,                          Hook_QueryBegin);
    HOOK_FN(pfnQueryEnd,                            Hook_QueryEnd);
    HOOK_FN(pfnSetPredication,                      Hook_SetPredication);
    HOOK_FN(pfnSetResourceMinLOD,                   Hook_SetResourceMinLOD);
    HOOK_FN(pfnFlush,                               Hook_Flush);
    HOOK_FN(pfnAcquireResource,                     Hook_AcquireResource);
    HOOK_FN(pfnReleaseResource,                     Hook_ReleaseResource);
    HOOK_FN(pfnRelocateDeviceFuncs,                 Hook_RelocateDeviceFuncs);
    HOOK_FN(pfnDestroyDevice,                       Hook_DestroyDevice);

#undef HOOK_FN
}

void InstallDxgiHooks(DeviceContext& dev, DXGI1_6_1_DDI_BASE_FUNCTIONS* g) {
    if (!g) return;

#define HOOK_DXGI(Field, HookFn) \
    if (dev.origDxgiFuncs.Field) { g->Field = HookFn; }

    HOOK_DXGI(pfnPresent,                    Hook_DxgiPresent);
    HOOK_DXGI(pfnPresent1,                   Hook_DxgiPresent1);
    HOOK_DXGI(pfnPresentMultiplaneOverlay,   Hook_DxgiPresentMpo);
    HOOK_DXGI(pfnPresentMultiplaneOverlay1,  Hook_DxgiPresentMpo1);
    HOOK_DXGI(pfnBlt,                        Hook_DxgiBlt);
    HOOK_DXGI(pfnBlt1,                       Hook_DxgiBlt1);
    HOOK_DXGI(pfnResolveSharedResource,      Hook_DxgiResolveSharedResource);
    HOOK_DXGI(pfnRotateResourceIdentities,   Hook_DxgiRotateResourceIdentities);

#undef HOOK_DXGI
}

} // namespace rd

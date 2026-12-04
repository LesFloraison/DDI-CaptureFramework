#include "capture/ddi11_initstate.h"

#include "capture/ipc_client.h"
#include "common/logging.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace dcf {

namespace {

struct InternalDdiScope {
    bool prevInternal = false;
    bool prevSuppress = false;

    InternalDdiScope() {
        prevInternal = tls_inInternalDdiCall;
        prevSuppress = tls_suppressSetError;
        tls_inInternalDdiCall = true;
        tls_suppressSetError  = true;
        tls_lastInternalError = S_OK;
    }

    ~InternalDdiScope() {
        tls_inInternalDdiCall = prevInternal;
        tls_suppressSetError  = prevSuppress;
    }
};

void ComputeSubresourceDims(const ResourceRecord& res, uint32_t subresource,
                            uint32_t& outW, uint32_t& outH, uint32_t& outD,
                            uint32_t& outTightRowPitch, uint32_t& outNumRows,
                            uint32_t& outTightSlicePitch, uint32_t& outTightByteSize) {
    const uint32_t mips = std::max<uint32_t>(res.mipLevels, 1u);
    const uint32_t mip  = subresource % mips;

    if (res.dimension == D3D10DDIRESOURCE_BUFFER || res.dimension == D3D11DDIRESOURCE_BUFFEREX) {
        outW = res.bufDesc.ByteWidth;
        outH = 1;
        outD = 1;
        outTightRowPitch   = outW;
        outNumRows         = 1;
        outTightSlicePitch = outW;
        outTightByteSize   = outW;
        return;
    }

    uint32_t baseW = 1, baseH = 1, baseD = 1;
    if (!res.mipInfos.empty()) {
        const size_t idx = std::min<size_t>(mip, res.mipInfos.size() - 1);
        baseW = std::max<uint32_t>(res.mipInfos[idx].TexelWidth, 1u);
        baseH = std::max<uint32_t>(res.mipInfos[idx].TexelHeight, 1u);
        baseD = std::max<uint32_t>(res.mipInfos[idx].TexelDepth, 1u);
    } else if (res.dimension == D3D10DDIRESOURCE_TEXTURE1D) {
        baseW = std::max<uint32_t>(res.tex1DDesc.Width >> mip, 1u);
    } else if (res.dimension == D3D10DDIRESOURCE_TEXTURE2D || res.dimension == D3D10DDIRESOURCE_TEXTURECUBE) {
        baseW = std::max<uint32_t>(res.tex2DDesc.Width >> mip, 1u);
        baseH = std::max<uint32_t>(res.tex2DDesc.Height >> mip, 1u);
    } else if (res.dimension == D3D10DDIRESOURCE_TEXTURE3D) {
        baseW = std::max<uint32_t>(res.tex3DDesc.Width >> mip, 1u);
        baseH = std::max<uint32_t>(res.tex3DDesc.Height >> mip, 1u);
        baseD = std::max<uint32_t>(res.tex3DDesc.Depth >> mip, 1u);
    }

    outW = baseW;
    outH = baseH;
    outD = baseD;

    outTightRowPitch = GetDxgiRowPitch(outW, res.format, 0);
    if (IsDxgiBlockFormat(res.format)) {
        outNumRows = std::max<uint32_t>((outH + 3u) / 4u, 1u);
    } else if (IsDxgiYuvPlanarFormat(res.format)) {
        outNumRows = GetDxgiYuvNumRows(res.format, outH);
    } else {
        outNumRows = outH;
    }
    outTightSlicePitch = outTightRowPitch * outNumRows;
    outTightByteSize   = outTightSlicePitch * outD;
}

bool SafeMemcpyRow(void* dst, const void* src, size_t len) {
    __try {
        std::memcpy(dst, src, len);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ReadbackBufferDdi(DeviceContext& dev, const ResourceRecord& res, std::vector<uint8_t>& outBytes) {
    const uint32_t byteWidth = res.bufDesc.ByteWidth;
    if (byteWidth == 0 || !res.drvPrivate) {
        outBytes.clear();
        return true;
    }
    if (!dev.origFuncs.pfnCalcPrivateResourceSize || !dev.origFuncs.pfnCreateResource ||
        !dev.origFuncs.pfnResourceCopy || !dev.origFuncs.pfnStagingResourceMap ||
        !dev.origFuncs.pfnStagingResourceUnmap || !dev.origFuncs.pfnDestroyResource) {
        return false;
    }

    InternalDdiScope guard;

    D3D10DDI_MIPINFO mipInfo = {};
    mipInfo.TexelWidth     = byteWidth;
    mipInfo.TexelHeight    = 1;
    mipInfo.TexelDepth     = 1;
    mipInfo.PhysicalWidth  = byteWidth;
    mipInfo.PhysicalHeight = 1;
    mipInfo.PhysicalDepth  = 1;

    D3D11DDIARG_CREATERESOURCE cr = {};
    cr.pMipInfoList      = &mipInfo;
    cr.pInitialDataUP    = nullptr;
    cr.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
    cr.Usage             = D3D10_DDI_USAGE_STAGING;
    cr.BindFlags         = 0;
    cr.MapFlags          = D3D10_DDI_CPU_ACCESS_READ;
    cr.MiscFlags         = 0;
    cr.Format            = DXGI_FORMAT_UNKNOWN;
    cr.SampleDesc.Count  = 1;
    cr.SampleDesc.Quality = 0;
    cr.MipLevels         = 1;
    cr.ArraySize         = 1;
    cr.pPrimaryDesc      = nullptr;
    cr.ByteStride        = 0;
    cr.TextureLayout     = D3DWDDM2_0DDI_TL_UNDEFINED;

    D3D10DDI_HDEVICE hDev = { dev.hDrvDevice };
    SIZE_T privSize = dev.origFuncs.pfnCalcPrivateResourceSize(hDev, &cr);
    if (privSize == 0 || FAILED(tls_lastInternalError)) {
        return false;
    }

    void* drvMem = _aligned_malloc(privSize, 16);
    if (!drvMem) return false;
    std::memset(drvMem, 0, privSize);

    D3D10DDI_HRESOURCE   hStaging = { drvMem };
    D3D10DDI_HRTRESOURCE hRTNull  = { nullptr };
    D3D10DDI_HRESOURCE   hSrc     = { res.drvPrivate };

    dev.origFuncs.pfnCreateResource(hDev, &cr, hStaging, hRTNull);
    if (FAILED(tls_lastInternalError)) {
        _aligned_free(drvMem);
        return false;
    }

    bool ok = false;
    dev.origFuncs.pfnResourceCopy(hDev, hStaging, hSrc);
    if (SUCCEEDED(tls_lastInternalError)) {
        D3D10DDI_MAPPED_SUBRESOURCE mapped = {};
        dev.origFuncs.pfnStagingResourceMap(hDev, hStaging, 0, D3D10_DDI_MAP_READ, 0, &mapped);
        if (SUCCEEDED(tls_lastInternalError) && mapped.pData != nullptr) {
            outBytes.resize(byteWidth);
            ok = SafeMemcpyRow(outBytes.data(), mapped.pData, byteWidth);
            dev.origFuncs.pfnStagingResourceUnmap(hDev, hStaging, 0);
        }
    }

    dev.origFuncs.pfnDestroyResource(hDev, hStaging);
    _aligned_free(drvMem);
    return ok;
}

bool ReadbackTextureDdi(DeviceContext& dev, const ResourceRecord& res,
                        std::vector<SubresourceBytes>& outSubs) {
    if (!res.drvPrivate || res.mipInfos.empty()) return false;
    if (res.sampleDesc.Count > 1) return false;
    if (res.ddiMisc & (D3DWDDM2_0DDI_RESOURCE_MISC_HW_PROTECTED | D3DWDDM1_3DDI_RESOURCE_MISC_TILED)) {
        return false;
    }
    if (!dev.origFuncs.pfnCalcPrivateResourceSize || !dev.origFuncs.pfnCreateResource ||
        !dev.origFuncs.pfnResourceCopy || !dev.origFuncs.pfnStagingResourceMap ||
        !dev.origFuncs.pfnStagingResourceUnmap || !dev.origFuncs.pfnDestroyResource) {
        return false;
    }

    InternalDdiScope guard;

    const D3D10DDIRESOURCE_TYPE stagingDim =
        (res.dimension == D3D10DDIRESOURCE_TEXTURECUBE) ? D3D10DDIRESOURCE_TEXTURE2D : res.dimension;

    D3D11DDIARG_CREATERESOURCE cr = {};
    cr.pMipInfoList       = res.mipInfos.data();
    cr.pInitialDataUP     = nullptr;
    cr.ResourceDimension  = stagingDim;
    cr.Usage              = D3D10_DDI_USAGE_STAGING;
    cr.BindFlags          = 0;
    cr.MapFlags           = D3D10_DDI_CPU_ACCESS_READ;
    cr.MiscFlags          = 0;
    cr.Format             = res.format;
    cr.SampleDesc.Count   = 1;
    cr.SampleDesc.Quality = 0;
    cr.MipLevels          = std::max<UINT>(res.mipLevels, 1u);
    cr.ArraySize          = std::max<UINT>(res.arraySize, 1u);
    cr.pPrimaryDesc       = nullptr;
    cr.ByteStride         = 0;
    cr.TextureLayout      = D3DWDDM2_0DDI_TL_UNDEFINED;

    D3D10DDI_HDEVICE hDev = { dev.hDrvDevice };
    SIZE_T privSize = dev.origFuncs.pfnCalcPrivateResourceSize(hDev, &cr);
    if (privSize == 0 || FAILED(tls_lastInternalError)) {
        return false;
    }

    void* drvMem = _aligned_malloc(privSize, 16);
    if (!drvMem) return false;
    std::memset(drvMem, 0, privSize);

    D3D10DDI_HRESOURCE   hStaging = { drvMem };
    D3D10DDI_HRTRESOURCE hRTNull  = { nullptr };
    D3D10DDI_HRESOURCE   hSrc     = { res.drvPrivate };

    dev.origFuncs.pfnCreateResource(hDev, &cr, hStaging, hRTNull);
    if (FAILED(tls_lastInternalError)) {
        _aligned_free(drvMem);
        return false;
    }

    bool ok = true;
    dev.origFuncs.pfnResourceCopy(hDev, hStaging, hSrc);
    if (FAILED(tls_lastInternalError)) {
        ok = false;
    }

    const uint32_t numSubs = cr.MipLevels * cr.ArraySize;
    outSubs.clear();
    if (ok) {
        outSubs.resize(numSubs);
        for (uint32_t sub = 0; sub < numSubs; ++sub) {
            D3D10DDI_MAPPED_SUBRESOURCE mapped = {};
            tls_lastInternalError = S_OK;
            dev.origFuncs.pfnStagingResourceMap(hDev, hStaging, sub, D3D10_DDI_MAP_READ, 0, &mapped);
            if (FAILED(tls_lastInternalError) || !mapped.pData) {
                ok = false;
                break;
            }

            bool copyOk = CopySubresourceUpTightly(res, sub, mapped.pData,
                                                   mapped.RowPitch, mapped.DepthPitch,
                                                   outSubs[sub]);
            dev.origFuncs.pfnStagingResourceUnmap(hDev, hStaging, sub);
            if (!copyOk) {
                ok = false;
                break;
            }
        }
    }

    dev.origFuncs.pfnDestroyResource(hDev, hStaging);
    _aligned_free(drvMem);
    if (!ok) {
        outSubs.clear();
    }
    return ok;
}

bool ReadbackUavCounterDdi(DeviceContext& dev, const ViewRecord& uav, uint32_t& outCounter) {
    if (!uav.drvPrivate || !uav.hasUavCounter) return false;
    if (!dev.origFuncs.pfnCalcPrivateResourceSize || !dev.origFuncs.pfnCreateResource ||
        !dev.origFuncs.pfnCopyStructureCount || !dev.origFuncs.pfnStagingResourceMap ||
        !dev.origFuncs.pfnStagingResourceUnmap || !dev.origFuncs.pfnDestroyResource) {
        return false;
    }

    InternalDdiScope guard;

    D3D10DDI_MIPINFO mipInfo = {};
    mipInfo.TexelWidth     = 16;
    mipInfo.TexelHeight    = 1;
    mipInfo.TexelDepth     = 1;
    mipInfo.PhysicalWidth  = 16;
    mipInfo.PhysicalHeight = 1;
    mipInfo.PhysicalDepth  = 1;

    D3D11DDIARG_CREATERESOURCE cr = {};
    cr.pMipInfoList       = &mipInfo;
    cr.ResourceDimension  = D3D10DDIRESOURCE_BUFFER;
    cr.Usage              = D3D10_DDI_USAGE_STAGING;
    cr.MapFlags           = D3D10_DDI_CPU_ACCESS_READ;
    cr.Format             = DXGI_FORMAT_UNKNOWN;
    cr.SampleDesc.Count   = 1;
    cr.MipLevels          = 1;
    cr.ArraySize          = 1;
    cr.TextureLayout      = D3DWDDM2_0DDI_TL_UNDEFINED;

    D3D10DDI_HDEVICE hDev = { dev.hDrvDevice };
    SIZE_T privSize = dev.origFuncs.pfnCalcPrivateResourceSize(hDev, &cr);
    if (privSize == 0 || FAILED(tls_lastInternalError)) return false;

    void* drvMem = _aligned_malloc(privSize, 16);
    if (!drvMem) return false;
    std::memset(drvMem, 0, privSize);

    D3D10DDI_HRESOURCE   hStaging = { drvMem };
    D3D10DDI_HRTRESOURCE hRTNull  = { nullptr };
    dev.origFuncs.pfnCreateResource(hDev, &cr, hStaging, hRTNull);
    if (FAILED(tls_lastInternalError)) {
        _aligned_free(drvMem);
        return false;
    }

    bool ok = false;
    D3D11DDI_HUNORDEREDACCESSVIEW hUav = { uav.drvPrivate };
    dev.origFuncs.pfnCopyStructureCount(hDev, hStaging, 0, hUav);
    if (SUCCEEDED(tls_lastInternalError)) {
        D3D10DDI_MAPPED_SUBRESOURCE mapped = {};
        dev.origFuncs.pfnStagingResourceMap(hDev, hStaging, 0, D3D10_DDI_MAP_READ, 0, &mapped);
        if (SUCCEEDED(tls_lastInternalError) && mapped.pData) {
            ok = SafeMemcpyRow(&outCounter, mapped.pData, sizeof(uint32_t));
            dev.origFuncs.pfnStagingResourceUnmap(hDev, hStaging, 0);
        }
    }

    dev.origFuncs.pfnDestroyResource(hDev, hStaging);
    _aligned_free(drvMem);
    return ok;
}

} // namespace

bool CopySubresourceUpTightly(const ResourceRecord& res, uint32_t subresource,
                              const void* srcPtr, uint32_t srcRowPitch, uint32_t srcDepthPitch,
                              SubresourceBytes& outBytes) {
    if (!srcPtr) return false;

    uint32_t w = 1, h = 1, d = 1;
    uint32_t tightRow = 0, numRows = 1, tightSlice = 0, tightTotal = 0;
    ComputeSubresourceDims(res, subresource, w, h, d, tightRow, numRows, tightSlice, tightTotal);
    if (tightTotal == 0) {
        outBytes.data.clear();
        outBytes.rowPitch   = tightRow;
        outBytes.depthPitch = tightSlice;
        return true;
    }

    outBytes.data.resize(tightTotal);
    outBytes.rowPitch   = tightRow;
    outBytes.depthPitch = tightSlice;

    if (res.dimension == D3D10DDIRESOURCE_BUFFER || res.dimension == D3D11DDIRESOURCE_BUFFEREX ||
        res.dimension == D3D10DDIRESOURCE_TEXTURE1D) {
        return SafeMemcpyRow(outBytes.data.data(), srcPtr, tightTotal);
    }

    const uint32_t effRowPitch   = (srcRowPitch >= tightRow) ? srcRowPitch : tightRow;
    const uint32_t effDepthPitch = (srcDepthPitch >= effRowPitch * numRows)
                                       ? srcDepthPitch
                                       : (effRowPitch * numRows);

    const auto* srcBase = static_cast<const uint8_t*>(srcPtr);
    uint8_t* dstBase    = outBytes.data.data();

    for (uint32_t z = 0; z < d; ++z) {
        const uint8_t* srcSlice = srcBase + static_cast<size_t>(z) * effDepthPitch;
        uint8_t* dstSlice       = dstBase + static_cast<size_t>(z) * tightSlice;
        if (effRowPitch == tightRow) {
            if (!SafeMemcpyRow(dstSlice, srcSlice, tightSlice)) return false;
        } else {
            for (uint32_t y = 0; y < numRows; ++y) {
                if (!SafeMemcpyRow(dstSlice + static_cast<size_t>(y) * tightRow,
                                   srcSlice + static_cast<size_t>(y) * effRowPitch,
                                   tightRow)) {
                    return false;
                }
            }
        }
    }
    return true;
}

bool SnapshotResourceInitialState(DeviceContext& dev, const std::shared_ptr<ResourceRecord>& res) {
    if (!res || res->id == kNullResourceId) return false;

    // Already snapshotted this frame?
    if (!dev.activeCap.snapshottedThisFrame.insert(res->id).second) {
        return true;
    }

    // Resources created mid-capture-frame do not have pre-frame initial state
    if (res->createdAtCaptureEpoch == dev.activeCap.epoch && dev.activeCap.epoch != 0) {
        return false;
    }

    // IMMUTABLE resources already have exact initial bytes saved at creation
    if (res->usage == D3D11_USAGE_IMMUTABLE) {
        return false;
    }

    const bool isBuffer =
        (res->dimension == D3D10DDIRESOURCE_BUFFER || res->dimension == D3D11DDIRESOURCE_BUFFEREX);

    CapturedInitialResource snap;
    snap.resourceId = res->id;
    snap.isBuffer   = isBuffer;

    if (isBuffer) {
        if (ReadbackBufferDdi(dev, *res, snap.bufferBytes)) {
            snap.valid = true;
        } else if (!res->cpuShadow.empty() && res->cpuShadow.size() == res->bufDesc.ByteWidth) {
            snap.bufferBytes = res->cpuShadow;
            snap.valid = true;
        }
    } else {
        if (res->sampleDesc.Count == 1 && res->hasContents) {
            if (ReadbackTextureDdi(dev, *res, snap.texSubresources)) {
                snap.valid = true;
            }
        }
    }

    if (snap.valid) {
        dev.activeCap.initialResources[res->id] = std::move(snap);
        return true;
    }
    return false;
}

bool SnapshotUavCounterInitialState(DeviceContext& dev, const std::shared_ptr<ViewRecord>& uav) {
    if (!uav || !uav->hasUavCounter || uav->id == kNullResourceId) return false;
    if (dev.activeCap.initialUavCounters.find(uav->id) != dev.activeCap.initialUavCounters.end()) {
        return true;
    }

    uint32_t counter = 0;
    if (ReadbackUavCounterDdi(dev, *uav, counter)) {
        dev.activeCap.initialUavCounters[uav->id] = counter;
        return true;
    }
    return false;
}

void EnsurePreWriteSnapshot(DeviceContext& dev, const std::shared_ptr<ResourceRecord>& res) {
    if (!dev.IsRecording() || !res) return;
    dev.activeCap.writtenThisFrame.insert(res->id);
    if (dev.activeCap.snapshottedThisFrame.find(res->id) != dev.activeCap.snapshottedThisFrame.end()) {
        return;
    }
    if (res->createdAtCaptureEpoch == dev.activeCap.epoch && dev.activeCap.epoch != 0) {
        return;
    }
    if (res->usage == D3D11_USAGE_IMMUTABLE) {
        return;
    }
    SnapshotResourceInitialState(dev, res);
}

void EnsureBoundWriteTargetsSnapshotted(DeviceContext& dev, bool isCompute) {
    if (!dev.IsRecording()) return;

    std::vector<std::shared_ptr<ResourceRecord>> toSnapRes;
    std::vector<std::shared_ptr<ViewRecord>>     toSnapUav;

    AcquireSRWLockShared(&dev.objLock);
    auto collectView = [&](ResourceId viewId, bool checkUavCounter) {
        if (viewId == kNullResourceId) return;
        auto it = dev.viewsById.find(viewId);
        if (it != dev.viewsById.end() && it->second) {
            if (it->second->resource) toSnapRes.push_back(it->second->resource);
            if (checkUavCounter && it->second->hasUavCounter) toSnapUav.push_back(it->second);
        }
    };
    auto collectRes = [&](ResourceId resId) {
        if (resId == kNullResourceId) return;
        auto it = dev.resourcesById.find(resId);
        if (it != dev.resourcesById.end() && it->second) {
            toSnapRes.push_back(it->second);
        }
    };

    if (isCompute) {
        for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumUAVs; ++i) {
            collectView(dev.liveState.csUavs[i], true);
        }
    } else {
        for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumRTVs; ++i) {
            collectView(dev.liveState.om.renderTargets[i], false);
        }
        collectView(dev.liveState.om.depthView, false);
        for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumUAVs; ++i) {
            collectView(dev.liveState.om.uavs[i], true);
        }
        for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumSO; ++i) {
            collectRes(dev.liveState.so.buffers[i]);
        }
    }
    ReleaseSRWLockShared(&dev.objLock);

    for (const auto& r : toSnapRes) {
        EnsurePreWriteSnapshot(dev, r);
    }
    for (const auto& u : toSnapUav) {
        SnapshotUavCounterInitialState(dev, u);
    }
}

void SnapshotReadOnlyReferencedAtCaptureEnd(DeviceContext& dev) {
    // Snapshot every referenced pre-existing resource that was NEVER written during the frame.
    // Because it wasn't modified during the frame, its live GPU contents now == frame-start contents!
    uint32_t snapCount = 0;
    for (const auto& res : dev.activeCap.capturedResources) {
        if (!res) continue;
        if (dev.activeCap.snapshottedThisFrame.find(res->id) != dev.activeCap.snapshottedThisFrame.end()) {
            continue;
        }
        if (res->createdAtCaptureEpoch == dev.activeCap.epoch && dev.activeCap.epoch != 0) {
            continue;
        }
        if (res->usage == D3D11_USAGE_IMMUTABLE) {
            continue;
        }
        if (SnapshotResourceInitialState(dev, res)) {
            ++snapCount;
        }
    }

    for (const auto& v : dev.activeCap.capturedViews) {
        if (v && v->hasUavCounter) {
            SnapshotUavCounterInitialState(dev, v);
        }
    }

    dcf_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(), 2, "ddi11cap",
                     "CaptureEnd initial-state readback complete: %u read-only resources snapshotted (total %zu initial states)",
                     snapCount, dev.activeCap.initialResources.size());
}

} // namespace dcf

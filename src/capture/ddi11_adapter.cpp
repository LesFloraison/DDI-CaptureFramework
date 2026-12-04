#include "capture/ddi11_adapter.h"

#include "capture/ddi11_device_hooks.h"
#include "capture/ddi11_state.h"
#include "capture/ipc_client.h"
#include "common/logging.h"

#include <cstring>

namespace dcf {
namespace {

HRESULT APIENTRY Hook_GetSupportedVersions(D3D10DDI_HADAPTER hAdapter,
                                           UINT32* puEntries,
                                           UINT64* pSupportedDDIInterfaceVersions) {
    auto rec = DdiRegistry::Get().FindAdapter(hAdapter.pDrvPrivate);
    if (!rec || !rec->origAdapterFuncs.pfnGetSupportedVersions) return E_FAIL;

    HRESULT hr = rec->origAdapterFuncs.pfnGetSupportedVersions(
        hAdapter, puEntries, pSupportedDDIInterfaceVersions);
    if (FAILED(hr) || !puEntries || !pSupportedDDIInterfaceVersions) {
        return hr;
    }

    // Cap D3D11 DDI versions at WDDM 2.6 so the runtime always negotiates exact
    // D3DWDDM2_6DDI_DEVICEFUNCS + DXGI1_6_1_DDI_BASE_FUNCTIONS + D3DWDDM2_6DDI_CORELAYER_DEVICECALLBACKS.
    const UINT32 origCount = *puEntries;
    UINT32 outCount = 0;
    bool hasWddm26 = false;
    bool strippedHigher = false;

    for (UINT32 i = 0; i < origCount; ++i) {
        const UINT64 ver   = pSupportedDDIInterfaceVersions[i];
        const UINT32 major = static_cast<UINT32>((ver >> 48) & 0xFFFFu);
        const UINT32 minor = static_cast<UINT32>((ver >> 32) & 0xFFFFu);

        if (major == D3D11_DDI_MAJOR_VERSION && minor > D3DWDDM2_6_DDI_MINOR_VERSION) {
            strippedHigher = true;
            continue;
        }
        if (major == D3D11_DDI_MAJOR_VERSION && minor == D3DWDDM2_6_DDI_MINOR_VERSION) {
            hasWddm26 = true;
        }
        pSupportedDDIInterfaceVersions[outCount++] = ver;
    }

    if (strippedHigher && !hasWddm26 && outCount < origCount) {
        pSupportedDDIInterfaceVersions[outCount++] = D3DWDDM2_6_DDI_SUPPORTED;
    }

    *puEntries = outCount;
    return hr;
}

HRESULT APIENTRY Hook_GetCaps(D3D10DDI_HADAPTER hAdapter,
                              const D3D10_2DDIARG_GETCAPS* pData) {
    auto rec = DdiRegistry::Get().FindAdapter(hAdapter.pDrvPrivate);
    if (!rec || !rec->origAdapterFuncs.pfnGetCaps) return E_FAIL;

    HRESULT hr = rec->origAdapterFuncs.pfnGetCaps(hAdapter, pData);
    if (SUCCEEDED(hr) && pData &&
        pData->Type == D3D11DDICAPS_THREADING &&
        pData->pData != nullptr &&
        pData->DataSize >= sizeof(D3D11DDI_THREADING_CAPS)) {
        // Mask off hardware command lists so d3d11.dll replays Deferred Contexts straight onto
        // our hooked Immediate Context DDI, while preserving FREETHREADED creation!
        auto* caps = static_cast<D3D11DDI_THREADING_CAPS*>(pData->pData);
        caps->Caps &= ~(D3D11DDICAPS_COMMANDLISTS | D3D11DDICAPS_COMMANDLISTS_BUILD_2);
    }
    return hr;
}

HRESULT APIENTRY Hook_CreateDevice(D3D10DDI_HADAPTER hAdapter,
                                   D3D10DDIARG_CREATEDEVICE* pCreateData) {
    auto rec = DdiRegistry::Get().FindAdapter(hAdapter.pDrvPrivate);
    if (!rec || !rec->origAdapterFuncs.pfnCreateDevice) return E_FAIL;

    const LONG logLvl = CaptureIpcClient::Get().GetLogLevel();
    const UINT iface  = pCreateData ? pCreateData->Interface : 0;
    const UINT major  = (iface >> 16) & 0xFFFFu;
    const UINT minor  = iface & 0xFFFFu;

    dcf_drv::DebugLog(logLvl, 2, "ddi11cap",
                     "CreateDevice called: Interface=0x%08X (major=%u, minor=%u), Version=0x%08X, Flags=0x%X",
                     iface, major, minor,
                     pCreateData ? pCreateData->Version : 0,
                     pCreateData ? pCreateData->Flags : 0);

    // Only hook D3D11 WDDM 2.6+ devices where D3DWDDM2_6DDI_DEVICEFUNCS & DXGI1_6_1_DDI_BASE_FUNCTIONS apply
    if (!pCreateData || !pCreateData->hDrvDevice.pDrvPrivate ||
        major != D3D11_DDI_MAJOR_VERSION || minor < D3DWDDM2_6_DDI_MINOR_VERSION ||
        !pCreateData->pWDDM2_6DeviceFuncs) {
        dcf_drv::DebugLog(logLvl, 1, "ddi11cap",
                         "Passing through unsupported DDI device Interface=0x%08X without capture hooks",
                         iface);
        return rec->origAdapterFuncs.pfnCreateDevice(hAdapter, pCreateData);
    }

    auto dev = std::make_shared<DeviceContext>();
    dev->hDrvDevice   = pCreateData->hDrvDevice.pDrvPrivate;
    dev->hRTDevice    = pCreateData->hRTDevice;
    dev->hRTCoreLayer = pCreateData->hRTCoreLayer;
    dev->ddiInterface = pCreateData->Interface;
    dev->ddiVersion   = pCreateData->Version;
    dev->pKTCallbacks = pCreateData->pKTCallbacks;

    // Populate DriverInit metadata
    dev->initParams.driverType         = D3D_DRIVER_TYPE_HARDWARE;
    dev->initParams.flags              = 0;
    dev->initParams.sdkVersion         = D3D11_SDK_VERSION;
    dev->initParams.numFeatureLevels   = 2;
    dev->initParams.featureLevels[0]   = D3D_FEATURE_LEVEL_11_1;
    dev->initParams.featureLevels[1]   = D3D_FEATURE_LEVEL_11_0;
    dev->initParams.adapterDescription = "NVIDIA GPU (DDI-CaptureFramework DDI11)";
    dev->initParams.vendorId           = 0x10DEu;

    // Wrap pWDDM2_6UMCallbacks to shield pfnSetErrorCb during internal staging readbacks
    const D3DWDDM2_6DDI_CORELAYER_DEVICECALLBACKS* origUmCbPtr = pCreateData->pWDDM2_6UMCallbacks;
    if (origUmCbPtr) {
        dev->origUMCallbacks    = *origUmCbPtr;
        dev->wrappedUMCallbacks = *origUmCbPtr;
        dev->wrappedUMCallbacks.pfnSetErrorCb = Hook_SetErrorCb;
        pCreateData->pWDDM2_6UMCallbacks = &dev->wrappedUMCallbacks;
    }

    // Pre-register before real CreateDevice so Hook_SetErrorCb resolves hRTCoreLayer cleanly
    DdiRegistry::Get().RegisterDevice(dev->hDrvDevice, dev->hRTCoreLayer.handle, dev);

    HRESULT hr = rec->origAdapterFuncs.pfnCreateDevice(hAdapter, pCreateData);

    // Restore caller struct field
    pCreateData->pWDDM2_6UMCallbacks = origUmCbPtr;

    if (FAILED(hr)) {
        dcf_drv::DebugLog(logLvl > 1 ? logLvl : 1, 1, "ddi11cap",
                         "orig CreateDevice failed (hr=0x%08X, Interface=0x%08X)",
                         static_cast<unsigned>(hr), iface);
        DdiRegistry::Get().UnregisterDevice(dev->hDrvDevice);
        return hr;
    }

    // Back up real NVIDIA tables and install our D3D11 + DXGI hooks
    dev->origFuncs     = *pCreateData->pWDDM2_6DeviceFuncs;
    dev->pRuntimeFuncs = pCreateData->pWDDM2_6DeviceFuncs;
    InstallDeviceHooks(*dev, pCreateData->pWDDM2_6DeviceFuncs);

    if (pCreateData->DXGIBaseDDI.pDXGIDDIBaseFunctions6_1) {
        dev->origDxgiFuncs     = *pCreateData->DXGIBaseDDI.pDXGIDDIBaseFunctions6_1;
        dev->pRuntimeDxgiFuncs = pCreateData->DXGIBaseDDI.pDXGIDDIBaseFunctions6_1;
        InstallDxgiHooks(*dev, pCreateData->DXGIBaseDDI.pDXGIDDIBaseFunctions6_1);
    }

    CaptureIpcClient::Get().EnsureConnected();

    dcf_drv::DebugLog(logLvl, 2, "ddi11cap",
                     "Hooked D3D11 WDDM2.6 device=%p (dxgi6_1=%p, ctxId=%llu)",
                     dev->hDrvDevice,
                     static_cast<void*>(dev->pRuntimeDxgiFuncs),
                     static_cast<unsigned long long>(dev->immediateContextId));
    return hr;
}

HRESULT APIENTRY Hook_CloseAdapter(D3D10DDI_HADAPTER hAdapter) {
    auto rec = DdiRegistry::Get().UnregisterAdapter(hAdapter.pDrvPrivate);
    if (!rec || !rec->origAdapterFuncs.pfnCloseAdapter) return S_OK;
    return rec->origAdapterFuncs.pfnCloseAdapter(hAdapter);
}

} // namespace

HRESULT AttachAdapter10_2(D3D10DDIARG_OPENADAPTER* pOpenArgs, HMODULE hOrigNvldumd) {
    if (!pOpenArgs || !pOpenArgs->hAdapter.pDrvPrivate || !pOpenArgs->pAdapterFuncs_2) {
        return E_INVALIDARG;
    }

    auto rec = std::make_shared<AdapterRecord>();
    rec->hDrvAdapter      = pOpenArgs->hAdapter.pDrvPrivate;
    rec->origAdapterFuncs = *pOpenArgs->pAdapterFuncs_2;
    rec->pRuntimeTable    = pOpenArgs->pAdapterFuncs_2;
    rec->hOrigNvldumd     = hOrigNvldumd;

    DdiRegistry::Get().RegisterAdapter(rec->hDrvAdapter, rec);

    if (rec->origAdapterFuncs.pfnGetSupportedVersions) {
        pOpenArgs->pAdapterFuncs_2->pfnGetSupportedVersions = Hook_GetSupportedVersions;
    }
    if (rec->origAdapterFuncs.pfnGetCaps) {
        pOpenArgs->pAdapterFuncs_2->pfnGetCaps = Hook_GetCaps;
    }
    if (rec->origAdapterFuncs.pfnCreateDevice) {
        pOpenArgs->pAdapterFuncs_2->pfnCreateDevice = Hook_CreateDevice;
    }
    if (rec->origAdapterFuncs.pfnCloseAdapter) {
        pOpenArgs->pAdapterFuncs_2->pfnCloseAdapter = Hook_CloseAdapter;
    }

    CaptureIpcClient::Get().EnsureConnected();

    dcf_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(), 2, "ddi11cap",
                     "Attached D3D11 adapter=%p (OpenAdapter10_2 Interface=0x%08X, Version=0x%08X)",
                     rec->hDrvAdapter, pOpenArgs->Interface, pOpenArgs->Version);
    return S_OK;
}

} // namespace dcf

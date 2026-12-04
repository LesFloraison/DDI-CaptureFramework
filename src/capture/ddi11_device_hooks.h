#pragma once

#include "capture/ddi11_state.h"

namespace dcf {

// Installs all D3D11 WDDM 2.6 DDI device function hooks into pRuntimeFuncs
// (backing up NVIDIA's originals in dev.origFuncs beforehand).
void InstallDeviceHooks(DeviceContext& dev, D3DWDDM2_6DDI_DEVICEFUNCS* pRuntimeFuncs);

// Installs all DXGI 1.6.1 DDI base function hooks into pRuntimeDxgiFuncs
// (backing up NVIDIA's originals in dev.origDxgiFuncs beforehand).
void InstallDxgiHooks(DeviceContext& dev, DXGI1_6_1_DDI_BASE_FUNCTIONS* pRuntimeDxgiFuncs);

} // namespace dcf

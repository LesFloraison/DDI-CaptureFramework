#pragma once

#include "capture/ddi11_state.h"

#include <string>

namespace rd {

// Assembles the complete RenderDuck v1.44 D3D11 .rdc chunk stream from dev.activeCap
// and streams it out-of-process to rd_ctl.exe via Local\RdDrvDataRing_v1.
// Returns the saved .rdc file path in outSavedPath on success.
bool AssembleAndStreamRdcCapture(DeviceContext& dev, std::wstring& outSavedPath);

} // namespace rd

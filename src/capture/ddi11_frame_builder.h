#pragma once

#include "capture/ddi11_state.h"

#include <string>

namespace dcf {

// Assembles the complete RenderDoc-compatible D3D11 .rdc chunk stream from dev.activeCap
// and streams it out-of-process to dcf_ctl.exe via Local\DcfDataRing_v1.
// Returns the saved .rdc file path in outSavedPath on success.
bool AssembleAndStreamRdcCapture(DeviceContext& dev, std::wstring& outSavedPath);

} // namespace dcf

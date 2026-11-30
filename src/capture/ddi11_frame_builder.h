#pragma once

#include "capture/ddi11_state.h"

#include <string>

namespace rd {

// Assembles the complete RenderDuck v1.44 D3D11 .rdc capture stream from dev.activeCap
// and writes it (LZ4-compressed) to outFilePath.
bool AssembleAndWriteRdcCapture(DeviceContext& dev, const std::wstring& outFilePath);

} // namespace rd

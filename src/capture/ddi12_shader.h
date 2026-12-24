#pragma once

#include "capture/ddi12_headers.h"

namespace dcf::ddi12 {
// Prefer the original complete container. For an isolated SM4/5 token stream,
// preserve the instructions and reconstruct stage linkage from DDI metadata.
bool RecoverShader(const D3D12DDIARG_CREATE_SHADER_0026& args, std::vector<uint8_t>& bytes);
} // namespace dcf::ddi12

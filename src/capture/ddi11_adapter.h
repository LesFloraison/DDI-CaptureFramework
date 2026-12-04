#pragma once

#include "capture/ddi11_headers.h"

namespace dcf {

// Attaches D3D11 DDI adapter hooks after the real NVIDIA OpenAdapter10_2 succeeds.
// Never replaces hAdapter.pDrvPrivate.
HRESULT AttachAdapter10_2(D3D10DDIARG_OPENADAPTER* pOpenArgs, HMODULE hOrigNvldumd);

} // namespace dcf

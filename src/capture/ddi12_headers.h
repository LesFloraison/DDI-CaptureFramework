#pragma once
#include <windows.h>
#include <winternl.h>
#include <d3d9types.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#pragma warning(push, 3)
#pragma warning(disable: 4201 4324 4100 4127 4200 4505)
#include <d3dkmthk.h>
#include <d3dumddi.h>
#include <dxgiddi.h>
#include <d3d12umddi.h>
#pragma warning(pop)
#include <vector>
#include <cstdint>
namespace dcf::ddi12 {
bool SerializeRoot(const D3D12DDI_ROOT_SIGNATURE_0100& root, std::vector<uint8_t>& bytes);
bool SerializeRoot(const D3D12DDI_ROOT_SIGNATURE_0013& root, std::vector<uint8_t>& bytes);
bool ShaderContainer(const UINT* code, std::vector<uint8_t>& bytes);
}

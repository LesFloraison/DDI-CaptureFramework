#pragma once
// Keep the WDK D3D12 and D3D11 declarations in separate translation units.
namespace dcf {
bool AttachAdapter12(void* openAdapterArgs) noexcept;
}

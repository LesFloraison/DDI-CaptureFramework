#include "capture/ddi12_headers.h"
#include "capture/dxbc_recover.h"
#include "rdc/rdc_writer.h"

namespace dcf::ddi12 {
namespace {
// RTS0 offsets are relative to the first byte after the part header. Serialize
// directly so the UMD never calls into the D3D12 runtime while it holds locks.
template<class Root>
bool Encode(const Root& root, std::vector<uint8_t>& bytes) {
    bytes.clear();
    if (root.NumParameters > 64 || root.NumStaticSamplers > 2048 ||
        (root.NumParameters && !root.pRootParameters) ||
        (root.NumStaticSamplers && !root.pStaticSamplers)) return false;

    ByteStream s;
    s.Write<uint32_t>(0x43425844); // DXBC
    for (int i = 0; i < 4; ++i) s.Write<uint32_t>(0);
    s.Write<uint32_t>(1);
    s.Write<uint32_t>(0); // file length
    s.Write<uint32_t>(1);
    s.Write<uint32_t>(36);
    s.Write<uint32_t>(0x30535452); // RTS0
    s.Write<uint32_t>(0);
    const size_t base = s.Size();
    auto offset = [&]() { return static_cast<uint32_t>(s.Size() - base); };
    // 1.2 extends the static sampler records. Use 1.1 when no flags are needed.
    bool v12 = false;
    if constexpr (requires { root.pStaticSamplers[0].Flags; }) {
        for (UINT i = 0; i < root.NumStaticSamplers; ++i)
            v12 |= root.pStaticSamplers[i].Flags != 0;
    }
    s.Write<uint32_t>(v12 ? 3 : 2);
    s.Write(root.NumParameters);
    s.Write<uint32_t>(24);
    s.Write(root.NumStaticSamplers);
    s.Write<uint32_t>(0);
    s.Write(root.Flags);
    for (UINT i = 0; i < root.NumParameters; ++i) {
        const auto& p = root.pRootParameters[i];
        s.Write(p.ParameterType);
        s.Write(p.ShaderVisibility);
        s.Write<uint32_t>(0);
    }
    for (UINT i = 0; i < root.NumParameters; ++i) {
        const auto& p = root.pRootParameters[i];
        s.WriteAt(base + 24 + 12 * i + 8, offset());
        switch (p.ParameterType) {
        case D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
            const auto& table = p.DescriptorTable;
            if (table.NumDescriptorRanges > 65536 ||
                (table.NumDescriptorRanges && !table.pDescriptorRanges)) return false;
            s.Write(table.NumDescriptorRanges);
            s.Write<uint32_t>(offset() + 4);
            static_assert(sizeof(D3D12DDI_DESCRIPTOR_RANGE_0013) == 24);
            s.WriteRaw(table.pDescriptorRanges, size_t(table.NumDescriptorRanges) * 24);
            break;
        }
        case D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
            s.Write(p.Constants);
            break;
        case D3D12DDI_ROOT_PARAMETER_TYPE_CBV:
        case D3D12DDI_ROOT_PARAMETER_TYPE_SRV:
        case D3D12DDI_ROOT_PARAMETER_TYPE_UAV:
            s.Write(p.Descriptor);
            break;
        default: return false;
        }
    }
    s.WriteAt(base + 16, offset());
    for (UINT i = 0; i < root.NumStaticSamplers; ++i) {
        static_assert(sizeof(D3D12DDI_STATIC_SAMPLER) == 52);
        s.WriteRaw(&root.pStaticSamplers[i], v12 ? 56 : 52);
    }
    s.WriteAt(40, offset());
    s.WriteAt(24, static_cast<uint32_t>(s.Size()));
    if (!HashDxbcContainer(s.Data(), s.Size())) return false;
    bytes = s.TakeBytes();
    return true;
}
} // namespace

bool SerializeRoot(const D3D12DDI_ROOT_SIGNATURE_0100& root, std::vector<uint8_t>& bytes) {
    return Encode(root, bytes);
}
bool SerializeRoot(const D3D12DDI_ROOT_SIGNATURE_0013& root, std::vector<uint8_t>& bytes) {
    return Encode(root, bytes);
}

// Accept either a complete container or a pointer into its SHDR/SHEX/DXIL chunk.
// Reject cache-only references and raw instructions lacking the original signature.
bool ShaderContainer(const UINT* code, std::vector<uint8_t>& bytes) {
    bytes.clear();
    if (!code) return false;
    if (*code != 0x43425844) return RecoverFullDxbcFromPCode(code, bytes);
    const uint32_t size = code[6], count = code[7];
    if (code[5] != 1 || !count || count > 256 || size < 32 + 4 * count ||
        size > 64 * 1024 * 1024) return false;
    bool executable = false;
    for (uint32_t i = 0; i < count; ++i) {
        const UINT offset = code[8 + i];
        if (offset % 4 || offset < 32 + count * 4 || offset > size - 8) return false;
        const UINT* part = code + offset / 4;
        if (part[1] > size - offset - 8) return false;
        executable |= part[0] == 0x52444853 || part[0] == 0x58454853 || part[0] == 0x4c495844;
    }
    if (!executable) return false;
    const auto* first = reinterpret_cast<const uint8_t*>(code);
    bytes.assign(first, first + size);
    return true;
}
} // namespace dcf::ddi12

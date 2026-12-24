#include "capture/ddi12_shader.h"

#include "capture/dxbc_recover.h"

#include <bit>
#include <cstring>

namespace dcf::ddi12 {
namespace {

// Copy only while the DDI arguments are live. Incomplete cache records cannot
// be used to recover a shader and must not cause a fault in the target process.
bool CopyChecked(void* out, const void* in, size_t n) {
    __try {
        std::memcpy(out, in, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool Signature(const D3D12DDIARG_SIGNATURE_ENTRY_0012* entries, UINT count,
               bool psOutput, std::vector<DxbcSigEntry>& dst) {
    if (!count) return true;
    if (!entries || count > 128) return false;
    dst.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        D3D12DDIARG_SIGNATURE_ENTRY_0012 in{};
        if (!CopyChecked(&in, entries + i, sizeof(in))) return false;
        if (!in.Mask || (in.Mask & 0xf0) || in.Stream || in.Register >= 32 ||
            in.RegisterComponentType > D3D10_SB_REGISTER_COMPONENT_FLOAT32)
            return false;
        auto& e = dst.emplace_back();
        e.systemValue = in.SystemValue;
        e.registerNum = in.Register;
        e.mask = e.rwMask = in.Mask;
        e.componentType = in.RegisterComponentType;
        e.minPrecision = in.MinPrecision;
        if (psOutput) {
            // FXC writes SV_TargetN as a user semantic (SystemValue == 0).
            if (in.Register >= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) return false;
            e.systemValue = 0;
            e.semanticName = "SV_Target";
            e.semanticIndex = in.Register;
        } else if (in.SystemValue == D3D10_SB_NAME_UNDEFINED) {
            // Original HLSL identifiers are not present in raw tokens. Both stages
            // and the reconstructed IA layout use the same register-based names.
            // Packed variables may share one register but never the same first lane.
            e.semanticName = "TEXCOORD";
            e.semanticIndex = in.Register + 32u * std::countr_zero(UINT(in.Mask));
        } else if (in.SystemValue > D3D10_SB_NAME_SAMPLE_INDEX) {
            return false;
        }
    }
    return true;
}

bool ValidProgram(const std::vector<UINT>& code, UINT stage) {
    bool threadGroup = false;
    for (size_t pos = 2; pos < code.size();) {
        const auto op = DECODE_D3D10_SB_OPCODE_TYPE(code[pos]);
        UINT length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(code[pos]);
        if (op == D3D10_SB_OPCODE_CUSTOMDATA) {
            if (pos + 1 >= code.size() || code[pos + 1] < 2) return false;
            length = code[pos + 1];
        }
        if (!length || length > code.size() - pos) return false;
        if (op == D3D11_SB_OPCODE_DCL_THREAD_GROUP) threadGroup = true;
        pos += length;
    }
    return threadGroup == (stage == D3D11_SB_COMPUTE_SHADER);
}

} // namespace

bool RecoverShader(const D3D12DDIARG_CREATE_SHADER_0026& args, std::vector<uint8_t>& bytes) {
    if (ShaderContainer(args.pShaderCode, bytes)) return true;
    UINT header[2]{};
    if (!args.pShaderCode || !CopyChecked(header, args.pShaderCode, sizeof(header))) return false;
    const auto stage = DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(header[0]);
    if (stage != D3D10_SB_VERTEX_SHADER && stage != D3D10_SB_PIXEL_SHADER &&
        stage != D3D11_SB_COMPUTE_SHADER) return false;
    const UINT model = header[0] & 0xffff;
    if (model != 0x40 && model != 0x41 && model != 0x50 && model != 0x51) return false;
    if (header[1] < 3 || header[1] > 16u * 1024 * 1024) return false;
    std::vector<UINT> tokens(header[1]);
    if (!CopyChecked(tokens.data(), args.pShaderCode, tokens.size() * sizeof(UINT)) ||
        tokens[0] != header[0] || tokens[1] != tokens.size() || !ValidProgram(tokens, stage))
        return false;

    std::vector<DxbcSigEntry> input, output;
    if (stage != D3D11_SB_COMPUTE_SHADER) {
        D3D12DDIARG_STAGE_IO_SIGNATURES sig{};
        if (!args.IOSignatures.Standard ||
            !CopyChecked(&sig, args.IOSignatures.Standard, sizeof(sig))) return false;
        if (!Signature(sig.pInputSignature, sig.NumInputSignatureEntries, false, input) ||
            !Signature(sig.pOutputSignature, sig.NumOutputSignatureEntries,
                       stage == D3D10_SB_PIXEL_SHADER, output)) return false;
        if (stage == D3D10_SB_VERTEX_SHADER && output.empty()) return false;
    }
    return SynthesizeDxbcContainer(tokens.data(), input.data(), UINT(input.size()),
                                   output.data(), UINT(output.size()), nullptr, 0, bytes);
}
} // namespace dcf::ddi12

#include "capture/ddi12_headers.h"
#include "capture/ddi12_adapter.h"
#include "capture/ddi12_shader.h"
#include "capture/dxbc_recover.h"
#include <cstdio>
#include <cstring>
#include <d3dcompiler.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "Failed line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

namespace {
// Copy the executable chunk without the surrounding DXBC header. This forces
// recovery to use only the token stream and the signature sent to the UMD.
std::vector<UINT> ExtractTokens(const void* dxbc, size_t size) {
    const auto words = static_cast<const UINT*>(dxbc);
    if (size < 32 || words[7] > (size - 32) / 4) return {};
    for (UINT i = 0; i < words[7]; ++i) {
        const UINT offset = words[8 + i];
        if (offset % 4 || offset > size - 8) return {};
        const UINT* part = words + offset / 4;
        if (part[0] != MAKEFOURCC('S','H','E','X') && part[0] != MAKEFOURCC('S','H','D','R'))
            continue;
        if (part[1] % 4 || part[1] > size - offset - 8) return {};
        return {part + 2, part + 2 + part[1] / 4};
    }
    return {};
}

int CheckTokens(const char* source, const char* profile, const D3D12DDIARG_STAGE_IO_SIGNATURES* io,
                std::vector<uint8_t>& recovered) {
    using namespace dcf::ddi12;
    ComPtr<ID3DBlob> compiled;
    CHECK(SUCCEEDED(D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr,
                               "main", profile, 0, 0, &compiled, nullptr)));
    auto tokens = ExtractTokens(compiled->GetBufferPointer(), compiled->GetBufferSize());
    CHECK(tokens.size() >= 4 && tokens[1] == tokens.size());
    CHECK(!ShaderContainer(tokens.data(), recovered));
    D3D12DDIARG_CREATE_SHADER_0026 args{};
    args.pShaderCode = tokens.data();
    args.IOSignatures.Standard = io;
    CHECK(RecoverShader(args, recovered));
    CHECK(dcf::VerifyDxbcDigest(recovered.data(), recovered.size()));
    CHECK(ExtractTokens(recovered.data(), recovered.size()) == tokens);
    ComPtr<ID3DBlob> disassembly;
    CHECK(SUCCEEDED(D3DDisassemble(recovered.data(), recovered.size(), 0, nullptr, &disassembly)));

    std::vector<uint8_t> rejected;
    if (io) {
        args.IOSignatures.Standard = nullptr;
        CHECK(!RecoverShader(args, rejected) && rejected.empty());
        auto invalid = *io;
        auto entry = io->pOutputSignature[0];
        entry.Mask = 0x10;
        invalid.pOutputSignature = &entry;
        invalid.NumOutputSignatureEntries = 1;
        args.IOSignatures.Standard = &invalid;
        CHECK(!RecoverShader(args, rejected) && rejected.empty());
        args.IOSignatures.Standard = io;
    } else {
        // A compute program without dcl_thread_group cannot be replayed.
        const UINT noGroup[] = {tokens[0], 3, 0x01000000u | D3D10_SB_OPCODE_RET};
        args.pShaderCode = noGroup;
        CHECK(!RecoverShader(args, rejected) && rejected.empty());
        args.pShaderCode = tokens.data();
    }
    tokens[2] = 0; // A non-custom instruction must have nonzero length.
    CHECK(!RecoverShader(args, rejected) && rejected.empty());
    tokens[2] = D3D10_SB_OPCODE_CUSTOMDATA;
    tokens[3] = tokens[1]; // Payload extends past the end of the token stream.
    CHECK(!RecoverShader(args, rejected) && rejected.empty());
    return 0;
}

int TestBareShaders() {
    // VS outputs a position and two float2 values packed into register 1.
    // The original HLSL names are unavailable to the DDI.
    auto entry = [](UINT reg, BYTE mask, D3D10_SB_NAME sv = D3D10_SB_NAME_UNDEFINED) {
        D3D12DDIARG_SIGNATURE_ENTRY_0012 e{};
        e.Register = reg;
        e.Mask = mask;
        e.SystemValue = sv;
        e.RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_FLOAT32;
        return e;
    };
    D3D12DDIARG_SIGNATURE_ENTRY_0012 input[] = {entry(0, 3), entry(1, 3)};
    D3D12DDIARG_SIGNATURE_ENTRY_0012 varyings[] = {
        entry(0, 15, D3D10_SB_NAME_POSITION), entry(1, 3), entry(1, 12)};
    D3D12DDIARG_SIGNATURE_ENTRY_0012 targets[] = {entry(0, 15), entry(1, 15)};
    D3D12DDIARG_STAGE_IO_SIGNATURES vsIO{}, psIO{};
    vsIO.pInputSignature = input;
    vsIO.NumInputSignatureEntries = 2;
    vsIO.pOutputSignature = psIO.pInputSignature = varyings;
    vsIO.NumOutputSignatureEntries = psIO.NumInputSignatureEntries = 3;
    psIO.pOutputSignature = targets;
    psIO.NumOutputSignatureEntries = 2;
    std::vector<uint8_t> data;
    std::vector<dcf::DxbcSigParam> vsIn, vsOut, psIn, psOut;
    CHECK(CheckTokens(R"(
        void main(float2 p:POSITION, float2 uv:TEXCOORD, out float4 pos:SV_Position,
                  out float2 a:COLOR0, out float2 b:COLOR1) {
            pos = float4(p,0,1); a = uv; b = p;
        })", "vs_5_0", &vsIO, data) == 0);
    CHECK(dcf::ParseDxbcInputSignature(data.data(), data.size(), vsIn));
    CHECK(vsIn.size() == 2 && vsIn[0].semanticName == "TEXCOORD" && vsIn[1].semanticIndex == 1);
    CHECK(dcf::ParseDxbcOutputSignature(data.data(), data.size(), vsOut));
    CHECK(vsOut.size() == 3 && vsOut[0].semanticName == "SV_Position");
    CHECK(vsOut[1].semanticIndex != vsOut[2].semanticIndex);
    CHECK(CheckTokens(R"(
        void main(float4 pos:SV_Position, float2 a:COLOR0, float2 b:COLOR1,
                  out float4 x:SV_Target0, out float4 y:SV_Target1) {
            x = float4(a,b); y = pos;
        })", "ps_5_0", &psIO, data) == 0);
    CHECK(dcf::ParseDxbcInputSignature(data.data(), data.size(), psIn));
    CHECK(psIn.size() == vsOut.size());
    for (size_t i = 0; i < psIn.size(); ++i) {
        CHECK(psIn[i].semanticName == vsOut[i].semanticName &&
              psIn[i].semanticIndex == vsOut[i].semanticIndex &&
              psIn[i].registerNum == varyings[i].Register && psIn[i].mask == varyings[i].Mask);
    }
    CHECK(dcf::ParseDxbcOutputSignature(data.data(), data.size(), psOut));
    CHECK(psOut.size() == 2 && psOut[0].semanticName == "SV_Target" && psOut[0].semanticIndex == 0);
    CHECK(psOut[1].semanticName == "SV_Target" && psOut[1].semanticIndex == 1);
    CHECK(CheckTokens(R"(
        RWStructuredBuffer<uint> output : register(u0);
        [numthreads(8,1,1)] void main(uint3 id:SV_DispatchThreadID) {
            output[id.x] = id.x;
        })", "cs_5_0", nullptr, data) == 0);
    return 0;
}
} // namespace

int main() {
    using namespace dcf::ddi12;
    std::vector<uint8_t> data;
    D3D12DDI_DESCRIPTOR_RANGE_0013 range{};
    range.NumDescriptors = 4;
    range.BaseShaderRegister = 2;
    D3D12DDI_ROOT_PARAMETER_0013 params[3]{};
    params[0].DescriptorTable = {1, &range};
    params[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, 1, 4};
    params[2].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_CBV;
    params[2].Descriptor.ShaderRegister = 2;
    D3D12DDI_ROOT_SIGNATURE_0100 root{};
    root.NumParameters = 3;
    root.pRootParameters = params;
    CHECK(SerializeRoot(root, data));
    CHECK(dcf::VerifyDxbcDigest(data.data(), data.size()));
    ComPtr<ID3D12VersionedRootSignatureDeserializer> des;
    CHECK(SUCCEEDED(D3D12CreateVersionedRootSignatureDeserializer(data.data(), data.size(), IID_PPV_ARGS(&des))));
    const auto& r = des->GetUnconvertedRootSignatureDesc()->Desc_1_1;
    CHECK(r.NumParameters == 3 && r.pParameters[0].DescriptorTable.pDescriptorRanges[0].BaseShaderRegister == 2);
    CHECK(r.pParameters[1].Constants.Num32BitValues == 4 && r.pParameters[2].Descriptor.ShaderRegister == 2);
    root.pRootParameters = nullptr;
    CHECK(!SerializeRoot(root, data) && data.empty());
    const char* vs = "float4 main(float2 p:POSITION,float2 uv:TEXCOORD1):SV_Position{return float4(p,uv);}";
    ComPtr<ID3DBlob> shader;
    CHECK(SUCCEEDED(D3DCompile(vs, strlen(vs), nullptr, nullptr, nullptr, "main", "vs_5_0",0,0,&shader,nullptr)));
    auto words = static_cast<const UINT*>(shader->GetBufferPointer());
    CHECK(ShaderContainer(words, data) && data.size() == shader->GetBufferSize());
    D3D12DDIARG_CREATE_SHADER_0026 complete{};
    complete.pShaderCode = words;
    CHECK(RecoverShader(complete, data) && data.size() == shader->GetBufferSize());
    CHECK(std::memcmp(data.data(), words, data.size()) == 0);
    std::vector<dcf::DxbcSigParam> inputs;
    CHECK(dcf::ParseDxbcInputSignature(data.data(),data.size(),inputs));
    CHECK(inputs.size() == 2 && inputs[1].semanticName == "TEXCOORD" && inputs[1].semanticIndex == 1);
    CHECK(!ShaderContainer(nullptr, data));
    CHECK(TestBareShaders() == 0);
    std::puts("PASS: DDI12 root signature deserialization, full DXBC and bare VS/PS/CS recovery");
    return 0;
}

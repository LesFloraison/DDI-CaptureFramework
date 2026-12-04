#include "capture/dxbc_recover.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr uint32_t MakeFourCC(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

const uint32_t* FindPCodeInDxbc(const void* dxbc, size_t size, uint32_t& outCodeBytes) {
    outCodeBytes = 0;
    const auto* bytes = static_cast<const uint8_t*>(dxbc);
    if (!bytes || size < 32) return nullptr;
    uint32_t numChunks = 0;
    std::memcpy(&numChunks, bytes + 28, 4);
    const uint32_t* offsets = reinterpret_cast<const uint32_t*>(bytes + 32);
    for (uint32_t i = 0; i < numChunks; ++i) {
        uint32_t off = offsets[i];
        if (off + 8 > size) continue;
        uint32_t fourcc = 0, len = 0;
        std::memcpy(&fourcc, bytes + off, 4);
        std::memcpy(&len, bytes + off + 4, 4);
        if (fourcc == MakeFourCC('S', 'H', 'E', 'X') || fourcc == MakeFourCC('S', 'H', 'D', 'R')) {
            outCodeBytes = len;
            return reinterpret_cast<const uint32_t*>(bytes + off + 8);
        }
    }
    return nullptr;
}

bool CompileShader(const char* src, const char* entry, const char* target,
                   std::vector<uint8_t>& outBytes) {
    ID3DBlob* blob = nullptr;
    ID3DBlob* err  = nullptr;
    HRESULT hr = D3DCompile(src, std::strlen(src), "test_shader.hlsl", nullptr, nullptr,
                            entry, target, D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION,
                            0, &blob, &err);
    if (FAILED(hr) || !blob) {
        if (err) {
            std::printf("D3DCompile failed: %s\n", static_cast<const char*>(err->GetBufferPointer()));
            err->Release();
        }
        return false;
    }
    outBytes.resize(blob->GetBufferSize());
    std::memcpy(outBytes.data(), blob->GetBufferPointer(), blob->GetBufferSize());
    blob->Release();
    if (err) err->Release();
    return true;
}

} // namespace

int main() {
    std::printf("=== DXBC Recovery & Synthesis Unit Test ===\n");

    const char* kVsSrc = R"(
        struct VSIn {
            float3 pos : POSITION;
            float4 col : COLOR0;
        };
        struct VSOut {
            float4 pos : SV_Position;
            float4 col : COLOR0;
        };
        cbuffer PerDraw : register(b0) {
            float4 tint;
        };
        VSOut main(VSIn v) {
            VSOut o;
            o.pos = float4(v.pos, 1.0f);
            o.col = v.col * tint;
            return o;
        }
    )";

    const char* kPsSrc = R"(
        struct PSIn {
            float4 pos : SV_Position;
            float4 col : COLOR0;
        };
        float4 main(PSIn i) : SV_Target0 {
            return i.col;
        }
    )";

    std::vector<uint8_t> vsOrig, psOrig;
    if (!CompileShader(kVsSrc, "main", "vs_5_0", vsOrig) ||
        !CompileShader(kPsSrc, "main", "ps_5_0", psOrig)) {
        std::printf("[FAIL] HLSL compilation failed\n");
        return 1;
    }
    std::printf("[OK] Compiled VS (%zu bytes) and PS (%zu bytes) via d3dcompiler\n",
                vsOrig.size(), psOrig.size());

    // 1. Verify our DXBC MD5-variant checksum matches Microsoft's compiler output!
    if (!dcf::VerifyDxbcDigest(vsOrig.data(), vsOrig.size())) {
        std::printf("[FAIL] VerifyDxbcDigest failed on VS compiled by d3dcompiler!\n");
        return 2;
    }
    if (!dcf::VerifyDxbcDigest(psOrig.data(), psOrig.size())) {
        std::printf("[FAIL] VerifyDxbcDigest failed on PS compiled by d3dcompiler!\n");
        return 3;
    }
    std::printf("[OK] DXBC MD5-variant digest matches Microsoft d3dcompiler 100%%\n");

    // 2. Test backward scan from raw pCode inside the original DXBC container
    uint32_t vsCodeBytes = 0, psCodeBytes = 0;
    const uint32_t* vsPCode = FindPCodeInDxbc(vsOrig.data(), vsOrig.size(), vsCodeBytes);
    const uint32_t* psPCode = FindPCodeInDxbc(psOrig.data(), psOrig.size(), psCodeBytes);
    if (!vsPCode || !psPCode) {
        std::printf("[FAIL] Could not locate SHEX pCode in compiled shaders\n");
        return 4;
    }

    std::vector<uint8_t> vsRecovered, psRecovered;
    if (!dcf::RecoverFullDxbcFromPCode(vsPCode, vsRecovered) || vsRecovered != vsOrig) {
        std::printf("[FAIL] RecoverFullDxbcFromPCode failed for VS (size=%zu vs %zu)\n",
                    vsRecovered.size(), vsOrig.size());
        return 5;
    }
    if (!dcf::RecoverFullDxbcFromPCode(psPCode, psRecovered) || psRecovered != psOrig) {
        std::printf("[FAIL] RecoverFullDxbcFromPCode failed for PS (size=%zu vs %zu)\n",
                    psRecovered.size(), psOrig.size());
        return 6;
    }
    std::printf("[OK] Backward scan recovered byte-identical full DXBC (with RDEF/SDBG/ISGN/OSGN)\n");

    // 3. Test ISGN parsing for InputLayout semantic resolution
    std::vector<dcf::DxbcSigParam> vsInputs;
    if (!dcf::ParseDxbcInputSignature(vsRecovered.data(), vsRecovered.size(), vsInputs) ||
        vsInputs.size() != 2 ||
        vsInputs[0].semanticName != "POSITION" || vsInputs[0].registerNum != 0 ||
        vsInputs[1].semanticName != "COLOR" || vsInputs[1].registerNum != 1) {
        std::printf("[FAIL] ParseDxbcInputSignature mismatch (count=%zu)\n", vsInputs.size());
        return 7;
    }
    std::printf("[OK] ParseDxbcInputSignature resolved reg0=%s%u, reg1=%s%u\n",
                vsInputs[0].semanticName.c_str(), vsInputs[0].semanticIndex,
                vsInputs[1].semanticName.c_str(), vsInputs[1].semanticIndex);

    // 4. Test isolated heap pCode (backward scan MUST fail safely, fallback MUST synthesize valid DXBC)
    std::vector<uint32_t> isolatedVsCode(vsCodeBytes / 4);
    std::memcpy(isolatedVsCode.data(), vsPCode, vsCodeBytes);

    std::vector<uint8_t> shouldFail;
    if (dcf::RecoverFullDxbcFromPCode(isolatedVsCode.data(), shouldFail)) {
        std::printf("[FAIL] Backward scan unexpectedly succeeded on isolated code buffer!\n");
        return 8;
    }

    dcf::DxbcSigEntry synthIn[2] = {};
    synthIn[0].registerNum = 0; synthIn[0].mask = 0x7; synthIn[0].rwMask = 0x7; synthIn[0].componentType = 3;
    synthIn[1].registerNum = 1; synthIn[1].mask = 0xF; synthIn[1].rwMask = 0xF; synthIn[1].componentType = 3;
    dcf::DxbcSigEntry synthOut[2] = {};
    synthOut[0].systemValue = 1; synthOut[0].registerNum = 0; synthOut[0].mask = 0xF; synthOut[0].rwMask = 0x0; synthOut[0].componentType = 3;
    synthOut[1].systemValue = 0; synthOut[1].registerNum = 1; synthOut[1].mask = 0xF; synthOut[1].rwMask = 0x0; synthOut[1].componentType = 3;

    auto synthRes = dcf::RecoverOrSynthesizeDxbc(isolatedVsCode.data(), synthIn, 2, synthOut, 2, nullptr, 0);
    if (synthRes.recoveredOriginal || synthRes.bytecode.empty() ||
        !dcf::VerifyDxbcDigest(synthRes.bytecode.data(), synthRes.bytecode.size())) {
        std::printf("[FAIL] SynthesizeDxbcContainer failed or invalid digest!\n");
        return 9;
    }
    std::printf("[OK] SynthesizeDxbcContainer built valid %zu-byte DXBC with valid checksum\n",
                synthRes.bytecode.size());

    // 5. Verify D3D11 runtime actually accepts the synthesized DXBC!
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                   &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (SUCCEEDED(hr) && dev) {
        ID3D11VertexShader* vsObj = nullptr;
        hr = dev->CreateVertexShader(synthRes.bytecode.data(), synthRes.bytecode.size(), nullptr, &vsObj);
        if (FAILED(hr) || !vsObj) {
            std::printf("[FAIL] D3D11 CreateVertexShader rejected synthesized DXBC (hr=0x%08X)\n",
                        static_cast<unsigned>(hr));
            ctx->Release();
            dev->Release();
            return 10;
        }
        std::printf("[OK] D3D11 CreateVertexShader accepted synthesized DXBC cleanly!\n");
        vsObj->Release();
        ctx->Release();
        dev->Release();
    } else {
        std::printf("[WARN] Could not create WARP D3D11 device (hr=0x%08X), skipping runtime shader load check\n",
                    static_cast<unsigned>(hr));
    }

    std::printf("=== ALL DXBC RECOVERY TESTS PASSED ===\n");
    return 0;
}

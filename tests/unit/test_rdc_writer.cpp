#include "rdc/d3d11_chunk_writer.h"
#include "rdc/rdc_writer.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

bool CompileShader(const char* src, const char* entry, const char* target,
                   std::vector<uint8_t>& outBytes) {
    ID3DBlob* blob = nullptr;
    ID3DBlob* err  = nullptr;
    HRESULT hr = D3DCompile(src, std::strlen(src), "synthetic_tri.hlsl", nullptr, nullptr,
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

struct Vertex {
    float x, y, z;
    float r, g, b, a;
};

} // namespace

int main(int argc, char** argv) {
    std::wstring outPath = L"test_synthetic_triangle.rdc";
    if (argc >= 2 && argv[1][0] != '\0') {
        int needed = MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, nullptr, 0);
        outPath.resize(needed - 1);
        MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, outPath.data(), needed);
    }

    std::printf("=== Synthetic D3D11 RDC Writer Test ===\n");

    const char* kVsSrc = R"(
        struct VSIn {
            float3 pos : POSITION;
            float4 col : COLOR0;
        };
        struct VSOut {
            float4 pos : SV_Position;
            float4 col : COLOR0;
        };
        VSOut main(VSIn v) {
            VSOut o;
            o.pos = float4(v.pos, 1.0f);
            o.col = v.col;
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

    std::vector<uint8_t> vsBytes, psBytes;
    if (!CompileShader(kVsSrc, "main", "vs_5_0", vsBytes) ||
        !CompileShader(kPsSrc, "main", "ps_5_0", psBytes)) {
        std::printf("[FAIL] Shader compilation failed\n");
        return 1;
    }

    // Resource IDs (non-zero monotonic uint64_t)
    constexpr rd::ResourceId kCtxId        = 10;
    constexpr rd::ResourceId kBackbufId    = 20;
    constexpr rd::ResourceId kBackbufRtvId = 21;
    constexpr rd::ResourceId kVbId         = 30;
    constexpr rd::ResourceId kVsId         = 40;
    constexpr rd::ResourceId kPsId         = 41;
    constexpr rd::ResourceId kLayoutId     = 50;
    constexpr rd::ResourceId kRsStateId    = 60;

    rd::ByteStream stream(64 * 1024);

    // 1. DriverInit
    rd::D3D11InitParamsData initParams;
    initParams.driverType = D3D_DRIVER_TYPE_HARDWARE;
    initParams.flags = 0;
    initParams.sdkVersion = D3D11_SDK_VERSION;
    initParams.numFeatureLevels = 1;
    initParams.featureLevels[0] = D3D_FEATURE_LEVEL_11_0;
    initParams.adapterDescription = "Synthetic DDI Test Adapter";
    rd::d3d11_rdc::WriteDriverInit(stream, initParams);

    // 2. DeviceInitialisation
    rd::d3d11_rdc::WriteDeviceInitialisation(stream, kCtxId);

    // 3. Referenced resource creation chunks
    D3D11_TEXTURE2D_DESC bbDesc = {};
    bbDesc.Width              = 256;
    bbDesc.Height             = 256;
    bbDesc.MipLevels          = 1;
    bbDesc.ArraySize          = 1;
    bbDesc.Format             = DXGI_FORMAT_R8G8B8A8_UNORM;
    bbDesc.SampleDesc.Count   = 1;
    bbDesc.SampleDesc.Quality = 0;
    bbDesc.Usage              = D3D11_USAGE_DEFAULT;
    bbDesc.BindFlags          = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    rd::d3d11_rdc::WriteCreateSwapBuffer(stream, 0, kBackbufId, bbDesc);
    rd::d3d11_rdc::WriteSetResourceName(stream, kBackbufId, "SwapChain Backbuffer");

    rd::d3d11_rdc::WriteCreateRTV(stream, kBackbufId, nullptr, kBackbufRtvId);

    const Vertex triVerts[3] = {
        {  0.0f,  0.75f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f }, // top: red
        {  0.75f, -0.75f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f }, // right: green
        { -0.75f, -0.75f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f }, // left: blue
    };
    D3D11_BUFFER_DESC vbDesc = {};
    vbDesc.ByteWidth = sizeof(triVerts);
    vbDesc.Usage     = D3D11_USAGE_IMMUTABLE;
    vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    rd::d3d11_rdc::WriteCreateBuffer(stream, vbDesc, kVbId, triVerts, true);

    rd::d3d11_rdc::WriteCreateShader(stream, rd::ShaderStageKind::Vertex,
                                     vsBytes.data(), vsBytes.size(), kVsId);
    rd::d3d11_rdc::WriteCreateShader(stream, rd::ShaderStageKind::Pixel,
                                     psBytes.data(), psBytes.size(), kPsId);

    D3D11_INPUT_ELEMENT_DESC ilDescs[2] = {};
    ilDescs[0].SemanticName      = "POSITION";
    ilDescs[0].SemanticIndex     = 0;
    ilDescs[0].Format            = DXGI_FORMAT_R32G32B32_FLOAT;
    ilDescs[0].InputSlot         = 0;
    ilDescs[0].AlignedByteOffset = 0;
    ilDescs[0].InputSlotClass    = D3D11_INPUT_PER_VERTEX_DATA;

    ilDescs[1].SemanticName      = "COLOR";
    ilDescs[1].SemanticIndex     = 0;
    ilDescs[1].Format            = DXGI_FORMAT_R32G32B32A32_FLOAT;
    ilDescs[1].InputSlot         = 0;
    ilDescs[1].AlignedByteOffset = 12;
    ilDescs[1].InputSlotClass    = D3D11_INPUT_PER_VERTEX_DATA;
    rd::d3d11_rdc::WriteCreateInputLayout(stream, ilDescs, 2, vsBytes.data(), vsBytes.size(), kLayoutId);

    D3D11_RASTERIZER_DESC rsDesc = {};
    rsDesc.FillMode        = D3D11_FILL_SOLID;
    rsDesc.CullMode        = D3D11_CULL_NONE;
    rsDesc.DepthClipEnable = TRUE;
    rd::d3d11_rdc::WriteCreateRasterizerState(stream, rsDesc, kRsStateId);

    // 4. InitialContentsList
    std::vector<rd::InitialContentsNeededEntry> needed = {
        { kBackbufId, false },
    };
    rd::d3d11_rdc::WriteInitialContentsList(stream, needed);

    // 5. CaptureScope (Frame #1)
    rd::d3d11_rdc::WriteCaptureScope(stream, 1);

    // 6. Frame stream: CaptureBegin -> Commands -> SwapchainPresent -> CaptureEnd
    rd::D3D11PipelineStateSnapshot initState;
    initState.Clear();
    rd::d3d11_rdc::WriteCaptureBegin(stream, initState);

    const float clearColor[4] = { 0.1f, 0.2f, 0.4f, 1.0f };
    rd::d3d11_rdc::WriteClearRenderTargetView(stream, kCtxId, kBackbufRtvId, clearColor);

    rd::ResourceId rtvs[1] = { kBackbufRtvId };
    rd::d3d11_rdc::WriteOMSetRenderTargets(stream, kCtxId, 1, rtvs, rd::kNullResourceId);

    D3D11_VIEWPORT vp = { 0.0f, 0.0f, 256.0f, 256.0f, 0.0f, 1.0f };
    rd::d3d11_rdc::WriteRSSetViewports(stream, kCtxId, 1, &vp);
    rd::d3d11_rdc::WriteRSSetState(stream, kCtxId, kRsStateId);

    rd::d3d11_rdc::WriteIASetInputLayout(stream, kCtxId, kLayoutId);
    rd::d3d11_rdc::WriteIASetPrimitiveTopology(stream, kCtxId, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    rd::ResourceId vbs[1] = { kVbId };
    uint32_t strides[1]   = { sizeof(Vertex) };
    uint32_t offsets[1]   = { 0 };
    rd::d3d11_rdc::WriteIASetVertexBuffers(stream, kCtxId, 0, 1, vbs, strides, offsets);

    rd::d3d11_rdc::WriteSetShader(stream, kCtxId, rd::ShaderStageKind::Vertex, kVsId);
    rd::d3d11_rdc::WriteSetShader(stream, kCtxId, rd::ShaderStageKind::Pixel, kPsId);

    rd::d3d11_rdc::WriteDraw(stream, kCtxId, 3, 0);
    rd::d3d11_rdc::WriteSwapchainPresent(stream, kCtxId, 1, 0);
    rd::d3d11_rdc::WriteCaptureEnd(stream, kCtxId);

    if (!rd::RdcFileWriter::WriteD3D11CaptureFile(outPath, stream.Data(), stream.Size())) {
        std::printf("[FAIL] Failed to write RDC file\n");
        return 2;
    }

    std::printf("[OK] Wrote %zu-byte FrameCapture stream to '%ls'\n",
                stream.Size(), outPath.c_str());
    return 0;
}

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" __declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;

namespace {

bool g_running = true;

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_CLOSE || msg == WM_DESTROY || (msg == WM_KEYDOWN && wp == VK_ESCAPE)) {
        g_running = false;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

IDXGIAdapter* FindNvidiaAdapter() {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
        return nullptr;
    }
    IDXGIAdapter* chosen = nullptr;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* adp = nullptr;
        if (factory->EnumAdapters1(i, &adp) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc = {};
        adp->GetDesc1(&desc);
        if (desc.VendorId == 0x10DE && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            std::printf("[sample_hot_trigger] Selected NVIDIA adapter [%u]: %ls\n", i, desc.Description);
            chosen = adp;
            break;
        }
        adp->Release();
    }
    factory->Release();
    return chosen;
}

struct Vertex {
    float x, y, z;
    float u, v;
};

} // namespace

// M3 Hot-Trigger Initial-State Verification Sample:
// - At frame 0 ONLY, uploads a vibrant RGB gradient texture via UpdateSubresource AND
//   populates a DEFAULT-usage static VertexBuffer + ConstantBuffer via CopyResource/UpdateSubresource.
// - Never re-uploads those resources on subsequent frames!
// - Runs for N frames (default 240); when hot-triggered at frame 120+, only a working
//   Initial-State Staging Readback will faithfully reconstruct the RGB texture & buffers!
int main(int argc, char** argv) {
    int maxFrames = 240;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            maxFrames = std::atoi(argv[++i]);
        }
    }

    std::printf("[sample_hot_trigger] PID=%lu, maxFrames=%d\n",
                static_cast<unsigned long>(GetCurrentProcessId()), maxFrames);

    WNDCLASSW wc = {};
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"RdSampleHotTriggerWnd";
    RegisterClassW(&wc);

    RECT rc = { 0, 0, 512, 512 };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"DDI-CaptureFramework sample_hot_trigger (D3D11)",
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                CW_USEDEFAULT, CW_USEDEFAULT,
                                rc.right - rc.left, rc.bottom - rc.top,
                                nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) return 1;

    IDXGIAdapter* nvAdapter = FindNvidiaAdapter();
    DXGI_SWAP_CHAIN_DESC scd = {};
    scd.BufferCount        = 2;
    scd.BufferDesc.Width   = 512;
    scd.BufferDesc.Height  = 512;
    scd.BufferDesc.Format  = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow       = hwnd;
    scd.SampleDesc.Count   = 1;
    scd.Windowed           = TRUE;
    scd.SwapEffect         = DXGI_SWAP_EFFECT_DISCARD;

    ID3D11Device*        dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain*      sc  = nullptr;
    D3D_FEATURE_LEVEL    fl  = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nvAdapter, nvAdapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
        nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    if (nvAdapter) nvAdapter->Release();
    if (FAILED(hr)) return 2;

    ID3D11Texture2D* backbuf = nullptr;
    sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf));
    ID3D11RenderTargetView* rtv = nullptr;
    dev->CreateRenderTargetView(backbuf, nullptr, &rtv);
    backbuf->Release();

    const char* kVsSrc = R"(
        cbuffer StaticCB : register(b0) { float4 scaleBias; };
        struct VSIn  { float3 pos : POSITION; float2 uv : TEXCOORD0; };
        struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
        VSOut main(VSIn v) {
            VSOut o;
            o.pos = float4(v.pos.xy * scaleBias.xy + scaleBias.zw, v.pos.z, 1.0f);
            o.uv  = v.uv;
            return o;
        }
    )";
    const char* kPsSrc = R"(
        Texture2D gradTex : register(t0);
        SamplerState samp : register(s0);
        struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
        float4 main(PSIn i) : SV_Target0 {
            return gradTex.Sample(samp, i.uv);
        }
    )";

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    D3DCompile(kVsSrc, std::strlen(kVsSrc), "hot.hlsl", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, nullptr);
    D3DCompile(kPsSrc, std::strlen(kPsSrc), "hot.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &psBlob, nullptr);

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader*  ps = nullptr;
    dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps);

    const D3D11_INPUT_ELEMENT_DESC ilDesc[2] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    ID3D11InputLayout* il = nullptr;
    dev->CreateInputLayout(ilDesc, 2, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &il);
    vsBlob->Release();
    psBlob->Release();

    // Create DEFAULT VB & CB with NO initial data, then upload ONLY on frame 0!
    D3D11_BUFFER_DESC vbDesc = {};
    vbDesc.ByteWidth = sizeof(Vertex) * 6;
    vbDesc.Usage     = D3D11_USAGE_DEFAULT;
    vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    ID3D11Buffer* vb = nullptr;
    dev->CreateBuffer(&vbDesc, nullptr, &vb);

    D3D11_BUFFER_DESC cbDesc = {};
    cbDesc.ByteWidth = 16;
    cbDesc.Usage     = D3D11_USAGE_DEFAULT;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ID3D11Buffer* cb = nullptr;
    dev->CreateBuffer(&cbDesc, nullptr, &cb);

    // Create DEFAULT Texture2D with NO initial data, then upload ONLY on frame 0!
    D3D11_TEXTURE2D_DESC texDesc = {};
    texDesc.Width = 128; texDesc.Height = 128; texDesc.MipLevels = 1; texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* tex = nullptr;
    dev->CreateTexture2D(&texDesc, nullptr, &tex);
    ID3D11ShaderResourceView* srv = nullptr;
    dev->CreateShaderResourceView(tex, nullptr, &srv);

    D3D11_SAMPLER_DESC sampDesc = {};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = sampDesc.AddressV = sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* sampler = nullptr;
    dev->CreateSamplerState(&sampDesc, &sampler);

    D3D11_RASTERIZER_DESC rsDesc = {};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_NONE;
    rsDesc.DepthClipEnable = TRUE;
    ID3D11RasterizerState* rs = nullptr;
    dev->CreateRasterizerState(&rsDesc, &rs);

    // Upload everything ONCE at frame 0 (before any hot-trigger happens!)
    {
        const Vertex quad[6] = {
            { -0.75f,  0.75f, 0.0f, 0.0f, 0.0f },
            {  0.75f,  0.75f, 0.0f, 1.0f, 0.0f },
            {  0.75f, -0.75f, 0.0f, 1.0f, 1.0f },
            { -0.75f,  0.75f, 0.0f, 0.0f, 0.0f },
            {  0.75f, -0.75f, 0.0f, 1.0f, 1.0f },
            { -0.75f, -0.75f, 0.0f, 0.0f, 1.0f },
        };
        ctx->UpdateSubresource(vb, 0, nullptr, quad, sizeof(quad), sizeof(quad));

        const float scaleBias[4] = { 1.0f, 1.0f, 0.0f, 0.0f };
        ctx->UpdateSubresource(cb, 0, nullptr, scaleBias, 16, 16);

        std::vector<uint32_t> pixels(128 * 128);
        for (uint32_t y = 0; y < 128; ++y) {
            for (uint32_t x = 0; x < 128; ++x) {
                uint8_t r = static_cast<uint8_t>((x * 255) / 127);
                uint8_t g = static_cast<uint8_t>((y * 255) / 127);
                uint8_t b = 180;
                pixels[y * 128 + x] = (0xFFu << 24) | (static_cast<uint32_t>(b) << 16) |
                                      (static_cast<uint32_t>(g) << 8) | r;
            }
        }
        ctx->UpdateSubresource(tex, 0, nullptr, pixels.data(), 128 * 4, 128 * 128 * 4);
    }

    int frame = 0;
    MSG msg = {};
    while (g_running && (maxFrames <= 0 || frame < maxFrames)) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        const float clearColor[4] = { 0.05f, 0.05f, 0.15f, 1.0f };
        ctx->ClearRenderTargetView(rtv, clearColor);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);

        D3D11_VIEWPORT vp = { 0.0f, 0.0f, 512.0f, 512.0f, 0.0f, 1.0f };
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetState(rs);

        UINT stride = sizeof(Vertex), offset = 0;
        ctx->IASetInputLayout(il);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &cb);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetShaderResources(0, 1, &srv);
        ctx->PSSetSamplers(0, 1, &sampler);
        ctx->Draw(6, 0);

        sc->Present(0, 0);
        ++frame;
    }

    std::printf("[sample_hot_trigger] Rendered %d frames cleanly.\n", frame);

    rs->Release(); sampler->Release(); srv->Release(); tex->Release();
    cb->Release(); vb->Release(); il->Release(); ps->Release(); vs->Release();
    rtv->Release(); sc->Release(); ctx->Release(); dev->Release();
    DestroyWindow(hwnd);
    return 0;
}

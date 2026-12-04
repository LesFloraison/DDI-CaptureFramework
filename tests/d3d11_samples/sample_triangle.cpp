#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

// Force MSHybrid / Optimus to prefer the NVIDIA discrete GPU
extern "C" __declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;

namespace {

bool g_running = true;

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_CLOSE || msg == WM_DESTROY) {
        g_running = false;
        PostQuitMessage(0);
        return 0;
    }
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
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
        if (factory->EnumAdapters1(i, &adp) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc = {};
        adp->GetDesc1(&desc);
        if (desc.VendorId == 0x10DE && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            std::printf("[sample_triangle] Selected NVIDIA adapter [%u]: %ls\n", i, desc.Description);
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
    float r, g, b, a;
};

struct FrameCB {
    float tint[4];
};

} // namespace

int main(int argc, char** argv) {
    int maxFrames = 60;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            maxFrames = std::atoi(argv[++i]);
        }
    }

    std::printf("[sample_triangle] PID=%lu, maxFrames=%d\n",
                static_cast<unsigned long>(GetCurrentProcessId()), maxFrames);

    WNDCLASSW wc = {};
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"RdSampleTriangleWnd";
    RegisterClassW(&wc);

    RECT rc = { 0, 0, 512, 512 };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"DDI-CaptureFramework sample_triangle (D3D11)",
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                CW_USEDEFAULT, CW_USEDEFAULT,
                                rc.right - rc.left, rc.bottom - rc.top,
                                nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        std::printf("[FAIL] CreateWindowExW failed\n");
        return 1;
    }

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
    D3D_DRIVER_TYPE      drvType = nvAdapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;

    HRESULT hr = D3D11CreateDeviceAndSwapChain(nvAdapter, drvType, nullptr, 0,
                                               &fl, 1, D3D11_SDK_VERSION,
                                               &scd, &sc, &dev, nullptr, &ctx);
    if (nvAdapter) nvAdapter->Release();
    if (FAILED(hr)) {
        std::printf("[FAIL] D3D11CreateDeviceAndSwapChain failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 2;
    }

    ID3D11Texture2D* backbuf = nullptr;
    sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf));
    ID3D11RenderTargetView* rtv = nullptr;
    dev->CreateRenderTargetView(backbuf, nullptr, &rtv);
    backbuf->Release();

    const char* kVsSrc = R"(
        cbuffer PerFrame : register(b0) { float4 tint; };
        struct VSIn  { float3 pos : POSITION; float4 col : COLOR0; };
        struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
        VSOut main(VSIn v) {
            VSOut o;
            o.pos = float4(v.pos, 1.0f);
            o.col = v.col * tint;
            return o;
        }
    )";
    const char* kPsSrc = R"(
        struct PSIn { float4 pos : SV_Position; float4 col : COLOR0; };
        float4 main(PSIn i) : SV_Target0 { return i.col; }
    )";

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    D3DCompile(kVsSrc, std::strlen(kVsSrc), "tri.hlsl", nullptr, nullptr, "main", "vs_5_0",
               D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION, 0, &vsBlob, nullptr);
    D3DCompile(kPsSrc, std::strlen(kPsSrc), "tri.hlsl", nullptr, nullptr, "main", "ps_5_0",
               D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION, 0, &psBlob, nullptr);

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader*  ps = nullptr;
    dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps);

    const D3D11_INPUT_ELEMENT_DESC ilDesc[2] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0,  0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    ID3D11InputLayout* il = nullptr;
    dev->CreateInputLayout(ilDesc, 2, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &il);
    vsBlob->Release();
    psBlob->Release();

    const Vertex verts[3] = {
        {  0.0f,  0.75f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f },
        {  0.75f, -0.75f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f },
        { -0.75f, -0.75f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f },
    };
    D3D11_BUFFER_DESC vbDesc = {};
    vbDesc.ByteWidth = sizeof(verts);
    vbDesc.Usage     = D3D11_USAGE_IMMUTABLE;
    vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vbInit = { verts, sizeof(verts), sizeof(verts) };
    ID3D11Buffer* vb = nullptr;
    dev->CreateBuffer(&vbDesc, &vbInit, &vb);

    D3D11_BUFFER_DESC cbDesc = {};
    cbDesc.ByteWidth      = sizeof(FrameCB);
    cbDesc.Usage          = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer* cb = nullptr;
    dev->CreateBuffer(&cbDesc, nullptr, &cb);

    D3D11_RASTERIZER_DESC rsDesc = {};
    rsDesc.FillMode        = D3D11_FILL_SOLID;
    rsDesc.CullMode        = D3D11_CULL_NONE;
    rsDesc.DepthClipEnable = TRUE;
    ID3D11RasterizerState* rs = nullptr;
    dev->CreateRasterizerState(&rsDesc, &rs);

    int frame = 0;
    MSG msg = {};
    while (g_running && (maxFrames <= 0 || frame < maxFrames)) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (SUCCEEDED(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* fcb = static_cast<FrameCB*>(mapped.pData);
            fcb->tint[0] = 1.0f;
            fcb->tint[1] = 1.0f;
            fcb->tint[2] = 1.0f;
            fcb->tint[3] = 1.0f;
            ctx->Unmap(cb, 0);
        }

        const float clearColor[4] = { 0.1f, 0.2f, 0.4f, 1.0f };
        ctx->ClearRenderTargetView(rtv, clearColor);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);

        D3D11_VIEWPORT vp = { 0.0f, 0.0f, 512.0f, 512.0f, 0.0f, 1.0f };
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetState(rs);

        UINT stride = sizeof(Vertex);
        UINT offset = 0;
        ctx->IASetInputLayout(il);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &cb);
        ctx->PSSetShader(ps, nullptr, 0);

        ctx->Draw(3, 0);
        sc->Present(1, 0);
        ++frame;
    }

    std::printf("[sample_triangle] Rendered %d frames cleanly.\n", frame);

    rs->Release();
    cb->Release();
    vb->Release();
    il->Release();
    ps->Release();
    vs->Release();
    rtv->Release();
    sc->Release();
    ctx->Release();
    dev->Release();
    DestroyWindow(hwnd);
    return 0;
}

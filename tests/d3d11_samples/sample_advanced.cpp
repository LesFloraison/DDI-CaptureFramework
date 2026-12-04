#include <d3d11_1.h>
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
            std::printf("[sample_advanced] Selected NVIDIA adapter [%u]: %ls\n", i, desc.Description);
            chosen = adp;
            break;
        }
        adp->Release();
    }
    factory->Release();
    return chosen;
}

struct QuadVert {
    float x, y, z;
    float u, v;
};

struct InstanceCB {
    float colorOffset[4];
};

ID3DBlob* Compile(const char* src, const char* entry, const char* target) {
    ID3DBlob* blob = nullptr;
    ID3DBlob* err  = nullptr;
    HRESULT hr = D3DCompile(src, std::strlen(src), "sample_advanced.hlsl", nullptr, nullptr,
                            entry, target, D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION,
                            0, &blob, &err);
    if (FAILED(hr) || !blob) {
        if (err) {
            std::printf("[FAIL] D3DCompile(%s): %s\n", entry,
                        static_cast<const char*>(err->GetBufferPointer()));
            err->Release();
        }
        return nullptr;
    }
    if (err) err->Release();
    return blob;
}

} // namespace

// Comprehensive D3D11 M3 test:
// - Texture2D checkerboard + SamplerState + UpdateSubresource1
// - Dynamic VB with MAP_WRITE_DISCARD + MAP_WRITE_NO_OVERWRITE
// - IndexBuffer + DrawIndexedInstanced
// - MRT (2 RTVs) + Depth-Stencil buffer + Custom BlendState + Custom DepthStencilState
// - ComputeShader + RWStructuredBuffer UAV + Dispatch + Indirect DrawInstancedIndirect
// - DeferredContext -> FinishCommandList -> ExecuteCommandList (validates DC flattening!)
int main(int argc, char** argv) {
    int maxFrames = 45;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            maxFrames = std::atoi(argv[++i]);
        }
    }

    std::printf("[sample_advanced] PID=%lu, maxFrames=%d\n",
                static_cast<unsigned long>(GetCurrentProcessId()), maxFrames);

    WNDCLASSW wc = {};
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"RdSampleAdvancedWnd";
    RegisterClassW(&wc);

    RECT rc = { 0, 0, 512, 512 };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"DDI-CaptureFramework sample_advanced (D3D11)",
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

    ID3D11DeviceContext1* ctx1 = nullptr;
    ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1));

    // Backbuffer RTV
    ID3D11Texture2D* backbuf = nullptr;
    sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf));
    ID3D11RenderTargetView* bbRtv = nullptr;
    dev->CreateRenderTargetView(backbuf, nullptr, &bbRtv);
    backbuf->Release();

    // Secondary MRT offscreen texture (512x512 RGBA8)
    D3D11_TEXTURE2D_DESC mrtDesc = {};
    mrtDesc.Width = 512; mrtDesc.Height = 512; mrtDesc.MipLevels = 1; mrtDesc.ArraySize = 1;
    mrtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    mrtDesc.SampleDesc.Count = 1;
    mrtDesc.Usage = D3D11_USAGE_DEFAULT;
    mrtDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* mrtTex = nullptr;
    dev->CreateTexture2D(&mrtDesc, nullptr, &mrtTex);
    ID3D11RenderTargetView* mrtRtv = nullptr;
    dev->CreateRenderTargetView(mrtTex, nullptr, &mrtRtv);

    // Depth-stencil texture
    D3D11_TEXTURE2D_DESC dsDesc = {};
    dsDesc.Width = 512; dsDesc.Height = 512; dsDesc.MipLevels = 1; dsDesc.ArraySize = 1;
    dsDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsDesc.SampleDesc.Count = 1;
    dsDesc.Usage = D3D11_USAGE_DEFAULT;
    dsDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ID3D11Texture2D* dsTex = nullptr;
    dev->CreateTexture2D(&dsDesc, nullptr, &dsTex);
    ID3D11DepthStencilView* dsv = nullptr;
    dev->CreateDepthStencilView(dsTex, nullptr, &dsv);

    // Checkerboard SRV texture (64x64 RGBA8)
    D3D11_TEXTURE2D_DESC chkDesc = {};
    chkDesc.Width = 64; chkDesc.Height = 64; chkDesc.MipLevels = 1; chkDesc.ArraySize = 1;
    chkDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    chkDesc.SampleDesc.Count = 1;
    chkDesc.Usage = D3D11_USAGE_DEFAULT;
    chkDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* chkTex = nullptr;
    dev->CreateTexture2D(&chkDesc, nullptr, &chkTex);
    ID3D11ShaderResourceView* chkSrv = nullptr;
    dev->CreateShaderResourceView(chkTex, nullptr, &chkSrv);

    std::vector<uint32_t> chkPixels(64 * 64);
    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            bool white = (((x / 8) + (y / 8)) & 1) == 0;
            chkPixels[y * 64 + x] = white ? 0xFFFFFFFFu : 0xFF30A0F0u;
        }
    }
    if (ctx1) {
        ctx1->UpdateSubresource1(chkTex, 0, nullptr, chkPixels.data(), 64 * 4, 64 * 64 * 4, 0);
    } else {
        ctx->UpdateSubresource(chkTex, 0, nullptr, chkPixels.data(), 64 * 4, 64 * 64 * 4);
    }

    // Compute Shader: writes DrawInstancedIndirect args (VertexCount=3, InstanceCount=1, StartV=0, StartI=0)
    // and fills a 4-float tint buffer read by PS
    const char* kCsSrc = R"(
        RWByteAddressBuffer indirectArgs : register(u0);
        RWStructuredBuffer<float4> csColor : register(u1);
        [numthreads(1, 1, 1)]
        void main(uint3 tid : SV_DispatchThreadID) {
            indirectArgs.Store4(0, uint4(3, 1, 0, 0));
            csColor[0] = float4(0.95f, 0.85f, 0.25f, 0.85f);
        }
    )";
    const char* kVsSrc = R"(
        cbuffer PerInst : register(b0) { float4 colorOffset; };
        struct VSIn  { float3 pos : POSITION; float2 uv : TEXCOORD0; uint iid : SV_InstanceID; };
        struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 tint : COLOR0; };
        VSOut main(VSIn v) {
            VSOut o;
            float shift = (v.iid == 0) ? -0.25f : 0.25f;
            o.pos = float4(v.pos.x + shift, v.pos.y, v.pos.z, 1.0f);
            o.uv  = v.uv;
            o.tint = (v.iid == 0) ? float4(1,1,1,1) : colorOffset;
            return o;
        }
    )";
    const char* kPsSrc = R"(
        Texture2D chkTex : register(t0);
        StructuredBuffer<float4> csColor : register(t1);
        SamplerState samp : register(s0);
        struct PSIn  { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 tint : COLOR0; };
        struct PSOut { float4 rt0 : SV_Target0; float4 rt1 : SV_Target1; };
        PSOut main(PSIn i) {
            float4 tex = chkTex.Sample(samp, i.uv);
            float4 c = tex * i.tint * csColor[0];
            PSOut o;
            o.rt0 = float4(c.rgb, 0.85f);
            o.rt1 = float4(1.0f - c.rgb, 1.0f);
            return o;
        }
    )";
    const char* kOverlayVs = R"(
        struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
        VSOut main(uint vid : SV_VertexID) {
            float2 p[3] = { float2(0.0f, 0.35f), float2(0.35f, -0.35f), float2(-0.35f, -0.35f) };
            float4 c[3] = { float4(1,0.2,0.2,0.7), float4(0.2,1,0.2,0.7), float4(0.2,0.4,1,0.7) };
            VSOut o;
            o.pos = float4(p[vid], 0.2f, 1.0f);
            o.col = c[vid];
            return o;
        }
    )";
    const char* kOverlayPs = R"(
        struct PSIn { float4 pos : SV_Position; float4 col : COLOR0; };
        float4 main(PSIn i) : SV_Target0 { return i.col; }
    )";

    ID3DBlob* csBlob = Compile(kCsSrc, "main", "cs_5_0");
    ID3DBlob* vsBlob = Compile(kVsSrc, "main", "vs_5_0");
    ID3DBlob* psBlob = Compile(kPsSrc, "main", "ps_5_0");
    ID3DBlob* ovVsBlob = Compile(kOverlayVs, "main", "vs_5_0");
    ID3DBlob* ovPsBlob = Compile(kOverlayPs, "main", "ps_5_0");
    if (!csBlob || !vsBlob || !psBlob || !ovVsBlob || !ovPsBlob) return 3;

    ID3D11ComputeShader* cs = nullptr;
    ID3D11VertexShader*  vs = nullptr;
    ID3D11PixelShader*   ps = nullptr;
    ID3D11VertexShader*  ovVs = nullptr;
    ID3D11PixelShader*   ovPs = nullptr;
    dev->CreateComputeShader(csBlob->GetBufferPointer(), csBlob->GetBufferSize(), nullptr, &cs);
    dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps);
    dev->CreateVertexShader(ovVsBlob->GetBufferPointer(), ovVsBlob->GetBufferSize(), nullptr, &ovVs);
    dev->CreatePixelShader(ovPsBlob->GetBufferPointer(), ovPsBlob->GetBufferSize(), nullptr, &ovPs);

    const D3D11_INPUT_ELEMENT_DESC ilDescs[2] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    ID3D11InputLayout* il = nullptr;
    dev->CreateInputLayout(ilDescs, 2, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &il);
    csBlob->Release(); vsBlob->Release(); psBlob->Release(); ovVsBlob->Release(); ovPsBlob->Release();

    // Dynamic VB (large enough to test WRITE_DISCARD + WRITE_NO_OVERWRITE!)
    D3D11_BUFFER_DESC vbDesc = {};
    vbDesc.ByteWidth      = sizeof(QuadVert) * 8;
    vbDesc.Usage          = D3D11_USAGE_DYNAMIC;
    vbDesc.BindFlags      = D3D11_BIND_VERTEX_BUFFER;
    vbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer* vb = nullptr;
    dev->CreateBuffer(&vbDesc, nullptr, &vb);

    const uint16_t indices[6] = { 0, 1, 2, 0, 2, 3 };
    D3D11_BUFFER_DESC ibDesc = {};
    ibDesc.ByteWidth = sizeof(indices);
    ibDesc.Usage     = D3D11_USAGE_IMMUTABLE;
    ibDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA ibInit = { indices, sizeof(indices), sizeof(indices) };
    ID3D11Buffer* ib = nullptr;
    dev->CreateBuffer(&ibDesc, &ibInit, &ib);

    // Constant buffer (256 bytes for ConstantBuffers1 offset test too)
    D3D11_BUFFER_DESC cbDesc = {};
    cbDesc.ByteWidth = 256;
    cbDesc.Usage     = D3D11_USAGE_DEFAULT;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ID3D11Buffer* cb = nullptr;
    dev->CreateBuffer(&cbDesc, nullptr, &cb);

    // Indirect args UAV buffer (raw + DRAWINDIRECT_ARGS)
    D3D11_BUFFER_DESC indDesc = {};
    indDesc.ByteWidth = 16;
    indDesc.Usage     = D3D11_USAGE_DEFAULT;
    indDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    indDesc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    ID3D11Buffer* indBuf = nullptr;
    dev->CreateBuffer(&indDesc, nullptr, &indBuf);
    D3D11_UNORDERED_ACCESS_VIEW_DESC indUavDesc = {};
    indUavDesc.Format        = DXGI_FORMAT_R32_TYPELESS;
    indUavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    indUavDesc.Buffer.FirstElement = 0;
    indUavDesc.Buffer.NumElements  = 4;
    indUavDesc.Buffer.Flags        = D3D11_BUFFER_UAV_FLAG_RAW;
    ID3D11UnorderedAccessView* indUav = nullptr;
    dev->CreateUnorderedAccessView(indBuf, &indUavDesc, &indUav);

    // StructuredBuffer UAV/SRV for CS->PS data handoff
    D3D11_BUFFER_DESC sbDesc = {};
    sbDesc.ByteWidth           = 16;
    sbDesc.Usage               = D3D11_USAGE_DEFAULT;
    sbDesc.BindFlags           = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    sbDesc.MiscFlags           = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    sbDesc.StructureByteStride = 16;
    ID3D11Buffer* sbBuf = nullptr;
    dev->CreateBuffer(&sbDesc, nullptr, &sbBuf);
    D3D11_UNORDERED_ACCESS_VIEW_DESC sbUavDesc = {};
    sbUavDesc.Format        = DXGI_FORMAT_UNKNOWN;
    sbUavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    sbUavDesc.Buffer.FirstElement = 0;
    sbUavDesc.Buffer.NumElements  = 1;
    ID3D11UnorderedAccessView* sbUav = nullptr;
    dev->CreateUnorderedAccessView(sbBuf, &sbUavDesc, &sbUav);
    D3D11_SHADER_RESOURCE_VIEW_DESC sbSrvDesc = {};
    sbSrvDesc.Format        = DXGI_FORMAT_UNKNOWN;
    sbSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sbSrvDesc.Buffer.FirstElement = 0;
    sbSrvDesc.Buffer.NumElements  = 1;
    ID3D11ShaderResourceView* sbSrv = nullptr;
    dev->CreateShaderResourceView(sbBuf, &sbSrvDesc, &sbSrv);

    // States: Blend (alpha), DepthStencil, Rasterizer, Sampler
    D3D11_BLEND_DESC blendDesc = {};
    blendDesc.RenderTarget[0].BlendEnable           = TRUE;
    blendDesc.RenderTarget[0].SrcBlend              = D3D11_BLEND_SRC_ALPHA;
    blendDesc.RenderTarget[0].DestBlend             = D3D11_BLEND_INV_SRC_ALPHA;
    blendDesc.RenderTarget[0].BlendOp               = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].SrcBlendAlpha         = D3D11_BLEND_ONE;
    blendDesc.RenderTarget[0].DestBlendAlpha        = D3D11_BLEND_ZERO;
    blendDesc.RenderTarget[0].BlendOpAlpha          = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ID3D11BlendState* blendState = nullptr;
    dev->CreateBlendState(&blendDesc, &blendState);

    D3D11_DEPTH_STENCIL_DESC dssDesc = {};
    dssDesc.DepthEnable    = TRUE;
    dssDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dssDesc.DepthFunc      = D3D11_COMPARISON_LESS_EQUAL;
    ID3D11DepthStencilState* dsState = nullptr;
    dev->CreateDepthStencilState(&dssDesc, &dsState);

    D3D11_RASTERIZER_DESC rsDesc = {};
    rsDesc.FillMode        = D3D11_FILL_SOLID;
    rsDesc.CullMode        = D3D11_CULL_NONE;
    rsDesc.DepthClipEnable = TRUE;
    rsDesc.ScissorEnable   = TRUE;
    ID3D11RasterizerState* rsState = nullptr;
    dev->CreateRasterizerState(&rsDesc, &rsState);

    D3D11_SAMPLER_DESC sampDesc = {};
    sampDesc.Filter         = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sampDesc.AddressU       = D3D11_TEXTURE_ADDRESS_WRAP;
    sampDesc.AddressV       = D3D11_TEXTURE_ADDRESS_WRAP;
    sampDesc.AddressW       = D3D11_TEXTURE_ADDRESS_WRAP;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MaxLOD         = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* sampler = nullptr;
    dev->CreateSamplerState(&sampDesc, &sampler);

    // Deferred context to verify COMMANDLISTS masking flattens DCs cleanly!
    ID3D11DeviceContext* defCtx = nullptr;
    dev->CreateDeferredContext(0, &defCtx);

    int frame = 0;
    MSG msg = {};
    while (g_running && (maxFrames <= 0 || frame < maxFrames)) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        // 1. Update CB via UpdateSubresource
        InstanceCB icb = { { 0.4f, 0.9f, 0.8f, 1.0f } };
        uint8_t cbData[256] = {};
        std::memcpy(cbData, &icb, sizeof(icb));
        ctx->UpdateSubresource(cb, 0, nullptr, cbData, 256, 256);

        // 2. Dynamic VB: DISCARD first half, NO_OVERWRITE second half!
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (SUCCEEDED(ctx->Map(vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            auto* v = static_cast<QuadVert*>(m.pData);
            v[0] = { -0.45f,  0.45f, 0.5f, 0.0f, 0.0f };
            v[1] = {  0.45f,  0.45f, 0.5f, 1.0f, 0.0f };
            v[2] = {  0.45f, -0.45f, 0.5f, 1.0f, 1.0f };
            v[3] = { -0.45f, -0.45f, 0.5f, 0.0f, 1.0f };
            ctx->Unmap(vb, 0);
        }
        if (SUCCEEDED(ctx->Map(vb, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m))) {
            auto* v = static_cast<QuadVert*>(m.pData);
            v[4] = { -0.2f,  0.2f, 0.3f, 0.0f, 0.0f };
            v[5] = {  0.2f,  0.2f, 0.3f, 1.0f, 0.0f };
            v[6] = {  0.2f, -0.2f, 0.3f, 1.0f, 1.0f };
            v[7] = { -0.2f, -0.2f, 0.3f, 0.0f, 1.0f };
            ctx->Unmap(vb, 0);
        }

        // 3. Compute Shader dispatch to populate indirect args + color buffer
        ID3D11ShaderResourceView* nullSrvs[2] = { nullptr, nullptr };
        ctx->PSSetShaderResources(0, 2, nullSrvs);
        ID3D11UnorderedAccessView* uavs[2] = { indUav, sbUav };
        ctx->CSSetShader(cs, nullptr, 0);
        ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        ctx->Dispatch(1, 1, 1);
        ID3D11UnorderedAccessView* nullUavs[2] = { nullptr, nullptr };
        ctx->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);

        // 4. Clear MRT + DSV
        const float c0[4] = { 0.08f, 0.12f, 0.24f, 1.0f };
        const float c1[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        ctx->ClearRenderTargetView(bbRtv, c0);
        ctx->ClearRenderTargetView(mrtRtv, c1);
        ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);

        // 5. Record main MRT + IndexedInstanced pass on Deferred Context!
        ID3D11RenderTargetView* rtvs[2] = { bbRtv, mrtRtv };
        D3D11_VIEWPORT vp = { 0.0f, 0.0f, 512.0f, 512.0f, 0.0f, 1.0f };
        D3D11_RECT scissor = { 0, 0, 512, 512 };
        const float bf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        UINT stride = sizeof(QuadVert), offset = 0;
        ID3D11ShaderResourceView* srvs[2] = { chkSrv, sbSrv };

        ID3D11DeviceContext* rec = defCtx ? defCtx : ctx;
        rec->OMSetRenderTargets(2, rtvs, dsv);
        rec->OMSetBlendState(blendState, bf, 0xFFFFFFFFu);
        rec->OMSetDepthStencilState(dsState, 0);
        rec->RSSetViewports(1, &vp);
        rec->RSSetScissorRects(1, &scissor);
        rec->RSSetState(rsState);
        rec->IASetInputLayout(il);
        rec->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        rec->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        rec->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
        rec->VSSetShader(vs, nullptr, 0);
        rec->VSSetConstantBuffers(0, 1, &cb);
        rec->PSSetShader(ps, nullptr, 0);
        rec->PSSetShaderResources(0, 2, srvs);
        rec->PSSetSamplers(0, 1, &sampler);
        rec->DrawIndexedInstanced(6, 2, 0, 0, 0);

        if (defCtx) {
            ID3D11CommandList* cmdList = nullptr;
            if (SUCCEEDED(defCtx->FinishCommandList(FALSE, &cmdList)) && cmdList) {
                ctx->ExecuteCommandList(cmdList, FALSE);
                cmdList->Release();
            }
        }

        // 6. Indirect Draw overlay triangle using CS-generated indirectArgs buffer
        ctx->OMSetRenderTargets(1, &bbRtv, dsv);
        ctx->OMSetBlendState(blendState, bf, 0xFFFFFFFFu);
        ctx->OMSetDepthStencilState(dsState, 0);
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetScissorRects(1, &scissor);
        ctx->RSSetState(rsState);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(ovVs, nullptr, 0);
        ctx->PSSetShader(ovPs, nullptr, 0);
        ctx->DrawInstancedIndirect(indBuf, 0);

        sc->Present(1, 0);
        ++frame;
    }

    std::printf("[sample_advanced] Rendered %d frames cleanly.\n", frame);

    if (defCtx) defCtx->Release();
    if (ctx1) ctx1->Release();
    sampler->Release(); rsState->Release(); dsState->Release(); blendState->Release();
    sbSrv->Release(); sbUav->Release(); sbBuf->Release();
    indUav->Release(); indBuf->Release();
    cb->Release(); ib->Release(); vb->Release(); il->Release();
    ovPs->Release(); ovVs->Release(); ps->Release(); vs->Release(); cs->Release();
    chkSrv->Release(); chkTex->Release();
    dsv->Release(); dsTex->Release();
    mrtRtv->Release(); mrtTex->Release();
    bbRtv->Release(); sc->Release(); ctx->Release(); dev->Release();
    DestroyWindow(hwnd);
    return 0;
}

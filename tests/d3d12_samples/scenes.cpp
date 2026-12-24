#include "sample.h"
#include "scene_data.h"

#include <d3dcompiler.h>

#include <cstring>

namespace dcf_sample {
namespace {

ComPtr<ID3DBlob> compile(const char* entry, const char* stage) {
    ComPtr<ID3DBlob> blob, error;
    HRESULT hr = D3DCompile(shaders, sizeof(shaders)-1, "dcf_samples.hlsl", nullptr, nullptr,
                            entry, stage, D3DCOMPILE_ENABLE_STRICTNESS, 0, &blob, &error);
    if (error) std::fprintf(stderr, "%s\n", static_cast<const char*>(error->GetBufferPointer()));
    check(hr, entry);
    return blob;
}

ComPtr<ID3D12RootSignature> makeRoot(ID3D12Device* device, bool textured, bool advanced, bool compute) {
    D3D12_ROOT_SIGNATURE_DESC desc{};
    D3D12_ROOT_PARAMETER params[2]{};
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    desc.Flags = compute ? D3D12_ROOT_SIGNATURE_FLAG_NONE :
                           D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    if (textured) {
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &range};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        desc.NumParameters = 2;
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        desc.NumStaticSamplers = 1;
        desc.pStaticSamplers = &sampler;
    } else if (compute) {
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        desc.NumParameters = 1;
    } else if (advanced) {
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 4};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        desc.NumParameters = 1;
    }
    desc.pParameters = desc.NumParameters ? params : nullptr;
    ComPtr<ID3DBlob> bytes, error;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &bytes, &error);
    if (error) std::fprintf(stderr, "%s\n", static_cast<const char*>(error->GetBufferPointer()));
    check(hr, "D3D12SerializeRootSignature");
    ComPtr<ID3D12RootSignature> root;
    check(device->CreateRootSignature(0, bytes->GetBufferPointer(), bytes->GetBufferSize(),
                                      IID_PPV_ARGS(&root)), "CreateRootSignature");
    return root;
}

ComPtr<ID3D12PipelineState> makePipeline(ID3D12Device* device, ID3D12RootSignature* root,
                                        bool textured, bool advanced) {
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    auto vs = compile(textured ? "TexturedVS" : advanced ? "AdvancedVS" : "TriangleVS", "vs_5_0");
    auto ps = compile(textured ? "TexturedPS" : advanced ? "AdvancedPS" : "TrianglePS", "ps_5_0");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root;
    desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    desc.InputLayout = {layout, 2};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.SampleMask = UINT_MAX;
    desc.SampleDesc.Count = 1;
    desc.BlendState.RenderTarget[0] = {
        FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP,
        D3D12_COLOR_WRITE_ENABLE_ALL
    };
    desc.NumRenderTargets = advanced ? 2 : 1;
    desc.RTVFormats[0] = colorFormat;
    if (advanced) {
        desc.RTVFormats[1] = colorFormat;
        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    }
    ComPtr<ID3D12PipelineState> pso;
    check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)), "CreateGraphicsPipelineState");
    return pso;
}

void upload(ID3D12Resource* resource, const void* data, size_t size) {
    std::memcpy(mapUpload(resource), data, size);
    resource->Unmap(0, nullptr);
}

struct Scene {
    Graphics& gfx;
    ID3D12Device* device;
    bool advanced, hot, queues;
    ComPtr<ID3D12RootSignature> root, computeRoot;
    ComPtr<ID3D12PipelineState> pipeline, computePipeline;
    ComPtr<ID3D12CommandSignature> signature;
    ComPtr<ID3D12DescriptorHeap> srv, dsv;
    Resource vb, ib, cb, tex[2], args, mrt, depth;
    Resource staging[2];
    Queue auxiliary;
    Commands work;
    Commands recorded[backbufferCount];
    void* persistent = nullptr;

    Scene(Graphics& graphics, std::string_view name)
        : gfx(graphics), device(gfx.device.Get()), advanced(name == "advanced"),
          hot(name == "hot_trigger"), queues(name == "queues") {
        root = makeRoot(device, hot || queues, advanced, false);
        pipeline = makePipeline(device, root.Get(), hot || queues, advanced);
        if (advanced || hot || queues) {
            ib = buffer(device, sizeof(indices), D3D12_HEAP_TYPE_UPLOAD);
            upload(ib.Get(), indices, sizeof(indices));
        }
        if (advanced) initAdvanced();
        else if (hot || queues) initTextured();
        else {
            vb = buffer(device, sizeof(tri), D3D12_HEAP_TYPE_UPLOAD);
            upload(vb.Get(), tri, sizeof(tri));
        }
    }

    ~Scene() {
        if (advanced) vb->Unmap(0, nullptr);
        if (queues) cb->Unmap(0, nullptr);
    }

    void initAdvanced() {
        auxiliary.init(device, D3D12_COMMAND_LIST_TYPE_COMPUTE);
        work.init(device, D3D12_COMMAND_LIST_TYPE_COMPUTE);
        vb = buffer(device, sizeof(quad), D3D12_HEAP_TYPE_UPLOAD);
        persistent = mapUpload(vb.Get());
        args = buffer(device, sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), D3D12_HEAP_TYPE_DEFAULT,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const D3D12_DRAW_INDEXED_ARGUMENTS empty{};
        staging[0] = buffer(device, sizeof(empty), D3D12_HEAP_TYPE_UPLOAD);
        upload(staging[0].Get(), &empty, sizeof(empty));
        auto cs = compile("ArgumentsCS", "cs_5_0");
        computeRoot = makeRoot(device, false, false, true);
        D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
        compute.pRootSignature = computeRoot.Get();
        compute.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        check(device->CreateComputePipelineState(&compute, IID_PPV_ARGS(&computePipeline)),
              "CreateComputePipelineState");
        D3D12_INDIRECT_ARGUMENT_DESC draw{};
        draw.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        D3D12_COMMAND_SIGNATURE_DESC sig{sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), 1, &draw, 0};
        check(device->CreateCommandSignature(&sig, nullptr, IID_PPV_ARGS(&signature)),
              "CreateCommandSignature");
        D3D12_CLEAR_VALUE clear{};
        clear.Format = colorFormat;
        std::memcpy(clear.Color, background, sizeof(background));
        mrt = texture(device, extent, colorFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                      D3D12_RESOURCE_STATE_RENDER_TARGET, &clear);
        device->CreateRenderTargetView(mrt.Get(), nullptr, gfx.rtv(backbufferCount));
        clear.Format = DXGI_FORMAT_D32_FLOAT;
        clear.DepthStencil = {1.f, 0};
        depth = texture(device, extent, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                        D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear);
        dsv = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1);
        device->CreateDepthStencilView(depth.Get(), nullptr, dsv->GetCPUDescriptorHandleForHeapStart());
    }

    void dispatch(unsigned frame) {
        // Change the left edge without changing the stable color probes.
        Vertex verts[4];
        std::memcpy(verts, quad, sizeof(quad));
        verts[0].x = verts[2].x = (frame & 1) ? -0.93f : -1.1f;
        std::memcpy(persistent, verts, sizeof(verts));

        auto* list = work.begin();
        // Reset the draw count every frame so a missing dispatch cannot accidentally
        // reuse a previous frame's valid indirect arguments.
        transition(list, args.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(args.Get(), 0, staging[0].Get(), 0, sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
        transition(list, args.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->SetComputeRootSignature(computeRoot.Get());
        list->SetPipelineState(computePipeline.Get());
        list->SetComputeRootUnorderedAccessView(0, args->GetGPUVirtualAddress());
        list->Dispatch(1, 1, 1);
        transition(list, args.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        work.end();
        auxiliary.execute(work);
        auxiliary.signal();
        gfx.direct.waitFor(auxiliary);
    }

    void initTextured() {
        auxiliary.init(device, D3D12_COMMAND_LIST_TYPE_COPY);
        work.init(device, D3D12_COMMAND_LIST_TYPE_COPY);
        srv = makeHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
        vb = buffer(device, sizeof(quad), D3D12_HEAP_TYPE_DEFAULT);
        cb = buffer(device, 256, hot ? D3D12_HEAP_TYPE_DEFAULT : D3D12_HEAP_TYPE_UPLOAD);

        // 128 RGBA8 texels make a row pitch of 512 bytes (aligned for texture copies).
        for (unsigned i = 0; i < (hot ? 1u : 2u); ++i) {
            tex[i] = texture(device, texExtent, colorFormat, D3D12_RESOURCE_FLAG_NONE,
                             D3D12_RESOURCE_STATE_COMMON);
            staging[i] = buffer(device, texExtent * texExtent * 4, D3D12_HEAP_TYPE_UPLOAD);
            auto* pixels = static_cast<uint32_t*>(mapUpload(staging[i].Get()));
            for (unsigned y = 0; y < texExtent; ++y) {
                for (unsigned x = 0; x < texExtent; ++x) {
                    unsigned r = hot ? (x*255)/(texExtent-1) : (i ? 48 : 240);
                    unsigned g = hot ? (y*255)/(texExtent-1) : (i ? 160 : 96);
                    unsigned b = hot ? 180 : (i ? 224 : 32);
                    pixels[y*texExtent+x] = r | (g<<8) | (b<<16) | 0xff000000u;
                }
            }
            staging[i]->Unmap(0, nullptr);
        }
        // Upload the vertex buffer once. The hot-trigger sample also uploads the CB and
        // texture only during startup and releases the staging buffers after completion.
        Resource initial = buffer(device, 512, D3D12_HEAP_TYPE_UPLOAD);
        auto* data = static_cast<uint8_t*>(mapUpload(initial.Get()));
        std::memcpy(data, quad, sizeof(quad));
        const float scale[64] = {0.75f, 0.75f, 0.f, 0.f};
        std::memcpy(data+256, scale, sizeof(scale));
        initial->Unmap(0, nullptr);
        auto* list = work.begin();
        list->CopyBufferRegion(vb.Get(), 0, initial.Get(), 0, sizeof(quad));
        if (hot) {
            list->CopyBufferRegion(cb.Get(), 0, initial.Get(), 256, sizeof(scale));
            copyTexture(list, 0, 0);
        }
        work.end();
        auxiliary.execute(work);
        auxiliary.signal();
        gfx.direct.waitFor(auxiliary);
        gfx.direct.drain();
        device->CreateShaderResourceView(tex[0].Get(), nullptr, srv->GetCPUDescriptorHandleForHeapStart());
        if (hot) {
            staging[0].Reset();
        } else {
            persistent = mapUpload(cb.Get());
            // One closed command list per backbuffer. The root signature uses 1.0
            // descriptor volatility semantics so SRV slot 0 can be updated between uses.
            for (UINT i = 0; i < backbufferCount; ++i) {
                recorded[i].init(device);
                draw(recorded[i].begin(), i);
                recorded[i].end();
            }
        }
    }

    void copyTexture(List* list, UINT target, UINT source) {
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = tex[target].Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = staging[source].Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Footprint = {colorFormat, texExtent, texExtent, 1, 4 * texExtent};
        // Copy queue resources enter and leave COMMON by promotion and decay.
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }

    void draw(List* cmd, UINT index) {
        cmd->SetGraphicsRootSignature(root.Get());
        cmd->SetPipelineState(pipeline.Get());
        const D3D12_VIEWPORT viewport{0, 0, float(extent), float(extent), 0, 1};
        const D3D12_RECT scissor{0, 0, extent, extent};
        cmd->RSSetViewports(1, &viewport);
        cmd->RSSetScissorRects(1, &scissor);
        D3D12_CPU_DESCRIPTOR_HANDLE targets[] = {gfx.rtv(index), gfx.rtv(backbufferCount)};
        D3D12_CPU_DESCRIPTOR_HANDLE ds{};
        if (advanced) {
            ds = dsv->GetCPUDescriptorHandleForHeapStart();
            cmd->ClearDepthStencilView(ds, D3D12_CLEAR_FLAG_DEPTH, 1.f, 0, 0, nullptr);
            cmd->ClearRenderTargetView(targets[1], background, 0, nullptr);
        }
        cmd->OMSetRenderTargets(advanced ? 2 : 1, targets, FALSE, advanced ? &ds : nullptr);
        D3D12_VERTEX_BUFFER_VIEW view{vb->GetGPUVirtualAddress(),
            static_cast<UINT>(vb->GetDesc().Width), sizeof(Vertex)};
        cmd->IASetVertexBuffers(0, 1, &view);
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        if (!ib) {
            cmd->DrawInstanced(3, 1, 0, 0);
            return;
        }
        D3D12_INDEX_BUFFER_VIEW indexView{ib->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R16_UINT};
        cmd->IASetIndexBuffer(&indexView);
        if (advanced) {
            const UINT foreground[] = {0, 0, 0, 0};
            cmd->SetGraphicsRoot32BitConstants(0, 4, foreground, 0);
            transition(cmd, args.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            cmd->ExecuteIndirect(signature.Get(), 1, args.Get(), 0, nullptr, 0);
            transition(cmd, args.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COMMON);
            const float center = 1.f;
            cmd->SetGraphicsRoot32BitConstants(0, 1, &center, 0);
        } else {
            ID3D12DescriptorHeap* heaps[] = {srv.Get()};
            cmd->SetDescriptorHeaps(1, heaps);
            cmd->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress());
            cmd->SetGraphicsRootDescriptorTable(1, srv->GetGPUDescriptorHandleForHeapStart());
        }
        cmd->DrawIndexedInstanced(6, 1, 0, 0, 0);
    }

    void repeatDraws(UINT index, unsigned frame) {
        // Swap physical destinations every frame. Both the copy and the descriptor
        // update are required to keep the left orange and the right cyan.
        const UINT first = frame & 1;
        List* copy = work.begin();
        copyTexture(copy, first, 0);
        copyTexture(copy, 1-first, 1);
        work.end();
        auxiliary.execute(work);
        auxiliary.signal();
        gfx.direct.waitFor(auxiliary);
        for (UINT i = 0; i != 2; ++i) {
            const float scale[] = {0.35f, 0.7f, i ? 0.45f : -0.45f, 0.f};
            std::memcpy(persistent, scale, sizeof(scale));
            device->CreateShaderResourceView(tex[first ^ i].Get(), nullptr,
                                             srv->GetCPUDescriptorHandleForHeapStart());
            gfx.direct.execute(recorded[index]);
            // No CPU mutation of descriptors, CB or reset of allocators while in flight.
            gfx.direct.drain();
        }
    }

    void render(UINT index, unsigned frame) {
        if (advanced) dispatch(frame);
        auto* back = gfx.back[index].Get();
        List* list = gfx.render.begin();
        transition(list, back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ClearRenderTargetView(gfx.rtv(index), background, 0, nullptr);
        if (queues) {
            gfx.render.end();
            gfx.direct.execute(gfx.render);
            repeatDraws(index, frame);
            list = gfx.render.begin();
        } else {
            draw(list, index);
        }
        transition(list, back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        gfx.render.end();
        gfx.direct.execute(gfx.render);
    }
};

} // namespace

void run(HWND hwnd, std::string_view scene, const Options& opt) {
    Graphics graphics(hwnd, opt);
    try {
        Scene workload(graphics, scene);
        graphics.checkMessages();
        unsigned frame = 0;
        while (!opt.frames || frame < opt.frames) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    if (opt.verify && opt.frames)
                        throw std::runtime_error("Verification cancelled before all requested frames");
                    return;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            UINT index = graphics.chain->GetCurrentBackBufferIndex();
            workload.render(index, frame);
            if (opt.verify)
                graphics.verify(scene, index, workload.mrt.Get(), workload.depth.Get(), frame);
            check(graphics.chain->Present(opt.hidden ? 0 : 1, 0), "Present");
            graphics.direct.drain();
            graphics.checkMessages();
            if (++frame == 120) std::puts("[D3D12] 120 frames complete, ready for late capture");
            if (opt.hidden && !opt.verify) Sleep(16);
        }
        std::printf("[OK] %u D3D12 frames %s\n", frame, opt.verify ? "rendered and verified" : "rendered");
    } catch (...) {
        HRESULT reason = graphics.device->GetDeviceRemovedReason();
        if (FAILED(reason))
            std::fprintf(stderr, "[D3D12] Device removal reason: 0x%08lX\n", static_cast<ULONG>(reason));
        graphics.checkMessages();
        throw;
    }
}

} // namespace dcf_sample

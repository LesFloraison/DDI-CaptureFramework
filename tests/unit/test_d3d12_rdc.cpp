#include "rdc/d3d12_chunk_writer.h"
#include "../d3d12_samples/scene_data.h"

#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <string_view>

namespace {
using Microsoft::WRL::ComPtr;
using namespace dcf::d3d12_rdc;
using namespace dcf_sample;

// Self-contained encoder fixtures. They share shader inputs and expected pixels
// with the real API samples, and deliberately do not exercise the driver hooks.
enum Object : Id {
    queue = 11, allocator, list, swap, rtvHeap, root, pipeline, vb, ib, cb, srvHeap,
    tex0, tex1, staging0, staging1, auxiliary, auxAllocator, auxList, fence,
    computeRoot, computePipeline, args, signature, mrt, depth, dsvHeap, cpuViews, samplerHeap
};
constexpr auto direct = D3D12_COMMAND_LIST_TYPE_DIRECT;
constexpr auto rgba = DXGI_FORMAT_R8G8B8A8_UNORM;

// The queues fixture selects mip 1, array slice 1 in the SRV. Its shader
// samples array index zero relative to that view.
constexpr char arrayPS[] = R"(
    Texture2DArray tex : register(t0);
    SamplerState pointSampler : register(s0);
    // Match TexturedVS's signature so TEXCOORD0 is read from register 1.
    struct Varying { float4 p : SV_Position; float2 uv : TEXCOORD0; };
    float4 ArrayPS(Varying input) : SV_Target {
        return tex.Sample(pointSampler, float3(input.uv, 0));
    }
)";

bool shader(const char* entry, const char* target, ComPtr<ID3DBlob>& code,
            std::string_view source = shaders) {
    ComPtr<ID3DBlob> errors;
    HRESULT hr = D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr) && errors) std::fprintf(stderr, "%s\n", static_cast<char*>(errors->GetBufferPointer()));
    return SUCCEEDED(hr);
}

bool emitRoot(dcf::ByteStream& s, Id id, bool textured, bool advanced, bool compute,
              bool dynamicSampler = false) {
    D3D12_ROOT_SIGNATURE_DESC rs = {};
    if (!compute) rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    D3D12_ROOT_PARAMETER params[3]{};
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE samplerRange{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    if (compute) {
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rs.NumParameters = 1;
    } else if (advanced) {
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 4};
        rs.NumParameters = 1;
    } else if (textured) {
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &range};
        rs.NumParameters = 2;
        if (dynamicSampler) {
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = {1, &samplerRange};
            rs.NumParameters = 3;
        } else {
            sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.MaxAnisotropy = 1;
            sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            sampler.MaxLOD = D3D12_FLOAT32_MAX;
            rs.NumStaticSamplers = 1;
            rs.pStaticSamplers = &sampler;
        }
    }
    rs.pParameters = rs.NumParameters ? params : nullptr;
    ComPtr<ID3DBlob> blob;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)))
        return false;
    WriteRootSignature(s, id, blob->GetBufferPointer(), blob->GetBufferSize());
    return true;
}

bool emitPipelines(dcf::ByteStream& s, bool textured, bool advanced, bool queues) {
    ComPtr<ID3DBlob> vs, ps;
    if (!emitRoot(s, root, textured, advanced, false, queues) ||
        !shader(textured ? "TexturedVS" : advanced ? "AdvancedVS" : "TriangleVS", "vs_5_0", vs) ||
        !shader(queues ? "ArrayPS" : textured ? "TexturedPS" : advanced ? "AdvancedPS" : "TrianglePS",
                "ps_5_0", ps, queues ? arrayPS : shaders))
        return false;
    constexpr D3D12_INPUT_ELEMENT_DESC inputs[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p = {};
    p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    p.InputLayout = {inputs, 2};
    p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    p.RasterizerState.DepthClipEnable = TRUE;
    p.DepthStencilState.DepthEnable = advanced;
    p.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    p.DepthStencilState.FrontFace = p.DepthStencilState.BackFace =
        {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    p.BlendState.RenderTarget[0] = {FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
    p.SampleMask = ~0u;
    p.NumRenderTargets = advanced ? 2 : 1;
    p.RTVFormats[0] = rgba;
    p.SampleDesc.Count = 1;
    if (advanced) {
        p.RTVFormats[1] = rgba;
        p.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        ComPtr<ID3DBlob> cs;
        if (!emitRoot(s, computeRoot, false, false, true) || !shader("ArgumentsCS", "cs_5_0", cs))
            return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
        compute.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        WriteComputePipeline(s, computePipeline, computeRoot, compute);
        D3D12_INDIRECT_ARGUMENT_DESC draw{};
        draw.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        WriteIndirectSignature(s, signature, 0, {sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), 1, &draw, 0});
    }
    WriteGraphicsPipeline(s, pipeline, root, p);
    return true;
}

struct Resources {
    dcf::ByteStream& s;
    dcf::ByteStream initial;
    std::vector<State> states;
    std::vector<Id> ids;

    void add(Id id, const D3D12_RESOURCE_DESC& d, bool upload, D3D12_RESOURCE_STATES state,
             const void* data = nullptr, size_t size = 0) {
        if (id == swap) {
            WriteSwapBuffer(s, id, 0, d);
        } else {
            D3D12_HEAP_PROPERTIES props{upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT,
                                       D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
            WriteResource(s, id, d, props, D3D12_HEAP_FLAG_NONE, state,
                          d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? id * 0x10000 : 0);
        }
        states.push_back({id, state, UINT(d.DepthOrArraySize) * d.MipLevels});
        if (data) {
            WriteInitialContents(initial, id, data, size);
            ids.push_back(id);
        }
    }

    void buffer(Id id, size_t size, const void* data, bool upload = true) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = size;
        d.DepthOrArraySize = d.MipLevels = 1;
        d.Height = d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (id == args) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        add(id, d, upload, upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON,
            data, size);
    }

    void texture(Id id, const void* data = nullptr) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        const bool sampled = id == tex0 || id == tex1;
        const bool queued = sampled && !data;
        d.Width = d.Height = sampled ? (queued ? 2u * texExtent : texExtent) : 512u;
        d.DepthOrArraySize = d.MipLevels = queued ? 2 : 1;
        d.Format = id == depth ? DXGI_FORMAT_D32_FLOAT : rgba;
        d.SampleDesc.Count = 1;
        if (id == swap || id == mrt) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (id == depth) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        add(id, d, false, id == depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE :
                          id == mrt ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_COMMON,
            data, texExtent * texExtent * 4);
    }

    void finish() {
        s.AppendAligned(initial);
        WriteInitialContentsList(s, ids);
        WriteCaptureScope(s, 121);
        WriteCaptureBegin(s, states);
    }
};

void beginList(dcf::ByteStream& s, Id baked, D3D12_COMMAND_LIST_TYPE type = direct) {
    WriteReset(s, type == direct ? list : auxList, baked, type == direct ? allocator : auxAllocator,
               0, type);
}
void endList(dcf::ByteStream& s, Id baked, bool aux = false) {
    WriteClose(s, aux ? auxList : list, baked);
    WriteExecute(s, aux ? auxiliary : queue, {&baked, 1});
    if (aux) {
        WriteSignal(s, auxiliary, fence, 1);
        WriteWait(s, queue, fence, 1);
    }
}

void dispatch(dcf::ByteStream& s) {
    Descriptor cpu{cpuViews, 0, args};
    cpu.uav.Format = DXGI_FORMAT_R32_TYPELESS;
    cpu.uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    cpu.uav.Buffer.NumElements = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) / sizeof(UINT);
    cpu.uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    WriteUAV(s, cpu, args, 0, &cpu.uav);
    WriteCopyDescriptorsSimple(s, 1, {srvHeap, 0}, cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    beginList(s, 101, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    WriteBarrier(s, auxList, args, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    WriteCopyBufferRegion(s, auxList, args, 0, staging0, 0, sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
    WriteBarrier(s, auxList, args, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    constexpr Id heap = srvHeap;
    constexpr UINT clear[4] = {};
    WriteSetDescriptorHeaps(s, auxList, {&heap, 1});
    WriteClearUAVUint(s, auxList, {srvHeap, 0}, cpu, clear);
    WriteUAVBarrier(s, auxList, args);
    WriteSetComputeRootSignature(s, auxList, computeRoot);
    WriteSetPipelineState(s, auxList, computePipeline);
    WriteSetRootView(s, auxList, true, 0, D3D12_ROOT_PARAMETER_TYPE_UAV, args, 0);
    WriteDispatch(s, auxList, 1, 1, 1);
    WriteBarrier(s, auxList, args, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    endList(s, 101, true);
}

void draw(dcf::ByteStream& s, bool textured, bool advanced, bool queues = false) {
    constexpr D3D12_VIEWPORT viewport = {0, 0, 512, 512, 0, 1};
    constexpr D3D12_RECT scissor = {0, 0, 512, 512};
    WriteSetPipelineState(s, list, pipeline);
    WriteSetGraphicsRootSignature(s, list, root);
    WriteSetViewports(s, list, {&viewport, 1});
    WriteSetScissors(s, list, {&scissor, 1});
    Descriptor targets[] = {{rtvHeap, 0, swap}, {rtvHeap, 1, mrt}};
    Descriptor ds{dsvHeap, 0, depth};
    if (advanced) {
        WriteClearDSV(s, list, ds, D3D12_CLEAR_FLAG_DEPTH, 1.f, 0);
        WriteClearRTV(s, list, targets[1], background);
    }
    WriteOMSetRenderTargets(s, list, {targets, advanced ? 2u : 1u}, advanced ? ds : Descriptor{});
    WriteIASetPrimitiveTopology(s, list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const auto bytes = static_cast<UINT>((advanced || textured) ? sizeof(quad) : sizeof(tri));
    const VertexBuffer v = {vb, 0, bytes, sizeof(Vertex)};
    WriteIASetVertexBuffers(s, list, 0, {&v, 1});
    if (!advanced && !textured) {
        WriteDrawInstanced(s, list, 3, 1, 0, 0);
        return;
    }
    WriteIASetIndexBuffer(s, list, ib, 0, sizeof(indices), DXGI_FORMAT_R16_UINT);
    if (advanced) {
        constexpr UINT constants[] = {0, 0, 0, 0};
        WriteSetRootConstants(s, list, false, 0, 0, constants);
        WriteBarrier(s, list, args, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        WriteExecuteIndirect(s, list, signature, 1, args, 0, 0, 0);
        WriteBarrier(s, list, args, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COMMON);
        constexpr UINT one = 0x3f800000; // 1.0f
        WriteSetRootConstants(s, list, false, 0, 0, {&one, 1});
    } else {
        constexpr Id tables[] = {srvHeap, samplerHeap};
        WriteSetDescriptorHeaps(s, list, {tables, queues ? 2u : 1u});
        WriteSetRootView(s, list, false, 0, D3D12_ROOT_PARAMETER_TYPE_CBV, cb, 0);
        WriteSetRootDescriptorTable(s, list, false, 1, {srvHeap, 0});
        if (queues) WriteSetRootDescriptorTable(s, list, false, 2, {samplerHeap, 0});
    }
    WriteDrawIndexedInstanced(s, list, 6, 1, 0, 0, 0);
}

bool fixture(dcf::ByteStream& s, std::wstring_view scene) {
    const bool simple = scene == L"triangle";
    const bool advanced = scene == L"advanced";
    const bool queues = scene == L"queues";
    const bool textured = scene == L"hot_trigger" || queues;
    if (!simple && !advanced && !textured) return false;

    WriteDriverInit(s);
    WriteQueue(s, queue, {direct, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0});
    WriteAllocator(s, allocator, direct);
    WriteList(s, list, allocator, direct);
    if (queues || advanced) {
        auto type = advanced ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_COPY;
        WriteQueue(s, auxiliary, {type, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0});
        WriteAllocator(s, auxAllocator, type);
        WriteList(s, auxList, auxAllocator, type);
        WriteFence(s, fence, 0);
    }
    if (!emitPipelines(s, textured, advanced, queues)) return false;
    WriteDescriptorHeap(s, rtvHeap, {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0});
    Resources res{s};
    res.texture(swap);
    if (simple) {
        res.buffer(vb, sizeof(tri), tri);
    } else {
        res.buffer(vb, sizeof(quad), quad, advanced);
        res.buffer(ib, sizeof(indices), indices);
    }
    if (!simple) {
        WriteDescriptorHeap(s, srvHeap, {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0});
    }
    if (queues || advanced)
        WriteDescriptorHeap(s, cpuViews, {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                         D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0});
    if (advanced) {
        WriteDescriptorHeap(s, dsvHeap, {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0});
        res.texture(mrt);
        res.texture(depth);
        const D3D12_DRAW_INDEXED_ARGUMENTS zero{};
        res.buffer(args, sizeof(zero), nullptr, false);
        res.buffer(staging0, sizeof(zero), &zero);
    }
    if (textured) {
        const float placement[64] = {queues ? .35f : .75f, queues ? .7f : .75f, queues ? -.45f : 0.f};
        res.buffer(cb, sizeof(placement), placement, queues);
        uint32_t pixels[texExtent * texExtent];
        if (queues) {
            WriteDescriptorHeap(s, samplerHeap, {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1,
                                                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0});
            res.texture(tex0);
            res.texture(tex1);
            std::fill_n(pixels, texExtent * texExtent, 0xff2060f0u);
            res.buffer(staging0, sizeof(pixels), pixels);
            std::fill_n(pixels, texExtent * texExtent, 0xffe0a030u);
            res.buffer(staging1, sizeof(pixels), pixels);
        } else {
            for (unsigned y = 0; y < texExtent; ++y)
                for (unsigned x = 0; x < texExtent; ++x)
                    pixels[y * texExtent + x] = 0xffb40000u | ((y*255/(texExtent-1)) << 8) |
                                               (x*255/(texExtent-1));
            res.texture(tex0, pixels);
        }
    }
    res.finish();

    const Descriptor backbuffer{rtvHeap, 0, swap};
    WriteRTV(s, backbuffer, swap);
    if (advanced) dispatch(s);
    if (textured) {
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = rgba;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (queues) {
            D3D12_SAMPLER_DESC sampler{};
            sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.MaxAnisotropy = 1;
            sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            sampler.MaxLOD = D3D12_FLOAT32_MAX;
            WriteSampler(s, {samplerHeap, 0}, sampler);
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            view.Texture2DArray = {1, 1, 1, 1, 0, 0.f};
            WriteSRV(s, {cpuViews, 0}, tex0, &view);
            WriteSRV(s, {cpuViews, 1}, tex1, &view);
        } else {
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Texture2D = {0, 1, 0, 0.f};
            WriteSRV(s, {srvHeap, 0}, tex0, &view);
        }
    }
    beginList(s, 102);
    WriteBarrier(s, list, swap, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    WriteClearRTV(s, list, backbuffer, background);
    if (queues) {
        endList(s, 102);
        beginList(s, 103, D3D12_COMMAND_LIST_TYPE_COPY);
        constexpr D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout =
            {0, {rgba, texExtent, texExtent, 1, 4 * texExtent}};
        constexpr UINT mip1slice1 = 3;
        WriteUploadTexture(s, auxList, tex0, mip1slice1, staging0, layout);
        constexpr D3D12_BOX full{0, 0, 0, texExtent, texExtent, 1};
        WriteCopyTextureRegion(s, auxList, {tex1, mip1slice1}, 0, 0, 0, {staging1, 0, &layout}, &full);
        endList(s, 103, true);
        // Reuse the same list ID and heap slot with a different texture and CB offset.
        for (UINT i = 0; i < 2; ++i) {
            if (i) {
                // Match the sample's queue drain before mutating memory that the
                // previous submission reads. RenderDoc drains at the signal event.
                WriteSignal(s, queue, fence, 2);
                constexpr float right = .45f;
                WriteMapData(s, cb, 2 * sizeof(float), &right, sizeof(right));
            }
            WriteCopyDescriptorsSimple(s, 1, {srvHeap, 0}, {cpuViews, i}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            beginList(s, 104 + i);
            draw(s, true, false, true);
            endList(s, 104 + i);
        }
        beginList(s, 106);
    } else {
        draw(s, textured, advanced);
    }
    WriteBarrier(s, list, swap, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    endList(s, queues ? 106 : 102);
    WritePresent(s, queue, swap);
    WriteCaptureEnd(s, swap);
    return true;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    dcf::ByteStream stream;
    const wchar_t* scene = argc > 2 ? argv[2] : L"triangle";
    if (!fixture(stream, scene)) return 1;
    const wchar_t* path = argc > 1 ? argv[1] : L"test_synthetic_d3d12_triangle.rdc";
    if (!dcf::RdcFileWriter::WriteD3D12CaptureFile(path, stream.Data(), stream.Size())) return 2;
    std::printf("Wrote synthetic D3D12 %ls fixture (%zu uncompressed bytes)\n", scene, stream.Size());
    return 0;
}

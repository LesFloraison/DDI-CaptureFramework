#pragma once

#include <cstdint>

// Test fixtures shared between the standalone samples and the simulated DDI tests.
namespace dcf_sample {

struct Vertex { float x, y, z, u, v; };
inline constexpr Vertex tri[] = {
    { 0.00f,  0.75f, 0.5f, 0.5f, 0.f},
    { 0.75f, -0.75f, 0.5f, 1.0f, 1.f},
    {-0.75f, -0.75f, 0.5f, 0.0f, 1.f},
};
inline constexpr Vertex quad[] = {
    {-1.f,  1.f, 0.f, 0.f, 0.f}, { 1.f,  1.f, 0.f, 1.f, 0.f},
    {-1.f, -1.f, 0.f, 0.f, 1.f}, { 1.f, -1.f, 0.f, 1.f, 1.f},
};
inline constexpr uint16_t indices[] = {0, 1, 2, 2, 1, 3};
inline constexpr float background[] = {16/255.f, 32/255.f, 64/255.f, 1.f};
inline constexpr unsigned texExtent = 128;

inline constexpr char shaders[] = R"(
struct Vertex { float3 p: POSITION; float2 uv: TEXCOORD0; };
struct Varying { float4 p: SV_Position; float2 uv: TEXCOORD0; };
Varying TriangleVS(Vertex v) {
    Varying o = {float4(v.p,1), v.uv};
    return o;
}
float4 TrianglePS(Varying i) : SV_Target {
    return float4(i.uv, 64.0/255, 1);
}

cbuffer PerDraw: register(b0) { float4 scaleBias; };
Texture2D tex: register(t0);
SamplerState pointSampler: register(s0);
Varying TexturedVS(Vertex v) {
    Varying o = {float4(v.p.xy * scaleBias.xy + scaleBias.zw, v.p.z, 1), v.uv};
    return o;
}
float4 TexturedPS(Varying i) : SV_Target {
    return tex.Sample(pointSampler, i.uv);
}

RWByteAddressBuffer args: register(u0);
[numthreads(1,1,1)]
void ArgumentsCS() {
    args.Store4(0, uint4(6, 2, 0, 0));
    args.Store(16, 0);
}

struct AdvancedVertex { float4 p: SV_Position; float3 rgb: COLOR; float2 uv: TEXCOORD0; };
AdvancedVertex AdvancedVS(Vertex v, uint id: SV_InstanceID) {
    AdvancedVertex o;
    if (scaleBias.x != 0) {
        o.p = float4(v.p.xy * float2(0.3,0.28), 0.75, 1);
        o.rgb = float3(176,96,224)/255;
    } else {
        o.p = float4(v.p.xy * float2(0.32,0.65) + float2(id == 0 ? -0.4 : 0.4, 0), 0.25, 1);
        o.rgb = (id == 0 ? float3(224,80,48) : float3(32,192,240))/255;
    }
    o.uv = v.uv;
    return o;
}
struct MRT { float4 color: SV_Target0; float4 auxiliary: SV_Target1; };
MRT AdvancedPS(AdvancedVertex i) {
    MRT o = {float4(i.rgb,1), float4(1-i.rgb,i.uv.x)};
    return o;
}
)";

} // namespace dcf_sample

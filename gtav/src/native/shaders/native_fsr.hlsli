// AMD FidelityFX FSR 1.0, GPUOpen-Effects/FidelityFX-FSR a21ffb8.
// EASU runs on the SDR front buffer. RCAS shares the presentation pass.
#define A_GPU 1
#define A_HLSL 1
#include "fsr1/ffx_a.h"
#define FSR_EASU_F 1
#define FSR_RCAS_F 1
#include "fsr1/ffx_fsr1.h"

float4 FsrEasuRF(float2 p) { return g_Textures[g_Push.TextureIndex].GatherRed(g_Samplers[g_Push.SamplerIndex], p); }
float4 FsrEasuGF(float2 p) { return g_Textures[g_Push.TextureIndex].GatherGreen(g_Samplers[g_Push.SamplerIndex], p); }
float4 FsrEasuBF(float2 p) { return g_Textures[g_Push.TextureIndex].GatherBlue(g_Samplers[g_Push.SamplerIndex], p); }

float4 PSEasu(float4 pos : SV_Position) : SV_Target {
    uint w, h;
    g_Textures[g_Push.TextureIndex].GetDimensions(w, h);
    uint4 a, b, c, d;
    FsrEasuCon(a, b, c, d, w, h, w, h, g_Push.SourceMinusDest.x, g_Push.SourceMinusDest.y);
    float3 color;
    FsrEasuF(color, uint2(pos.xy), a, b, c, d);
    return float4(saturate(color), 1);
}

float4 FsrRcasLoadF(int2 p) {
    uint w, h;
    g_Textures[g_Push.TextureIndex].GetDimensions(w, h);
    return g_Textures[g_Push.TextureIndex].Load(int3(clamp(p, 0, int2(w,h) - 1), 0));
}
void FsrRcasInputF(inout float r, inout float g, inout float b) {}

float3 SharpenFsr(float2 uv) {
    uint w, h;
    g_Textures[g_Push.TextureIndex].GetDimensions(w, h);
    uint4 con;
    FsrRcasCon(con, 2.0 * (1.0 - 0.01 * g_Push.SourceMinusDest.y));
    float3 color;
    FsrRcasF(color.r, color.g, color.b, uint2(uv * float2(w, h)), con);
    return saturate(color);
}

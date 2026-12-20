#pragma once

namespace gtav::native::metalfx {
// The game supplies rigid transforms, but no per-bone motion. Reject history
// where a moving silhouette covers the background or reveals a new surface.
// Compare in unjittered coordinates, with motion in current-to-previous pixels.
inline constexpr char visibility[] = R"FSR(
#include <metal_stdlib>
using namespace metal;
kernel void CS(depth2d<float> depth [[texture(0)]], texture2d<float> motion [[texture(1)]],
               texture2d<float> previous [[texture(2)]], texture2d<float, access::write> current [[texture(3)]],
               texture2d<float, access::write> mask [[texture(4)]], texture2d<float> color [[texture(5)]],
               constant float4& shift [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {
    float z = depth.read(p);
    float3 rgb = max(color.read(p).rgb, 0.f);
    float luma = log2(0.01f + dot(rgb, float3(0.2126f,0.7152f,0.0722f)));
    current.write(float4(z, luma, 0, 0), p);
    float2 pos = float2(p) + 0.5f + motion.read(p).xy + shift.xy;
    float2 size = float2(previous.get_width(), previous.get_height());
    float reactive = 1.f;
    if (shift.z == 0 && all(pos >= 0.f) && all(pos < size)) {
        float2 old = previous.read(uint2(pos)).xy;
        float change = abs(old.x - z) / max(max(old.x, z), 1e-5f);
        // Ignore small depth changes from camera translation. Large changes
        // take precedence over color similarity at the edge of a silhouette.
        // A jittered edge can straddle two texels even with a static camera.
        // Look for the same surface inside the reprojected bilinear footprint
        // before rejecting its history. Do not average foreground/background Z.
        if (change > 0.015f) {
            int2 origin = int2(floor(pos - 0.5f));
            for (int i = 0; i < 4; ++i) {
                int2 q = clamp(origin + int2(i & 1, i >> 1), int2(0), int2(size) - 1);
                float2 sampleData = previous.read(uint2(q)).xy;
                float relative = abs(sampleData.x - z) / max(max(sampleData.x, z), 1e-5f);
                if (relative < change) {
                    old = sampleData;
                    change = relative;
                }
            }
        }
        reactive = smoothstep(0.10f, 0.35f, change);
        float contrast = smoothstep(0.8f, 2.5f, abs(luma - old.y));
        reactive = max(reactive, contrast * smoothstep(0.015f, 0.10f, change));
    }
    mask.write(float4(reactive), p);
}
)FSR";
}

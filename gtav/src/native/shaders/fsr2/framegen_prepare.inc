// Pack the two luma planes into RG. Optical flow runs at a reduced resolution,
// independent of the scene upscaler. The game presents SDR before Auto HDR.
constexpr char prepareLuma[] = R"FSR(
#include <metal_stdlib>
using namespace metal;
kernel void CS(texture2d<float> current [[texture(0)]], texture2d<float> previous [[texture(1)]],
               texture2d<float, access::write> dst [[texture(2)]], uint2 p [[thread_position_in_grid]]) {
    constexpr sampler linear(coord::normalized, filter::linear, address::clamp_to_edge);
    float2 size(dst.get_width(), dst.get_height());
    float2 pos = (float2(p) + 0.5f) / size;
    float3 weights = float3(0.2126f, 0.7152f, 0.0722f);
    float2 luma = 0;
    int count = current.get_width() >= 4 * dst.get_width() ? 4 : 1;
    for (int i = 0; i < count; ++i) {
        float2 offset = count == 1 ? float2(0) : (float2(i & 1, i >> 1) - 0.5f) * 0.5f;
        float2 uv = pos + offset / size;
        luma += float2(dot(current.sample(linear, uv).rgb, weights),
                       dot(previous.sample(linear, uv).rgb, weights));
    }
    dst.write(float4(luma / float(count), 0, 0), p);
}
)FSR";

// Rigid game transforms miss animation within a mesh. Estimate a residual
// from the HUD-less pair, keeping the original vector when the match is weak.
constexpr char refineMotion[] = R"FSR(
#include <metal_stdlib>
using namespace metal;
constexpr sampler linear(coord::normalized, filter::linear, address::clamp_to_edge);
float luma(texture2d<float> t, float2 uv) {
    return dot(t.sample(linear, uv).rgb, float3(0.25, 0.5, 0.25));
}
float cost(texture2d<float> prev, float2 uv, float2 step, thread const float *patch) {
    float error = 0;
    for (int i = 0; i < 9; ++i) {
        float2 offset = float2(i % 3 - 1, i / 3 - 1) * step;
        error += min(abs(patch[i] - luma(prev, uv + offset)), 0.2f);
    }
    return error;
}
kernel void CS(texture2d<float> current [[texture(0)]], texture2d<float> previous [[texture(1)]],
               texture2d<float> motion [[texture(2)]], texture2d<float, access::write> dst [[texture(3)]],
               constant int2& renderSize [[buffer(20)]], uint2 p [[thread_position_in_grid]]) {
    float2 size(current.get_width(), current.get_height());
    float2 grid(dst.get_width(), dst.get_height());
    float2 render = float2(renderSize);
    uint2 q = uint2((float2(p) + 0.5f) * render / grid);
    float2 uv = (float2(q) + 0.5f) / render;
    float2 mv = motion.read(q).xy * size / render;
    float2 target = uv + mv / size;
    float2 delta = 0;
    // Leave uncovered borders to the SDK. The search reaches 7 pixels
    // in either direction, plus 2.5 pixels and the bilinear filter.
    float2 margin = 10.0f / size;
    if (all(target >= margin) && all(target <= 1.0f - margin)) {
        float patch[9];
        float2 spacing = 2.5f / size;
        for (int i = 0; i < 9; ++i)
            patch[i] = luma(current, uv + float2(i % 3 - 1, i / 3 - 1) * spacing);
        float start = cost(previous, target, spacing, patch);
        if (start > 0.16f) {
            float best = start;
            for (float radius = 4; radius >= 1; radius *= 0.5f) {
                float2 center = delta;
                for (int i = 0; i < 8; ++i) {
                    int j = i + int(i >= 4);
                    float2 candidate = center + float2(j % 3 - 1, j / 3 - 1) * radius;
                    float score = cost(previous, target + candidate / size, spacing, patch)
                                + 0.008f * length(candidate);
                    if (score < best) { best = score; delta = candidate; }
                }
            }
            delta *= smoothstep(0.30f, 0.65f, 1.0f - best / start);
        }
    }
    dst.write(float4(mv, delta), p);
}
)FSR";

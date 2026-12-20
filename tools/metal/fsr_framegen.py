"""Generate AMD FSR Frame Interpolation and Optical Flow for Metal from FidelityFX SDK v2.4.0."""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

root, dxc, translator = sys.argv[1:]
sdk = Path(root) / 'Kits/FidelityFX'
dest = Path(__file__).resolve().parents[2] / 'gtav/src/native/shaders/fsr2/framegen.inc'


def replace(file, before, after):
    src = file.read_text()
    if before not in src:
        raise ValueError(f'Unexpected SDK source in {file}: {before}')
    file.write_text(src.replace(before, after))


def prepare_fi(gpu, shaders):
    prefix = 'ffx_frameinterpolation'
    header = gpu / (prefix + '_callbacks_hlsl.h')
    # M1 uses buffer atomics. Guard both coordinates before linearizing the
    # scatter destinations. The optical flow field has its own block grid.
    src = header.read_text()
    field = r'rw?_(?:reconstructed_depth_(?:previous|interpolated)_frame|(?:game|optical_flow)_motion_vector_field_[xy])'
    src, count = re.subn(r'Texture2D<FfxUInt32>(\s+' + field + r'\b)', r'StructuredBuffer<FfxUInt32>\1', src)
    assert count == 12

    def index(match):
        name, pos = match.groups()
        size = 'GetOpticalFlowSize2()' if 'optical_flow' in name else 'RenderSize()'
        return (f'{name}[clamp(int({pos}.y), 0, {size}.y - 1) * {size}.x'
                f' + clamp(int({pos}.x), 0, {size}.x - 1)]')

    # The secondary pass runs after every primary has been written. The
    # high bit can no longer change. Avoid two atomic maxima on covered
    # pixels while walking the disocclusion trail during camera pans.
    probe = 'FfxUInt32 uPreviousValueX = 0;'
    pos = src.index(probe, src.index('FfxUInt32 UpdateGameMotionVectorFieldEx('))
    src = src[:pos] + """uint existing;
        InterlockedOr(rw_game_motion_vector_field_x[iPxPos], 0u, existing);
        if (existing & 0x80000000u) return existing;
        """ + src[pos:]
    src = re.sub(r'(' + field + r')\[(\w+)\]', index, src)
    # No lens distortion map in the guest. The renderer already skips cuts.
    src = src.replace('return r_input_distortion_field.SampleLevel(s_LinearClamp, fUv, 0);', 'return float2(0,0);')
    src = src.replace('return (r_optical_flow_scd[FfxInt32x2(SCD_OUTPUT_HISTORY_BITS_SLOT, 0)] & 0xfu) != 0;', 'return false;')
    src = src.replace('FfxInt32x2 iOpticalFlowSize = (1.0f / opticalFlowScale) / FfxFloat32x2(opticalFlowBlockSize.xx);',
                      'int2 iOpticalFlowSize = (int2(round(1.0f / opticalFlowScale)) + opticalFlowBlockSize - 1) / opticalFlowBlockSize;')
    header.write_text(src)
    # Interpolate residuals only among tiles with similar scene motion.
    # This keeps a moving background from dragging the player along with it.
    dilate = gpu / (prefix + '_reconstruct_dilated_velocity_and_previous_depth.h')
    replace(dilate, 'void ReconstructAndDilate(', """
Texture2D<float4> motionCorrection : register(t2);
float2 RefineVector(int2 p, float2 mv) {
    uint w, h;
    motionCorrection.GetDimensions(w, h);
    int2 grid = int2(w, h);
    float2 pos = (p + 0.5f) / RenderSize() * grid - 0.5f;
    float2 f = frac(pos);
    float2 correction = 0;
    float weight = 0;
    [unroll] for (int i = 0; i < 4; ++i) {
        int2 off = int2(i & 1, i >> 1);
        float4 tile = motionCorrection[clamp(int2(floor(pos)) + off, 0, grid - 1)];
        float2 dist = tile.xy - mv * DisplaySize();
        float2 tap = lerp(1.0f - f, f, float2(off));
        float a = tap.x * tap.y * saturate(1.0f - dot(dist, dist) / 16.0f);
        correction += a * tile.zw;
        weight += a;
    }
    return mv + correction / (max(weight, 0.5f) * DisplaySize());
}
void ReconstructAndDilate(""")
    replace(dilate, 'LoadInputMotionVector(iMotionVectorPos);',
            'RefineVector(iMotionVectorPos, LoadInputMotionVector(iMotionVectorPos));')
    field_shader = gpu / (prefix + '_game_motion_vector_field.h')
    replace(field_shader, '// pixel position in current frame', 'if (Mode == 0) { // pixel position in current frame')
    replace(field_shader, '// Update secondary vectors', 'return; }\n    FfxUInt32 uLowPriorityFactor = 0;')
    # Both inputs occupy the full texture. The clamp sampler renormalizes
    # edge taps just like the SDK's four loads. Retain the exact coverage
    # for samples that leave the image during fast camera motion.
    interpolation = gpu / (prefix + '.h')
    src = interpolation.read_text()
    start = src.index('    BilinearSamplingData bilinearInfo', src.index('InterpolationSourceColor SampleTextureBilinear('))
    end = src.index('    result.fRaw', start)
    interpolation.write_text(src[:start] + """    float2 coverage = saturate(min(fReprojectedUv, 1.0f - fReprojectedUv) * texSize + 0.5f);
    float fWeightSum = coverage.x * coverage.y;
    float3 fColor = isCurrent ? SampleCurrentBackbuffer(fReprojectedUv) : SamplePreviousBackbuffer(fReprojectedUv);
    if (fWeightSum == 0.0f) fColor = 0.0f;

""" + src[end:])
    # The midpoint scatter picks a single foreground vector for each
    # low-res cell. Look it up again at the actual subpixel endpoint on
    # smooth surfaces. Reject discontinuities at foreground silhouettes.
    replace(interpolation, 'void computeInterpolatedColor(', """
Texture2D<float2> sceneMotion : register(t9);
void computeInterpolatedColor(""")
    replace(interpolation, 'LoadInpaintedGameFieldMv(fUvInUpscalerOutputSpace, gameMv);', """
    LoadInpaintedGameFieldMv(fUvInUpscalerOutputSpace, gameMv);
    float2 pos = fUvInUpscalerOutputSpace - gameMv.fMotionVector;
    float2 estimate = sceneMotion.SampleLevel(s_LinearClamp, pos, 0) * 0.5f;
    float2 diff = (estimate - gameMv.fMotionVector) * DisplaySize();
    gameMv.fMotionVector = lerp(gameMv.fMotionVector, estimate, 1.0f - smoothstep(0.04f, 1.0f, dot(diff, diff)));
    gameMv.bNegOutside = !IsUvInside(fUvInUpscalerOutputSpace - gameMv.fMotionVector);
    gameMv.bPosOutside = !IsUvInside(fUvInUpscalerOutputSpace + gameMv.fMotionVector);
    gameMv.fVelocity = length(gameMv.fMotionVector);
""")
    # Keep weights in the fourth channel of the intermediate RGBA16F surface.
    for shader in shaders.glob('ffx_frameinterpolation*pass.hlsl'):
        src = re.sub(r'^#define FFX_FRAMEINTERPOLATION_BIND_(?:SRV|UAV)_INPAINTING_MASK\s+\d+',
                     '', shader.read_text(), flags=re.M)
        shader.write_text(src)
    fill = gpu / (prefix + '_inpainting.h')
    replace(fill, 'RWLoadFrameinterpolationOutput(iPxPos)', 'LoadFrameInterpolationOutput(iPxPos)')
    # Skip color-space conversions for pixels below the HUD threshold.
    replace(fill, 'FfxFloat32x3(0.0, 0.0, 0.0))))',
            'FfxFloat32x3(3.0/255.0, 3.0/255.0, 3.0/255.0))))')
    # Resolve quantization alone can differ by a few SDR code values. A
    # relative-only comparison promoted entire dark surfaces to static HUD.
    replace(fill, 'const FfxFloat32 fStaticFactor = CalculateStaticContentFactor(',
            """float3 delta = abs(fCurrentInterpolationSource - fPresentColor);
            float hud = smoothstep(3.0/255.0, 12.0/255.0, max(delta.r, max(delta.g, delta.b)));
            const FfxFloat32 fStaticFactor = hud * CalculateStaticContentFactor(""")
    replace(fill, 'if (bWriteColor)', 'if (true)')
    replace(fill, 'return fColor.rgb / fColor.w;', 'return fColor.rgb / max(fColor.w, 1e-6f);')
    shader = shaders / (prefix + '_inpainting_pass.hlsl')
    shader.write_text('#define FFX_FRAMEINTERPOLATION_BIND_SRV_OUTPUT 4\n' + shader.read_text())
    # Zero velocity is common in static scenes. Avoid propagating a NaN.
    replace(gpu / (prefix + '_optical_flow_vector_field.h'), 'fOpticalFlowVector3x3Avg /= sw;',
            'fOpticalFlowVector3x3Avg /= max(sw, FFX_FRAMEINTERPOLATION_EPSILON);')
    # Use AMD's reduction at every mip. Separate dispatches replace SPD's
    # global counter and cross-group synchronization on Metal.
    for suffix in ('compute_game_vector_field_inpainting_pyramid', 'compute_inpainting_pyramid'):
        shader = shaders / f'{prefix}_{suffix}_pass.hlsl'
        src = shader.read_text().split('#ifndef FFX_FRAMEINTERPOLATION_THREAD_GROUP_WIDTH')[0]
        shader.write_text(src + """
Texture2D<float4> previousLevel : register(t9);
RWTexture2D<float4> nextLevel : register(u14);
cbuffer Reduction : register(b2) { uint mip; };
float4 source(int2 p) {
    if (mip == 0) return SpdLoadSourceImage(p, 0);
    return previousLevel[p];
}
[numthreads(8,8,1)]
void CS(uint2 p : SV_DispatchThreadID) {
    int2 a = 2 * p;
    nextLevel[p] = SpdReduce4(source(a), source(a + int2(1,0)), source(a + int2(0,1)), source(a + 1));
}
""")


def prepare_flow(gpu):
    header = gpu / 'ffx_opticalflow_callbacks_hlsl.h'
    # Portable SAD path in the SDK. Feed both frames from a two-channel
    # half-resolution luma pyramid. The game signals scene cuts explicitly.
    replace(header, '#define FFX_OPTICALFLOW_USE_MSAD4_INSTRUCTION 1', '#define FFX_OPTICALFLOW_USE_MSAD4_INSTRUCTION 0')
    replace(header, 'return (LoadRwSCDOutput(SCD_OUTPUT_HISTORY_BITS_SLOT) & 0xfu) != 0;', 'return false;')
    src = header.read_text()
    src = re.sub(r'Texture2D<FfxUInt32>(\s+r_optical_flow_input\s)', r'Texture2D<float2>\1', src)
    src = src.replace('r_optical_flow_input[iPxPos]', 'uint(255.0 * r_optical_flow_input[iPxPos].x + 0.5)')
    src = src.replace('r_optical_flow_previous_input[iPxPos]', 'uint(255.0 * r_optical_flow_input[iPxPos].y + 0.5)')
    # Read the prediction separately to avoid racing the store to the same block.
    src = src.replace('return rw_optical_flow[iPxPos];', 'return prediction[iPxPos];')
    header.write_text('Texture2D<int2> prediction : register(t6);\n' + src)
    compute = gpu / 'ffx_opticalflow_compute_optical_flow_v5.h'
    replace(compute, 'StoreOpticalFlow(ofGroupOffset + blockId, newVector);',
            'if (iLocalIndex == 0) StoreOpticalFlow(ofGroupOffset + blockId, newVector); FFX_GROUP_MEMORY_BARRIER;')


def translate(name, shader):
    spv = shader.with_suffix('.spv')
    flags = ['-DFFX_GPU=1', '-DFFX_HLSL=1', '-DFFX_HALF=0', '-DFFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH=1',
             '-DFFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS=1']
    subprocess.run([dxc, '-spirv', '-fspv-target-env=vulkan1.1', '-T', 'cs_6_2', '-E', 'CS', '-HV', '2018',
                    '-fvk-u-shift', '12', '0', '-fvk-b-shift', '20', '0', '-I', gpu, *flags, shader, '-Fo', spv],
                   check=True)
    msl = subprocess.check_output([translator, spv], text=True)
    if name == 'game_motion_vector_field':
        # InterlockedOr(x, 0) is a read. Use a Metal atomic load for this operation.
        msl, count = re.subn(r'atomic_fetch_or_explicit\((.*?rw_game_motion_vector_field_x[^\n]*?), 0u, memory_order_relaxed\)',
                             r'atomic_load_explicit(\1, memory_order_relaxed)', msl)
        assert count == 1
    msl = msl.replace('texture2d<float> r_input_depth ', 'depth2d<float> r_input_depth ')
    msl = re.sub(r'= (r_input_depth.read\(.*?\));', r'= float4(\1);', msl)
    msl = '\n'.join(line.rstrip() for line in msl.splitlines())
    return f'static constexpr char {name}[] = R"FSR(\n{msl}\n)FSR";\n'


with tempfile.TemporaryDirectory() as tmp:
    for folder in ('api/internal/gpu', 'framegeneration/fsr3/include/gpu', 'framegeneration/fsr3/internal/shaders'):
        shutil.copytree(sdk / folder, Path(tmp) / folder)
    base = Path(tmp) / 'framegeneration/fsr3'
    gpu = base / 'include/gpu'
    shaders = base / 'internal/shaders'
    prepare_fi(gpu / 'frameinterpolation', shaders)
    prepare_flow(gpu / 'opticalflow')
    result = '// Generated by tools/metal/fsr_framegen.py from AMD FidelityFX SDK v2.4.0. See LICENSE.txt.\n'
    for name in ('reconstruct_and_dilate', 'reconstruct_previous_depth', 'game_motion_vector_field',
                 'compute_game_vector_field_inpainting_pyramid', 'optical_flow_vector_field',
                 'disocclusion_mask', 'interpolate', 'compute_inpainting_pyramid', 'inpainting', 'debug_view'):
        suffix = '' if name == 'interpolate' else '_' + name
        result += translate(name, shaders / f'ffx_frameinterpolation{suffix}_pass.hlsl')
    for name in ('compute_optical_flow_advanced', 'filter_optical_flow', 'scale_optical_flow_advanced'):
        result += translate(name, shaders / f'ffx_opticalflow_{name}_pass_v5.hlsl')
    dest.write_text(result)

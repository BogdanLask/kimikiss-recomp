#version 450

// [kimikiss-recomp] Direct Vulkan swapchain presentation fragment shader.
// Samples the active GS per-FBP (1024*S x 1024*S) render target cropped to the
// active DISPFB/DISPLAY (or 16:9 cropped) region, applying optional field-line
// selection, selectable scaling filter (Nearest, Bilinear, Sharp-Bilinear,
// Mitchell-Netravali Bicubic), optional subtle scanlines, and opaque alpha.

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D uTarget;

layout(push_constant) uniform PresentParams
{
    vec2 dispOrigin;        // Full active DISPFB origin in scaled target pixels (integer)
    vec2 dispSize;          // Full active DISPLAY size in scaled target pixels (integer)
    vec2 cropOrigin;        // Visible sub-region origin in scaled target pixels (may be fractional for 16:9 crop)
    vec2 cropSize;          // Visible sub-region size in scaled target pixels
    vec2 invTarget;         // 1.0 / scaledTargetSize
    float scanlineIntensity;// 0.0 = off, 0.0..1.0 subtle CRT scanlines
    float scanlineCount;    // Logical GS scanline count visible in viewport (e.g. 224 or 168)
    int fieldMode;          // 0 = progressive/line-doubled, 1 = even field, 2 = odd field
    int filterMode;         // 0 = nearest, 1 = bilinear, 2 = sharp-bilinear, 3 = bicubic
    int internalScale;      // 1..4
    int pad0;
} pc;

float mitchellWeight(float x)
{
    x = abs(x);
    const float B = 1.0 / 3.0;
    const float C = 1.0 / 3.0;
    if (x < 1.0)
    {
        return ((12.0 - 9.0 * B - 6.0 * C) * x * x * x +
                (-18.0 + 12.0 * B + 6.0 * C) * x * x +
                (6.0 - 2.0 * B)) / 6.0;
    }
    if (x < 2.0)
    {
        return ((-B - 6.0 * C) * x * x * x +
                (6.0 * B + 30.0 * C) * x * x +
                (-12.0 * B - 48.0 * C) * x +
                (8.0 * B + 24.0 * C)) / 6.0;
    }
    return 0.0;
}

vec3 sampleTexelClamped(vec2 texelIdx, vec2 minTexel, vec2 maxTexel)
{
    const vec2 clamped = clamp(texelIdx, minTexel, maxTexel);
    return texture(uTarget, (clamped + 0.5) * pc.invTarget).rgb;
}

vec3 sampleBicubic(vec2 pos, vec2 minTexel, vec2 maxTexel)
{
    const vec2 p = pos - 0.5;
    const vec2 base = floor(p);
    const vec2 f = p - base;

    const float wx0 = mitchellWeight(-1.0 - f.x);
    const float wx1 = mitchellWeight(0.0 - f.x);
    const float wx2 = mitchellWeight(1.0 - f.x);
    const float wx3 = mitchellWeight(2.0 - f.x);

    const float wy[4] = float[4](
        mitchellWeight(-1.0 - f.y),
        mitchellWeight(0.0 - f.y),
        mitchellWeight(1.0 - f.y),
        mitchellWeight(2.0 - f.y)
    );

    vec3 acc = vec3(0.0);
    for (int j = 0; j < 4; ++j)
    {
        const float y = base.y + float(j - 1);
        vec3 row =
            sampleTexelClamped(vec2(base.x - 1.0, y), minTexel, maxTexel) * wx0 +
            sampleTexelClamped(vec2(base.x + 0.0, y), minTexel, maxTexel) * wx1 +
            sampleTexelClamped(vec2(base.x + 1.0, y), minTexel, maxTexel) * wx2 +
            sampleTexelClamped(vec2(base.x + 2.0, y), minTexel, maxTexel) * wx3;
        acc += row * wy[j];
    }
    return clamp(acc, 0.0, 1.0);
}

void main()
{
    const vec2 minTexel = pc.dispOrigin;
    const vec2 maxTexel = pc.dispOrigin + max(pc.dispSize - 1.0, vec2(0.0));
    const vec2 minSample = minTexel + 0.5;
    const vec2 maxSample = maxTexel + 0.5;

    vec2 pos = pc.cropOrigin + vUv * pc.cropSize;
    vec3 rgb;

    if (pc.fieldMode != 0)
    {
        const float scale = max(float(pc.internalScale), 1.0);
        const float localY = pos.y - pc.dispOrigin.y;
        const float gsH = max(pc.dispSize.y / scale, 1.0);
        const float gsY = clamp(floor(localY / scale), 0.0, max(gsH - 1.0, 0.0));
        const float fieldGsY = floor(gsY * 0.5) * 2.0 + float(pc.fieldMode - 1);
        const float clampedGsY = min(fieldGsY, max(gsH - 1.0, 0.0));
        const float subY = clamp(localY - gsY * scale, 0.5, max(scale - 0.5, 0.5));
        pos.y = clamp(pc.dispOrigin.y + clampedGsY * scale + subY, minSample.y, maxSample.y);
        if (pc.filterMode == 0)
        {
            pos.x = clamp(floor(pos.x), minTexel.x, maxTexel.x) + 0.5;
        }
        else
        {
            pos.x = clamp(pos.x, minSample.x, maxSample.x);
        }
        rgb = texture(uTarget, pos * pc.invTarget).rgb;
    }
    else if (pc.filterMode == 0)
    {
        // Nearest-neighbor (pixel-sharp / integer)
        const vec2 nearestPos = clamp(floor(pos), minTexel, maxTexel) + 0.5;
        rgb = texture(uTarget, nearestPos * pc.invTarget).rgb;
    }
    else if (pc.filterMode == 2)
    {
        // Sharp-bilinear: crisp texel interiors with 1-output-pixel anti-aliased edges
        const vec2 p = pos - 0.5;
        const vec2 texelFloor = floor(p);
        const vec2 frac = p - texelFloor;
        const vec2 fw = max(fwidth(pos), vec2(1e-5));
        const vec2 smoothFrac = clamp((frac - 0.5) / fw + 0.5, vec2(0.0), vec2(1.0));
        const vec2 samplePos = clamp(texelFloor + 0.5 + smoothFrac, minSample, maxSample);
        rgb = texture(uTarget, samplePos * pc.invTarget).rgb;
    }
    else if (pc.filterMode == 3)
    {
        // Mitchell-Netravali 16-tap bicubic
        rgb = sampleBicubic(pos, minTexel, maxTexel);
    }
    else
    {
        // Edge-clamped hardware bilinear
        const vec2 bilinearPos = clamp(pos, minSample, maxSample);
        rgb = texture(uTarget, bilinearPos * pc.invTarget).rgb;
    }

    if (pc.scanlineIntensity > 0.001 && pc.scanlineCount > 1.0)
    {
        const float phase = vUv.y * pc.scanlineCount * 6.28318530718;
        const float mask = 1.0 - clamp(pc.scanlineIntensity, 0.0, 1.0) * 0.35 * (0.5 - 0.5 * cos(phase));
        rgb *= mask;
    }

    outColor = vec4(rgb, 1.0);
}

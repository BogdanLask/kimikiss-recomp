#version 450

// [kimikiss-recomp] Anime4K CNN pre-pass:
// Resamples the active GS render target region onto the exact logical 1x grid
// (e.g. 640x768 for FBP=0x110 characters or 640x448 for full-frame) so the 3x3
// CNN always sees true 1x source pixels regardless of internalScale.
// When alphaBleed != 0 (FBP=0x110 character compositor), bleeds neighbor RGB
// across 0-alpha pixels so 3x3 convolutions and bilinear upsampling never pull
// black halos into hair or outline silhouettes.

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D uSource;

layout(push_constant) uniform PrepParams
{
    vec2 srcOrigin;   // Source region origin in source target pixels
    vec2 srcStep;     // Source target pixels per 1 logical output pixel
    vec2 invSrcSize;  // 1.0 / source target dimensions
    vec2 srcMinSample;// Clamped min sample pos in source pixels (origin + 0.5)
    vec2 srcMaxSample;// Clamped max sample pos in source pixels (origin + size - 0.5)
    int alphaBleed;   // 1 = bleed RGB into transparent pixels (FBP=0x110 characters)
    int pad0;
} pc;

vec4 sampleLogical(vec2 logicalPos)
{
    const vec2 pos = clamp(pc.srcOrigin + logicalPos * pc.srcStep, pc.srcMinSample, pc.srcMaxSample);
    return texture(uSource, pos * pc.invSrcSize);
}

void main()
{
    // gl_FragCoord.xy is in [0.5, activeW - 0.5] x [0.5, activeH - 0.5]
    const vec2 logicalPos = gl_FragCoord.xy;
    vec4 center = sampleLogical(logicalPos);

    if (pc.alphaBleed != 0 && center.a < 0.01)
    {
        vec3 rgbSum = vec3(0.0);
        float wSum = 0.0;
        for (int dy = -2; dy <= 2; ++dy)
        {
            for (int dx = -2; dx <= 2; ++dx)
            {
                if (dx == 0 && dy == 0)
                    continue;
                const vec4 n = sampleLogical(logicalPos + vec2(float(dx), float(dy)));
                if (n.a >= 0.01)
                {
                    const float dist2 = float(dx * dx + dy * dy);
                    const float w = n.a / dist2;
                    rgbSum += n.rgb * w;
                    wSum += w;
                }
            }
        }
        if (wSum > 1e-5)
            center.rgb = rgbSum / wSum;
    }

    outColor = center;
}

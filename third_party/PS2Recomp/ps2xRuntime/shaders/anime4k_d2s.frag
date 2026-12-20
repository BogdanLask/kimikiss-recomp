#version 450

// [kimikiss-recomp] Anime4K v3.2/v4 Upscale-CNN-x2 (M) Depth-to-Space combine pass.
// Adapted from bloc97/Anime4K (MIT License): combines the 4 subpixel residual
// channels from conv2d_last with the bilinearly upscaled logical input image,
// preserving smooth alpha for FBP=0x110 character targets.

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D uPrep; // LINEAR sampler on 1024x1024 scratch
layout(set = 0, binding = 1) uniform sampler2D uLast; // conv2d_last_tf on 1024x1024 scratch

layout(push_constant) uniform D2SParams
{
    ivec2 maxCoord;    // (activeW - 1, activeH - 1) in logical input pixels
    vec2 activeSize;   // (activeW, activeH)
    vec2 invScratch;   // 1.0 / (1024, 1024)
    int preserveAlpha; // 1 = preserve uPrep.a (characters), 0 = opaque alpha 1.0 (full frame)
    int pad0;
} pc;

void main()
{
    const ivec2 outPx = ivec2(gl_FragCoord.xy);
    const ivec2 convPx = clamp(outPx >> 1, ivec2(0), pc.maxCoord);
    const int subIdx = ((outPx.y & 1) << 1) | (outPx.x & 1);

    const float residual = texelFetch(uLast, convPx, 0)[subIdx];

    // Exact subpixel bilinear center matching mpv MAIN_tex(MAIN_pos) with CLAMP_TO_EDGE
    // within the active [0, activeSize) sub-rect of the shared scratch texture.
    const vec2 prepPos = clamp((vec2(outPx) + 0.5) * 0.5,
                               vec2(0.5),
                               max(pc.activeSize - 0.5, vec2(0.5)));
    const vec4 base = texture(uPrep, prepPos * pc.invScratch);

    const vec3 rgb = clamp(base.rgb + vec3(residual), 0.0, 1.0);
    const float alpha = (pc.preserveAlpha != 0) ? clamp(base.a, 0.0, 1.0) : 1.0;
    outColor = vec4(rgb, alpha);
}

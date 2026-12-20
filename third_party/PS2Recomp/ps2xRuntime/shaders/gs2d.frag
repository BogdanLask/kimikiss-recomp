#version 450

// GS fragment stage: texture function, per-vertex fog, alpha test and the
// texture/vertex modulation rules of the PS2 GS. Blending is fixed-function
// and selected by the pipeline (see gs_vulkan_backend.cpp).

layout(location = 0) in vec2 vTexCoord;
layout(location = 1) in vec4 vColor;
layout(location = 2) in float vFog;

layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform DrawConstants
{
    float targetWidth;
    float targetHeight;
    float textureWidth;
    float textureHeight;
    int tme;
    int tcc;
    int tfx;
    int atst;
    float aref;
    float fogR;
    float fogG;
    float fogB;
    float fogFactor;
    int fge;
    int ate;
    int linearFilter;
    int wrapU;
    int wrapV;
    int minU;
    int maxU;
    int minV;
    int maxV;
    float texAlphaScale;
    float alphaBlendScale;
    float vertexShift;
    float pad1;
} u;

layout(set = 0, binding = 1) uniform sampler2D uTexture;

int wrapCoordinate(int coordinate, int size, int mode, int regionMin, int regionMax)
{
    if (mode == 0)
        return coordinate & (size - 1);
    if (mode == 1)
        return clamp(coordinate, 0, size - 1);
    if (mode == 2)
        return clamp(coordinate, regionMin, regionMax);
    return (coordinate & regionMin) | regionMax;
}

bool alphaTestPasses(float alpha)
{
    if (u.ate == 0)
        return true;

    const int reference = int(u.aref + 0.5);
    const int value = int(alpha * 255.0 + 0.5);
    if (u.atst == 0)
        return false;
    if (u.atst == 1)
        return true;
    if (u.atst == 2)
        return value < reference;
    if (u.atst == 3)
        return value <= reference;
    if (u.atst == 4)
        return value == reference;
    if (u.atst == 5)
        return value >= reference;
    if (u.atst == 6)
        return value > reference;
    return value != reference;
}

vec4 fetchWrappedTexel(ivec2 size, int x, int y)
{
    const int texelU = wrapCoordinate(x, size.x, u.wrapU, u.minU, u.maxU);
    const int texelV = wrapCoordinate(y, size.y, u.wrapV, u.minV, u.maxV);
    const vec2 uv = (vec2(texelU, texelV) + 0.5) / vec2(size);
    return texture(uTexture, uv);
}

void main()
{
    vec4 color = vColor;

    if (u.tme != 0)
    {
        const ivec2 size = ivec2(max(int(u.textureWidth + 0.5), 1), max(int(u.textureHeight + 0.5), 1));
        vec4 texel;
        if (u.linearFilter != 0)
        {
            // Bilinear: matches GSCpuBackend::SampleTexture (filter after
            // CLUT/TEXA decode, wrap per tap, then TFX combine below).
            const vec2 texPos = vTexCoord * vec2(size) - 0.5;
            const ivec2 base = ivec2(floor(texPos));
            const vec2 frac = texPos - vec2(base);
            const vec4 c00 = fetchWrappedTexel(size, base.x, base.y);
            const vec4 c10 = fetchWrappedTexel(size, base.x + 1, base.y);
            const vec4 c01 = fetchWrappedTexel(size, base.x, base.y + 1);
            const vec4 c11 = fetchWrappedTexel(size, base.x + 1, base.y + 1);
            texel = mix(mix(c00, c10, frac.x), mix(c01, c11, frac.x), frac.y);
        }
        else
        {
            texel = fetchWrappedTexel(size, int(floor(vTexCoord.x * float(size.x))), int(floor(vTexCoord.y * float(size.y))));
        }
        texel.a *= u.texAlphaScale;
        const bool textureHasAlpha = u.tcc != 0;

        if (u.tfx == 1)
        {
            // DECAL
            color = vec4(texel.rgb, textureHasAlpha ? texel.a : vColor.a);
        }
        else if (u.tfx == 2)
        {
            // HIGHLIGHT
            color = vec4(min(texel.rgb * vColor.rgb * 2.0 + vColor.a, vec3(1.0)),
                         textureHasAlpha ? min(texel.a + vColor.a, 1.0) : vColor.a);
        }
        else if (u.tfx == 3)
        {
            // HIGHLIGHT2
            color = vec4(min(texel.rgb * vColor.rgb * 2.0 + vColor.a, vec3(1.0)),
                         textureHasAlpha ? texel.a : vColor.a);
        }
        else
        {
            // MODULATE: the GS treats 0x80 as 1.0, so normalized colors are
            // multiplied by two and saturated.
            color = vec4(min(texel.rgb * vColor.rgb * 2.0, vec3(1.0)),
                         textureHasAlpha ? min(texel.a * vColor.a * 2.0, 1.0) : vColor.a);
        }
    }

    if (u.fge != 0)
        color.rgb = mix(vec3(u.fogR, u.fogG, u.fogB), color.rgb, clamp(vFog, 0.0, 1.0));

    if (!alphaTestPasses(color.a))
        discard;

    outColor = vec4(clamp(color.rgb, 0.0, 1.0), clamp(color.a * u.alphaBlendScale, 0.0, 1.0));
}

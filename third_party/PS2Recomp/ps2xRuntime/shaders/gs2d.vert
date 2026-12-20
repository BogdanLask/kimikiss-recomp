#version 450

// GS 2D/primitive vertex stage: positions are GS framebuffer pixel
// coordinates, UVs are normalized texture coordinates.

layout(location = 0) in vec2 aPosition;
layout(location = 1) in vec2 aTexCoord;
layout(location = 2) in vec4 aColor;
layout(location = 3) in float aFog;

layout(location = 0) out vec2 vTexCoord;
layout(location = 1) out vec4 vColor;
layout(location = 2) out float vFog;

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

void main()
{
    // [kimikiss-recomp] PS2 GS samples at integer pixel coordinates (px, py)
    // with ceil(x0)..ceil(x1)-1 coverage, whereas Vulkan samples at (px+0.5,
    // py+0.5). Shifting by +15/32 divided by internalScale (+0.46875 / S)
    // aligns 1/16-subpixel GS vertices to scaled Vulkan pixel centers with no
    // tie-breaking ambiguity and prevents +1 texel shift / 1px tile-edge seams
    // on FST=1 nearest-sampled character sprites at 1x..4x internal scale.
    const vec2 ndc = vec2((aPosition.x + u.vertexShift) / u.targetWidth * 2.0 - 1.0,
                          (aPosition.y + u.vertexShift) / u.targetHeight * 2.0 - 1.0);
    gl_Position = vec4(ndc, 0.0, 1.0);
    vTexCoord = aTexCoord;
    vColor = aColor;
    vFog = aFog;
}

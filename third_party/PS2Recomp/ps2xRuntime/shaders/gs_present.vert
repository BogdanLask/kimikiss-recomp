#version 450

// [kimikiss-recomp] Fullscreen triangle vertex stage for direct Vulkan swapchain presentation.
// Generates clip-space coordinates covering [-1, 1] with top-left UV (0, 0) to bottom-right (1, 1).

layout(location = 0) out vec2 vUv;

void main()
{
    const vec2 pos = vec2((gl_VertexIndex == 1) ? 3.0 : -1.0,
                          (gl_VertexIndex == 2) ? 3.0 : -1.0);
    gl_Position = vec4(pos, 0.0, 1.0);
    vUv = pos * 0.5 + 0.5;
}

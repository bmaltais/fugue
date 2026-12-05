#version 440
// A pixel of a Gaussian (engine/splat_render.cpp): alpha = min(opacity exp(-d^T V^-1 d / 2), kMaxAlpha), nothing below
// kMinAlpha, premultiplied for blending back to front.
layout(location = 0) in vec2 vSigma;
layout(location = 1) in vec4 vColor;
layout(location = 0) out vec4 fragColor;
layout(std140, binding = 0) uniform buf {
    mat4 clip;
    mat4 world;
    vec4 pinhole;
    vec4 frame;
    vec4 held;
    vec4 limits;
};

void main() {
    float alpha = min(vColor.a * exp(-0.5 * dot(vSigma, vSigma)), limits.z);
    if (!(alpha >= limits.y))
        discard;
    fragColor = vec4(vColor.rgb * alpha, alpha);
}

#version 440
// The 360 View node's live look (spec 14.2, canvas/PanoramaView.qml): a perspective camera inside an equirectangular picture, the
// same one the node's kernel cuts out (engine/panorama_view.h, whose conventions are these: the camera's axes `axisRight`, `axisUp` and
// `axisFront` are the columns of its rotation, a pixel's ray is (tx, ty, 1) with tx, ty = the frame's distance from the middle, in
// units of the sensor's half long side over the focal length, then longitude = atan2(x, z) and latitude = asin(y)). The saved
// pictures are the kernel's; this only shows where they will look.
// The picture is read with mip maps and the gradient of its own coordinates, taken across the 0/360 edge, so no seam line
// appears where the longitude jumps and a wide view does not shimmer. The filter is done here, by hand, on texelFetch with the column
// wrapped round (the texture's own sampler clamps at its left and right edges, and at a coarse mip level a texel is wide, so a clamped
// bilinear read leaves a visible band at the 0/360 edge). The mip level is the larger of the two gradients' lengths in texels, as the
// hardware takes it, read at the two levels about it and mixed (trilinear). GLSL 300 es and 330 have texelFetch and textureSize.
layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;
layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    vec3 axisRight;
    vec3 axisUp;
    vec3 axisFront;
    vec2 extent;   // the frame's width and height as shares of its long side (1 on the long side)
    float tanScale; // the sensor's half long side over the focal length
};
layout(binding = 1) uniform sampler2D source;

const float PI = 3.14159265358979323846;

// Where in the picture (0..1, y down) the frame's point `t` (0..1, y down) looks.
vec2 lookUp(vec2 t) {
    float tx = (t.x - 0.5) * 2.0 * extent.x * tanScale;
    float ty = -(t.y - 0.5) * 2.0 * extent.y * tanScale;
    vec3 d = normalize(axisRight * tx + axisUp * ty + axisFront);
    return vec2(atan(d.x, d.z) / (2.0 * PI) + 0.5, 0.5 - asin(clamp(d.y, -1.0, 1.0)) / PI);
}

// A step in the picture's longitude across the edge is the short way round.
vec2 across(vec2 step) {
    step.x -= floor(step.x + 0.5);
    return step;
}

// The texel (x, y) of mip level `level`: x wraps round the picture, y stops at its first and last rows.
vec4 texelAt(ivec2 at, int level, ivec2 size) {
    at.x = (at.x % size.x + size.x) % size.x;
    at.y = clamp(at.y, 0, size.y - 1);
    return texelFetch(source, at, level);
}

// Bilinear read of mip level `level` at `uv` (0..1), the column wrapped.
vec4 bilinear(vec2 uv, int level) {
    ivec2 size = textureSize(source, level);
    vec2 t = uv * vec2(size) - 0.5;
    ivec2 i = ivec2(floor(t));
    vec2 f = t - vec2(i);
    vec4 top = mix(texelAt(i, level, size), texelAt(i + ivec2(1, 0), level, size), f.x);
    vec4 bottom = mix(texelAt(i + ivec2(0, 1), level, size), texelAt(i + ivec2(1, 1), level, size), f.x);
    return mix(top, bottom, f.y);
}

// Trilinear read at `uv` for the gradients gx and gy (in the picture's 0..1).
vec4 wrapped(vec2 uv, vec2 gx, vec2 gy) {
    ivec2 whole = textureSize(source, 0);
    float footprint = max(length(gx * vec2(whole)), length(gy * vec2(whole)));
    float last = floor(log2(float(max(whole.x, whole.y))));  // the coarsest level of a full mip chain
    float level = clamp(log2(max(footprint, 1e-6)), 0.0, last);
    int below = int(floor(level));
    int above = int(min(float(below) + 1.0, last));
    return mix(bilinear(uv, below), bilinear(uv, above), level - float(below));
}

void main() {
    vec2 here = lookUp(qt_TexCoord0);
    vec2 gx = across(lookUp(qt_TexCoord0 + dFdx(qt_TexCoord0)) - here);
    vec2 gy = across(lookUp(qt_TexCoord0 + dFdy(qt_TexCoord0)) - here);
    vec4 colour = wrapped(vec2(here.x - floor(here.x), clamp(here.y, 0.0, 1.0)), gx, gy);
    fragColor = vec4(colour.rgb, 1.0) * qt_Opacity;
}

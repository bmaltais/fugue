#version 440
// One Gaussian of a splat (spec 14.7, PointCloudView) as a screen-space quad around its ellipse: engine/splat_render.cpp's
// project(), in floats, with its constants passed in. `index` is the instance's Gaussian, furthest first
// (canvas/splat_data.h); `data` holds kSplatTexels texels a Gaussian, 1024 Gaussians a row. Pixel centres are at whole
// numbers; gl_Position is made in OpenGL's conventions and `clip` is the GPU API's own correction on top.
layout(location = 0) in float index;
layout(location = 0) out vec2 vSigma;  // where in the Gaussian, in standard deviations along the ellipse's axes
layout(location = 1) out vec4 vColor;  // red, green, blue and the filtered opacity
layout(std140, binding = 0) uniform buf {
    mat4 clip;
    mat4 world;    // xyz of its columns: the camera's right, down and forward in the world; column 3: its centre
    vec4 pinhole;  // fx, fy, cx, cy in the target's pixels
    vec4 frame;    // width, height, nearest depth, furthest depth
    vec4 held;     // the largest x / z and y / z in the Jacobian (kJacobianLimit times the half frame)
    vec4 limits;   // kFilterVariance, kMinAlpha, kMaxAlpha, unused
};
layout(binding = 1) uniform sampler2D data;
out gl_PerVertex { vec4 gl_Position; };

const vec4 kNowhere = vec4(0.0, 0.0, 2.0, 1.0); // outside the clip volume: the quad is not drawn

void main() {
    vSigma = vec2(0.0);
    vColor = vec4(0.0);
    gl_Position = kNowhere;
    int i = int(index);
    ivec2 at = ivec2((i % 1024) * 4, i / 1024);
    vec4 centre = texelFetch(data, at, 0);
    vec4 a0 = texelFetch(data, at + ivec2(1, 0), 0);
    vec4 a1 = texelFetch(data, at + ivec2(2, 0), 0);
    vec4 a2 = texelFetch(data, at + ivec2(3, 0), 0);

    mat3 toCamera = transpose(mat3(world));
    vec3 p = toCamera * (centre.xyz - world[3].xyz);
    if (!(p.z > frame.z) || !(p.z < frame.w))
        return;
    vec2 t = clamp(p.xy / p.z, -held.xy, held.xy);
    // The axes in camera space, then through the projection's Jacobian: the covariance on screen is M M^T.
    vec3 c0 = toCamera * a0.xyz, c1 = toCamera * a1.xyz, c2 = toCamera * a2.xyz;
    vec3 mu = pinhole.x / p.z * (vec3(c0.x, c1.x, c2.x) - t.x * vec3(c0.z, c1.z, c2.z));
    vec3 mv = pinhole.y / p.z * (vec3(c0.y, c1.y, c2.y) - t.y * vec3(c0.z, c1.z, c2.z));
    float xx = dot(mu, mu), xy = dot(mu, mv), yy = dot(mv, mv);
    vec3 n = cross(mu, mv); // |n|^2 = det(M M^T), without the cancellation of xx yy - xy^2
    float before = dot(n, n);
    float filtering = limits.x;
    float after = before + filtering * (xx + yy) + filtering * filtering;
    xx += filtering;
    yy += filtering;
    float opacity = centre.w * sqrt(before / after);
    if (!(opacity >= limits.y) || !(after > 0.0) || isinf(after))
        return;

    // The ellipse's axes: the covariance's eigenvectors, and its reach where alpha falls to kMinAlpha.
    float half_ = 0.5 * (xx - yy);
    float spread = sqrt(half_ * half_ + xy * xy);
    float major = 0.5 * (xx + yy) + spread;
    float minor = after / major;
    vec2 e = half_ >= 0.0 ? vec2(half_ + spread, xy) : vec2(xy, spread - half_);
    float len = length(e);
    e = len > 0.0 ? e / len : vec2(1.0, 0.0);
    float limit = 2.0 * log(opacity / limits.y);
    float edge = sqrt(max(limit, 0.0));

    vec2 corner = vec2((gl_VertexIndex & 1) == 0 ? -1.0 : 1.0, (gl_VertexIndex & 2) == 0 ? -1.0 : 1.0);
    vSigma = corner * edge;
    vColor = vec4(a0.w, a1.w, a2.w, opacity);
    vec2 offset = e * (vSigma.x * sqrt(major)) + vec2(-e.y, e.x) * (vSigma.y * sqrt(minor));
    vec2 pixel = pinhole.xy * (p.xy / p.z) + pinhole.zw + offset;
    gl_Position = clip * vec4(2.0 * (pixel.x + 0.5) / frame.x - 1.0, 1.0 - 2.0 * (pixel.y + 0.5) / frame.y, 0.0, 1.0);
}

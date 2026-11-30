#version 440
// A point of a cloud (spec 14.6, PointCloudView): `mvp` is engine/view_camera.h's clipMatrix with the GPU API's own
// correction on top, so the point lands where the node's render puts it. A point is drawn as big as the photo's pixel it
// came from (view3d::pointSize): `sizeScale` is lens * frame width / photo width, in the target's pixels, and the
// point's own z is its depth in the photo (its axes are the photo camera's). gl_Position.w is its depth in the view.
layout(location = 0) in vec3 position;
layout(location = 1) in vec4 color;
layout(location = 0) out vec3 vColor;
layout(std140, binding = 0) uniform buf {
    mat4 mvp;
    float sizeScale;
    float maxSize;
};
out gl_PerVertex { vec4 gl_Position; float gl_PointSize; };

void main() {
    gl_Position = mvp * vec4(position, 1.0);
    vColor = color.rgb;
    gl_PointSize = clamp(sizeScale * position.z / max(gl_Position.w, 1e-6), 1.0, maxSize);
}

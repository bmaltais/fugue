#version 440
// ShaderEffect's own vertex shader, built beside panorama.frag for GLSL 300 es and 330: the fragment shader needs textureGrad, and a
// program's two stages must be of one GLSL version (Qt's built-in one is of 100 es, 120 and 150).
layout(location = 0) in vec4 qt_Vertex;
layout(location = 1) in vec2 qt_MultiTexCoord0;
layout(location = 0) out vec2 qt_TexCoord0;
layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
};
out gl_PerVertex {
    vec4 gl_Position;
};

void main() {
    qt_TexCoord0 = qt_MultiTexCoord0;
    gl_Position = qt_Matrix * qt_Vertex;
}

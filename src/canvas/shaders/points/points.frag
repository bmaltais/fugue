#version 440
// A point of a cloud: its colour, a solid square (squares tile without the gaps discs leave).
layout(location = 0) in vec3 vColor;
layout(location = 0) out vec4 fragColor;

void main() {
    fragColor = vec4(vColor, 1.0);
}

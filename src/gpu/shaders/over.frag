#version 450
// gpuOver(): a pixel of the CPU's, whose colour is already times its alpha
layout(location = 0) in vec2 vAt;
layout(location = 0) out vec4 o;
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(push_constant) uniform Constants {
	vec2 size;
} c;

void main() {
	o = texelFetch(tex, ivec2(min(vAt * c.size, c.size - 1.0)), 0);
}

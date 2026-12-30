#version 450
// gpuOver(): one triangle over the whole viewport, and where in the picture each corner is
layout(location = 0) out vec2 vAt;

void main() {
	vec2 at = vec2(gl_VertexIndex == 1 ? 2.0 : 0.0, gl_VertexIndex == 2 ? 2.0 : 0.0);
	vAt = at;
	gl_Position = vec4(at * 2.0 - 1.0, 0.0, 1.0);
}

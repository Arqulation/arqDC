#version 450
#extension GL_GOOGLE_include_directive : require
// gpu.c's polygons: a corner's place in the render's pixels and its Z (1/w), each volume's U and V, base
// and offset colours (ARGB words read as bytes: blue, green, red, alpha), and its polygon's words (the
// ISP/TSP instruction, each volume's TSP instruction and texture control words, gpu.c's flags). Z is the
// corner's 1/w, so the GPU's perspective is the PowerVR2's: a value between corners is the plane of it
// times Z over the plane of Z, and the fragment's gl_FragCoord.w is Z's plane.
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec4 aUv;
layout(location = 2) in vec4 aBase0;
layout(location = 3) in vec4 aOffset0;
layout(location = 4) in vec4 aBase1;
layout(location = 5) in vec4 aOffset1;
layout(location = 6) in uvec4 aWords;
layout(location = 7) in uvec2 aMore;
layout(location = 0) out vec4 vUv;
layout(location = 1) out vec4 vBase0;
layout(location = 2) out vec4 vOffset0;
layout(location = 3) out vec4 vBase1;
layout(location = 4) out vec4 vOffset1;
layout(location = 5) flat out uvec4 vWords;
layout(location = 6) flat out uvec2 vMore;
invariant gl_Position;

#include "pvr.glsl"

void main() {
	float w = 1.0 / max(aPos.z, 1e-20);
	vec2 at = (aPos.xy + screen.zw) * screen.xy - 1.0;
#ifdef ARQ_DC_LINEAR_DEPTH
	// the depth Z times DEPTH_SCALE (the clip Z over w), or the background's (gpu.c's F_BACKGROUND)
	gl_Position = vec4(at * w, ((aMore.y & 8u) != 0u ? c.background * w : 1.0) * DEPTH_SCALE, w);
#else
	gl_Position = vec4(at * w, 0.5 * w, w);
#endif
	vUv = aUv;
	vBase0 = aBase0;
	vOffset0 = aOffset0;
	vBase1 = aBase1;
	vOffset1 = aOffset1;
	vWords = aWords;
	vMore = aMore;
}

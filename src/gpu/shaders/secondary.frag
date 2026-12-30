#version 450
#extension GL_GOOGLE_include_directive : require
// A polygon whose color is the secondary accumulation buffer's (its TSP instruction's SRC Select): that
// buffer's pixel here, whatever the polygon's own colors say. Its blend is the draw's.
layout(location = 0) out vec4 o;
layout(set = 0, binding = 0) uniform sampler2D secondary;

#include "pvr.glsl"

void main() {
	o = texelFetch(secondary, ivec2(gl_FragCoord.xy), 0);
#ifndef ARQ_DC_LINEAR_DEPTH
	gl_FragDepth = depthOf(gl_FragCoord.w);
#endif
}

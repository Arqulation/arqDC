#version 450
#extension GL_GOOGLE_include_directive : require
// A modifier volume's triangle: only its depth, which the stencil's count of insides is tested with.
#include "pvr.glsl"

void main() {
#ifndef ARQ_DC_LINEAR_DEPTH
	gl_FragDepth = depthOf(gl_FragCoord.w);
#endif
}

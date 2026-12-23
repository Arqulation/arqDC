// What gpu.c's programs share. The push constants: 2 over the render's width and height (in its own
// pixels), and how far its corners move so the GPU's pixel centres are where the PowerVR2's ISP samples
// (HALF_OFFSET bit 0); what is drawn (0 the polygons as they are, 1 again where the modifier volumes make
// area 1); the background's depth (ISP_BACKGND_D); how far from there the TSP samples, across and down,
// in the GPU's pixels (HALF_OFFSET bit 1).
layout(push_constant) uniform Constants {
	vec4 screen;
	uint pass;
	float background;
	float tsp;
	uint floatDepth;
} c;
#define screen c.screen

// With ARQ_DC_LINEAR_DEPTH, a 32-bit float depth buffer holds Z itself times 2^-64 (exact: a power of
// two), from the corners: Z is a plane on the screen, as the GPU's depth is, so a pixel's depth is the
// PowerVR2's Z there without the fragment program writing it, and the GPU can drop hidden pixels before
// shading them. (A Z past 2^64, nearer than any game draws, would be clipped.)
const float DEPTH_SCALE = 5.42101086242752217e-20;  // 2^-64

// Otherwise the fragment program writes the depth. With c.floatDepth (a 32-bit float depth buffer, where
// clip space's depth can't hold Z finely enough: GL's), it is Z times 2^-64 as above. Else the depth
// buffer holds Z by its logarithm, spread over 0 to 1 (Z from 2^-64 to 2^64), which keeps a 24-bit depth
// buffer as fine for a far polygon as for a near one, but can't tell apart two Zs a few parts in a
// million apart (a polygon drawn just in front of the background, to pass a "greater" compare). Either
// way its order is Z's, so the PowerVR2's compares (on Z itself) are the GPU's.
float depthOf(float z) {
	if (c.floatDepth != 0u) {
		return z > 0.0 ? min(z * DEPTH_SCALE, 1.0) : 0.0;
	}
	return z > 0.0 ? clamp((log2(z) + 64.0) / 128.0, 0.0, 1.0) : 0.0;
}

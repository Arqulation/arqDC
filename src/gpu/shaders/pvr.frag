#version 450
#extension GL_GOOGLE_include_directive : require
// A polygon's pixel, shaded as the CPU's renderer shades it (core.inc's coreShade, coreFilter and
// coreTexel, with its 8-bit arithmetic): the base and offset colours, Gouraud or flat, the texture
// (point sampled, bilinear or tri-linear from its mipmaps, clamped, flipped or repeated), the shading
// instruction, the colour clamp and the fog; punch-through polygons drop what's below PT_ALPHA_REF.
layout(location = 0) in vec4 vUv;
layout(location = 1) in vec4 vBase0;
layout(location = 2) in vec4 vOffset0;
layout(location = 3) in vec4 vBase1;
layout(location = 4) in vec4 vOffset1;
layout(location = 5) flat in uvec4 vWords;  // ISP/TSP, TSP and TCW of volume 0, TSP of volume 1
layout(location = 6) flat in uvec2 vMore;   // TCW of volume 1, flags
layout(location = 0) out vec4 o;

// The polygon's texture as gpu.c keeps it: each texel the word video RAM gives (coreTexelStored) in a
// BGRA8 texel, its mipmaps beside it. The palette: 1024 ARGB words, BGRA8 too, in its row 0; its rows 1
// and 2 the fog table's coefficients (fogTable()).
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(set = 0, binding = 1) uniform sampler2D palette;
// The registers the TSP reads: FOG_COL_RAM, FOG_COL_VERT,
// FOG_CLAMP_MIN, FOG_CLAMP_MAX; FOG_DENSITY, FPU_SHAD_SCALE, PT_ALPHA_REF, HALF_OFFSET (with fast
// filtering in its bit 31).
layout(std140, set = 0, binding = 2) uniform Registers {
	uvec4 colours;
	uvec4 misc;
} r;

#include "pvr.glsl"

// gpu.c's flags
const uint F_PUNCH_THROUGH = 1u, F_SHADOW = 2u, F_VOLUMES = 4u, F_BACKGROUND = 8u;

// A specialization for a draw's polygons (gpu.c's specialize()): with S_ON set, their TSP's bits in
// TSP_SPECIAL, their TCW's in TCW_SPECIAL, their ISP's offset bit, their flags, whether the pass is
// area 1's and whether filtering is fast, as constants the compiler folds the program's choices with.
// Each is what the polygon's words or the pass would say anyway, so a specialized program shades as the
// general one does.
const uint S_ON = 1u, S_OFFSET = 2u, S_AREA = 0x100u, S_FAST = 0x200u, S_PART = 10u;
const uint TSP_SPECIAL = 0x00FFE0C0u, TCW_SPECIAL = 0xFE000000u, TSP_WRAPS = 0x00078000u;
#ifndef V_FAST
#define V_FAST 0
#endif
layout(constant_id = 0) const uint SPEC_TSP = 0u;
layout(constant_id = 1) const uint SPEC_TCW = 0u;
layout(constant_id = 2) const uint SPEC_MORE = 0u;

// Which of gpu.c's variants this is (its variantOf()), from what the polygon's words say: V_TEXTURED, the
// ISP/TSP instruction's Texture bit; V_BILINEAR, a filter mode other than point sampling; V_FOG, a fog
// mode that changes the colour; V_KIND, the texture's kind (1 palette, 2 bump map, 0 the others). Each
// is what the words would say anyway, so the variant shades as the whole program would, without the
// work its polygons never need.

uint channel(uint c, uint s) {
	return (c >> s) & 255u;
}

// a times b over 255, rounded: (x + (x >> 8) + 1) >> 8 is x / 255 for every x below 65536, without the
// divide a GPU spends a long run of instructions on
uint mul(uint a, uint b) {
	uint x = a * b + 127u;
	return (x + (x >> 8) + 1u) >> 8;
}

uvec3 mul(uvec3 a, uvec3 b) {
	uvec3 x = a * b + 127u;
	return (x + (x >> 8) + 1u) >> 8;
}

uvec4 mul(uvec4 a, uvec4 b) {
	uvec4 x = a * b + 127u;
	return (x + (x >> 8) + 1u) >> 8;
}

uint byteOf(float v) {
	return v > 0.0 ? (v < 255.0 ? uint(v + 0.5) : 255u) : 0u;
}

// A colour the GPU brought between the corners, its bytes 0 to 1 (blue, green, red, alpha), as its
// channels 0 to 255 in that order (byteOf() of each: clamped, then rounded)
uvec4 colourOf(vec4 c) {
	return uvec4(clamp(c * 255.0, 0.0, 255.0) + 0.5);
}

// An ARGB word's channels, blue, green, red, alpha
uvec4 unpacked(uint c) {
	return uvec4(c & 255u, (c >> 8) & 255u, (c >> 16) & 255u, c >> 24);
}

// The texture's channels at a place, 0 to 255, in the order an ARGB word holds them from its bottom:
// blue, green, red, alpha
uvec4 stored(ivec2 at) {
	return uvec4(texelFetch(tex, at, 0).bgra * 255.0 + 0.5);
}

uint packed(uvec4 c) {
	return c.x | c.y << 8 | c.z << 16 | c.w << 24;
}

// The texture being sampled: its words, its level 0's size, the level, and its bump parameters
uint tcw, tsp, w, h, level, bump;
// Whether the polygon's own words filter it, where a specialized program doesn't say (fastFiltered())
bool smoothed;

// A texel of the level's channels (as stored() gives them): from the palette, or a bump map's alpha
uvec4 texel(uint u, uint v) {
	ivec2 at = ivec2(u, v);
	bool mip = (tcw & 0x80000000u) != 0u && (((tcw >> 27) & 7u) >= 5u || (tcw & 0x04000000u) == 0u);
	if (mip && level > 0u) {
		at += ivec2(w, w - (w >> (level - 1u)));
	}
	uvec4 t = stored(at);
	if (V_KIND == 1) {
		// the index's 10 bits: the word's lowest
		return uvec4(texelFetch(palette, ivec2(t.x | (t.y & 3u) << 8, 0), 0).bgra * 255.0 + 0.5);
	}
	if (V_KIND == 2) {
		const float pi = 3.14159265358979323846;
		uint s = t.y, rr = t.x, q = bump & 255u;
		float k1 = float(channel(bump, 24u)), k2 = float(channel(bump, 16u)), k3 = float(channel(bump, 8u));
		float sAngle = pi / 2.0 * float(s == 255u ? 256u : s) / 256.0;
		float rAngle = 2.0 * pi * float(rr == 255u ? 256u : rr) / 256.0, qAngle = 2.0 * pi * float(q == 255u ? 256u : q) / 256.0;
		float alpha = k1 + k2 * sin(sAngle) + k3 * sin(sAngle + pi / 2.0) * sin(rAngle - qAngle + pi / 2.0);
		return uvec4(255u, 255u, 255u, byteOf(alpha));
	}
	return t;
}

uint wrap(int i, uint n, bool clampIt, bool flip) {
	if (clampIt) {
		return i < 0 ? 0u : uint(i) >= n ? n - 1u : uint(i);
	}
	uint m = uint(i) & (2u * n - 1u);
	if (flip) {
		return m >= n ? 2u * n - 1u - m : m;
	}
	return m & (n - 1u);
}

// The texture's colour at (u, v), 0 to 1 across it, from the level: point sampled or bilinear
uvec4 filtered(float u, float v, bool bilinear) {
	uint lw = max(w >> level, 1u), lh = max(h >> level, 1u);
	bool clampU = (tsp & (1u << 16)) != 0u, clampV = (tsp & (1u << 15)) != 0u, flipU = (tsp & (1u << 18)) != 0u, flipV = (tsp & (1u << 17)) != 0u;
	float fu = u * float(lw), fv = v * float(lh);
	fu = isnan(fu) ? 0.0 : clamp(fu, -1e9, 1e9);
	fv = isnan(fv) ? 0.0 : clamp(fv, -1e9, 1e9);
	if (!bilinear) {
		// (a pixel sampled on a texel's edge, as a texture drawn a texel a pixel and sampled at the pixels'
		// corners is, takes the texel after it as core.inc's exact arithmetic does, not the one before by
		// the float's last bit)
		fu += 1.0 / 1024.0;
		fv += 1.0 / 1024.0;
		return texel(wrap(int(floor(fu)), lw, clampU, flipU), wrap(int(floor(fv)), lh, clampV, flipV));
	}
	if ((r.misc.w & 4u) != 0u) {
		fu -= 0.5;
		fv -= 0.5;
	}
	float iu = floor(fu), iv = floor(fv);
	bool fast = (SPEC_MORE & S_ON) != 0u ? (SPEC_MORE & S_FAST) != 0u : (r.misc.w & 0x80000000u) != 0u;
	if (V_KIND == 0 && fast && iu >= 0.0 && iv >= 0.0 && iu + 1.0 < float(lw) && iv + 1.0 < float(lh)) {
		// Fast filtering (gpu.c's gpuSetFastFiltering): the four texels inside the level, the GPU's
		// own bilinear filter between them, its weights' rounding its own
		bool mip = (tcw & 0x80000000u) != 0u && (((tcw >> 27) & 7u) >= 5u || (tcw & 0x04000000u) == 0u);
		vec2 at = vec2(fu, fv) + 0.5;
		if (mip && level > 0u) {
			at += vec2(float(w), float(w - (w >> (level - 1u))));
		}
		return uvec4(textureLod(tex, at / vec2(textureSize(tex, 0)), 0.0).bgra * 255.0 + 0.5);
	}
	uint wu = uint((fu - iu) * 256.0), wv = uint((fv - iv) * 256.0);
	uint u0 = wrap(int(iu), lw, clampU, flipU), u1 = wrap(int(iu) + 1, lw, clampU, flipU);
	uint v0 = wrap(int(iv), lh, clampV, flipV), v1 = wrap(int(iv) + 1, lh, clampV, flipV);
	uint w0 = (256u - wu) * (256u - wv), w1 = wu * (256u - wv), w2 = (256u - wu) * wv, w3 = wu * wv;
	uvec4 sum = texel(u0, v0) * w0 + texel(u1, v0) * w1 + texel(u0, v1) * w2 + texel(u1, v1) * w3;
	return (sum + 32768u) >> 16;
}

// The fog table's coefficient for Z (coreFogTable)
uint fogTable(float z) {
	uint density = r.misc.x;
	int exponent = int(density << 24) >> 24;
	float v = z * (float((density >> 8) & 255u) / 128.0) * exp2(float(exponent));
	v = v >= 1.0 ? (v < 255.9999 ? v : 255.9999) : 1.0;
	// the entry (the exponent's 3 bits and the mantissa's top 4), the sixteenths to the next (its next 4):
	// gpu.c works the coefficient out for each of these 11 bits' values, in the palette's rows 1 and 2
	uint key = (floatBitsToUint(v) >> 15) & 2047u;
	return uint(texelFetch(palette, ivec2(key & 1023u, 1u + (key >> 10)), 0).x * 255.0 + 0.5);
}

// ---- Fast shading (gpu.c's gpuSetFastShading): the same steps in floats, the GPU's own bilinear filter
// where the four texels are inside the level and a float one elsewhere, no TSP offset. Off by default;
// a shade different now and then, for the handhelds whose GPUs the exact steps keep busy.

// A texel of the level, its channels 0 to 1 (blue, green, red, alpha), from the palette for one
vec4 fastTexel(uint u, uint v, bool mip) {
	ivec2 at = ivec2(u, v);
	if (mip && level > 0u) {
		at += ivec2(w, w - (w >> (level - 1u)));
	}
	vec4 t = texelFetch(tex, at, 0).bgra;
	if (V_KIND == 1) {
		uvec2 i = uvec2(t.xy * 255.0 + 0.5);
		return texelFetch(palette, ivec2(i.x | (i.y & 3u) << 8, 0), 0).bgra;
	}
	return t;
}

vec4 fastFiltered(float u, float v, bool bilinear, bool mip) {
	if (V_KIND == 2) {
		return vec4(filtered(u, v, bilinear)) / 255.0;
	}
	if (V_KIND == 0 && (SPEC_MORE & S_ON) != 0u && !mip) {
		// a specialized program's texture without mipmaps is its level 0 alone, and gpu.c's sampler wraps
		// and filters it as the TSP says: the GPU does it all (one program for both filters)
		vec2 size = vec2(float(w), float(h)), f = vec2(u, v) * size;
		f += !smoothed ? 1.0 / 1024.0 : (r.misc.w & 4u) != 0u ? 0.0 : 0.5;
		return textureLod(tex, f / size, 0.0).bgra;
	}
	uint lw = max(w >> level, 1u), lh = max(h >> level, 1u);
	bool clampU = (tsp & (1u << 16)) != 0u, clampV = (tsp & (1u << 15)) != 0u, flipU = (tsp & (1u << 18)) != 0u, flipV = (tsp & (1u << 17)) != 0u;
	float fu = u * float(lw), fv = v * float(lh);
	fu = isnan(fu) ? 0.0 : clamp(fu, -1e9, 1e9);
	fv = isnan(fv) ? 0.0 : clamp(fv, -1e9, 1e9);
	if (!bilinear) {
		return fastTexel(wrap(int(floor(fu + 1.0 / 1024.0)), lw, clampU, flipU), wrap(int(floor(fv + 1.0 / 1024.0)), lh, clampV, flipV), mip);
	}
	if ((r.misc.w & 4u) != 0u) {
		fu -= 0.5;
		fv -= 0.5;
	}
	float iu = floor(fu), iv = floor(fv);
	if (V_KIND == 0 && iu >= 0.0 && iv >= 0.0 && iu + 1.0 < float(lw) && iv + 1.0 < float(lh)) {
		vec2 at = vec2(fu, fv) + 0.5;
		if (mip && level > 0u) {
			at += vec2(float(w), float(w - (w >> (level - 1u))));
		}
		return textureLod(tex, at / vec2(textureSize(tex, 0)), 0.0).bgra;
	}
	float wu = fu - iu, wv = fv - iv;
	uint u0 = wrap(int(iu), lw, clampU, flipU), u1 = wrap(int(iu) + 1, lw, clampU, flipU);
	uint v0 = wrap(int(iv), lh, clampV, flipV), v1 = wrap(int(iv) + 1, lh, clampV, flipV);
	return mix(mix(fastTexel(u0, v0, mip), fastTexel(u1, v0, mip), wu), mix(fastTexel(u0, v1, mip), fastTexel(u1, v1, mip), wu), wv);
}

// A sorted translucent polygon drawn in two parts (gpu.c's PASS_SOLID and PASS_SHEER): whether a pixel of
// this alpha belongs to the other one
bool otherPart(uint alpha) {
	uint part = (SPEC_MORE & S_ON) != 0u ? SPEC_MORE >> S_PART : c.pass > 1u ? c.pass - 1u : 0u;
	return part == 1u ? alpha != 255u : part == 2u && alpha == 255u;
}

void main() {
	bool special = (SPEC_MORE & S_ON) != 0u;
	uint flags = special ? (SPEC_MORE >> 4) & 15u : vMore.y;
	uint isp = special ? (vWords.x & ~(1u << 24)) | (SPEC_MORE & S_OFFSET) << 23 : vWords.x;
	bool area = special ? (SPEC_MORE & S_AREA) != 0u : c.pass == 1u, volumes = (flags & F_VOLUMES) != 0u;
	bool vol = area && volumes;
	tsp = vol ? vWords.w : vWords.y;
	tcw = vol ? vMore.x : vWords.z;
	smoothed = ((tsp >> 13) & 3u) != 0u;
	if (special) {
		// (Fast shading's programs for mipmaps leave the wrapping to the polygon's words)
		uint said = TSP_SPECIAL;
#if V_FAST
		if ((SPEC_TCW & 0x80000000u) != 0u) {
			said = TSP_SPECIAL & ~TSP_WRAPS;
		}
#endif
		tsp = (tsp & ~said) | SPEC_TSP;
		uint is = SPEC_TCW;
#if V_FAST
		if ((SPEC_TCW & 0x80000000u) != 0u && ((tcw & 0x80000000u) == 0u || (((tcw >> 27) & 7u) < 5u && (tcw & 0x04000000u) != 0u))) {
			is = 0u;  // the program for mipmaps draws textures without them, too
		}
#endif
		tcw = (tcw & ~TCW_SPECIAL) | is;
	}
	bool textured = V_TEXTURED != 0, offset = textured && (isp & (1u << 24)) != 0u;
	float z = gl_FragCoord.w;  // (the ISP's, which the depth takes; the TSP's below)
	vec2 uv = vol ? vUv.zw : vUv.xy;
	vec4 baseIn = vol ? vBase1 : vBase0, offsetIn = vol ? vOffset1 : vOffset0;
	// (the derivatives here, where every pixel of the quad takes them)
	vec2 dx = dFdx(uv), dy = dFdy(uv);
	if (V_FAST == 0 && c.tsp != 0.0) {
		// Where the TSP samples: U, V and the colours times Z, and Z, are planes on the screen, so their
		// derivatives take them there exactly. dFdy goes down the picture or up it (gfx's GL draws a
		// window's picture upside down), as gl_FragCoord's y says.
		float down = dFdy(gl_FragCoord.y);
		vec4 a = vec4(uv * z, z, 0.0), b = baseIn * z, f = offsetIn * z;
		vec4 da = dFdx(a) + dFdy(a) * down, db = dFdx(b) + dFdy(b) * down, df = dFdx(f) + dFdy(f) * down;
		a += da * c.tsp;
		z = a.z;
		uv = a.xy / z;
		baseIn = (b + db * c.tsp) / z;
		offsetIn = (f + df * c.tsp) / z;
	}
	float u = uv.x, v = uv.y;
#if V_FAST
	{
		vec4 fb = clamp(baseIn, 0.0, 1.0), fo = offset ? clamp(offsetIn, 0.0, 1.0) : vec4(0.0);
		if ((tsp & (1u << 20)) == 0u) {
			fb.w = 1.0;
		}
		if (area && (flags & F_SHADOW) != 0u && !volumes) {
			float scale = float(r.misc.y & 255u) / 256.0;
			fb.xyz *= scale;
			fo.xyz *= scale;
		}
		vec4 fc = fb;
		if (textured) {
			bump = packed(colourOf(fo));
			w = 8u << ((tsp >> 3) & 7u);
			h = 8u << (tsp & 7u);
			level = 0u;
			uint filtering = V_BILINEAR != 0 ? (tsp >> 13) & 3u : 0u, format = (tcw >> 27) & 7u;
			bool mip = (tcw & 0x80000000u) != 0u && (format >= 5u || (tcw & 0x04000000u) == 0u);
			float fraction = 0.0;
			if (mip) {
				float d = max(max(abs(dx.x) * float(w), abs(dx.y) * float(h)), max(abs(dy.x) * float(w), abs(dy.y) * float(h)));
				d *= float((tsp >> 8) & 15u) / 4.0;
				if (d > 1.0) {
					int l = int(floor(log2(d)));
					fraction = d / exp2(float(l)) - 1.0;
					uint most = 3u + ((tsp >> 3) & 7u);
					level = uint(l) > most ? most : uint(l);
					fraction = uint(l) >= most ? 0.0 : fraction;
				}
			}
			bool tri = filtering >= 2u && mip;
			if (tri && filtering == 3u && level < 10u) {
				++level;
			}
			vec4 t = fastFiltered(u, v, V_BILINEAR != 0, mip);
			if (tri) {
				t *= filtering == 2u ? 1.0 - fraction : fraction;
			}
			if ((tsp & (1u << 19)) != 0u) {
				t.w = 1.0;
			}
			uint instruction = (tsp >> 6) & 3u;
			vec3 x = instruction == 0u ? t.xyz : instruction == 2u ? mix(fb.xyz, t.xyz, t.w) : fb.xyz * t.xyz;
			float a = instruction <= 1u ? t.w : instruction == 2u ? fb.w : fb.w * t.w;
			fc = vec4(min(x + fo.xyz, vec3(1.0)), a);
		}
		if ((tsp & (1u << 21)) != 0u) {
			fc = clamp(fc, vec4(unpacked(r.colours.z)) / 255.0, vec4(unpacked(r.colours.w)) / 255.0);
		}
		uint fog = (tsp >> 22) & 3u;
		if (V_FOG != 0 && (fog == 0u || (fog == 1u && offset) || fog == 3u)) {
			float f = fog == 1u ? fo.w : float(fogTable(z)) / 255.0;
			vec3 colourOfFog = vec3(unpacked(fog == 1u ? r.colours.y : r.colours.x).xyz) / 255.0;
			if (fog == 3u) {
				fc = vec4(colourOfFog, f);
			} else {
				fc.xyz = mix(fc.xyz, colourOfFog, f);
			}
		}
		if ((flags & F_PUNCH_THROUGH) != 0u) {
			if (uint(fc.w * 255.0 + 0.5) < (r.misc.z & 255u)) {
				discard;
			}
			fc.w = 1.0;
		}
		if (otherPart(uint(fc.w * 255.0 + 0.5))) {
			discard;
		}
		o = fc.zyxw;
#ifndef ARQ_DC_LINEAR_DEPTH
		gl_FragDepth = (flags & F_BACKGROUND) != 0u ? depthOf(c.background) : depthOf(gl_FragCoord.w);
#endif
		return;
	}
#endif
	// the colours' channels, blue, green, red and alpha
	uvec4 base = colourOf(baseIn), off = offset ? colourOf(offsetIn) : uvec4(0u);
	bump = packed(off);
	if ((tsp & (1u << 20)) == 0u) {
		base.w = 255u;  // Use Alpha clear: opaque
	}
	if (area && (flags & F_SHADOW) != 0u && !volumes) {
		// intensity volume mode: area 1's colours times FPU_SHAD_SCALE's scale over 256
		uint scale = r.misc.y & 255u;
		base.xyz = (base.xyz * scale) >> 8;
		off.xyz = (off.xyz * scale) >> 8;
	}
	uvec4 colour = base;
	if (textured) {
		w = 8u << ((tsp >> 3) & 7u);
		h = 8u << (tsp & 7u);
		level = 0u;
		uint filtering = V_BILINEAR != 0 ? (tsp >> 13) & 3u : 0u, format = (tcw >> 27) & 7u;
		bool mip = (tcw & 0x80000000u) != 0u && (format >= 5u || (tcw & 0x04000000u) == 0u);
		float fraction = 0.0;
		if (mip) {
			// the level from how far U and V move a pixel across and down, in texels, times the D adjust
			float d = max(max(abs(dx.x) * float(w), abs(dx.y) * float(h)), max(abs(dy.x) * float(w), abs(dy.y) * float(h)));
			d *= float((tsp >> 8) & 15u) / 4.0;
			if (d > 1.0) {
				int l = int(floor(log2(d)));
				fraction = d / exp2(float(l)) - 1.0;
				uint most = 3u + ((tsp >> 3) & 7u);
				level = uint(l) > most ? most : uint(l);
				fraction = uint(l) >= most ? 0.0 : fraction;
			}
		}
		// tri-linear: pass A this level's bilinear times 1 less the fraction, pass B the next's times it
		// (one filtered() for either: a tri-linear polygon's variant is a bilinear one)
		bool tri = filtering >= 2u && mip;
		if (tri && filtering == 3u && level < 10u) {
			++level;
		}
		uvec4 t = filtered(u, v, V_BILINEAR != 0);
		if (tri) {
			t = mul(t, uvec4(uint((filtering == 2u ? 1.0 - fraction : fraction) * 255.0 + 0.5)));
		}
		if ((tsp & (1u << 19)) != 0u) {
			t.w = 255u;  // Ignore Texture Alpha
		}
		uint ta = t.w, ba = base.w, instruction = (tsp >> 6) & 3u;
		uvec3 x = instruction == 0u ? t.xyz + off.xyz
		          : instruction == 2u ? mul(t.xyz, uvec3(ta)) + mul(base.xyz, uvec3(255u - ta)) + off.xyz : mul(base.xyz, t.xyz) + off.xyz;
		uint a = instruction <= 1u ? ta : instruction == 2u ? ba : mul(ba, ta);
		colour = uvec4(min(x, uvec3(255u)), a);
	}
	if ((tsp & (1u << 21)) != 0u) {
		// colour clamp, before the fog
		colour = min(max(colour, unpacked(r.colours.z)), unpacked(r.colours.w));
	}
	uint fog = (tsp >> 22) & 3u;
	if (V_FOG != 0 && (fog == 0u || (fog == 1u && offset) || fog == 3u)) {
		uint f = fog == 1u ? off.w : fogTable(z);
		uvec4 fc = unpacked(fog == 1u ? r.colours.y : r.colours.x);
		if (fog == 3u) {
			colour = uvec4(fc.xyz, f);
		} else {
			colour.xyz = mul(colour.xyz, uvec3(255u - f)) + mul(fc.xyz, uvec3(f));
		}
	}
	if ((flags & F_PUNCH_THROUGH) != 0u) {
		if (colour.w < (r.misc.z & 255u)) {
			discard;
		}
		colour.w = 255u;  // drawn with an alpha of 1
	}
	if (otherPart(colour.w)) {
		discard;
	}
	o = vec4(colour.zyxw) / 255.0;
#ifndef ARQ_DC_LINEAR_DEPTH
	gl_FragDepth = (flags & F_BACKGROUND) != 0u ? depthOf(c.background) : depthOf(gl_FragCoord.w);
#endif
}

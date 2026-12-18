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
// BGRA8 texel, its mipmaps beside it. The palette: 1024 ARGB words, BGRA8 too.
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(set = 0, binding = 1) uniform sampler2D palette;
// The registers the TSP reads: the fog table's 128 entries, four to a vector; FOG_COL_RAM, FOG_COL_VERT,
// FOG_CLAMP_MIN, FOG_CLAMP_MAX; FOG_DENSITY, FPU_SHAD_SCALE, PT_ALPHA_REF, HALF_OFFSET.
layout(std140, set = 0, binding = 2) uniform Registers {
	uvec4 fog[32];
	uvec4 colours;
	uvec4 misc;
} r;

#include "pvr.glsl"

// gpu.c's flags
const uint F_PUNCH_THROUGH = 1u, F_SHADOW = 2u, F_VOLUMES = 4u, F_BACKGROUND = 8u;

uint channel(uint c, uint s) {
	return (c >> s) & 255u;
}

// a times b over 255, rounded: (x + (x >> 8) + 1) >> 8 is x / 255 for every x below 65536, without the
// divide a GPU spends a long run of instructions on
uint mul(uint a, uint b) {
	uint x = a * b + 127u;
	return (x + (x >> 8) + 1u) >> 8;
}

uint argb(uint a, uint red, uint green, uint blue) {
	return a << 24 | red << 16 | green << 8 | blue;
}

uint byteOf(float v) {
	return v > 0.0 ? (v < 255.0 ? uint(v + 0.5) : 255u) : 0u;
}

// A colour the GPU brought between the corners, its bytes 0 to 1 (blue, green, red, alpha)
uint colourOf(vec4 c) {
	c *= 255.0;
	return argb(byteOf(c.w), byteOf(c.z), byteOf(c.y), byteOf(c.x));
}

uint stored(ivec2 at) {
	vec4 t = texelFetch(tex, at, 0) * 255.0 + 0.5;
	return argb(uint(t.a), uint(t.r), uint(t.g), uint(t.b));
}

// The texture being sampled: its words, its level 0's size, the level, and its bump parameters
uint tcw, tsp, w, h, level, bump;

// A texel of the level as ARGB: from the palette, or a bump map's alpha
uint texel(uint u, uint v) {
	ivec2 at = ivec2(u, v);
	bool mip = (tcw & 0x80000000u) != 0u && (((tcw >> 27) & 7u) >= 5u || (tcw & 0x04000000u) == 0u);
	if (mip && level > 0u) {
		at += ivec2(w, w - (w >> (level - 1u)));
	}
	uint t = stored(at);
	uint format = (tcw >> 27) & 7u;
	if (format == 5u || format == 6u) {
		vec4 p = texelFetch(palette, ivec2(t & 1023u, 0), 0) * 255.0 + 0.5;
		return argb(uint(p.a), uint(p.r), uint(p.g), uint(p.b));
	}
	if (format == 4u) {
		const float pi = 3.14159265358979323846;
		uint s = (t >> 8) & 255u, rr = t & 255u, q = bump & 255u;
		float k1 = float(channel(bump, 24u)), k2 = float(channel(bump, 16u)), k3 = float(channel(bump, 8u));
		float sAngle = pi / 2.0 * float(s == 255u ? 256u : s) / 256.0;
		float rAngle = 2.0 * pi * float(rr == 255u ? 256u : rr) / 256.0, qAngle = 2.0 * pi * float(q == 255u ? 256u : q) / 256.0;
		float alpha = k1 + k2 * sin(sAngle) + k3 * sin(sAngle + pi / 2.0) * sin(rAngle - qAngle + pi / 2.0);
		return argb(byteOf(alpha), 255u, 255u, 255u);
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
uint filtered(float u, float v, bool bilinear) {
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
	uint wu = uint((fu - iu) * 256.0), wv = uint((fv - iv) * 256.0);
	uint u0 = wrap(int(iu), lw, clampU, flipU), u1 = wrap(int(iu) + 1, lw, clampU, flipU);
	uint v0 = wrap(int(iv), lh, clampV, flipV), v1 = wrap(int(iv) + 1, lh, clampV, flipV);
	uint t0 = texel(u0, v0), t1 = texel(u1, v0), t2 = texel(u0, v1), t3 = texel(u1, v1);
	uint w0 = (256u - wu) * (256u - wv), w1 = wu * (256u - wv), w2 = (256u - wu) * wv, w3 = wu * wv;
	uint result = 0u;
	for (uint s = 0u; s < 32u; s += 8u) {
		uint sum = channel(t0, s) * w0 + channel(t1, s) * w1 + channel(t2, s) * w2 + channel(t3, s) * w3;
		result |= ((sum + 32768u) >> 16) << s;
	}
	return result;
}

// The fog table's coefficient for Z (coreFogTable)
uint fogTable(float z) {
	uint density = r.misc.x;
	int exponent = int(density << 24) >> 24;
	float v = z * (float((density >> 8) & 255u) / 128.0) * exp2(float(exponent));
	v = v >= 1.0 ? (v < 255.9999 ? v : 255.9999) : 1.0;
	uint bits = floatBitsToUint(v);
	uint index = ((bits >> 23) & 7u) << 4 | ((bits >> 19) & 15u), between = (bits >> 15) & 15u;
	uint entry = r.fog[index >> 2][index & 3u];
	int here = int((entry >> 8) & 255u), next = int(entry & 255u), d = (next - here) * int(between);
	return uint(here + (d >= 0 ? d / 16 : -(-d / 16)));
}

void main() {
	uint flags = vMore.y, isp = vWords.x;
	bool area = c.pass == 1u, volumes = (flags & F_VOLUMES) != 0u;
	bool vol = area && volumes;
	tsp = vol ? vWords.w : vWords.y;
	tcw = vol ? vMore.x : vWords.z;
	bool textured = (isp & (1u << 25)) != 0u, offset = textured && (isp & (1u << 24)) != 0u;
	float z = gl_FragCoord.w;  // (the ISP's, which the depth takes; the TSP's below)
	vec2 uv = vol ? vUv.zw : vUv.xy;
	vec4 baseIn = vol ? vBase1 : vBase0, offsetIn = vol ? vOffset1 : vOffset0;
	// (the derivatives here, where every pixel of the quad takes them)
	vec2 dx = dFdx(uv), dy = dFdy(uv);
	if (c.tsp != 0.0) {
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
	uint base = colourOf(baseIn), off = offset ? colourOf(offsetIn) : 0u;
	bump = off;
	if ((tsp & (1u << 20)) == 0u) {
		base |= 0xFF000000u;  // Use Alpha clear: opaque
	}
	if (area && (flags & F_SHADOW) != 0u && !volumes) {
		// intensity volume mode: area 1's colours times FPU_SHAD_SCALE's scale over 256
		uint scale = r.misc.y & 255u;
		for (uint s = 0u; s < 24u; s += 8u) {
			base = (base & ~(255u << s)) | ((channel(base, s) * scale) >> 8) << s;
			off = (off & ~(255u << s)) | ((channel(off, s) * scale) >> 8) << s;
		}
	}
	uint colour = base;
	if (textured) {
		w = 8u << ((tsp >> 3) & 7u);
		h = 8u << (tsp & 7u);
		level = 0u;
		uint filtering = (tsp >> 13) & 3u, format = (tcw >> 27) & 7u;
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
		uint t;
		if (filtering >= 2u && mip) {
			// tri-linear: pass A this level's bilinear times 1 less the fraction, pass B the next's times it
			if (filtering == 3u && level < 10u) {
				++level;
			}
			t = filtered(u, v, true);
			uint f = uint((filtering == 2u ? 1.0 - fraction : fraction) * 255.0 + 0.5);
			for (uint s = 0u; s < 32u; s += 8u) {
				t = (t & ~(255u << s)) | mul(channel(t, s), f) << s;
			}
		} else {
			t = filtered(u, v, filtering != 0u);
		}
		if ((tsp & (1u << 19)) != 0u) {
			t |= 0xFF000000u;  // Ignore Texture Alpha
		}
		uint ta = t >> 24, ba = base >> 24, instruction = (tsp >> 6) & 3u;
		uint rgb[3];
		for (uint i = 0u; i < 3u; ++i) {
			uint tc = channel(t, 8u * i), bc = channel(base, 8u * i), oc = channel(off, 8u * i);
			uint x = instruction == 0u ? tc + oc : instruction == 2u ? mul(tc, ta) + mul(bc, 255u - ta) + oc : mul(bc, tc) + oc;
			rgb[i] = min(x, 255u);
		}
		uint a = instruction <= 1u ? ta : instruction == 2u ? ba : mul(ba, ta);
		colour = argb(a, rgb[2], rgb[1], rgb[0]);
	}
	if ((tsp & (1u << 21)) != 0u) {
		// colour clamp, before the fog
		uint lo = r.colours.z, hi = r.colours.w, clamped = 0u;
		for (uint s = 0u; s < 32u; s += 8u) {
			clamped |= min(max(channel(colour, s), channel(lo, s)), channel(hi, s)) << s;
		}
		colour = clamped;
	}
	uint fog = (tsp >> 22) & 3u;
	if (fog == 0u || (fog == 1u && offset) || fog == 3u) {
		uint f = fog == 1u ? off >> 24 : fogTable(z);
		uint fc = fog == 1u ? r.colours.y : r.colours.x;
		if (fog == 3u) {
			colour = argb(f, channel(fc, 16u), channel(fc, 8u), channel(fc, 0u));
		} else {
			uint fogged = colour & 0xFF000000u;
			for (uint s = 0u; s < 24u; s += 8u) {
				fogged |= (mul(channel(colour, s), 255u - f) + mul(channel(fc, s), f)) << s;
			}
			colour = fogged;
		}
	}
	if ((flags & F_PUNCH_THROUGH) != 0u) {
		if ((colour >> 24) < (r.misc.z & 255u)) {
			discard;
		}
		colour |= 0xFF000000u;  // drawn with an alpha of 1
	}
	o = vec4(float(channel(colour, 16u)), float(channel(colour, 8u)), float(channel(colour, 0u)), float(colour >> 24)) / 255.0;
	gl_FragDepth = (flags & F_BACKGROUND) != 0u ? depthOf(c.background) : depthOf(gl_FragCoord.w);
}

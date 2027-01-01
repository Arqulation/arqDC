#!/usr/bin/env python3
# Copyright (c) 2026 Magnominus
#
# SPDX-License-Identifier: GPL-2.0-or-later

# tools/mkfont.py [NotoSansCJK-Regular.ttc] [sheet.png]: draws the font of arqDC's own boot ROM into
# src/bios/font.inc, deflated. The characters are Noto Sans Mono CJK JP's (SIL Open Font License 1.1,
# src/bios/font-OFL.txt, which also covers font.inc), and most of the VMU symbols are Noto Color Emoji's
# and Noto Music's (the same licence); the others are drawn here. Only for whoever changes the font, as the
# bytes are kept with the source. Needs Pillow.
#
# The layout is the one KallistiOS documents (dc/biosfont.h): 288 characters of 12x24, then 24x24 ones:
# JIS X 0208's rows 1-7 and 16-84, and 22 symbols. One bit a pixel, the leftmost the highest. Then come 129
# symbols of 32x32 for a VMU's screen, which is upside down in the controller: they are turned around.
import math, os, sys, zlib
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

TTC = sys.argv[1] if len(sys.argv) > 1 else "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"
FACE = 5  # Noto Sans Mono CJK JP
SCALE = 8  # drawn this much larger, then each pixel is set if enough of it is covered
SIZE, BASELINE, COVERED = 22, 20, 108
font = ImageFont.truetype(TTC, SIZE * SCALE, index=FACE)
NOTO = "/usr/share/fonts/truetype/noto/"
emoji = ImageFont.truetype(NOTO + "NotoColorEmoji.ttf", 109)  # the only size it has
music = ImageFont.truetype(NOTO + "NotoMusic-Regular.ttf", 26 * SCALE)
small = ImageFont.truetype(TTC, 15 * SCALE, index=FACE)


def pack(image, width):
	image = image.resize((width, 24), Image.BOX)
	bits = 0
	for p in image.tobytes():
		bits = bits << 1 | (p >= COVERED)
	return bits.to_bytes(width * 3, "big")


MISSING = bytes(font.getmask("\U0010FFFF"))


def glyph(c, width):
	image = Image.new("L", (width * SCALE, 24 * SCALE))
	if c == "\u2252":  # nearly equal, which the font hasn't: an equals sign and two dots
		draw = ImageDraw.Draw(image)
		for box in ((3, 9, 21, 11), (3, 14, 21, 16), (4, 4, 7, 7), (17, 18, 20, 21)):
			draw.rectangle([v * SCALE for v in box], 255)
		return pack(image, width)
	if c and c.isprintable() and not c.isspace():
		if bytes(font.getmask(c)) == MISSING:
			print("the font hasn't U+%04X" % ord(c))
			return bytes(width * 3)
		length = font.getlength(c)
		if length <= width * SCALE:
			ImageDraw.Draw(image).text(((width * SCALE - length) / 2, BASELINE * SCALE), c, 255, font, anchor="ls")
		else:  # too wide for its cell: made narrower
			wide = Image.new("L", (int(length), 24 * SCALE))
			ImageDraw.Draw(wide).text((0, BASELINE * SCALE), c, 255, font, anchor="ls")
			image = wide.resize(image.size, Image.BOX)
	return pack(image, width)


def jis(row, cell):
	try:
		return bytes((0xA0 + row, 0xA0 + cell)).decode("euc_jp")
	except UnicodeDecodeError:
		return None


def symbol(draw):
	image = Image.new("L", (24 * SCALE, 24 * SCALE))
	draw(ImageDraw.Draw(image), lambda *v: [x * SCALE for x in v])
	return pack(image, 24)


def ring(text, face=small):
	def draw(d, s):
		d.ellipse(s(1, 1, 23, 23), 255)
		d.ellipse(s(2.5, 2.5, 21.5, 21.5), 0)
		d.text(s(12, 12), text, 255, face, anchor="mm")
	return symbol(draw)


def button(text):  # a letter cut out of a disc
	def draw(d, s):
		d.ellipse(s(1, 1, 23, 23), 255)
		d.text(s(12, 12), text, 0, small, anchor="mm", stroke_width=SCALE // 3, stroke_fill=0)
	return symbol(draw)


def trigger(text, left):
	def draw(d, s):
		d.rounded_rectangle(s(1, 3, 23, 21), 8 * SCALE, 255, corners=(left, not left, False, False))
		d.text(s(12, 12), text, 0, small, anchor="mm", stroke_width=SCALE // 3, stroke_fill=0)
	return symbol(draw)


def arrow(turn):
	image = Image.new("L", (24 * SCALE, 24 * SCALE))
	ImageDraw.Draw(image).polygon([x * SCALE for x in (12, 2, 21, 12, 15, 12, 15, 22, 9, 22, 9, 12, 3, 12)], 255)
	return pack(image.rotate(-turn, Image.BICUBIC), 24)


def start(d, s):
	d.polygon(s(12, 3, 22, 20, 2, 20), 255)
	d.polygon(s(12, 7, 18.7, 18, 5.3, 18), 0)


def vmu(d, s):
	d.rounded_rectangle(s(5, 1, 19, 23), 2 * SCALE, 255)
	d.rectangle(s(7, 5, 17, 12), 0)
	d.rectangle(s(7, 16, 11, 17), 0)
	d.rectangle(s(8.5, 14.5, 9.5, 18.5), 0)
	d.ellipse(s(13, 15, 17, 19), 0)


def trademark(d, s):
	tiny = ImageFont.truetype(TTC, 13 * SCALE, index=FACE)
	d.text(s(12, 8), "TM", 255, tiny, anchor="mm", stroke_width=SCALE // 4, stroke_fill=255)


# ---- The VMU's symbols, 32x32

def pack32(image):
	bits = 0
	for p in image.resize((32, 32), Image.BOX).tobytes():
		bits = bits << 1 | (p >= 120)
	return int(format(bits, "01024b")[::-1], 2).to_bytes(128, "big")


def drawn(draw):
	image = Image.new("L", (32 * SCALE, 32 * SCALE))
	draw(ImageDraw.Draw(image), lambda *v: [x * SCALE for x in v])
	return pack32(image)


def split(values):  # Otsu's threshold: the grey that parts the dark from the light best
	count = [values.count(i) for i in range(256)]
	total, n, below, s, best = sum(i * c for i, c in enumerate(count)), len(values), 0, 0, (0, 128)
	for i in range(256):
		below += count[i]
		s += i * count[i]
		if 0 < below < n:
			best = max(best, (below * (n - below) * (s / below - (total - s) / (n - below)) ** 2, i))
	return best[1]


def picture(c):  # a colour symbol in one bit: its outline, its dark parts, and the lines between its colours
	image = Image.new("RGBA", (160, 160))
	ImageDraw.Draw(image).text((12, 16), chr(c), font=emoji, embedded_color=True)
	image = image.crop(image.getbbox())
	side = max(image.size)
	square = Image.new("RGBA", (side, side))
	square.paste(image, ((side - image.width) // 2, (side - image.height) // 2))
	image = Image.new("RGBA", (256, 256))
	image.paste(square.resize((240, 240), Image.LANCZOS), (8, 8))
	shape = image.getchannel("A").point(lambda p: 255 * (p > 128))
	white = Image.new("RGBA", image.size, "white")
	white.alpha_composite(image)
	grey = white.convert("L")
	dark = min(split(bytes(g for g, a in zip(grey.tobytes(), shape.tobytes()) if a)), 150)
	lines = grey.filter(ImageFilter.GaussianBlur(2)).filter(ImageFilter.FIND_EDGES)
	lines = lines.point(lambda p: 255 * (p > 14)).filter(ImageFilter.MaxFilter(5))
	ink = ImageChops.multiply(grey.point(lambda p: 255 * (p <= dark)), shape)
	ink = ImageChops.lighter(ink, ImageChops.subtract(shape, shape.filter(ImageFilter.MinFilter(17))))
	return pack32(ImageChops.lighter(ink, ImageChops.multiply(lines, shape.filter(ImageFilter.MinFilter(15)))))


def hourglass(stage):  # the sand runs from the top to the bottom
	def draw(d, s):
		for y in (2, 27):
			d.rectangle(s(6, y, 26, y + 3), 255)
		d.polygon(s(8, 5, 24, 5, 17, 16, 24, 27, 8, 27, 15, 16), 255)
		d.polygon(s(10, 5, 22, 5, 16, 14.5), 0)
		d.polygon(s(16, 17.5, 22, 27, 10, 27), 0)
		top, bottom = (6.5, 8.5, 11, 14)[stage], (26, 24, 22, 20.5)[stage]
		half = (14.5 - top) * 6 / 9.5
		d.polygon(s(16 - half, top, 16 + half, top, 16, 14.5), 255)
		half = (bottom - 17.5) * 6 / 9.5
		d.polygon(s(16 - half, bottom, 16 + half, bottom, 22, 27, 10, 27), 255)
		if 0 < stage < 3:
			d.rectangle(s(15.5, 14, 16.5, 27), 255)
	return drawn(draw)


def vmu32(d, s):
	d.rounded_rectangle(s(7, 1, 25, 31), 3 * SCALE, 255)
	d.rectangle(s(10, 6, 22, 15), 0)
	d.rectangle(s(10, 22, 16, 24), 0)
	d.rectangle(s(12, 20, 14, 26), 0)
	d.ellipse(s(18, 21, 22, 25), 0)


def stars(n):
	places = {1: [(16, 17, 15)], 2: [(9, 10, 8.5), (23, 23, 8.5)], 3: [(16, 9, 8.5), (8, 24, 8), (24, 24, 8)],
		4: [(8, 8, 8), (24, 8, 8), (8, 24, 8), (24, 24, 8)]}

	def draw(d, s):
		for x, y, size in places[n]:
			points = []
			for i in range(10):
				turn, far = math.pi * i / 5, size if i % 2 == 0 else size * 0.42
				points += [x + far * math.sin(turn), y - far * math.cos(turn)]
			d.polygon(s(*points), 255)
	return drawn(draw)


def text32(text):
	face = ImageFont.truetype(TTC, 34 * SCALE, index=FACE)
	return drawn(lambda d, s: d.text(s(16, 28.5), text, 255, face, anchor="ms", stroke_width=SCALE // 2, stroke_fill=255))


def court(letter):  # a playing card
	def draw(d, s):
		d.rounded_rectangle(s(5, 1, 27, 31), 3 * SCALE, 255)
		d.rounded_rectangle(s(6, 2, 26, 30), 2 * SCALE, 0)
		face = ImageFont.truetype(TTC, 22 * SCALE, index=FACE)
		d.text(s(16, 24), letter, 255, face, anchor="ms", stroke_width=SCALE // 2, stroke_fill=255)
		for x, y in ((9, 5.5), (23, 26.5)):
			d.polygon(s(x, y - 2.5, x + 2, y, x, y + 2.5, x - 2, y), 255)
	return drawn(draw)


def note(d, s):
	d.ellipse(s(7, 21, 17, 29), 255)
	d.rectangle(s(15, 3, 17, 25), 255)
	d.polygon(s(17, 3, 19, 8, 25, 13, 25, 20, 23, 20, 22, 15, 17, 11), 255)


def clef():
	image = Image.new("L", (64 * SCALE, 96 * SCALE))
	ImageDraw.Draw(image).text((20 * SCALE, 60 * SCALE), "\U0001D11E", 255, music, anchor="ls")
	image = image.crop(image.getbbox())
	out = Image.new("L", (32 * SCALE, 32 * SCALE))
	image = image.resize((image.width * 30 * SCALE // image.height, 30 * SCALE), Image.BOX)
	out.paste(image, ((out.width - image.width) // 2, SCALE))
	return pack32(out)


def suit(d, s, heart):
	if heart:
		for x in (3, 15.5):
			d.pieslice(s(x, 4, x + 13.5, 18), 0, 360, 255)
		d.polygon(s(3.7, 13.5, 28.3, 13.5, 16, 29), 255)
	else:
		d.polygon(s(16, 1, 27, 16, 16, 31, 5, 16), 255)


def pattern(on):
	return drawn(lambda d, s: [d.rectangle([x * SCALE, y * SCALE, x * SCALE + SCALE - 1, y * SCALE + SCALE - 1], 255)
		for y in range(32) for x in range(32) if on(x, y)])


PACMAN = ("..####..", ".######.", "#####...", "###.....", "###.....", "#####...", ".######.", "..####..")
FLOWER = ("...##...", "..#..#..", ".#.##.#.", "#.####.#", "#.####.#", ".#.##.#.", "..#..#..", "...##...")


def vmuSymbols():
	e = lambda *codes: [picture(c) for c in codes]
	out = [bytes(128)] + [hourglass(i) for i in range(4)] + [drawn(vmu32)]
	out += e(0x1F30D, 0x1FA90, 0x1F319)  # Earth, Saturn, the moon
	out += e(0x1F600, 0x1F642, 0x1F610, 0x1F620)  # faces
	out += e(0x1F42E, 0x1F434, 0x1F430, 0x1F431, 0x1F425, 0x1F981, 0x1F435, 0x1F43C, 0x1F43B, 0x1F437, 0x1F436)
	out += e(0x1F41F, 0x1F419, 0x1F991, 0x1F433, 0x1F980, 0x1F98B, 0x1F41E, 0x1F421, 0x1F427)  # sea and garden
	out += e(0x1F352, 0x1F337, 0x1F342, 0x1F338, 0x1F34E, 0x1F366, 0x1F335)  # plants and an ice cream
	out += e(0x1F3B9, 0x1F3B8) + [drawn(note), clef()]
	out += e(0x26F5, 0x1F697, 0x26D1, 0x1F3CD, 0x1F690, 0x1F69A)  # a boat, and the road
	out += e(0x1F552, 0x260E, 0x270F, 0x2615, 0x1F374, 0x1F3E0, 0x1F514, 0x1F451, 0x1F9E6, 0x1F370, 0x1F511, 0x1F4D6)
	out += e(0x26BE, 0x26BD, 0x1F4A1, 0x1F9F8, 0x1F380, 0x1F3F9, 0x26C4, 0x26A1, 0x2600, 0x2601, 0x2602)
	out += [stars(i) for i in range(1, 5)]
	out += [drawn(lambda d, s: suit(d, s, True)), drawn(lambda d, s: suit(d, s, False))] + e(0x2660, 0x2663)
	out += [court(c) for c in "JQK"] + e(0x1F0CF, 0x1F3DD)  # and the joker, an island
	out += [text32(c) for c in "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"]
	out += [pattern(lambda x, y: (x // 4 + y // 4) % 2 == 0), pattern(lambda x, y: x % 4 == 0 or y % 4 == 0),
		pattern(lambda x, y: x % 2 == 0 and (x // 2 + y) % 2 == 0),
		pattern(lambda x, y: (x + y) % 8 == 0 or (x - y) % 8 == 0), pattern(lambda x, y: PACMAN[y % 8][x % 8] == "#"),
		pattern(lambda x, y: not (x % 2 == 0 and (x // 2 + y) % 2 == 0)), pattern(lambda x, y: FLOWER[y % 8][x % 8] == "#")]
	assert len(out) == 129
	return b"".join(out)


narrow = ["\u00AF"] + [chr(c) for c in range(33, 127)] + ["\u00A5"] + [chr(c) for c in range(160, 256)]
narrow += [chr(0xFF61 + c - 0xA1) if 0xA1 <= c <= 0xDF else None for c in range(160, 256)]  # JIS X 0201
wide = [jis(r, c) for r in (*range(1, 8), *range(16, 85)) for c in range(1, 95)][:7056]
data = b"".join(glyph(c, 12) for c in narrow) + b"".join(glyph(c, 24) for c in wide)
data += ring("C") + ring("R") + symbol(trademark)
data += b"".join(arrow(t) for t in (0, 180, 270, 90, 45, 135, 225, 315))
data += b"".join(button(c) for c in "ABCDXYZ") + trigger("L", True) + trigger("R", False) + symbol(start) + symbol(vmu)
VMU = 288 * 36 + 7078 * 72
assert len(data) == VMU
data += vmuSymbols()

if len(sys.argv) > 2:  # a sheet to look at: the narrow ones, the symbols, and some of the wide ones
	sheet = Image.new("1", (48 * 24, 24 * 24))
	for i in range(288):
		bits = bin(int.from_bytes(data[i * 36:i * 36 + 36], "big") | 1 << 288)[3:]
		sheet.paste(Image.frombytes("L", (12, 24), bytes(255 * int(b) for b in bits)), (i % 96 * 12, i // 96 * 24))
	for n, i in enumerate([*range(7056, 7078), *([0] * 26), *range(0, 658), *range(658, 658 + 240)]):
		o = 288 * 36 + i * 72
		sheet.paste(Image.frombytes("1", (24, 24), data[o:o + 72]), (n % 48 * 24, 72 + n // 48 * 24))
	sheet.save(sys.argv[2])
	sheet = Image.new("1", (16 * 34, 9 * 34), 1)
	for i in range(129):
		bits = Image.frombytes("1", (32, 32), data[VMU + i * 128:VMU + i * 128 + 128]).rotate(180)
		sheet.paste(ImageChops.invert(bits.convert("L")), (i % 16 * 34 + 1, i // 16 * 34 + 1))
	sheet.resize((16 * 68, 9 * 68)).save(os.path.splitext(sys.argv[2])[0] + "-vmu.png")

z = zlib.compressobj(9, zlib.DEFLATED, -15, 9)
packed = z.compress(data) + z.flush()
with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../src/bios/font.inc"), "w") as f:
	f.write("// Made by tools/mkfont.py from Noto Sans Mono CJK JP, Noto Color Emoji and Noto Music: the boot ROM's font,\n"
		"// deflated\n"
		"// Copyright 2014-2021 Adobe (http://www.adobe.com/), 2018, 2022 Google Inc. SPDX-License-Identifier: OFL-1.1 (font-OFL.txt)\n")
	for i in range(0, len(packed), 24):
		f.write("\t" + "".join("%d," % b for b in packed[i:i + 24]) + "\n")
print(len(data), "bytes,", len(packed), "deflated")

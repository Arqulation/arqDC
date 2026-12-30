#!/usr/bin/env python3
# Copyright (c) 2026 Magnominus
#
# SPDX-License-Identifier: GPL-2.0-or-later

# tools/mkfont.py [NotoSansCJK-Regular.ttc] [sheet.png]: draws the font of arqDC's own boot ROM into
# src/bios/font.inc, deflated. The characters are Noto Sans Mono CJK JP's (SIL Open Font License 1.1,
# src/bios/font-OFL.txt, which also covers font.inc); the console's symbols are drawn here. Only for
# whoever changes the font, as the bytes are kept with the source. Needs Pillow.
#
# The layout is the one KallistiOS documents (dc/biosfont.h): 288 characters of 12x24, then 24x24 ones:
# JIS X 0208's rows 1-7 and 16-84, and 22 symbols. One bit a pixel, the leftmost the highest. The VMU
# icons that follow in Sega's ROM are left out, so they are blank.
import os, sys, zlib
from PIL import Image, ImageDraw, ImageFont

TTC = sys.argv[1] if len(sys.argv) > 1 else "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"
FACE = 5  # Noto Sans Mono CJK JP
SCALE = 8  # drawn this much larger, then each pixel is set if enough of it is covered
SIZE, BASELINE, COVERED = 22, 20, 108
font = ImageFont.truetype(TTC, SIZE * SCALE, index=FACE)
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


narrow = ["\u00AF"] + [chr(c) for c in range(33, 127)] + ["\u00A5"] + [chr(c) for c in range(160, 256)]
narrow += [chr(0xFF61 + c - 0xA1) if 0xA1 <= c <= 0xDF else None for c in range(160, 256)]  # JIS X 0201
wide = [jis(r, c) for r in (*range(1, 8), *range(16, 85)) for c in range(1, 95)][:7056]
data = b"".join(glyph(c, 12) for c in narrow) + b"".join(glyph(c, 24) for c in wide)
data += ring("C") + ring("R") + symbol(trademark)
data += b"".join(arrow(t) for t in (0, 180, 270, 90, 45, 135, 225, 315))
data += b"".join(button(c) for c in "ABCDXYZ") + trigger("L", True) + trigger("R", False) + symbol(start) + symbol(vmu)
assert len(data) == 288 * 36 + 7078 * 72

if len(sys.argv) > 2:  # a sheet to look at: the narrow ones, the symbols, and some of the wide ones
	sheet = Image.new("1", (48 * 24, 24 * 24))
	for i in range(288):
		bits = bin(int.from_bytes(data[i * 36:i * 36 + 36], "big") | 1 << 288)[3:]
		sheet.paste(Image.frombytes("L", (12, 24), bytes(255 * int(b) for b in bits)), (i % 96 * 12, i // 96 * 24))
	for n, i in enumerate([*range(7056, 7078), *([0] * 26), *range(0, 658), *range(658, 658 + 240)]):
		o = 288 * 36 + i * 72
		sheet.paste(Image.frombytes("1", (24, 24), data[o:o + 72]), (n % 48 * 24, 72 + n // 48 * 24))
	sheet.save(sys.argv[2])

z = zlib.compressobj(9, zlib.DEFLATED, -15, 9)
packed = z.compress(data) + z.flush()
with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../src/bios/font.inc"), "w") as f:
	f.write("// Made by tools/mkfont.py from Noto Sans Mono CJK JP: the boot ROM's font, deflated\n"
		"// Copyright 2014-2021 Adobe (http://www.adobe.com/). SPDX-License-Identifier: OFL-1.1 (font-OFL.txt)\n")
	for i in range(0, len(packed), 24):
		f.write("\t" + "".join("%d," % b for b in packed[i:i + 24]) + "\n")
print(len(data), "bytes,", len(packed), "deflated")

#!/bin/sh
# Copyright (c) 2026 Magnominus
#
# SPDX-License-Identifier: GPL-2.0-or-later

# tools/mkbios.sh: builds arqDC's own boot ROM (src/bios) into src/bios/bios.inc, the bytes the machine
# starts from without a dc_boot.bin. Needs an SH-4 compiler (sh4-linux-gnu-gcc, or SH4=prefix); only
# for whoever changes the ROM, as the bytes are kept with the source.
set -e
cd "$(dirname "$0")/../src/bios"
P=${SH4:-sh4-linux-gnu-}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
F="-m4-nofpu -ml -Os -ffreestanding -fno-builtin -fno-pic -fno-pie -fno-stack-protector -fno-asynchronous-unwind-tables -fno-tree-loop-distribute-patterns -nostdlib"
"${P}gcc" $F -Wall -Wextra -c bios.c -o "$T/bios.o"
"${P}gcc" $F -Wall -Wextra -c menu.c -o "$T/menu.o"
"${P}as" --little --isa=sh4 start.s -o "$T/start.o"
"${P}ld" -EL -T bios.ld "$T/start.o" "$T/bios.o" "$T/menu.o" -o "$T/bios.elf"
"${P}objcopy" -O binary -j .boot -j .low "$T/bios.elf" "$T/bios.bin"
{
	echo "// Made by tools/mkbios.sh from bios.c, menu.c and start.s: arqDC's own boot ROM"
	od -An -v -tx1 "$T/bios.bin" | sed 's/ \([0-9a-f][0-9a-f]\)/0x\1,/g; s/^/\t/'
} > bios.inc
"${P}size" -A "$T/bios.elf" | grep -E '^\.(boot|low|bss)'
[ -z "$KEEP" ] || cp "$T/bios.elf" "$KEEP"

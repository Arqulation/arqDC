! Copyright (c) 2026 Magnominus
!
! SPDX-License-Identifier: GPL-2.0-or-later

! arqDC's own boot ROM, its assembly: where the CPU starts (H'A0000000), the services' addresses in low
! RAM, and what an interrupt does before a game sets its own handlers. bios.c has the rest, with what
! it was written from. tools/mkbios.sh builds both.

	.section .boot, "ax"
	.globl	_start
_start:
	mov.l	sr_start, r0
	ldc	r0, sr
	mov.l	stack, r15
	! the services and their variables go into low RAM
	mov.l	low_from, r1
	mov.l	low_to, r2
	mov.l	low_end, r3
1:	mov.l	@r1+, r0
	mov.l	r0, @r2
	add	#4, r2
	cmp/hs	r3, r2
	bf	1b
	mov.l	bss_end, r3
	mov	#0, r0
2:	mov.l	r0, @r2
	add	#4, r2
	cmp/hs	r3, r2
	bf	2b
	mov.l	low_to, r0
	ldc	r0, vbr
	ldc	r0, gbr
	mov.l	fpscr_start, r0
	lds	r0, fpscr
	mov.l	main, r0
	jsr	@r0
	nop
	! main() returns when the disc's startup code and the game's are in RAM: IP.BIN runs uncached
	mov.l	sr_disc, r0
	ldc	r0, sr
	mov.l	stack, r15
	mov.l	ip, r0
	jmp	@r0
	nop
	.balign	4
sr_start:	.long 0x700000F0
sr_disc:	.long 0x400000F0
stack:		.long 0x8D000000
low_from:	.long __low_load
low_to:		.long 0x8C000000
low_end:	.long __low_end
bss_end:	.long __bss_end
fpscr_start:	.long 0x00040001
main:		.long bios_main
ip:		.long 0xAC008300

	! one game reads its controller's kind through a pointer that is still H'44C, so out of this ROM, and
	! without bit 0 takes it that there is none, and then calls through an empty pointer: the ROM again
	.org	0x44C
	.long	1

	.section .low, "ax"
	! an end-of-file character before anything here: one game puts what it takes for a text file in lower
	! case up to the first one, with a pointer that has run past the end of RAM and so comes round to here
	.org	0x1F
	.byte	0x1A
	.org	0xB0
	! the services, each through its address here
	.long	sysinfo          ! B0
	.long	romfont_r1        ! B4
	.long	flashrom         ! B8
	.long	gdrom            ! BC
	.long	gdrom            ! C0
	.org	0xE0
	.long	system           ! E0

	! VBR + H'100 and H'400: an exception nothing handles stops here
	.org	0x100
1:	bra	1b
	nop
	.org	0x400
1:	bra	1b
	nop
	! VBR + H'600: an interrupt before the game has a handler is masked, and what it stopped goes on
	.org	0x600
	mov.l	r0, @-r15
	mov.l	r1, @-r15
	stc	ssr, r0
	mov.w	mask, r1
	extu.w	r1, r1
	or	r1, r0
	ldc	r0, ssr
	mov.l	@r15+, r1
	mov.l	@r15+, r0
	rte
	nop
mask:	.word	0x00F0
	! the font's service takes its function in r1, where C can't see it
	.balign	4
romfont_r1:
	mov.l	romfont_c, r0
	jmp	@r0
	mov	r1, r4
	.balign	4
romfont_c:	.long romfont

	! Windows CE's driver calls the drive's service here, without looking at H'8C0000BC
	.org	0x10F0
	mov.l	gdrom_c, r0
	jmp	@r0
	nop
	.balign	4
gdrom_c:	.long gdrom

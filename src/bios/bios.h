/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// What the boot ROM's two parts share: bios.c (the services and the disc's start) and menu.c

#pragma once

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned u32;

#define R8(a) (*(volatile u8*) (a))
#define R16(a) (*(volatile u16*) (a))
#define R32(a) (*(volatile u32*) (a))

#define GD_SECTOR 0xA05F708C  // the drive's state in its low four bits: 6 open, 7 no disc

void* memcpy(void* to, const void* from, u32 n);
void* memset(void* to, int v, u32 n);
int flashrom(u32 a, u32 b, u32 n, u32 function);
u32 romfont(u32 function);

// Until the disc is to be started. back: a game went back to it, so a disc that is in doesn't start by itself
void menu(int back);

// The logo while a disc is read (menu.c says what each step does)
enum { LOGO_STEPS = 40 };
void logo(int step);

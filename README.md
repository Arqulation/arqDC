# arqDC

arqDC is Arqulation's emulator for the Sega Dreamcast, the Sega NAOMI and NAOMI 2, and the Sammy
Atomiswave, written from scratch in C11. It is built as a libretro core, with a headless runner for the
checks, on the Arqulators submodule like the other Arqulators.

Version 1.0 is its first release; `docs/PLAN.md` says what comes next. What there is:

- **The SH-4** (the SH7091): an interpreter of every instruction, written from Renesas's manuals, with
  the exceptions, the register banks, the FPU in single and double precision (rounded the same way on
  every host), FIPR, FTRV, FSCA and FSRRA by the chip's own method (bit for bit), the store queues, the
  cache and TLB controller's registers, and the on-chip modules the BIOS uses first: the bus state
  controller with its refresh timer and port A, the clocks, the interrupt controller and the timer unit.
  The operand cache's RAM and the MMU (its two TLBs, the exceptions, the memory-mapped arrays) are in;
  the caches as caches and DMA transfers are not yet.
- **A machine around it**: the boot ROM, the flash and the main RAM; Holly's system block (its interrupt
  controller and registers), the PowerVR2's registers with the video timing (SPG) and the video RAM; the
  ch2 DMA; the tile accelerator, building the object lists and the polygons' parameters in video RAM; and
  a software renderer, the PowerVR2's tiles drawn on the CPU (depth and sorting, modifier volumes, every
  texture format but palette VQ, blending, fog, the scaler); the AICA's registers, clock and sound RAM,
  its ARM7DI (Arqulators' ARM core) with the timers and interrupts; the Maple bus with its devices
  (below), and the light gun's latch in the video timing; and the GD-ROM drive with its packet commands
  and the GD-DMA. The BIOS sets everything up, starts its sound driver on the ARM, reads the controllers, draws
  its boot logo and menus, and boots a disc: it checks it, loads its program and runs it. The flash
  takes its commands (AMD's), so the BIOS keeps its settings. The AICA's sound: its 64 slots (16- and
  8-bit PCM and ADPCM, the envelopes, the LFO, the filter), the DSP, the mix and the drive's CD-DA, with
  the G2 DMA that games feed it through.
- **Disc images** (Arqulators' `disc/`): `.gdi` and DiscJuggler's `.cdi`, GD-ROM and CD `.chd`, a GD-ROM's
  split `.bin`/`.cue` as Redump writes it (its high-density area from LBA 45000), the other CD images
  (`.cue`, `.iso`, `.ccd`, `.mds`, `.ecm`), any of these in a `.zip` or `.7z`, and `.m3u` for several discs,
  changed through the frontend's disk control. A `.zip` is read as it is and a `.7z` is unpacked into memory
  first, unless the Archives option (Media and Saves) says otherwise.
- **The Maple devices** (`src/maple/`), from Sega's specifications for each: the controller, the arcade
  stick, the twin stick, the racing controller (with or without its pedals), the fishing controller with
  its vibration, the gun, the mouse and the US keyboard in the ports; the VMU (its saves, its screen and
  its clock) and the vibration pack in the sockets.
- **The libretro core**, which loads and runs that machine with the disc it is given (or none) and the
  devices the frontend chooses, keeps the VMUs in files, gives the vibration to the frontend's rumble
  and shows its framebuffer and plays its sound, with the VMU's screen on it if asked; **dcrun**, which
  runs it headless, says where the CPU got to, can save the framebuffer and the sound, press buttons,
  show the drive's packets, the AICA's register writes and a VMU's screen; and **gdinfo**, which shows what the drive reads from an image.

- **The standalone app**: Arqulators' SDL2 app as `arq_dc` (`app.cmake` names it and its keys, and
  `app/hooks.c` gives the achievements' disc reader and the files it opens), with `-DARQ_DC_APP=ON`.
- **The recompiler** (`src/jit/`), for x86-64 and AArch64, below.
- **The GPU renderer** (`src/gpu/`), on Vulkan or GL and GLES 3.0, below.

`docs/PLAN.md` is the plan: what comes next and in what order. `docs/OPEN.md` lists the questions the
manuals leave open and what was chosen for each.

## Building

```sh
git submodule update --init
cmake -S . -B build
cmake --build build
```

This builds `arq_dc_libretro.so`, `dcrun`, `gdinfo`, the SH-4's tests `sh4test`, `sh4sst` and
`fscatest`, Holly's `hollytest`, the renderer's `coretest`, the AICA's `aicatest`, Maple's `mapletest`,
the drive's `gdromtest`, the image reader's `gdimagetest` and the flash's `flashtest`. `ctest` in the
build folder runs `sh4test`, `hollytest`, `coretest`, `aicatest`, `mapletest`, `gdromtest`,
`gdimagetest` and `flashtest`; `sh4sst` too
when CMake was given `-DARQ_DC_SST=<folder>` with the SingleStepTests SH-4 set, and `fscatest` when
given `-DARQ_DC_FSCA=<file>` with a console's table of FSCA's sines (`tests/README.md` says where
each comes from).

## The recompiler

The SH-4 recompiler (`src/jit/`) is arqGBA's, laid out the same way and with the same names: the run
loop, blocks keyed by address and mode, the lookup table, links patched in place, careful copies for
the instructions an event falls in, the code map and self-modifying code by 64 KB pages, the code
memory in stretches with hot and cold parts, and waiting loops skipped. `jit.c` is shared;
`x64/backend.c` and `a64/backend.c` emit the code. The integer instructions, loads and stores, and the
branches with their delay slots are compiled, and so are the FPU's moves, compares, FTRC, FRCHG and
(where the result is exact in the host's double) its add, subtract and multiply; the rest of the FPU's
instructions, the MMU's and the cache's, and those that write SR run on the interpreter's own code from
compiled code, and PREF sends a store queue through its own helper. While the MMU translates
(MMUCR.AT), the interpreter runs instead. Its pictures and sound are the interpreter's, frame for frame: `dcrun --jit --hashes n` shows hashes of main RAM and video RAM every n
frames to check that. The core's System: CPU Emulation option turns it off; on other hosts the
interpreter runs everything.

How fast it is (9 December, the Retroid Pocket Nova's Cortex-X3 with Vulkan, 1200 frames from a state
in play): a 3D fighting game at 52 frames a second, another game at 118; with Balanced float, 98 and
209.

The core's System: Mode option picks Turbo, Fast (the default), Balanced or Exact. Exact works the floating
point as the console's chip does (its rounding, FIPR and FTRV bit for bit, its exception flags) and
draws every pixel as the console does. Balanced works single precision in the host's own float: much
faster, a hair different in the last bits, with no exception flags; double precision stays exact. Fast
adds the GPU's own texture filtering and shading (Video: Texture Filtering and Shading, whose Auto
follows the Mode). The recompiler and the interpreter give the same bits in each (`dcrun --lean-float`,
`--fast-gpu`, `--fast-shading`).
Fast also runs the tile accelerator, and the walk that makes a render's polygons, on a thread of their
own (`src/holly/ta-thread.inc`, `dcrun --ta-thread`). Whatever reads their results waits for them, so a
game plays the same every time; only the accelerator's error interrupts come later, and a game that reads
its lists from video RAM as they are made may find them unfinished.
With the OpenGL renderer's thread, the core shows each picture a frame late while the frontend goes fast
forward, or while the device can't keep up with the console, so that the emulation doesn't wait for a
picture to be drawn (`gpuSetShowLater()`). At full speed, and with run-ahead, pictures come at once.
System: Performance: One Frame Late makes that always or never. Frame Skip, off at first, leaves out the
drawing of pictures (`dcSetFrameSkip()`): a set number after each one shown, or on Auto up to two while
sound is about to run short. The console runs the same with either. A picture is never left out with
run-ahead, when it's drawn to a texture, or for a while after a state is loaded or when a game keeps
reading them back from the GPU (`dcrun --frame-skip`).
Turbo is Fast with the AICA's effects, its DSP's echo and reverb, left out (`dcSetSoundEffects()`,
`dcrun --no-effects`), for a device that can't keep up.
The sound side has a thread too (`src/aica/aica-thread.inc`), which the CPU waits for whenever it
reaches the AICA: its sound is the same sample for sample.

Some of arqGBA's mechanisms have nothing to do on the Dreamcast and are left out:

- The cartridge's wait states, the prefetch buffer and the times they need (`jit-tiny.h`'s timing
  routines): an SH-4 instruction's time here is its own clocks, which compiled code adds as one number.
- The warm list (cartridge blocks compiled ahead from an earlier run): a disc's program is loaded into
  RAM, where its code can change.
- The cheat cartridge's hook block, the prefetched words after a block (`CODE_MAP_TAIL`) and the opcodes a
  store leaves stale in the prefetch: the SH-4 has no cheat cartridge, and its fetches aren't seen.
- Patchable and polymorphic instructions (an ARM instruction whose constant or shape a game rewrites):
  arqGBA has them only for ARM code. A rewritten SH-4 word recompiles its block.
- Events deferred to the end of an instruction (`jitDeferred`): the SH-4's events come between
  instructions.
- The routines for ARM's shifts by a register and its multiplies' carry: SHAD and SHLD set no flag, and
  the SH-4's multiplies none.

## The GPU renderer

`src/gpu/` draws the PowerVR2's renders on the GPU with Arqulators' `gfx/`, on Vulkan or on GL 3.3 and
GLES 3.0, at 1 to 8 times the console's resolution. The machine hands it each render as a scene, every
tile's polygons once and set up by the software renderer's own code, and its shaders shade each pixel
as the software renderer does. The opaque modifier volumes go through the stencil buffer, and the
translucent polygons that the hardware would sort are drawn in two steps: first the pixels that let
nothing through, which the depth buffer sorts, then the see-through ones, a polygon at a time from the
back. A render into the frame buffer is kept on the GPU and shown when the video output reads that frame
buffer; a render to a texture is read back into video RAM, where the textures it makes come from.
Textures are made from video RAM as it stores them and made again when that video RAM is written.
Its renders match the software renderer's pixel for pixel; the picture shown differs on purpose: it
keeps 8 bits a channel where the console writes 16-bit pixels, it skips the scaler's vertical filter
that softens interlaced flicker (SCALER_CTL above 0x400 with Y_COEFF), and a picture stretched to PAL's
height is interpolated where the console repeats lines. `docs/PLAN.md` lists what isn't in yet.

In the libretro core, Video: Renderer picks Auto (the default: the GPU, with whatever the frontend
draws with), Software, Vulkan or OpenGL, and Resolution the scale; both apply when a game next
starts. On OpenGL the renderer draws on a thread and context of its own, sharing the frontend's,
unless System: Performance: OpenGL Renderer Thread is Off or the frontend's EGL can't share; `gpu.c`
gives it each render as a job with copies of what it needs, so the picture is the same either way.
Under a frontend that gives no context, or takes the request and never makes one, the core opens an EGL
context of its own on another thread and reads each picture back, at 1x. The frontend then gets plain
pixels. On a device that falls behind, they come a frame late. Without a GPU the software renderer draws.
`dcrun --gpu vulkan` (or `gl`, on an EGL context with no window) draws with it headless, and
`--scale n` sets the scale; `--shot` then saves the GPU's picture. CMake builds it with
`-DARQ_DC_GPU=ON`, the default; it needs a C++ compiler for `gfx/`.

## The BIOS

The core reads `dc/dc_boot.bin` (the Dreamcast's 2 MB boot ROM) and `dc/dc_flash.bin` (its 128 KB flash)
from the frontend's system folder (on ROCKNIX `/storage/roms/bios`), or the
same names in the system folder itself when they aren't in its `dc` folder. What the console then writes to the flash
(its settings: the date, the language, the sound) is kept in the saves folder, `arqDC/dc_flash.bin`,
and read from there in place of the system folder's from then on; the system folder's file is never
written. The console's clock follows the host's, and the BIOS asks for the date when that is far from
the date last set (measured: 20 days after it, nothing; 24 days after, it saves the clock's date as the
new one; 30 days after, it asks), so the real date set once holds while the core is started now and
then. dcrun reads the same two files from the folder it is given, or the flash from `--flash <file>`,
which it writes back when the console has changed it:

Both are optional. Without `dc_boot.bin` arqDC uses a boot ROM of its own (`src/bios`), with a new flash: it
shows its own logo while the disc is read, starts it, and answers the services games call, the font among
them. With no disc, or when a game goes back to it, it shows a menu of its own: it starts the disc, shows the
VMUs' files with their icons, copies and deletes them (but doesn't copy VMU games), and sets the language and
the sound. The date is the host's. Its characters are drawn from Noto Sans Mono CJK JP and the symbols for a
VMU's screen mostly from Noto Color Emoji, so they look a little different from the console's. A `dc_boot.bin`
is always used when there is one, and is still what games run most faithfully with. `tools/mkbios.sh` builds
the ROM (it needs an SH-4 compiler) and `tools/mkfont.py` the font (Pillow and the fonts' files); both results
are kept in `src/bios`, so building arqDC needs neither.

The console's region and TV standard are in the flash too. A console starts only the discs made for its
region (the disc's IP.BIN says which), and shows its standard's video. The core's System options set
them: Region's Auto keeps the flash's region when the disc is made for it, and otherwise takes one the
disc is made for (the USA first, then Japan, then Europe); TV Standard's Auto takes the region's (PAL
for Europe, NTSC for the others). They go into the running machine's flash alone: the files keep their
own. The frontend paces by the rate the video timing runs at (59.94 or 50 fields a second), told again
when a game changes it. dcrun takes `--region` (auto, japan, usa or europe) and `--tv` (auto, ntsc or
pal) the same way.

```sh
build/dcrun --bios <folder> --frames 60 --trace 100 --shot picture.ppm
build/dcrun --bios <folder> --disc <image> --frames 1500 --packets --press right@620 --press a@730
build/gdinfo <image> --sector 45150
```

A frame is a field of the video timing the BIOS sets (50 or 60 a second). `--disc` puts an image in the
drive, `--packets` shows each packet command the drive takes, `--press button@frame` holds a button
for 6 frames (the BIOS's date screen wants the cursor moved to its Select and A), `--clock now` sets
the AICA's clock to the host's time (or `--clock <seconds since 1950>`), `--flash <file>` keeps the
flash in a file of its own, `--wav <file>` records the sound, and `--aica-writes <n>` shows the first n
writes to the AICA's registers.

## Save states

The core saves and loads states, so the frontend's run-ahead, rewind and netplay work. A state is the
whole machine as it stands (and the on-screen keyboard), 28,969,176 bytes: the CPU, Holly with the video RAM, the AICA with its RAM,
the drive, the Maple devices with the VMUs, the RAM and the flash. The VMUs and the flash are in it
because the game's RAM holds what it read from them, so loading a state also takes back what was saved
since (a VMU every game shares included), in the sockets that hold a VMU then and now; the other VMUs'
files are left as they are. A state loads into a build of the same layout (its tag says
which). States from before the on-screen
keyboard load too, with it closed. Loading one keeps the recompiler's code and the GPU's textures for what didn't change, so
run-ahead costs little more than its second frame (on the desktop, 2.9 ms to save and 4.2 ms to load),
and gives the same frames as running without it (checked over 1200 frames: RAM and pictures, both
renderers, the recompiler and the interpreter).

A picture drawn by the GPU is only there until the game reads it, so an ordinary save reads it back into
the state, for the screen to be right when the state is loaded later. That can take longer than a frame,
so run-ahead's and netplay's states go without. So do rewind's: states that keep coming, each within 60
frames of the last, are saved without it from the third on. A state saved by hand while rewind is on may
then show a wrong picture after loading, until the game draws its next one; nothing else in it differs.

dcrun saves a state with `--state-save frame:file`, starts from one with `--state-load file`, runs as
run-ahead does with `--runahead`, and with `--save-every n` saves one every n frames and drops it.

## Cheats

The frontend's cheats write to the RAM before every frame (not into states: the frontend gives them again).
A code is pairs of hex numbers, an address and a value. The address's top byte gives the size, as in the
cheat devices' plain codes: `00` a byte, `01` a halfword, `02` a word, at the RAM offset in the low 24
bits (`02123456 0000270F`); a RAM address (`8C123456 0000270F`) writes a word, and `8C123456:0F` is sized
by the value's digits. A cheat device's encrypted codes and conditional codes aren't taken. A write over
code the recompiler built drops that code, as a store by the CPU does.

## Controllers and VMUs

Each port's device is chosen in the frontend's controls (port A has a controller to start with). A
RetroPad stands in for the pads, sticks and wheels, its buttons where they sit on the Dreamcast's
controller (the bottom face button is A, the right B, the left X, the top Y):

| Device | What the RetroPad does |
| --- | --- |
| Controller | the face buttons and Start, the D-pad, L2 and R2 the triggers, the left stick the stick |
| Arcade Stick | A, B and C the bottom face button, the right one and R; X, Y and Z the left, the top and L; the D-pad or left stick the stick |
| Twin Stick | the left lever the D-pad or left stick, the right lever the right stick; the face buttons, Start, and Select for D |
| Racing Controller | the wheel the left stick, its levers R2 and L2; A, B, Start, and the D-pad's up and down |
| Racing Controller with Pedals | as above, the accelerator and brake R2 and L2 and the levers R and L |
| Fishing Controller | the stick the left stick (or the D-pad), the reel R2, the tilt sensor the right stick and L2 |
| Light Gun | the frontend's light gun: the trigger, Aux A the other button, Start, the D-pad; a reload shoots off the screen |
| Mouse | the frontend's mouse: its left, right and wheel buttons and its wheel |
| Keyboard | the frontend's keyboard, as the US 104-key keyboard (the Windows keys are S1 and S2, Menu is S3), and the on-screen one |

With a keyboard in any port, Select on the RetroPad in port A opens one over the picture (L3 when port A has
the twin stick, whose D is Select), and closes it again. Each stick moves over its half of the keys and L2
and R2 type, or the D-pad and A do; Y holds a key down (Shift, say) until it's pressed again, X deletes,
Start enters, and L and R change between the keys and the number pad. A touch screen's keys can be touched.
Two quick taps on Shift, Ctrl or Alt hold it too.
Two-Thumb Typing's Buttons is for a controller without sticks: the D-pad moves over the left half and the
face buttons over the right, and L and R type. While it's open the pad types only: port A's controller, and
any light gun and mouse, are at rest. R3, or a touch on the arrow in its corner, moves it to the other end
of the picture. Keyboard Typing Buttons says which pair types, L and R or L2 and R2; Keyboard Opacity says
how much of the picture the keys hide (10% to 100%, 50% unless changed), and Keyboard Position where it
opens, at the bottom or the top. On-Screen Keyboard (Input) turns it off.

The core's options (Input) put a VMU, a vibration pack or nothing in each device's sockets: a VMU in the
first and a vibration pack in the second to start with. A VMU is kept in the saves folder as
`arqDC/vmu_A1.bin` (port A, socket 1) to `vmu_D2.bin`, the flash's 128 KB as the console reads it, and is
formatted as a new one when there is no file (a file that isn't a VMU's is kept beside it, as `.kept`);
Media and Saves can give each game a set of its own. A device changed while a game runs is taken out, and
the next one goes in a second later, so that the game notices.

Up to version 1.1 every socket got what Port A Socket 1 was set to, so the second sockets held a VMU too.
They now hold a Vibration Pack unless told otherwise. If a game's saves seem to be missing, they may be on
the second VMU: set **Port A Socket 2** (in Input) to **VMU** to see them. Their file is kept either way.

The Video options have the cable (Composite, RGB or VGA) and the VMU's screen: port A's first VMU's, in a
corner of the picture or beside it.

dcrun takes the same devices: `--device B=gun` (controller, arcade, twin, racing, pedals, fishing, gun,
mouse, keyboard or none), `--socket A1=vmu` (vmu, pack or empty; dcrun's sockets are empty unless told),
`--vmu A1=file` to keep a VMU in a file, and `--lcd` to show port A's VMU's screen at the end.

## Licenses

arqDC is GPL-2.0-or-later (`LICENSE`). No other emulator's code is in it: Flycast is read for notes
(`docs/notes/flycast.md`), and the code is written from the manuals and those notes. The PowerVR2 (its
registers, the tile accelerator and the renderer) follows Sega's "Dreamcast/Dev.Box System
Architecture" manual (segaretro.org), as do Holly's system block's registers (§8.4.1), and the GD-ROM
drive Sega's "GD-ROM Protocol SPI (Sega Packet Interface) Specifications" (segaretro.org). How the
system block is used comes from KallistiOS's drivers (BSD-3-Clause) and the community's notes, with
Flycast and MAME read as places to look; the
AICA from Sega's AICA manual (`tests/README.md`) and KallistiOS's sound drivers. One exception is
`src/sh4/sh4fipr.h`, the values of FIPR, FTRV, FSCA and FSRRA, which follows Stefanos Kornilios Mitsis
Poiitidis's bit-exact models of the chip (`sh4_fpu_approx.h`, https://gist.github.com/skmp/4bd7b38149fc455978b5104201573236) and is MIT,
under their notice (in the file). `src/bios/font.inc`, the font of arqDC's own boot ROM, is made from Noto Sans
Mono CJK JP, Noto Color Emoji and Noto Music, and stays under the SIL Open Font License 1.1
(`src/bios/font-OFL.txt`). The Arqulators submodule is
GPL-2.0-or-later, with the licenses of its own third-party parts in its `LICENSES` folder. The
SingleStepTests set the tests use is MIT and is not part of this repository.

# What the standalone app (Arqulators' app/) is for this core: its names, Android package, look and the
# games it opens. CMake writes them into app-info.h for the C code.
set(APP_ID arq_dc)
set(APP_NAME arqDC)
set(APP_WORDMARK ARQDC)
set(APP_ACCENT Cyan)
set(APP_JAVA_PACKAGE org.arq_dc.app)
set(APP_JAVA_CLASS Arq_dc)
# Its version, and how it's built: the CMake option that turns it on, and its target.
set(APP_VERSION 1.2)
set(APP_BUILD_OPTION ARQ_DC_APP)
set(APP_BUILD_TARGET arq_dc-app)
# For the desktop: what it is, and the files it opens.
set(APP_COMMENT "Sega Dreamcast emulator")
set(APP_MIME application/x-chd application/x-cue application/zip application/x-7z-compressed)
# The console's screen: the window is a multiple of it before a game says its own.
set(APP_WINDOW 640 480)
# The game list's files (archives too), and what's looked for inside an archive.
set(APP_EXTENSIONS chd gdi cdi cue iso ccd mds ecm m3u zip 7z)
set(APP_ARCHIVED gdi cdi cue)
# The systems: each one's key (its folder setting is <key>_folder), name, and the folder names it's
# found by in the Games folder (its key and these, any case).
set(APP_SYSTEMS dreamcast)
set(APP_SYSTEM_dreamcast "Dreamcast" dc segadreamcast "sega dreamcast")
# The keyboard's default keys, as SDL names them (NONE for none), in libretro's order: B, Y, Select,
# Start, Up, Down, Left, Right, A, X, L, R, L2, R2, L3, R3, then the left stick's up, down, left and
# right and the right stick's. APP_BUTTON_NAMES names them in the menus, and APP_BUTTON_ORDER lists
# the buttons by libretro's numbers.
set(APP_KEYS Z A BACKSPACE RETURN UP DOWN LEFT RIGHT X S Q W 1 2 NONE NONE NONE NONE NONE NONE NONE NONE NONE NONE)
# The controller's A, B, X, Y, triggers and Start; the arcade stick's C, Z and D on L, R and Select.
set(APP_BUTTON_NAMES A X D Start "D-Pad Up" "D-Pad Down" "D-Pad Left" "D-Pad Right" B Y Z C "L Trigger" "R Trigger" L3 R3
	"Left Stick Up" "Left Stick Down" "Left Stick Left" "Left Stick Right" "Right Stick Up" "Right Stick Down" "Right Stick Left" "Right Stick Right")
# A, B, X, Y, the triggers, Start, the D-pad, then the arcade stick's C, Z and D.
set(APP_BUTTON_ORDER 0 8 1 9 12 13 3 4 5 6 7 11 10 2)
# Help texts that name the console's buttons and what the app draws over its picture.
set(APP_HELP_SWAP "Off: the bottom button is A and the right one B. On: they swap, and X and Y.")

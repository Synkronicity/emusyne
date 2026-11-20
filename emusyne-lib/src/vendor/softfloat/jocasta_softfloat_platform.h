/* jocasta_gen note (mirrors the m68k-ssts-010-020-musashi-plan / m68kfpu.c vendoring
 * approach): Berkeley SoftFloat release 2b (as vendored by Musashi, see
 * ~/dev/musashi_ssts/softfloat/) assumes its includer (originally Musashi's m68kcpu.h)
 * has already typedef'd the base fixed-width integer types (uint8/sint8/../uint64/sint64)
 * and defined the INLINE macro before "milieu.h"/"mamesf.h"/"softfloat.h" are included.
 * jocasta vendors softfloat standalone (no Musashi/MAME headers in the tree), so this
 * tiny shim provides those same names -- kept separate from helpers/int.h's u8/i8/... so
 * this directory stays a drop-in, unmodified copy of upstream SoftFloat 2b otherwise (only
 * softfloat.c's own top #include line and the macros/specialize filenames were touched,
 * see the neighboring .h renames).
 */
#pragma once

typedef unsigned char      uint8;
typedef signed   char      sint8;
typedef unsigned short     uint16;
typedef signed   short     sint16;
typedef unsigned int       uint32;
typedef signed   int       sint32;
typedef unsigned long long uint64;
typedef signed   long long sint64;

#define LSB_FIRST
#define INLINE static inline

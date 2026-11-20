#!/bin/sh
set -eu

CC=${CC:-i686-w64-mingw32-clang}
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

"$CC" -Os -Wall -Wextra -Werror -march=i586 -mno-sse -mno-sse2 -mno-mmx \
    -nostdlib -shared \
    -I"$HERE/../../emusyne-lib/src/system/pc" \
    -Wl,--entry,_DllMain@12 -Wl,--subsystem,windows:4.0 \
    -Wl,--image-base,0x20000000 -Wl,--disable-dynamicbase -Wl,--disable-nxcompat \
    -o "$HERE/glide2x.dll" "$HERE/glide2x.c" "$HERE/glide2x.def" -lkernel32

"$CC" -Os -Wall -Wextra -Werror -march=i586 -mno-sse -mno-sse2 -mno-mmx \
    -nostdlib \
    -Wl,--entry,_entry@0 -Wl,--subsystem,windows:4.0 \
    -Wl,--image-base,0x30000000 -Wl,--disable-dynamicbase -Wl,--disable-nxcompat \
    -o "$HERE/glide_probe.exe" "$HERE/glide_probe.c" -lkernel32

"$CC" -Os -Wall -Wextra -Werror -march=i586 -mno-sse -mno-sse2 -mno-mmx \
    -nostdlib \
    -Wl,--entry,_entry@0 -Wl,--subsystem,windows:4.0 \
    -Wl,--image-base,0x31000000 -Wl,--disable-dynamicbase -Wl,--disable-nxcompat \
    -o "$HERE/glide_launch.exe" "$HERE/glide_launch.c" -lkernel32 -luser32

"$CC" -Os -Wall -Wextra -Werror -march=i586 -mno-sse -mno-sse2 -mno-mmx \
    -nostdlib \
    -Wl,--entry,_entry@0 -Wl,--subsystem,windows:4.0 \
    -Wl,--image-base,0x32000000 -Wl,--disable-dynamicbase -Wl,--disable-nxcompat \
    -o "$HERE/dx7_launch.exe" "$HERE/dx7_launch.c" -lkernel32

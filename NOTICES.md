# Third-Party Notices

Emusyne is distributed under the PolyForm Noncommercial License 1.0.0, with an
additional permission for videos, streams and other content, and no license for
machine-learning training (see `LICENSE`).
That license covers Emusyne's own code only. The third-party code below keeps its
original license, and the required copyright and permission notices are kept,
either in the component's own license file or source headers or reproduced below.
Releases before this one were distributed under the MIT License, and stay so.

## Bundled libraries

| Component | Where | License |
|---|---|---|
| MIR (Vladimir Makarov), Emusyne's fork | `emusyne-lib/src/vendor/mir` | MIT (`LICENSE`) |
| mimalloc (Microsoft, Daan Leijen) | `emusyne-lib/vendor/mimalloc` | MIT (`LICENSE`) |
| nanosha256 (oopsio) | `emusyne-gui/vendor/nanosha256`, `emusyne-lib/vendor/nanosha256` | MIT (`LICENSE`) |
| SoftFloat, release 2 (John R. Hauser), as adapted by MAME | `emusyne-lib/src/vendor/softfloat` | SoftFloat's own terms (notice in `softfloat.h`) |
| xxHash (Yann Collet) | `emusyne-lib/src/vendor/xxhash` | BSD 2-Clause (in `xxhash.h`) |
| Dear ImGui (Omar Cornut), Emusyne's fork | `emusyne-gui/vendor/myimgui` | MIT (`LICENSE.txt`); its Japanese glyph ranges in `imgui_draw.cpp` come from lists published under CC BY 4.0 |
| miniaudio (mackron) | `emusyne-gui/vendor/miniaudio` | Public domain (Unlicense) or MIT No Attribution (`LICENSE`) |
| miniz (Rich Geldreich, RAD Game Tools, Valve Software) | `emusyne-gui/vendor/miniz` | MIT (`LICENSE`) |
| mINI (Danijel Durakovic) | `emusyne-gui/vendor/mINI` | MIT (`LICENSE`) |
| libchdr (Romain Tisserand) | `emusyne-gui/vendor/libchdr` | BSD 3-Clause (`LICENSE.txt`) |
| zstd, in libchdr (Meta Platforms, Inc. and affiliates) | `emusyne-gui/vendor/libchdr/deps/zstd-1.5.7` | BSD (below; chosen of its BSD or GPLv2 licenses) |
| LZMA SDK, in libchdr (Igor Pavlov) | `emusyne-gui/vendor/libchdr/deps/lzma-25.01` | Public domain (`LICENSE`) |
| miniz, in libchdr | `emusyne-gui/vendor/libchdr/deps/miniz-3.1.1` | MIT |
| Freeverb (Jezar at Dreampoint), its comb and allpass design and tunings in Symphony's reverb | `emusyne-lib/src/system/xbox/apu/hle_freeverb.h` | Public domain |
| clownresampler (Clownacy) | `emusyne-gui/vendor/clownresampler` | Zero-clause BSD (`LICENCE.txt`) |
| stb_image, stb_image_write (Sean Barrett) | `emusyne-gui/vendor/stb_image.h`, `stb_image_write.h` | Public domain or MIT (end of each file) |
| tinyfiledialogs (Guillaume Vareille) | `emusyne-gui/vendor/tinyfiledialogs` | zlib (in `tinyfiledialogs.h`) |
| Vulkan Memory Allocator (Advanced Micro Devices) | `emusyne-gui/vendor/vma` | MIT (in `vk_mem_alloc.h`) |
| Mesa's Turnip (freedreno's Vulkan driver), in the Android APK | built apart from Emusyne; packaged from `EMUSYNE_ANDROID_TURNIP` | MIT, with the other permissive licenses Mesa's `docs/license.rst` lists |
| nxdk runtime, inside the Xbox dashboard `xboxdash.xbe` | `emusyne-lib/src/system/xbox/dashboard` | MIT; CC0-1.0 (PDCLib); Apache-2.0 with the LLVM exception (compiler-rt builtins) |
| libusb-1.0 (the libusb project), for a real Steel Battalion controller on USB | not in this tree: linked dynamically; a release ships its unmodified shared library (`libusb-1.0.dylib`, `libusb-1.0.dll`) beside the app, or uses the system's | LGPL-2.1-or-later (its `COPYING`, shipped with it). Its source: https://github.com/libusb/libusb; replacing the shared library with another build of it is permitted and works |

Not bundled: the PC's Bochs system and VGA BIOS (LGPL) are downloaded by the user
from the Bochs project when asked for, and never shipped with Emusyne.

## Thanks

Beyond the projects thanked in the README, these were of great help:

- **ares** (https://github.com/ares-emulator/ares): several subsystems were modeled on it (below).
- **mimalloc** (https://github.com/microsoft/mimalloc): the allocator, including the hypervisor (EL1) thread heaps.
- **libchdr** (https://github.com/rtissera/libchdr): CHD disc images for Dreamcast, PS1 and others.
- **nxdk** (https://github.com/XboxDev/nxdk): the built-in Xbox dashboard is built with it.
- **Mesa's Turnip (freedreno)** (https://docs.mesa3d.org/drivers/freedreno.html): the Vulkan driver in the Android build.
- **Bochs** (https://bochs.sourceforge.io): its BIOS is what the PC core downloads.
- **Vulkan Memory Allocator** (https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator): all GPU memory in the Vulkan renderers.

---

## FFmpeg (WMA Pro codebooks)

The XMA decoder's codebooks and band edges in
`emusyne-lib/src/component/audio/xma/xma_tables.cpp` are the WMA Pro format's own
data, taken as data from FFmpeg's `libavcodec/wmaprodata.h`
(https://github.com/FFmpeg/FFmpeg, commit `48f73e9288ad2883b385ba10d1473cc4ab02d67e`),
Copyright (c) 2007 Baptiste Coudurier, Benjamin Larsson, Ulion; (c) 2008-2009 Sascha
Sommer. That file is distributed under the GNU Lesser General Public License, version
2.1 or later, and the tables in `xma_tables.cpp` stay under it
(https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html). No FFmpeg code is used:
the decoder itself (`xma_frame.cpp`) is Emusyne's own, written from the format as
FFmpeg's decoder documents it.

---

## ares

Some subsystems of Emusyne were modeled on **ares**
(https://github.com/ares-emulator/ares), reference commit
`e67f0cefc5e156439528bc7fa73a0af8a7640775` (2026-06-04). ares is distributed
under the ISC license, which permits this use provided the following copyright
and permission notice is retained. The noted subsystems have appropriate
comments:

```
ares

Copyright (c) 2004-2025 ares team, Near et al

Permission to use, copy, modify, and/or distribute this software for any
purpose with or without fee is hereby granted, provided that the above
copyright notice and this permission notice appear in all copies.

THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
```

---

## J-Runner with Extras

The Xbox 360 CPU key's check bits and validity rule in `tools/x360_nand.py`
(`cpu_key_ecd`, `cpu_key_problems`) follow `CalculateCPUKeyECD` and `VerifyKey` in
**J-Runner with Extras** (https://github.com/Octal450/J-Runner-with-Extras,
`J-Runner/Classes/CpuKeyGen.cs`, branch `release` at
`24083e41e95dcdf8c09b8311cc5e595757cd7416`). J-Runner is distributed under the MIT
license, which permits this use provided the following copyright and permission
notice is retained:

```
MIT License

Copyright (c) 2021 Nick Stefanou, Josh Davidson, Mena Azer, and Other J-Runner Developers

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

---

## zstd

libchdr (`emusyne-gui/vendor/libchdr`) carries zstd 1.5.7 (https://github.com/facebook/zstd),
which is offered under a BSD license or the GPLv2. Emusyne uses it under the BSD
license:

```
BSD License

For Zstandard software

Copyright (c) Meta Platforms, Inc. and affiliates. All rights reserved.

Redistribution and use in source and binary forms, with or without modification,
are permitted provided that the following conditions are met:

 * Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.

 * Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

 * Neither the name Facebook, nor Meta, nor the names of its contributors may
   be used to endorse or promote products derived from this software without
   specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

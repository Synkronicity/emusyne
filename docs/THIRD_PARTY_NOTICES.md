# Third-Party Notices

Emusyne is MIT-licensed. It additionally incorporates the following third-party
material under its own license.

## AM64DS (Super Mario 64 DS analog-stick patch)

`emusyne-lib/src/system/nds/nds_sm64_hack.cpp` ports the Super Mario 64 DS analog
patch from LRFLEW's AM64DS Wii U patcher:

- Project: https://github.com/LRFLEW/AM64DS_WiiU
- Copyright (c) LRFLEW
- License: Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)

Specifically, the `GET_ANALOG_BIN` byte array is assembled verbatim from that
project's `arm_asm/get_analog.s`, and the per-region patch addresses
(`PATCH_OFFSETS`) and the patch-table construction reproduce
`installer/ntr_patch.cpp`. These portions are licensed under Apache-2.0; the
surrounding Emusyne integration code is MIT.

No code from the GPL-licensed DeSmuME / AM64DS_DeSmuME project is used.

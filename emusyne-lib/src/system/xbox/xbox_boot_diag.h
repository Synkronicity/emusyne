#pragma once

// XBOX_BOOT_DIAG: the boot harness's captures and counters (emusyne-headless xbox-boot), built
// with the PC lockstep diagnostics.
#ifndef XBOX_BOOT_DIAG
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#define XBOX_BOOT_DIAG 1
#else
#define XBOX_BOOT_DIAG 0
#endif
#endif

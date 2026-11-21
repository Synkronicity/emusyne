#pragma once

#ifndef XBOX_BOOT_DIAG
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#define XBOX_BOOT_DIAG 1
#else
#define XBOX_BOOT_DIAG 0
#endif
#endif

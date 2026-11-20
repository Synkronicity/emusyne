#pragma once
#include <cstdio>

#ifndef DC_DIAG
#define DC_DIAG 0
#endif
#if DC_DIAG
#define DC_DIAGF(...) printf(__VA_ARGS__)
#else
#define DC_DIAGF(...) ((void)0)
#endif

#ifndef DC_PTCOUNT
#define DC_PTCOUNT 0
#endif
#ifndef DC_SH4_PROF
#define DC_SH4_PROF 0
#endif
#ifndef DC_PC_HEARTBEAT
#define DC_PC_HEARTBEAT 0
#endif
#ifndef DC_PROF_DELAY_MS
#define DC_PROF_DELAY_MS 0
#endif
#ifndef DC_FLATCHK
#define DC_FLATCHK 0
#endif
#ifndef DC_FD_COUNT
#define DC_FD_COUNT 0
#endif
#ifndef DC_CF_VERIFY
#define DC_CF_VERIFY 0
#endif

#ifndef DC_SUBSYS_TIMING
#define DC_SUBSYS_TIMING 0
#endif
#ifndef DC_RENDER_DIAG
#define DC_RENDER_DIAG 0
#endif

#ifndef DC_TA_PROF
#define DC_TA_PROF 0
#endif
#ifndef DC_RENDLOG
#define DC_RENDLOG 0
#endif

#ifndef DC_MMU_PROF
#define DC_MMU_PROF 0
#endif
#ifndef DC_HOSTMMU_DIAG
#define DC_HOSTMMU_DIAG 0
#endif

#ifndef DC_DUMPRAM
#define DC_DUMPRAM 0
#endif
#ifndef DC_HASHLOG
#define DC_HASHLOG 0
#endif
#ifndef DC_HASHCHK
#define DC_HASHCHK 0
#endif
#ifndef DC_PRPIN_STATS
#define DC_PRPIN_STATS 0
#endif
#ifndef DC_JIT_STATS
#define DC_JIT_STATS 0
#endif

#ifndef DC_ARM_INS
#define DC_ARM_INS 0
#endif
#ifndef DC_ARM_JIT_STATS
#define DC_ARM_JIT_STATS 0
#endif
#ifndef DC_AICA_TIME
#define DC_AICA_TIME 0
#endif
#ifndef DC_EVCOUNT
#define DC_EVCOUNT 0
#endif
#ifndef DC_DSP_HASH
#define DC_DSP_HASH 0
#endif
#ifndef DC_DSP_NOJIT
#define DC_DSP_NOJIT 0
#endif

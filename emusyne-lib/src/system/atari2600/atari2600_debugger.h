#pragma once

#include "helpers/int.h"
#include "helpers/debugger/debugger.h"

enum A26_DBLOG_CATEGORIES : u32 {
    A26_CAT_UNKNOWN = 0,
    A26_CAT_CPU_INSTRUCTION,
    A26_CAT_CPU_READ,
    A26_CAT_CPU_WRITE,
};

#define dbgloglog(r_cat, r_severity, r_format, ...) if (dbg.dvptr->ids_enabled[r_cat]) dbg.dvptr->add_printf(r_cat, master_clock, r_severity, r_format, __VA_ARGS__);

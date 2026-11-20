//
// Created by . on 6/18/25.
//

#pragma once

#include "helpers/debugger/debugger.h"
#include "helpers/sys_interface.h"

enum TG16_DBLOG_CATEGORIES {
    TG16_CAT_UNKNOWN = 0,
    TG16_CAT_CPU_INSTRUCTION = 1,
    TG16_CAT_CPU_READ,
    TG16_CAT_CPU_WRITE,
    TG16_CAT_CPU_IRQS
};

#define DBG_TG16_CATEGORY_CPU 0
#define DBG_TG16_CATEGORY_VCE 1
#define DBG_TG16_CATEGORY_VDC0 2
#define DBG_TG16_CATEGORY_VDC1 3

enum TG16_EVENTS {
    DBG_TG16_EVENT_IRQ1 = 0,
    DBG_TG16_EVENT_IRQ2,
    DBG_TG16_EVENT_TIQ,
    DBG_TG16_EVENT_HSYNC_UP,
    DBG_TG16_EVENT_VSYNC_UP,
    DBG_TG16_EVENT_WRITE_CRAM,
    DBG_TG16_EVENT_WRITE_VRAM,
    DBG_TG16_EVENT_WRITE_RCR,
    DBG_TG16_EVENT_HIT_RCR,
    DBG_TG16_EVENT_WRITE_XSCROLL,
    DBG_TG16_EVENT_WRITE_YSCROLL,
    DBG_TG16_EVENT_WRITE_VRAM1,
    DBG_TG16_EVENT_WRITE_RCR1,
    DBG_TG16_EVENT_HIT_RCR1,
    DBG_TG16_EVENT_WRITE_XSCROLL1,
    DBG_TG16_EVENT_WRITE_YSCROLL1,
    DBG_TG16_EVENT_MAX
};


#ifdef FOR_DREAMCAST
#define dbgloglog(...)
#else
#define dbgloglog(r_cat, r_severity, r_format, ...) if (this->dbg.dvptr->ids_enabled[r_cat]) dbglog_view_add_printf(this->dbg.dvptr, r_cat, this->clock.master_cycle_count9+this->waitstates.current_transaction, r_severity, r_format, __VA_ARGS__);
#endif

void TG16J_setup_debugger_interface(jsm_system *, debugger_interface *dbgr);


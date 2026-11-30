/*
 * Emusyne - Pure ISO C99/C11 Compatibility Shim for Xemu Symphony MCPX Core
 *
 * Replaces upstream host primitives with self-contained inline C99 helpers
 * under EMUSYNE_SYMPHONY_BUILD.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef EMUSYNE_SYMPHONY_QEMU_SHIM_H
#define EMUSYNE_SYMPHONY_QEMU_SHIM_H

#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "symphony_core_api.h"

#ifndef M_E
#define M_E 2.71828182845904523536
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#if defined(__GNUC__) || defined(__clang__)
#ifndef likely
#define likely(x)   __builtin_expect(!!(x), 1)
#endif
#ifndef unlikely
#define unlikely(x) __builtin_expect(!!(x), 0)
#endif
#else
#ifndef __builtin_expect
#define __builtin_expect(x, c) (x)
#endif
#ifndef likely
#define likely(x)   (x)
#endif
#ifndef unlikely
#define unlikely(x) (x)
#endif
#endif

typedef uint64_t hwaddr;

#ifndef HWADDR_PRIx
#define HWADDR_PRIx PRIx64
#endif

#ifndef TARGET_PAGE_SIZE
#define TARGET_PAGE_SIZE 4096u
#endif

/* --- Bitfield & Math Helpers --- */

static inline int ctz32(uint32_t val)
{
    if (val == 0u) {
        return 32;
    }
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_ctz(val);
#else
    int n = 0;
    while ((val & 1u) == 0u) {
        val >>= 1;
        n++;
    }
    return n;
#endif
}

static inline int ctz64(uint64_t val)
{
    if (val == 0ull) {
        return 64;
    }
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_ctzll(val);
#else
    int n = 0;
    while ((val & 1ull) == 0ull) {
        val >>= 1;
        n++;
    }
    return n;
#endif
}

static inline uint32_t extract32(uint32_t value, int start, int length)
{
    assert(start >= 0 && length > 0 && length <= 32 - start);
    return (value >> start) & (~0u >> (32 - length));
}

static inline uint32_t deposit32(uint32_t value, int start, int length,
                                 uint32_t fieldval)
{
    uint32_t mask;
    assert(start >= 0 && length > 0 && length <= 32 - start);
    mask = (~0u >> (32 - length)) << start;
    return (value & ~mask) | ((fieldval << start) & mask);
}

#ifndef GET_MASK
#define GET_MASK(v, mask) (((v) & (mask)) >> ctz32(mask))
#endif

#ifndef SET_MASK
#define SET_MASK(v, mask, val)                                   \
    do {                                                         \
        (v) &= ~(mask);                                          \
        (v) |= (((uint32_t)(val)) << ctz32(mask)) & (mask);      \
    } while (0)
#endif

#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif

#ifndef MAX
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#endif

#ifndef DIV_ROUND_UP
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#endif

#ifndef container_of
#define container_of(ptr, type, member) \
    ((type *)((char *)(ptr) - offsetof(type, member)))
#endif

/* --- Endian & Unaligned Memory Access Helpers --- */

static inline uint16_t symphony_bswap16(uint16_t x)
{
    return (uint16_t)((x >> 8) | (x << 8));
}

static inline uint32_t symphony_bswap32(uint32_t x)
{
    return ((x & 0x000000FFu) << 24) |
           ((x & 0x0000FF00u) << 8)  |
           ((x & 0x00FF0000u) >> 8)  |
           ((x & 0xFF000000u) >> 24);
}

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
static inline uint16_t le16_to_cpu(uint16_t v) { return symphony_bswap16(v); }
static inline uint32_t le32_to_cpu(uint32_t v) { return symphony_bswap32(v); }
static inline uint16_t cpu_to_le16(uint16_t v) { return symphony_bswap16(v); }
static inline uint32_t cpu_to_le32(uint32_t v) { return symphony_bswap32(v); }
#else
static inline uint16_t le16_to_cpu(uint16_t v) { return v; }
static inline uint32_t le32_to_cpu(uint32_t v) { return v; }
static inline uint16_t cpu_to_le16(uint16_t v) { return v; }
static inline uint32_t cpu_to_le32(uint32_t v) { return v; }
#endif

static inline uint16_t lduw_le_p(const void *ptr)
{
    uint16_t v;
    memcpy(&v, ptr, sizeof(v));
    return le16_to_cpu(v);
}

static inline uint32_t ldl_le_p(const void *ptr)
{
    uint32_t v;
    memcpy(&v, ptr, sizeof(v));
    return le32_to_cpu(v);
}

static inline void stw_le_p(void *ptr, uint16_t v)
{
    uint16_t le = cpu_to_le16(v);
    memcpy(ptr, &le, sizeof(le));
}

static inline void stl_le_p(void *ptr, uint32_t v)
{
    uint32_t le = cpu_to_le32(v);
    memcpy(ptr, &le, sizeof(le));
}

/* --- Heap Allocation Shims (Init / Teardown Only) --- */

static inline void *g_malloc(size_t n_bytes)
{
    return malloc(n_bytes ? n_bytes : 1u);
}

static inline void *g_malloc0(size_t n_bytes)
{
    return calloc(1u, n_bytes ? n_bytes : 1u);
}

static inline void *g_malloc0_n(size_t n_blocks, size_t n_block_bytes)
{
    if (n_blocks == 0u || n_block_bytes == 0u) {
        return calloc(1u, 1u);
    }
    return calloc(n_blocks, n_block_bytes);
}

static inline void *g_realloc(void *mem, size_t n_bytes)
{
    return realloc(mem, n_bytes ? n_bytes : 1u);
}

static inline void g_free(void *mem)
{
    free(mem);
}

#define g_new0(struct_type, n_structs) \
    ((struct_type *)g_malloc0_n((size_t)(n_structs), sizeof(struct_type)))

/* --- Single-Threaded Atomic & Lock Stubs (Externally Serialized by apu_lock) --- */

#define qatomic_read(ptr)     (*(ptr))
#define qatomic_set(ptr, val) do { *(ptr) = (val); } while (0)
#define qatomic_or(ptr, val)  do { *(ptr) |= (val); } while (0)
#define qatomic_and(ptr, val) do { *(ptr) &= (val); } while (0)

typedef struct QemuMutex  { int unused; } QemuMutex;
typedef struct QemuCond   { int unused; } QemuCond;
typedef struct QemuEvent  { int unused; } QemuEvent;
typedef struct QemuThread { int unused; } QemuThread;

static inline void qemu_mutex_init(QemuMutex *m)    { (void)m; }
static inline void qemu_mutex_destroy(QemuMutex *m) { (void)m; }
static inline void qemu_mutex_lock(QemuMutex *m)    { (void)m; }
static inline void qemu_mutex_unlock(QemuMutex *m)  { (void)m; }

static inline void qemu_cond_init(QemuCond *c)                    { (void)c; }
static inline void qemu_cond_destroy(QemuCond *c)                 { (void)c; }
static inline void qemu_cond_signal(QemuCond *c)                  { (void)c; }
static inline void qemu_cond_broadcast(QemuCond *c)               { (void)c; }
static inline void qemu_cond_wait(QemuCond *c, QemuMutex *m)      { (void)c; (void)m; }

static inline void qemu_event_init(QemuEvent *ev, bool init)      { (void)ev; (void)init; }
static inline void qemu_event_destroy(QemuEvent *ev)              { (void)ev; }
static inline void qemu_event_set(QemuEvent *ev)                  { (void)ev; }
static inline void qemu_event_reset(QemuEvent *ev)                { (void)ev; }
static inline void qemu_event_wait(QemuEvent *ev)                 { (void)ev; }

/* --- Host-Agnostic Guest RAM DMA Helpers --- */

static inline bool symphony_dma_read(const SymphonyHostBus *bus,
                                     hwaddr phys_addr,
                                     void *dst,
                                     size_t len)
{
    if (len == 0u) {
        return true;
    }
    if (!dst) {
        return false;
    }
    if (!bus || !bus->ram_read ||
        phys_addr > (hwaddr)bus->ram_size ||
        len > (size_t)((hwaddr)bus->ram_size - phys_addr)) {
        memset(dst, 0, len);
        return false;
    }
    if (!bus->ram_read(bus->opaque, (uint32_t)phys_addr, dst, (uint32_t)len)) {
        memset(dst, 0, len);
        return false;
    }
    return true;
}

static inline bool symphony_dma_write(const SymphonyHostBus *bus,
                                      hwaddr phys_addr,
                                      const void *src,
                                      size_t len)
{
    if (len == 0u) {
        return true;
    }
    if (!src || !bus || !bus->ram_write ||
        phys_addr > (hwaddr)bus->ram_size ||
        len > (size_t)((hwaddr)bus->ram_size - phys_addr)) {
        return false;
    }
    return bus->ram_write(bus->opaque, (uint32_t)phys_addr, src, (uint32_t)len);
}

static inline uint8_t symphony_ldub_phys(const SymphonyHostBus *bus, hwaddr addr)
{
    uint8_t v = 0u;
    symphony_dma_read(bus, addr, &v, sizeof(v));
    return v;
}

static inline uint16_t symphony_lduw_le_phys(const SymphonyHostBus *bus, hwaddr addr)
{
    uint8_t buf[2];
    symphony_dma_read(bus, addr, buf, sizeof(buf));
    return lduw_le_p(buf);
}

static inline uint32_t symphony_ldl_le_phys(const SymphonyHostBus *bus, hwaddr addr)
{
    uint8_t buf[4];
    symphony_dma_read(bus, addr, buf, sizeof(buf));
    return ldl_le_p(buf);
}

static inline void symphony_stb_phys(const SymphonyHostBus *bus, hwaddr addr, uint8_t val)
{
    symphony_dma_write(bus, addr, &val, sizeof(val));
}

static inline void symphony_stl_le_phys(const SymphonyHostBus *bus, hwaddr addr, uint32_t val)
{
    uint8_t buf[4];
    stl_le_p(buf, val);
    symphony_dma_write(bus, addr, buf, sizeof(buf));
}

/* --- Rate-Limited Diagnostics & QEMU Trace No-Ops --- */

#define SYMPHONY_LOG_LIMIT 32u

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 4)))
#endif
static inline void symphony_log_impl(uint32_t *counter, const char *site, const char *fmt, ...)
{
    if (*counter >= SYMPHONY_LOG_LIMIT) {
        return;
    }
    (*counter)++;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[symphony] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    if (*counter == SYMPHONY_LOG_LIMIT) {
        fprintf(stderr, "[symphony] (further messages from %s suppressed)\n", site);
    }
}

#define SYMPHONY_LOG(...)                                                \
    do {                                                                 \
        static uint32_t symphony_log_count_ = 0u;                        \
        symphony_log_impl(&symphony_log_count_, __func__, __VA_ARGS__);  \
    } while (0)

#ifndef error_report
#define error_report(...) SYMPHONY_LOG(__VA_ARGS__)
#endif

#ifndef DPRINTF
#ifdef DEBUG_MCPX
#define DPRINTF(...) fprintf(stderr, __VA_ARGS__)
#else
#define DPRINTF(...) do { } while (0)
#endif
#endif

#define TRACE_DSP56K_EXECUTE_INSTRUCTION_DISASM 0
#define trace_event_get_state(id) (0)

#define trace_mcpx_apu_method(m, d) \
    do { (void)(m); (void)(d); } while (0)
#define trace_mcpx_apu_reg_read(a, s, v, n) \
    do { (void)(a); (void)(s); (void)(v); (void)(n); } while (0)
#define trace_mcpx_apu_reg_write(a, s, v, n) \
    do { (void)(a); (void)(s); (void)(v); (void)(n); } while (0)
#define trace_dsp_read_peripheral(a, v) \
    do { (void)(a); (void)(v); } while (0)
#define trace_dsp_write_peripheral(a, v, n) \
    do { (void)(a); (void)(v); (void)(n); } while (0)
#define trace_dsp56k_execute_instruction(p, i) \
    do { (void)(p); (void)(i); } while (0)
#define trace_dsp56k_execute_instruction_disasm(s) \
    do { (void)(s); } while (0)

#endif /* EMUSYNE_SYMPHONY_QEMU_SHIM_H */

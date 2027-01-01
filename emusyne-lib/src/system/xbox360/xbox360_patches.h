#pragma once
// Every change the emulator makes to the guest's own code or data: the one list to look at when
// the firmware changes. Each is matched on the words it expects, so another build of the kernel or
// hypervisor (a newer dashboard's, another console's) is left alone, and then the patch says so: a
// patch that never applies on a new firmware is one to find again there. Each was the owner's
// decision, made where a real console's answer needs a secret or a chip no source gives; the notes
// keep the same list (X360_BRINGUP.md, "Guest patches").
//
// Applied once a millisecond (core::apply_guest_patches), in this order, each once.
#include <span>
#include <utility>
#include <vector>

#include "component/cpu/ppc/ppc.h"
#include "helpers/int.h"

namespace XBOX360 {

struct guest_patch {
    const char *name;      // a short name, as the notes' table has it
    const char *component; // report_unmodelled's component
    const char *report;    // what it reports when it applies
    // (physical address, word): every one must hold, then each write is made.
    std::vector<std::pair<u32, u32>> expect, write;
    // The writes are code: the cached interpreter's blocks and the host layer's code on those pages
    // are dropped.
    bool code{};
    // The addresses are guest virtual ones, translated through the page table as the guest's code sees
    // them when the patch is tried (XAM's: its pages are placed where the loader finds room, so their
    // physical addresses are no fixed fact). Tried only once every address translates.
    bool virtual_addresses{};
};

const std::vector<guest_patch> &guest_patches();

// The emulator's own calls in guest code (PPC::HOST_CALL): a guest patch puts `hostcall n` over a
// function's first instruction, and the machine runs the function natively (core::run_host_call),
// returning to its caller. Not a change in what the guest computes: each gives every byte the
// guest's own code would leave (its stack below r1 and its volatile registers aside), only
// faster. Each displaces an `mflr r12` (HOST_CALL_DISPLACED); where the machine cannot run the
// call (its bytes not all RAM), that instruction runs and the guest's own code goes on.
enum class native_call : u32 {
    none,
    // The hypervisor's XeCryptShaUpdate(state, bytes, count) and its block transform (h, block).
    // Its hashes of images and their pages ran single-stepped (its keyed addresses leave the
    // cached interpreter): ~10 s of a game's launch.
    sha_update,
    sha_transform,
    // The kernel's KeDelayExecutionThread(mode, alertable, interval): a zero-length delay (Sleep(0), a
    // yield) that the thread repeats within a millisecond, in real time, first waits XBOX360_YIELD_US
    // on the host (an interrupt ends it); then the guest's own code runs, the displaced mflr first.
    // A game that waits on another thread's work by yielding in a loop spun a host core at full
    // speed through the kernel's dispatcher (Mirror's Edge's main thread, 2026-12-12).
    delay_yield,
    // D3D's wait for the GPU (statically linked into each title, found by pattern: d3d_gpu_wait_at),
    // over the `or 2,2,2` (thread priority medium) that ends its polite spin: the thread parks until
    // any event (core::park: an interrupt, an end of interrupt, a GPU write the CPU can see) or the
    // park's limit, then runs the displaced hint and the wait's own checks.
    gpu_wait_park,
    // The 17559 kernel's halt of every processor (0x8006A8B0: each raises itself to 7Ch and spins for
    // ever, HalHaltSystem-like): the thread that asks and why reported (its registers and back chain),
    // then the displaced lis. Real time only. Seen ending Deus Ex runs, at boot and at a level load.
    halt_all,
    // The kernel's NtYieldExecution (SwitchToThread): in real time, from the sixteenth this thread makes with less than a
    // millisecond between them, each first waits XBOX360_YIELD_NOW_US on the host (an interrupt ends it); then the
    // kernel's own code runs, the displaced mflr first. (The first fifteen as they are: a yield or two while another
    // thread holds a lock must not cost the wait.) A loop that waits for a time by reading the time base and yielding (Fable II's main thread
    // between its ticks: three fifths of that thread) has no word to park on, and what it stores each round is read by
    // others (its share of the tick gone by), so it is slowed, not stopped. With three host threads the wait is a park:
    // the thread's turns pass it by, its core's host thread running its sibling or asleep (core::free_turn).
    yield_now,
    // The 17559 XAM's XamLoaderGetLaunchData, where the dashboard first asks what it was started for: a title on the
    // hard drive is started there, by XAM's own call (core::start_title_call, xbox360_start_title.cpp). Then the
    // displaced mflr and XAM's own code.
    start_title,
    // The 17559 XAM's XamNotifyCreateListener, which every title and the dashboard call as they start: where the hard drive
    // has fewer than three profiles, the missing ones are made there, by XAM's own code
    // (core::make_profiles_call, xbox360_profiles.cpp). Then the displaced mflr and XAM's own code.
    make_profiles,
};
// The 17559 XAM's XamLoaderGetLaunchData(buffer, bytes) (export 1A8h), XamContentLaunchImageFromFileInternal(package's path,
// image) (257h), XamUserGetSigninState(user) (0 signed out, 1 in, 2 in to Live) and RtlSleep(ms, alertable).
constexpr u32 XAM_GET_LAUNCH_DATA = 0x816a0430, XAM_LAUNCH_IMAGE_FROM_FILE = 0x816f0108, XAM_USER_GET_SIGNIN_STATE = 0x816dd118,
              XAM_RTL_SLEEP = 0x81721b90;
// Its XamNotifyCreateListener(areas, largest version) (28Ah), and what its XamProfileCreate (230h) ends in, on a thread of its own, once it has
// an XUID and a drive: (device, XUID, account, a new one rather than that there) writes the profile's package.
// And its own sign-in of the default profile, the one the console's settings name: (by those settings, 0, 0).
constexpr u32 XAM_NOTIFY_CREATE_LISTENER = 0x816a9378, XAM_WRITE_NEW_PROFILE = 0x81686d78, XAM_SIGN_IN_DEFAULT = 0x816dd308;
// Spin barriers: hostcall BARRIER_CALL_BASE + n over the `std` with which the thread that finds every byte of a doubleword
// set clears it for the others, each spinning until it reads 0 (statically linked into titles and the system's own code,
// found by pattern: spin_barrier_clear_at). A Xenon core's two threads run side by side, so the one spinning always sees
// the 0. Taking turns on one host thread (core_mode), the clearing thread could go on, meet the barrier again and set its
// byte in one turn: the other never saw the 0, or cleared the byte just set, and both then waited for ever (Crackdown's two
// audio threads, 3 starts in 10, its other threads starved under them). The call waits until the thread's sibling, where its
// byte is set, stands in the loop on the same doubleword, clears it, and has the sibling read the 0 there and then: out of
// the loop, at the return.
constexpr u32 BARRIER_CALL_BASE = 0x110000;
// The poll park's host calls (core::poll_call): hostcall POLL_CALL_BASE + n over site n's load, found at
// run time by the yield that precedes it (core::poll_find), each site's displaced word kept with it.
constexpr u32 POLL_CALL_BASE = 0x100000;
constexpr u32 POLL_SITES = 256;
// (0x120000-0x12003f: the waiting loops' parks, WAIT_CALL_BASE in xbox360_wait_loop.h.)
// The `or 2,2,2` the GPU wait's park displaces.
constexpr u32 GPU_WAIT_PARK_DISPLACED = 0x7c421378;
// The halt report's displaced first word: lis r11,-0x7ff9 (17559 0x8006A8B0).
constexpr u32 HALT_ALL_DISPLACED = 0x3d608007;
// Whether the word at ram + at is the `or 2,2,2` ending the polite spin of D3D's wait for the GPU,
// as two titles' D3D (Mirror's Edge 0x827FF614, Deus Ex: Human Revolution 0x821AE38C) have it: the
// spin's backward branch before it; after it the device's lost flag (lbz, rlwinm. bit 30, bne), its
// pointer to the GPU's read pointer writeback (lwz r11,d(r29)), the thread's time (r13 + 0x100, +0x58),
// the read pointer against the last seen. `bytes`: the RAM's size.
bool d3d_gpu_wait_at(const u8 *ram, u64 at, u64 bytes);
// Whether the word at ram + at is a spin barrier's clearing store: `li rX,0; std rX,d(rB); blr` right after the loop
// `or 31,31,31; ld rY,d(rB); cmpdi rY,0; bne back; blr` on the same doubleword.
// `loop`: how far before it the loop begins (bytes).
bool spin_barrier_clear_at(const u8 *ram, u64 at, u64 bytes, u32 &loop);
constexpr u32 HOST_CALL_DISPLACED = 0x7d8802a6; // mflr r12
// Where the 17559 kernel's KeDelayExecutionThread, for a zero interval, returns to from its own call of NtYieldExecution
// (bl 0x80075EA8 at 0x80072D10): native_call::yield_now leaves that one be.
constexpr u32 YIELD_NOW_FROM_DELAY = 0x80072d14;
constexpr u32 native_call_word(native_call n) { return PPC::HOST_CALL | static_cast<u32>(n); }

// XeCryptSha's state as the hypervisors keep it, big-endian words: the bytes hashed so far (their
// low 32 bits) at +0, SHA-1's five words at +4, the block being filled at +0x18.
constexpr u32 SHA_STATE_BYTES = 0x58;
// The bytes an update hashes, wherever they lie (the guest's pages, in pieces).
struct sha_bytes {
    // The contiguous bytes from `offset` on, at most `most` of them (at least one).
    virtual std::span<const u8> piece(u64 offset, u64 most) const = 0;
};
// XeCryptShaUpdate on that state as the hypervisors' own code does it (1888's 0xCDA0, 17559's
// 0x22BD0), the block buffer's bytes included: a partial block is filled first; whole blocks are
// hashed where they are when the guest's address of them is a multiple of 4, else each copied into
// the buffer first (the last stays there); what is left is copied in after the partial block's
// bytes. `data_ea`: the guest's address of the bytes.
void xecrypt_sha_update(u8 *state, const sha_bytes &data, u32 bytes, u64 data_ea);
void xecrypt_sha_update(u8 *state, const u8 *data, u32 bytes, u64 data_ea);
// The block transform (1888's 0xC908, 17559's 0x22738): SHA-1's five words at h (big-endian)
// with one 64-byte block compressed into them.
void xecrypt_sha_transform(u8 *h, const u8 *block);
// What the hypervisors' own code takes, in instructions (the core's cycles), its call included: an
// update of `bytes` onto a state that had hashed `count` (the guest's address of the bytes
// `data_ea`), and a transform. Measured on the interpreter (x360-sha-hook-tests prints them).
[[nodiscard]] u64 xecrypt_sha_update_cycles(u32 count, u32 bytes, u64 data_ea);
[[nodiscard]] u64 xecrypt_sha_transform_cycles();

} // namespace XBOX360

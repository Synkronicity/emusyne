#include "../emusyne-lib/src/component/cpu/x86/host_fault_access.h"

#include <array>
#include <cstdio>

using X86::host_fault::access;
using X86::host_fault::backing_span;
using X86::host_fault::decode_ci_scalar;
using X86::host_fault::span;
using X86::host_fault::split_linear;
using X86::host_fault::store_matches_validated_backing;

static int failures;
static void expect(bool good, const char *name) {
    if (!good) {
        std::fprintf(stderr, "FAIL host-fault-access: %s\n", name);
        ++failures;
    }
}

int main() {
    std::uint64_t gprs[32]{};
    gprs[3] = 0x12345000abcdef01ull;
    gprs[5] = 0x8877665544332211ull;
    gprs[31] = 0xabcde000ull; // captured SP, not ZR

    struct decode_case {
        std::uint32_t opcode;
        std::uint8_t size;
        bool store;
    };
    constexpr decode_case cases[] = {
        {0x39400000u, 1, false}, {0x79400000u, 2, false},
        {0xb9400000u, 4, false}, {0xf9400000u, 8, false},
        {0x39000000u, 1, true},  {0x79000000u, 2, true},
        {0xb9000000u, 4, true},  {0xf9000000u, 8, true},
    };
    for (const auto &row : cases) {
        access got{};
        const auto instruction = row.opcode | (3u << 5) | 5u;
        expect(decode_ci_scalar(instruction, gprs, got), "accepted CI scalar encoding");
        expect(got.address == gprs[3] && got.size == row.size &&
                   got.store == row.store, "decoded address, width, direction");
        for (std::uint8_t n = 0; n < row.size; ++n)
            expect(got.bytes[n] == (row.store ? ((gprs[5] >> (8 * n)) & 0xffu) : 0),
                   "decoded little-endian store bytes or empty read bytes");
        for (std::uint8_t n = row.size; n < got.bytes.size(); ++n)
            expect(got.bytes[n] == 0, "unused store byte cleared");
    }

    access got{};
    expect(decode_ci_scalar(0xf9000000u | (31u << 5) | 31u, gprs, got) &&
               got.address == gprs[31] && got.size == 8 && got.store,
           "SP base and ZR data");
    for (std::uint8_t byte : got.bytes) expect(byte == 0, "ZR emits zero bytes");

    constexpr std::uint32_t rejected[] = {
        0xb9000400u, // unsigned offset 1, not the CI imm0 form
        0xb8000400u, // STR with writeback
        0xb8000000u, // STUR, unscaled offset
        0xa9000000u, // STP pair
        0xbd000000u, // scalar SIMD/FP STR
        0x3d800000u, // Q register STR
        0x39c00000u, // signed byte load
        0xd503201fu, // NOP
    };
    for (auto instruction : rejected) {
        got = {0xdeadbeefull, 8, true, {0xaau}};
        expect(!decode_ci_scalar(instruction, gprs, got), "rejected unmodeled encoding");
        expect(got.address == 0 && got.size == 0 && !got.store && got.bytes[0] == 0,
               "decode failure clears output");
    }
    got = {0xdeadbeefull, 8, true, {0xaau}};
    expect(!decode_ci_scalar(0xb9000000u, nullptr, got) && got.size == 0,
           "null register image rejected and cleared");

    std::array<span, 2> parts{};
    std::uint8_t count{};
    expect(split_linear(0x2000u, 16, parts, count) && count == 1 &&
               parts[0].linear == 0x2000u && parts[0].offset == 0 &&
               parts[0].size == 16 && parts[1].size == 0, "single-page span");
    expect(split_linear(0x2ffdu, 8, parts, count) && count == 2 &&
               parts[0].linear == 0x2ffdu && parts[0].offset == 0 &&
               parts[0].size == 3 && parts[1].linear == 0x3000u &&
               parts[1].offset == 3 && parts[1].size == 5,
           "cross-page span and data offsets");
    expect(split_linear(0xfffffffcu, 4, parts, count) && count == 1 &&
               parts[0].size == 4, "last valid dword");
    for (std::uint8_t bad : {std::uint8_t{0}, std::uint8_t{3}, std::uint8_t{17}}) {
        parts[0] = {0x1234u, 1, 1}; count = 1;
        expect(!split_linear(0x1000u, bad, parts, count) && count == 0 &&
                   parts[0].size == 0, "bad width rejected and cleared");
    }
    expect(!split_linear(0xfffffffeu, 4, parts, count) && count == 0,
           "4 GiB wrap rejected");
    expect(!split_linear(0xffffffffu, 16, parts, count) && count == 0,
           "4 GiB wrap at final byte rejected");

    access write{};
    write.store = true;
    write.size = 8;
    for (std::uint8_t n = 0; n < 8; ++n) write.bytes[n] = n + 0x30u;
    expect(split_linear(0x2ffdu, write.size, parts, count) && count == 2,
           "comparison setup split");
    std::uint8_t physical_a[3]{0x30, 0x31, 0x32};
    std::uint8_t physical_b[5]{0x33, 0x34, 0x35, 0x36, 0x37};
    const std::array<backing_span, 2> backing{{{physical_a, 3}, {physical_b, 5}}};
    expect(!store_matches_validated_backing(write, parts, count, backing, false),
           "permission gate precedes backing comparison");
    expect(store_matches_validated_backing(write, parts, count, backing, true),
           "identical bytes on distinct physical pages");
    physical_b[2]++;
    expect(!store_matches_validated_backing(write, parts, count, backing, true),
           "changed byte on second physical page");
    physical_b[2]--;
    const std::array<backing_span, 2> short_backing{{{physical_a, 3}, {physical_b, 4}}};
    expect(!store_matches_validated_backing(write, parts, count, short_backing, true),
           "short second backing span rejected");
    write.store = false;
    expect(!store_matches_validated_backing(write, parts, count, backing, true),
           "load cannot match a store");

    for (std::uint32_t width : {1u, 2u, 4u}) {
        for (bool source : {false, true}) {
            X86::host_fault::rep_batch_snapshot snapshot;
            std::uint32_t cx = 10, si = 0x1000, di = 0x2000;
            expect(snapshot.publish(cx, si, di, 3, width, source) &&
                       cx == 7 && si == 0x1000 + (source ? 3 * width : 0) &&
                       di == 0x2000 + 3 * width,
                   "fault publishes exactly completed REP elements");
            snapshot.resume(cx, si, di);
            expect(cx == 10 && si == 0x1000 && di == 0x2000 && !snapshot.pending,
                   "host retry restores batch-entry architectural indices");
            expect(snapshot.publish(cx, si, di, 6, width, source),
                   "later fault can publish cumulative batch progress");
            snapshot.abandon(); // guest fault or nonlocal retry: retain progress
            snapshot.resume(cx, si, di);
            expect(cx == 4 && si == 0x1000 + (source ? 6 * width : 0) &&
                       di == 0x2000 + 6 * width && !snapshot.pending,
                   "nonlocal restart retains completed elements exactly once");
        }
    }
    {
        X86::host_fault::rep_batch_snapshot snapshot;
        std::uint32_t cx = 10, si = 0x1000, di = 0x2000;
        expect(snapshot.publish(cx, si, di, 0, 4, true) && !snapshot.pending && cx == 10,
               "first element needs no index adjustment");
        expect(!snapshot.publish(cx, si, di, 10, 4, true) && !snapshot.pending && cx == 10,
               "completed count cannot include faulting element");
        expect(!snapshot.publish(cx, si, di, 1, 8, true) && !snapshot.pending,
               "batch width restricted to actual string leaves");
        cx = 5000;
        expect(!snapshot.publish(cx, si, di, 4096, 1, true) && !snapshot.pending,
               "page-local batch cannot already have completed a page");
    }

    if (!failures) std::puts("host-fault-access: PASS");
    return failures ? 1 : 0;
}

// The kernel's idle loop: two priority hints (or r1,r1,r1 and or r31,r31,r31), the processor
// block's byte +8 loaded into r3, compared with 0, and back while it is 0. An interrupt's DPC
// request or another processor sets the byte. The same five words in each kernel seen, at 1888's
// 0x8005F2AC (0x8005F2A8 sets EE) and 17559's 0x8007588C; a thread is parked only where RAM holds
// them at its loop's top.
static constexpr std::array<u64, 2> IDLE_TOPS{0x8005f2ac, 0x8007588c};
static constexpr std::array<u32, 5> IDLE_WORDS{0x7c210b78, 0x7ffffb78, 0x886d0008, 0x28030000, 0x41e2fff0};
static constexpr u64 IDLE_BYTES = 4 * IDLE_WORDS.size();
// The top of the idle loop `pc` is in, or 0.
static constexpr u64 idle_top_of(u64 pc) {
    for (const u64 top : IDLE_TOPS)
        if (pc >= top && pc < top + IDLE_BYTES) return top;
    return 0;
}

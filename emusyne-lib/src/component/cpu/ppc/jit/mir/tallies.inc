// The declines' tallies, printed at exit with XBOX360_JIT_MIR_REPORT=1.
struct tallies {
    std::atomic<u64> made{}, refused{}, framed{}, recipe{}, moved{}, empty{}, ns{};
    // Where compiles stopped (the instruction MIR had no emitter for), by name: the parity work's
    // list (compiles, not executions).
    std::mutex ends_lock;
    std::unordered_map<std::string, u64> ends;
    void ended(u32 op) {
        const op_entry *e = PPC::decode(op);
        std::string key = e && e->name ? e->name : "(unknown)";
        if (key == "mfspr" || key == "mtspr") key += ":" + std::to_string(((op >> 16) & 31) | (((op >> 11) & 31) << 5));
        const std::lock_guard held(ends_lock);
        ++ends[key];
    }
    ~tallies() {
        if (test_env("XBOX360_JIT_MIR_REPORT") && !ends.empty()) {
            std::vector<std::pair<u64, std::string>> v;
            for (const auto &[k, n] : ends) v.push_back({n, k});
            std::sort(v.rbegin(), v.rend());
            std::fprintf(stderr, "[ppc-mir] compiles stopped before:");
            for (size_t i = 0; i < v.size() && i < 30; ++i) std::fprintf(stderr, " %s %llu", v[i].second.c_str(), static_cast<unsigned long long>(v[i].first));
            std::fprintf(stderr, "\n");
        }
        if (test_env("XBOX360_JIT_MIR_REPORT"))
            std::fprintf(stderr, "[ppc-mir] made %llu; declined: MIR refused %llu, a relocation %llu, a recipe %llu, a site's "
                                 "registers moved across its access %llu, nothing %llu\n",
                         static_cast<unsigned long long>(made.load()), static_cast<unsigned long long>(refused.load()),
                         static_cast<unsigned long long>(framed.load()), static_cast<unsigned long long>(recipe.load()),
                         static_cast<unsigned long long>(moved.load()), static_cast<unsigned long long>(empty.load()));
        if (test_env("XBOX360_JIT_MIR_REPORT"))
            std::fprintf(stderr, "[ppc-mir] native code's calls into C: %llu host calls, %llu VMX handlers\n",
                         static_cast<unsigned long long>(mir_host_calls.load()), static_cast<unsigned long long>(mir_interpreter_calls.load()));
            std::fprintf(stderr, "[ppc-mir] compiling took %.1f ms (both passes, made or declined)\n",
                         static_cast<double>(ns.load()) / 1e6);
    }
};
tallies g_tallies;

// The body's code survives the copy into the pool: no pc-relative call (bl), no address
// relocation (adrp), no literal outside it. (A frame is allowed: the unwind stub undoes it.)
bool plain_body(const u32 *w, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        const u32 x = w[i];
        if ((x & 0xfc000000u) == 0x94000000u) return false;                                       // bl
        if ((x & 0x9f000000u) == 0x90000000u) return false;                                       // adrp
        if ((x & 0x3b000000u) == 0x18000000u) {                                                   // a literal load
            const i64 at = static_cast<i64>(i) + (static_cast<i32>(x << 8) >> 13);
            if (at < 0 || static_cast<size_t>(at) >= n) return false;
        }
    }
    return true;
}

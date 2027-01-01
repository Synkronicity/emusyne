void xenos_renderer::settle_samples(in_flight &slot) {
    const bool gpu = slot.zpd_on_gpu;
    slot.zpd_on_gpu = false;
    // The GPU's endian swap of a word for the block (the CP's gpu_swap).
    const auto swapped = [](u32 v, u32 mode) {
        switch (mode & 3) {
            case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
            case 2: return std::byteswap(v);
            case 3: return (v << 16) | (v >> 16);
            default: return v;
        }
    };
    if (gpu && !zpd_verify) {
        // Written by the GPU at the batch's end (draw: its count pass).
        if (zpd_reuse) {
            vmaInvalidateAllocation(vk->allocator, slot.zpd_results.allocation, 0, VK_WHOLE_SIZE);
            const u64 *count = static_cast<const u64 *>(slot.zpd_results.mapped) + std::max<u32>(slot.zpd_queries, 1);
            for (const auto &s : slot.zpd) {
                if (!s.write || s.query == ~0u) continue;
                const u32 v = swapped(static_cast<u32>(*count++), s.endian);
                if (s.reused) zpd_reuse->check(*s.reused, {v, 0, 0, 0, v, 0, 0, 0});
            }
        }
        slot.zpd.clear();
        return;
    }
    u32 queries = 0;
    for (const auto &s : slot.zpd)
        if (!s.write) queries = std::max(queries, s.query + 1);
    std::vector<u64> samples(queries);
    // (A lost device's queries never end: not waited for.)
    const bool lost = vk->device_lost.load(std::memory_order_relaxed);
    if (queries && (lost || vkGetQueryPoolResults(device, slot.samples, 0, queries, queries * sizeof(u64), samples.data(), sizeof(u64),
                                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS)) {
        if (!lost) report_unmodelled("xenos renderer", "an occlusion query's results could not be read: its draws counted 1,000 samples each (visible)");
        std::fill(samples.begin(), samples.end(), 1000);
    }
    // XBOX360_ZPD_COUNTS=n[,frame]: the first n blocks written (-1 all; from that frame on), with the
    // samples since the one before (CPU path: not with XBOX360_ZPD_ON_GPU=1).
    static long shown = test_env("XBOX360_ZPD_COUNTS") ? std::atol(test_env("XBOX360_ZPD_COUNTS")) : 0;
    static const u32 shown_from = [] {
        const char *e = test_env("XBOX360_ZPD_COUNTS");
        const char *comma = e ? std::strchr(e, ',') : nullptr;
        return comma ? static_cast<u32>(std::strtoul(comma + 1, nullptr, 0)) : 0u;
    }();
    static u64 last_written = 0;
    // XBOX360_ZPD_VERIFY=1 (with the GPU's blocks): the GPU's count for each block, as it wrote it.
    const u64 *gpu_counts = nullptr;
    u32 gpu_block = 0;
    if (gpu) {
        vmaInvalidateAllocation(vk->allocator, slot.zpd_results.allocation, 0, VK_WHOLE_SIZE);
        gpu_counts = static_cast<const u64 *>(slot.zpd_results.mapped) + std::max<u32>(slot.zpd_queries, 1);
    }
    // XBOX360_ZPD_EACH=n (a debugging aid): the first n counted draws' own samples (CPU path).
    static long each = test_env("XBOX360_ZPD_EACH") ? std::atol(test_env("XBOX360_ZPD_EACH")) : 0;
    for (const auto &s : slot.zpd) {
        if (!s.write) {
            zpass_count += samples[s.query];
            if (s.extra) {
                ++(samples[s.query] == s.extra ? fills_checked : fills_wrong)[s.endian & 7];
                if (static u32 said = 0; samples[s.query] != s.extra && said++ < 20)
                    std::fprintf(stderr, "[xenos zpd] a clear of %u samples (MSAA mode %u%s) counted %llu\n", s.extra, s.endian & 3, s.endian & 4 ? ", cut by the scissor" : "",
                                 static_cast<unsigned long long>(samples[s.query]));
            }
            if (each > 0) {
                --each;
                std::fprintf(stderr, "[xenos zpd each] query %u: %llu samples\n", s.query, static_cast<unsigned long long>(samples[s.query]));
            }
            continue;
        }
        zpass_count += s.extra;
        constexpr u32 MARKER = 0xfffffeedu; // Direct3D's "not yet written", as the CPU reads it
        if (std::byteswap(swapped(static_cast<u32>(zpass_count), s.endian)) == MARKER) ++zpass_count;
        if (s.query == ~0u) continue; // a draw past the pool's queries (its 1,000 added)
        if (gpu) {
            const u64 g = gpu_counts[gpu_block++];
            ++zpd_checked;
            if (g != zpass_count && ++zpd_mismatched <= 20)
                std::fprintf(stderr, "[xenos zpd] verify: block %08x the GPU wrote %llu, the CPU counts %llu\n", s.at,
                             static_cast<unsigned long long>(g), static_cast<unsigned long long>(zpass_count));
            if ((zpd_checked & (zpd_checked - 1)) == 0 && zpd_checked >= 1024)
                std::fprintf(stderr, "[xenos zpd] verify: %llu blocks compared, %llu differ\n", static_cast<unsigned long long>(zpd_checked),
                             static_cast<unsigned long long>(zpd_mismatched));
            continue;
        }
        const u32 v = static_cast<u32>(zpass_count);
        if (shown && s.frame >= shown_from) {
            if (shown > 0) --shown;
            std::fprintf(stderr, "[xenos zpd] frame %u block %08x: %llu samples since the last block (running %u)%s\n", s.frame, s.at,
                         static_cast<unsigned long long>(zpass_count - last_written), v, s.extra ? ", some draws not counted" : "");
        }
        last_written = zpass_count;
        // Total and Z pass (the A words; B, Z fail and stencil fail 0).
        const u32 words[8] = {v, 0, 0, 0, v, 0, 0, 0};
        u32 out[8];
        for (u32 n = 0; n < 8; ++n) out[n] = swapped(words[n], s.endian);
        // Written only where the block is still the query's: each word as it stood at the event, or as something on the way there
        // then has left it since (the marker, a word of the command processor's, an earlier query's result). And each store only
        // over the words just read: one the CPU makes meanwhile stands. (A game told of the work's end by an interrupt, which
        // does not wait for the results, frees the blocks: Far Cry 3 put a vertex shader there, and the GPU's own write, which
        // looks and then writes, went over it once in some fifteen runs. The machine stopped at the shader.)
        std::array<u32, 8> now;
        if (!s.compare || !memory || !memory->ram || u64{s.at} + 32 > memory->ram_size) {
            write_count_block(s.at, out, nullptr);
        } else {
            if (s.reused) zpd_reuse->at(*s.reused, zpd_reuse_test::BEFORE_LOOK);
            for (u32 n = 0; n < 8; ++n) now[n] = std::atomic_ref<u32>(*reinterpret_cast<u32 *>(memory->ram + s.at + 4 * n)).load(std::memory_order_acquire);
            const std::array<u32, 8> *const earlier = s.earlier ? zpd_results_written.find(s.at) : nullptr;
            bool changed = false;
            for (u32 n = 0; n < 8; ++n)
                changed |= now[n] != s.was[n] && now[n] != ZPD_MARK && !(earlier && now[n] == (*earlier)[n]) &&
                           std::ranges::none_of(s.marks, [&](const auto &m) { return m.first == n && m.second == now[n]; });
            zpd_early_again += s.earlier, zpd_early_changed += s.earlier && changed;
            if (changed) {
                zpd_left_zero += std::all_of(now.begin(), now.end(), [](u32 w) { return !w; });
                if (zpd_left_out++ < ZPD_CASES) say_left_out(s.at, s.was.data(), now.data(), s.earlier);
            } else if (!write_count_block(s.at, out, &now, s.reused.get()) && ++zpd_overtaken <= ZPD_CASES) {
                std::fprintf(stderr, "[xenos zpd] block %08x written by the game as its result was: the game's words stand\n", s.at);
            }
            if (s.reused) zpd_reuse->check(*s.reused, out);
        }
        zpd_results_written.put(s.at, out);
    }
    slot.zpd.clear();
}

// A query's block as the CPU sees the GPU's burst: whole once anything a reader waits on shows.
// Dishonored's pool (17559 title, 0x82742B18) spins while its last block's words 4 and 7 both hold
// the marker, then sums words 4 and 5 (the pass counts A and B) of every block; Direct3D waits on
// the pass counts. Written a word at a time in order, word 4 showed before word 5 (read as the
// marker, -275), and ARM lets other cores see stores in another order, so a query could sum
// markers and read hidden: the boat ride's heads came and went frame to frame (more in the GUI,
// whose renderer runs further behind). So: the words nobody waits on first; then, released, the
// pass counts as one 64-bit store; then word 7. XBOX360_ZPD_WORDWISE=1 (a test's): a word at a
// time in order, as before 2026-12-10. XBOX360_ZPD_DELAY_US=n (a test's): n microseconds between
// the stores, and before the first where the block was looked at, to widen the window a reader or a writer could fall into. With `seen`, the block as just read: each store only where those
// words still stand; false, and the rest left, at the first that do not.
bool xenos_renderer::write_count_block(u32 at, const u32 (&w)[8], const std::array<u32, 8> *seen, zpd_reused *reused) {
    static const bool wordwise = test_env("XBOX360_ZPD_WORDWISE") != nullptr;
    static const long delay_us = test_env("XBOX360_ZPD_DELAY_US") ? std::atol(test_env("XBOX360_ZPD_DELAY_US")) : 0;
    const auto pause = [] {
        if (delay_us > 0) std::this_thread::sleep_for(std::chrono::microseconds(delay_us));
    };
    if (!memory || !memory->ram || u64{at} + 32 > memory->ram_size) {
        if (deferred_error.empty()) deferred_error = "xenos renderer: a query's count block outside RAM";
        return false;
    }
    u8 *const p = memory->ram + at;
    bool whole = true;
    // A store of one word, or of two as one.
    const auto put = [&]<typename T>(u32 n, T) {
        T value, old;
        std::memcpy(&value, &w[n], sizeof value);
        std::atomic_ref<T> to(*reinterpret_cast<T *>(p + 4 * n));
        if (!seen) return to.store(value, std::memory_order_release);
        std::memcpy(&old, seen->data() + n, sizeof old);
        whole = whole && to.compare_exchange_strong(old, value, std::memory_order_acq_rel);
    };
    if (wordwise || (at & 7)) {
        if (!wordwise) report_unmodelled("xenos renderer", "a query's count block not 8-byte aligned: its words in order", at);
        for (u32 n = 0; n < 8; ++n) {
            // Word 5 about to go in: the guest's marker back in word 4 means it read the block
            // (and marked it again) with word 5 still unwritten.
            if (n == 5 && std::memcmp(p + 16, &w[4], 4) != 0) {
                static std::atomic<u32> raced{0};
                const u32 k = raced.fetch_add(1, std::memory_order_relaxed) + 1;
                if (k <= 20 || (k & (k - 1)) == 0)
                    std::fprintf(stderr, "[xenos zpd] block %08x read by the guest before its word 5 was written (%u so far)\n", at, k);
            }
            put(n, u32{});
            pause();
        }
    } else {
        const auto test = [&](zpd_reuse_test::place here) {
            pause();
            if (reused) zpd_reuse->at(*reused, here);
        };
        if (seen) test(zpd_reuse_test::BEFORE_STORES);
        put(0, u64{}), put(2, u64{}), put(6, u32{});
        test(zpd_reuse_test::BEFORE_COUNTS);
        put(4, u64{});
        test(zpd_reuse_test::BEFORE_LAST);
        put(7, u32{});
    }
    jsm::g_ram_write_log.note(p, 32);
    return whole;
}

void xenos_renderer::write_after(u32 at, u32 stored) {
    if (completed >= submissions && later_writes.empty()) {
        write_now(at, stored);
        return;
    }
    later_writes.push_back({submissions, at, stored});
}

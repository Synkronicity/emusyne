#if PC_NONRAM_CENSUS
bool core::cpu_bus_span_is_ram(u32 addr, u32 size, bool write) const {
    for (u32 byte = 0; byte < size; byte++) {
        u32 physical = addr + byte;
        if (physical >= DISPI::LFB_BASE &&
            physical - DISPI::LFB_BASE < DISPI::LFB_SIZE)
            return false;
        if (physical >= 0xFFF00000u) return false; // reset-vector BIOS alias
        if (!a20_enabled()) physical &= ~0x100000u;

        bool ram = (physical < 0xA0000u && physical < RAM_size) ||
                   (physical >= 0x100000u && physical < RAM_size);
        if (!ram && physical >= 0xC0000u && physical <= 0xFFFFFu &&
            physical < RAM_size) {
            const u8 need = write ? 2 : 1;
            ram = (pam_attr(physical) & need) != 0;
        }
        if (!ram && bios_type == bios_kind::micronics && RAM_size <= 0xFA0000u &&
            physical >= 0xFA0000u && physical <= 0xFFFFFFu)
            ram = true;
        if (!ram) return false;
    }
    return true;
}

void core::note_cpu_nonram(u32 addr, u32 size, bool write) {
    if (!nonram_census_enabled || cpu_bus_span_is_ram(addr, size, write)) return;
    const u32 width = size == 1 ? 0 : size == 2 ? 1 : 2;
    (write ? nonram_total.write : nonram_total.read)[width]++;

    u32 segment = 0;
    while (segment < 4 && clock.master_frame >= nonram_frame_end[segment]) segment++;
    if (segment < 4)
        nonram_pages[addr >> 12][segment * 2 + static_cast<u32>(write)]++;
}

void core::sample_cpu_nonram_frame() {
    if (!nonram_census_enabled) return;
    nonram_count frame{};
    for (u32 width = 0; width < 3; width++) {
        frame.read[width] = nonram_total.read[width] - nonram_frame_start.read[width];
        frame.write[width] = nonram_total.write[width] - nonram_frame_start.write[width];
    }
    nonram_frames.push_back(frame);
    nonram_frame_start = nonram_total;
}

void core::dump_cpu_nonram_census() const {
    if (!nonram_census_enabled) return;
    static constexpr const char *segment_name[4] = {
        "firmware", "windows_boot", "deus_load", "gameplay"};
    auto transaction_count = [](const nonram_count &count) {
        u64 total = 0;
        for (u32 width = 0; width < 3; width++)
            total += count.read[width] + count.write[width];
        return total;
    };

    u64 first = 0;
    for (u32 segment = 0; segment < 4; segment++) {
        const u64 last = std::min<u64>(nonram_frame_end[segment], nonram_frames.size());
        nonram_count sum{};
        std::vector<u64> per_frame;
        per_frame.reserve(static_cast<size_t>(last > first ? last - first : 0));
        for (u64 frame = first; frame < last; frame++) {
            const auto &count = nonram_frames[static_cast<size_t>(frame)];
            for (u32 width = 0; width < 3; width++) {
                sum.read[width] += count.read[width];
                sum.write[width] += count.write[width];
            }
            per_frame.push_back(transaction_count(count));
        }
        std::sort(per_frame.begin(), per_frame.end());
        auto percentile = [&](u32 p) -> u64 {
            if (per_frame.empty()) return 0;
            return per_frame[(per_frame.size() - 1) * p / 100];
        };
        const u64 total = transaction_count(sum);
        const u64 frames = last > first ? last - first : 0;
        fprintf(stderr,
                "[PC-NONRAM] %-12s frames=%llu transactions=%llu per_frame{mean=%.3f "
                "p50=%llu p95=%llu p99=%llu max=%llu} "
                "read{8=%llu 16=%llu 32=%llu} write{8=%llu 16=%llu 32=%llu}\n",
                segment_name[segment], static_cast<unsigned long long>(frames),
                static_cast<unsigned long long>(total),
                frames ? static_cast<f64>(total) / static_cast<f64>(frames) : 0.0,
                static_cast<unsigned long long>(percentile(50)),
                static_cast<unsigned long long>(percentile(95)),
                static_cast<unsigned long long>(percentile(99)),
                static_cast<unsigned long long>(per_frame.empty() ? 0 : per_frame.back()),
                static_cast<unsigned long long>(sum.read[0]),
                static_cast<unsigned long long>(sum.read[1]),
                static_cast<unsigned long long>(sum.read[2]),
                static_cast<unsigned long long>(sum.write[0]),
                static_cast<unsigned long long>(sum.write[1]),
                static_cast<unsigned long long>(sum.write[2]));

        std::vector<std::pair<u32, u64>> pages;
        pages.reserve(nonram_pages.size());
        for (const auto &[page, count] : nonram_pages) {
            const u64 n = count[segment * 2] + count[segment * 2 + 1];
            if (n) pages.emplace_back(page, n);
        }
        std::sort(pages.begin(), pages.end(), [](const auto &a, const auto &b) {
            return a.second > b.second;
        });
        const size_t shown = std::min<size_t>(12, pages.size());
        for (size_t n = 0; n < shown; n++) {
            const u32 page = pages[n].first;
            const auto found = nonram_pages.find(page);
            const u64 reads = found->second[segment * 2];
            const u64 writes = found->second[segment * 2 + 1];
            const u32 physical = page << 12;
            const char *kind = physical >= 0xA0000u && physical < 0xC0000u ? "vga" :
                               physical >= 0xC0000u && physical < 0x100000u ? "rom/pam" :
                               physical >= DISPI::LFB_BASE &&
                                   physical - DISPI::LFB_BASE < DISPI::LFB_SIZE                                     ? "lfb" :
                               physical >= 0xFFF00000u                                                                                         ? "reset-rom" : "other";
            fprintf(stderr, "[PC-NONRAM]   %08x %-9s n=%llu read=%llu write=%llu\n",
                    physical, kind, static_cast<unsigned long long>(pages[n].second),
                    static_cast<unsigned long long>(reads),
                    static_cast<unsigned long long>(writes));
        }
        first = last;
    }
}
#endif

#if PC_EVENT_PROFILE
void core::profile_event_deadline() {
    if (!event_profile_enabled || !scheduler.first_event) return;
    u32 segment = 0;
    while (segment < event_profile_segments &&
           clock.master_frame >= event_profile_frame_end[segment]) segment++;
    if (segment == event_profile_segments) return;

    const scheduler_callback callback = scheduler.first_event->bound_func.func[0];
    u32 kind = 11;
    if (callback == &ev_sample) {
        kind = 0;
        if (sb16.active) {
            event_profile_audio_active[segment]++;
            event_profile_audio_rate_sum[segment] += sb16.sample_rate;
        }
        if (sb16.paused) event_profile_audio_paused[segment]++;
        if (io.port61 & 2) event_profile_audio_speaker[segment]++;
    }
    else if (callback == &ev_irq0) kind = 1;
    else if (callback == &ev_frame) kind = 2;
    else if (callback == &ev_opl_timer) kind = 3;
    else if (callback == &ev_kbc) kind = 4;
    else if (callback == &ev_ata) kind = 5;
    else if (callback == &ev_fdc) kind = 6;
    else if (callback == &ev_rtc) kind = 7;
    else if (callback == &ev_bat) kind = 8;
    else if (callback == &ev_sb16_reset) kind = 9;
    else if (callback == &ev_noop) kind = 10;
    event_profile_count[segment][kind]++;
}

void core::dump_event_profile() const {
    if (!event_profile_enabled) return;
    static constexpr const char *segment_name[event_profile_segments] = {
        "firmware", "windows_boot", "deus_load", "gameplay"
    };
    static constexpr const char *kind_name[event_profile_kinds] = {
        "audio_sample", "pit_irq0", "frame", "opl_timer", "keyboard",
        "ata", "fdc", "rtc", "bat", "sb16_reset", "tag_noop", "other"
    };
    for (u32 segment = 0; segment < event_profile_segments; segment++) {
        u64 total = 0;
        for (u32 kind = 0; kind < event_profile_kinds; kind++)
            total += event_profile_count[segment][kind];
        fprintf(stderr, "[PC-EVENTS] %-12s total=%llu", segment_name[segment],
                static_cast<unsigned long long>(total));
        for (u32 kind = 0; kind < event_profile_kinds; kind++) {
            const u64 count = event_profile_count[segment][kind];
            if (count)
                fprintf(stderr, " %s=%llu(%.2f%%)", kind_name[kind],
                        static_cast<unsigned long long>(count),
                        total ? 100.0 * static_cast<f64>(count) / static_cast<f64>(total) : 0.0);
        }
        if (event_profile_count[segment][0]) {
            const u64 active = event_profile_audio_active[segment];
            fprintf(stderr, " audio{active=%.2f%% paused=%.2f%% speaker=%.2f%% mean_rate=%.0f}",
                    100.0 * static_cast<f64>(active) /
                        static_cast<f64>(event_profile_count[segment][0]),
                    100.0 * static_cast<f64>(event_profile_audio_paused[segment]) /
                        static_cast<f64>(event_profile_count[segment][0]),
                    100.0 * static_cast<f64>(event_profile_audio_speaker[segment]) /
                        static_cast<f64>(event_profile_count[segment][0]),
                    active ? static_cast<f64>(event_profile_audio_rate_sum[segment]) /
                                 static_cast<f64>(active) : 0.0);
        }
        fputc('\n', stderr);
    }
}

#endif

#if PC_AUDIO_STATE_PROFILE
namespace {
enum audio_profile_kind : u32 {
    ap_sb_write, ap_opl_write, ap_mpu_write, ap_speaker_write, ap_pit2_write, ap_dma_write,
    ap_sb_read, ap_opl_read, ap_mpu_read, ap_speaker_read, ap_pit2_read, ap_dma_read,
    ap_dma_buffer_change, ap_sb_irq
};

static u32 audio_profile_bucket(u64 barriers) {
    if (barriers <= 4) return static_cast<u32>(barriers);
    if (barriers <= 7) return 5;
    if (barriers <= 15) return 6;
    if (barriers <= 31) return 7;
    if (barriers <= 63) return 8;
    return 9;
}

} // namespace

void core::profile_audio_port(u16 port, bool write, u8 value) {
    if (!audio_profile_enabled || clock.master_frame >= audio_profile_frame_end[3]) return;
    u32 kind = audio_profile_kinds;
    if (write) {
        // 224h is only the mixer index latch.
        if ((port == 0x225 || port == 0x226 || port == 0x22C) &&
            sound_type == sound_kind::sb16) kind = ap_sb_write;
        else if (port >= 0x388 && port <= 0x38B && sound_type != sound_kind::none) kind = ap_opl_write;
        else if (port >= 0x330 && port <= 0x331 && sound_type == sound_kind::sb16) kind = ap_mpu_write;
        else if (port == 0x61 && ((io.port61 ^ value) & 3)) kind = ap_speaker_write;
        else if ((io.port61 & 2) && (port == 0x42 ||
                 (port == 0x43 && ((value >> 6) == 2 ||
                  ((value >> 6) == 3 && !(value & 0x08)))))) kind = ap_pit2_write;
        else if (audio_dma_port_relevant(*this, port, true)) kind = ap_dma_write;
    } else {
        if (port >= 0x220 && port <= 0x22F && sound_type == sound_kind::sb16) kind = ap_sb_read;
        else if (port >= 0x388 && port <= 0x38B && sound_type != sound_kind::none) kind = ap_opl_read;
        else if (port >= 0x330 && port <= 0x331 && sound_type == sound_kind::sb16) kind = ap_mpu_read;
        else if (port == 0x61) kind = ap_speaker_read;
        else if ((io.port61 & 2) && (port == 0x42 || port == 0x43)) kind = ap_pit2_read;
        else if (audio_dma_port_relevant(*this, port, false)) kind = ap_dma_read;
    }
    if (kind == audio_profile_kinds) return;
    u32 segment = 0;
    while (clock.master_frame >= audio_profile_frame_end[segment]) segment++;
    audio_profile_count[segment][kind]++;
    if (write) audio_profile_frame_mutations++;
    else audio_profile_frame_observations++;
    if (write && io.sample_no != audio_profile_last_barrier_sample) {
        audio_profile_last_barrier_sample = io.sample_no;
        audio_profile_frame_catchups++;
    }
}

void core::profile_audio_irq() {
    if (!audio_profile_enabled || clock.master_frame >= audio_profile_frame_end[3]) return;
    u32 segment = 0;
    while (clock.master_frame >= audio_profile_frame_end[segment]) segment++;
    audio_profile_count[segment][ap_sb_irq]++;
    audio_profile_frame_mutations++;
    auto &hash = audio_profile_irq_hash[segment];
    if (!hash) hash = 1469598103934665603ull;
    const u64 words[] = {
        io.sample_no, sb16.blocks, sb16.block_remaining,
        static_cast<u64>(sb16.bits16) | (static_cast<u64>(sb16.auto_init) << 1)
    };
    for (u64 word : words) hash = (hash ^ word) * 1099511628211ull;
}

void core::profile_audio_sample(f32 left, f32 right) {
    if (!audio_profile_enabled || clock.master_frame >= audio_profile_frame_end[3]) return;
    u32 segment = 0;
    while (clock.master_frame >= audio_profile_frame_end[segment]) segment++;
    u32 left_bits = 0, right_bits = 0;
    static_assert(sizeof(left_bits) == sizeof(left));
    memcpy(&left_bits, &left, sizeof(left_bits));
    memcpy(&right_bits, &right, sizeof(right_bits));
    auto &hash = audio_profile_sample_hash[segment];
    if (!hash) hash = 1469598103934665603ull;
    hash = (hash ^ left_bits) * 1099511628211ull;
    hash = (hash ^ right_bits) * 1099511628211ull;
}

void core::profile_audio_batch(u32 reason, u64 samples, u64 elapsed_ns) {
    if (!audio_profile_enabled || reason >= audio_profile_batch_reasons ||
        clock.master_frame >= audio_profile_frame_end[3]) return;
    u32 segment = 0;
    while (clock.master_frame >= audio_profile_frame_end[segment]) segment++;
    audio_profile_batch_calls[segment][reason]++;
    audio_profile_nonempty_batches[segment][reason] += samples != 0;
    audio_profile_batch_samples[segment][reason] += samples;
    audio_profile_batch_ns[segment][reason] += elapsed_ns;
}

void core::profile_audio_frame() {
    if (!audio_profile_enabled || clock.master_frame >= audio_profile_frame_end[3]) return;
    u32 segment = 0;
    while (clock.master_frame >= audio_profile_frame_end[segment]) segment++;

    if (sound_type == sound_kind::sb16 && sb16.active && !sb16.input && !sb16.silence) {
        const u8 channel = audio_dma_channel(sb16);
        if (channel != 0xFF && channel != 4) {
            const u8 ctl = channel < 4 ? 0 : 1;
            const u8 local = channel & 3;
            const auto &d = dma[ctl];
            const u32 units = static_cast<u32>(d.base_count[local]) + 1;
            const u32 page_byte = io.dma_page[audio_dma_page_index(channel)];
            const u64 identity = static_cast<u64>(channel) |
                (static_cast<u64>(page_byte) << 8) |
                (static_cast<u64>(d.base_addr[local]) << 16) |
                (static_cast<u64>(d.base_count[local]) << 32) |
                (static_cast<u64>(d.mode[local]) << 48);
            u64 hash = 1469598103934665603ull;
            for (u32 unit = 0; unit < units; unit++) {
                const u16 dma_offset = (d.mode[local] & 0x20)
                    ? static_cast<u16>(d.base_addr[local] - unit)
                    : static_cast<u16>(d.base_addr[local] + unit);
                const u32 addr = channel < 4
                    ? (static_cast<u32>(page_byte) << 16) | dma_offset
                    : (static_cast<u32>(page_byte & 0xFE) << 16) |
                          (static_cast<u32>(dma_offset) << 1);
                hash = (hash ^ mem_read8_raw(addr)) * 1099511628211ull;
                if (channel >= 5)
                    hash = (hash ^ mem_read8_raw(addr + 1)) * 1099511628211ull;
            }
            if (audio_profile_dma_hash_valid && identity == audio_profile_dma_identity &&
                hash != audio_profile_dma_hash) {
                audio_profile_count[segment][ap_dma_buffer_change]++;
                audio_profile_frame_mutations++;
            }
            audio_profile_dma_identity = identity;
            audio_profile_dma_hash = hash;
            audio_profile_dma_hash_valid = true;
        } else audio_profile_dma_hash_valid = false;
    } else audio_profile_dma_hash_valid = false;

    const u64 barriers = audio_profile_frame_mutations + audio_profile_frame_observations;
    if (io.sample_no != audio_profile_last_barrier_sample) audio_profile_frame_catchups++;
    audio_profile_last_barrier_sample = io.sample_no;
    auto &state_hash = audio_profile_frame_state_hash[segment];
    if (!state_hash) state_hash = 1469598103934665603ull;
    const u64 state_words[] = {
        io.sample_no, sb16.phase, sb16.block_remaining, sb16.blocks,
        static_cast<u64>(sb16.active) | (static_cast<u64>(sb16.paused) << 1) |
            (static_cast<u64>(sb16.irq8_pending) << 2) |
            (static_cast<u64>(sb16.irq16_pending) << 3),
        static_cast<u64>(dma[0].addr[0]) | (static_cast<u64>(dma[0].count[0]) << 16) |
            (static_cast<u64>(dma[0].addr[1]) << 32) |
            (static_cast<u64>(dma[0].count[1]) << 48),
        static_cast<u64>(dma[1].addr[0]) | (static_cast<u64>(dma[1].count[0]) << 16) |
            (static_cast<u64>(dma[1].addr[1]) << 32) |
            (static_cast<u64>(dma[1].count[1]) << 48)
    };
    for (u64 word : state_words) state_hash = (state_hash ^ word) * 1099511628211ull;
    audio_profile_mutation_hist[segment][audio_profile_bucket(audio_profile_frame_mutations)]++;
    audio_profile_observation_hist[segment][audio_profile_bucket(audio_profile_frame_observations)]++;
    audio_profile_barrier_hist[segment][audio_profile_bucket(barriers)]++;
    audio_profile_catchup_hist[segment][audio_profile_bucket(audio_profile_frame_catchups)]++;
    audio_profile_frames[segment]++;
    audio_profile_frame_mutations = 0;
    audio_profile_frame_observations = 0;
    audio_profile_frame_catchups = 0;
}

void core::dump_audio_profile() const {
    if (!audio_profile_enabled) return;
    static constexpr const char *segment_name[audio_profile_segments] = {
        "firmware", "windows_boot", "deus_load", "gameplay"
    };
    static constexpr const char *kind_name[audio_profile_kinds] = {
        "sb_w", "opl_w", "mpu_w", "speaker_w", "pit2_w", "dma_w",
        "sb_r", "opl_r", "mpu_r", "speaker_r", "pit2_r", "dma_r",
        "dma_buf_changed", "sb_irq"
    };
    static constexpr const char *bucket_name[audio_profile_buckets] = {
        "0", "1", "2", "3", "4", "5-7", "8-15", "16-31", "32-63", "64+"
    };
    static constexpr const char *reason_name[audio_profile_batch_reasons] = {
        "sample", "frame", "io_read", "io_write", "sb_deadline"
    };
    for (u32 segment = 0; segment < audio_profile_segments; segment++) {
        const u64 frames = audio_profile_frames[segment];
        fprintf(stderr, "[PC-AUDIO-STATE] %-12s frames=%llu mutations/frame{",
                segment_name[segment], static_cast<unsigned long long>(frames));
        for (u32 bucket = 0; bucket < audio_profile_buckets; bucket++) {
            if (bucket) fputc(' ', stderr);
            fprintf(stderr, "%s=%llu(%.2f%%)", bucket_name[bucket],
                    static_cast<unsigned long long>(audio_profile_mutation_hist[segment][bucket]),
                    frames ? 100.0 * audio_profile_mutation_hist[segment][bucket] / frames : 0.0);
        }
        fputs("} observations/frame{", stderr);
        for (u32 bucket = 0; bucket < audio_profile_buckets; bucket++) {
            if (bucket) fputc(' ', stderr);
            fprintf(stderr, "%s=%llu(%.2f%%)", bucket_name[bucket],
                    static_cast<unsigned long long>(audio_profile_observation_hist[segment][bucket]),
                    frames ? 100.0 * audio_profile_observation_hist[segment][bucket] / frames : 0.0);
        }
        fputs("} barriers/frame{", stderr);
        for (u32 bucket = 0; bucket < audio_profile_buckets; bucket++) {
            if (bucket) fputc(' ', stderr);
            fprintf(stderr, "%s=%llu(%.2f%%)", bucket_name[bucket],
                    static_cast<unsigned long long>(audio_profile_barrier_hist[segment][bucket]),
                    frames ? 100.0 * audio_profile_barrier_hist[segment][bucket] / frames : 0.0);
        }
        fputs("} render_batches/frame{", stderr);
        for (u32 bucket = 0; bucket < audio_profile_buckets; bucket++) {
            if (bucket) fputc(' ', stderr);
            fprintf(stderr, "%s=%llu(%.2f%%)", bucket_name[bucket],
                    static_cast<unsigned long long>(audio_profile_catchup_hist[segment][bucket]),
                    frames ? 100.0 * audio_profile_catchup_hist[segment][bucket] / frames : 0.0);
        }
        fputs("} totals{", stderr);
        for (u32 kind = 0; kind < audio_profile_kinds; kind++) {
            if (kind) fputc(' ', stderr);
            fprintf(stderr, "%s=%llu", kind_name[kind],
                    static_cast<unsigned long long>(audio_profile_count[segment][kind]));
        }
        fputs("}\n", stderr);
        fprintf(stderr,
                "[PC-AUDIO-BATCH] %-12s sample_hash=%016llx irq_hash=%016llx "
                "frame_state_hash=%016llx",
                segment_name[segment],
                static_cast<unsigned long long>(audio_profile_sample_hash[segment]),
                static_cast<unsigned long long>(audio_profile_irq_hash[segment]),
                static_cast<unsigned long long>(audio_profile_frame_state_hash[segment]));
        for (u32 reason = 0; reason < audio_profile_batch_reasons; reason++) {
            const u64 calls = audio_profile_batch_calls[segment][reason];
            fprintf(stderr, " %s{%llu/%llu calls,samples=%llu,ns=%llu}",
                    reason_name[reason],
                    static_cast<unsigned long long>(audio_profile_nonempty_batches[segment][reason]),
                    static_cast<unsigned long long>(calls),
                    static_cast<unsigned long long>(audio_profile_batch_samples[segment][reason]),
                    static_cast<unsigned long long>(audio_profile_batch_ns[segment][reason]));
        }
        fputc('\n', stderr);
    }
}

bool core::audio_txn_relevant(u16 port) const {
    if (port >= 0x220 && port <= 0x22F) return sound_type == sound_kind::sb16;
    if (port >= 0x388 && port <= 0x38B) return sound_type != sound_kind::none;
    if (port >= 0x330 && port <= 0x331) return sound_type == sound_kind::sb16;
    if (port == 0x61 || port == 0x42 || port == 0x43) return true;
    if (port < 0x10) return true; // 8237 #1 addr/count/status/command
    if (port >= 0x80 && port <= 0x8F) return true; // DMA page registers
    if (port >= 0xC0 && port <= 0xDF) return true; // 8237 #2
    return false;
}

void core::audio_txn_access(u16 port, bool write, u8 value) {
    if (port == audio_txn_port && write == audio_txn_write && value == audio_txn_val) {
        audio_txn_count++;
        audio_txn_last_cycle = clock.master_cycles;
        return;
    }
    audio_txn_flush();
    audio_txn_port = port;
    audio_txn_write = write;
    audio_txn_val = value;
    audio_txn_count = 1;
    audio_txn_first_cycle = audio_txn_last_cycle = clock.master_cycles;
    audio_txn_first_frame = clock.master_frame;
}

void core::audio_txn_flush() {
    if (!audio_txn_count) return;
    fprintf(audio_txn_file, "%c %03x=%02x n=%llu f=%llu c=%llu..%llu s=%llu\n",
            audio_txn_write ? 'W' : 'R', audio_txn_port, audio_txn_val,
            static_cast<unsigned long long>(audio_txn_count),
            static_cast<unsigned long long>(audio_txn_first_frame),
            static_cast<unsigned long long>(audio_txn_first_cycle),
            static_cast<unsigned long long>(audio_txn_last_cycle),
            static_cast<unsigned long long>(io.sample_no));
    audio_txn_count = 0;
    audio_txn_port = 0xFFFF;
}

void core::audio_txn_note(const char *tag, u64 a, u64 b, u64 c, u64 d) {
    if (!audio_txn_file) return;
    audio_txn_flush();
    fprintf(audio_txn_file, "%s a=%llu b=%llu c=%llu d=%llu f=%llu c=%llu s=%llu\n", tag,
            static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
            static_cast<unsigned long long>(c), static_cast<unsigned long long>(d),
            static_cast<unsigned long long>(clock.master_frame),
            static_cast<unsigned long long>(clock.master_cycles),
            static_cast<unsigned long long>(io.sample_no));
}
#endif

template<bool do_debug>

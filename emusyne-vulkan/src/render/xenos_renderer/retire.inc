void xenos_renderer::retire(in_flight &slot) {
    // Its fence (waited for if it has not passed), then its resolves into their destinations'
    // layout (tiled, the rectangle at its own place: Xenia's rule) and into RAM, then what it made.
    render_jitter();
    static const long memory_every = test_env("XBOX360_RENDER_MEMORY") ? std::max(1l, std::atol(test_env("XBOX360_RENDER_MEMORY"))) : 0;
    const auto t0 = job_times::clock::now();
    if (memory_every && t0 - memory_said >= std::chrono::seconds(memory_every)) memory_said = t0, say_memory("now");
    await_submitted(slot.handed, UINT64_MAX);
    wait_fence(slot.fence);
    fences->let_go(slot.fence);
    vkResetFences(device, 1, &slot.fence);
    if (!slot.dumps.empty()) write_dumps(slot);
    if (!slot.zpd.empty()) settle_samples(slot);
    const auto t1 = job_times::clock::now();
    if (const u64 waited = ns_between(t0, t1); waited >= 1'000'000) {
        ++job_now.fences, job_now.fence_ns += waited;
        if (slot.interp_cost) job_now.fence_cost += slot.interp_cost, job_now.fence_parts += slot.parts;
    }
    for (auto &r : slot.readbacks) {
        // Where the GPU encoded the destination (encode_resolve), the rectangle's bytes are copied
        // into RAM from that; XBOX360_VERIFY_ENCODE=1 also converts the pixels here as before, into
        // a copy, and compares the two.
        if (r.kept) {
            // Kept on the GPU: its copy is its range's bytes until release_kept.
            free_buffer(r.data);
            free_buffer(r.stencil);
            free_buffer(r.encoded);
            continue;
        }
        if (r.exported) {
            // A memory export's destination: its copy into RAM as it is, or compared with RAM's
            // bytes (the CPU's exports, XBOX360_EXPORT_VERIFY).
            vmaInvalidateAllocation(vk->allocator, r.data.allocation, 0, VK_WHOLE_SIZE);
            const auto *copy = static_cast<const u8 *>(r.data.mapped);
            if (!memory || !memory->ram || u64{r.address} + r.extent > memory->ram_size) {
                if (deferred_error.empty()) deferred_error = "xenos renderer: a memory export's store is outside RAM";
            } else if (r.export_verify) {
                u64 differ = 0;
                u32 first = ~0u;
                const u8 *expected = r.export_expected.size() >= r.extent ? r.export_expected.data() : memory->ram + r.address;
                for (u32 i = 0; i < r.extent; ++i)
                    if (copy[i] != expected[i]) {
                        if (first == ~0u) first = i;
                        ++differ;
                    }
                ++export_checks[0];
                if (differ) {
                    ++export_checks[1];
                    export_checks[2] += differ;
                    // Each shader's first few (a count of each at the end).
                    static std::unordered_map<u64, u32> told;
                    if (++told[r.export_vs] <= 3) {
                        const u32 at = first & ~15u;
                        std::fprintf(stderr, "[xenos renderer] XBOX360_EXPORT_VERIFY: export %llu (vs %016llx) into %08x (%u bytes): %llu bytes differ, the first at +%u; "
                                             "the GPU's / the CPU's from +%u:",
                                     static_cast<unsigned long long>(r.serial), static_cast<unsigned long long>(r.export_vs), r.address, r.extent,
                                     static_cast<unsigned long long>(differ), first, at);
                        for (u32 i = at; i < std::min(at + 16, r.extent); ++i) std::fprintf(stderr, " %02x/%02x", copy[i], expected[i]);
                        std::fprintf(stderr, "\n");
                    }
                }
            } else {
                // The bytes it changed, eight at a time where none did.
                u8 *ram = memory->ram + r.address;
                for (const auto &s : r.export_starts)
                    if (s.from && u64{s.to} + s.bytes <= r.export_base.size()) std::memcpy(r.export_base.data() + s.to, s.from, s.bytes);
                const u8 *base = r.export_base.data();
                const u32 known = static_cast<u32>(std::min<size_t>(r.export_base.size(), r.extent));
                u32 i = 0;
                for (; i + 8 <= known; i += 8) {
                    u64 a, b;
                    std::memcpy(&a, copy + i, 8);
                    std::memcpy(&b, base + i, 8);
                    if (a == b) continue;
                    for (u32 k = 0; k < 8; ++k)
                        if (copy[i + k] != base[i + k]) ram[i + k] = copy[i + k];
                }
                for (; i < known; ++i)
                    if (copy[i] != base[i]) ram[i] = copy[i];
                if (known < r.extent) std::memcpy(ram + known, copy + known, r.extent - known);
                // The emulator's own stores: the RAM write log noted, as the CPU's export is (a texture
                // or kept vertex buffer read from here after is hashed again).
                jsm::g_ram_write_log.note(ram, r.extent);
            }
            if (r.export_verify) free_buffer(r.data); // (else export_outputs')
            continue;
        }
        const bool encoded = r.encoded.handle != VK_NULL_HANDLE;
        const bool in_ram = memory && memory->ram && u64{r.address} + size_t{r.extent} <= memory->ram_size;
        if (encoded && !verify_encode) {
            if (in_ram) X::check_renderer_store(r.address, r.address + r.extent, r.recorded, "a read-back resolve's store");
            if (in_ram && r.ram_then.size() == r.extent) {
                // XBOX360_STORE_CHECK: the bytes this store changes that are not as they were when the resolve was
                // recorded: written since, by the CPU, or by another resolve's store into the same place.
                const u8 *ram = memory->ram + r.address;
                const std::vector<u8> before(ram, ram + r.extent);
                store_encoded(r, memory->ram + r.address, nullptr);
                u32 newer = 0, first = 0;
                for (u32 i = 0; i < r.extent; ++i)
                    if (ram[i] != before[i] && before[i] != r.ram_then[i] && !newer++) first = i;
                static u64 stores = 0, over = 0;
                over += newer != 0;
                if (newer && over <= 400)
                    std::fprintf(stderr, "[xenos store check] a read-back resolve's store into %08x+%x overwrites %u bytes written since it was recorded (first %08x)\n",
                                 r.address, r.extent, newer, r.address + first);
                if (++stores % 2000 == 0)
                    std::fprintf(stderr, "[xenos store check] read-back resolves' stores %llu, %llu over bytes written since\n",
                                 static_cast<unsigned long long>(stores), static_cast<unsigned long long>(over));
            } else if (in_ram) store_encoded(r, memory->ram + r.address, nullptr);
            else if (deferred_error.empty()) deferred_error = "xenos renderer: a resolve's store is outside RAM";
            free_buffer(r.data);
            free_buffer(r.stencil);
            free_buffer(r.encoded);
            continue;
        }
        std::vector<u8> check(encoded ? size_t{r.extent} : 0);
        u8 *const out = encoded ? check.data() : in_ram ? memory->ram + r.address : nullptr;
        vmaInvalidateAllocation(vk->allocator, r.data.allocation, 0, VK_WHOLE_SIZE);
        const bool swap_red_blue = (r.info >> 24) & 1;
        const auto *pixels = static_cast<const u32 *>(r.data.mapped);
        // A depth resolve's words: depth in bits 8-31 (24-bit unsigned normalised, or 20e4 for
        // D24FS8), stencil in 0-7, from the host's depth (32-bit float, or 24-bit normalised in the
        // low bits) and stencil bytes.
        std::vector<u32> depth_words;
        if (r.depth) {
            vmaInvalidateAllocation(vk->allocator, r.stencil.allocation, 0, VK_WHOLE_SIZE);
            const auto *stencil = static_cast<const u8 *>(r.stencil.mapped);
            const bool host_float = depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT;
            depth_words.resize(size_t{r.rect_w} * r.rect_h);
            for (size_t i = 0; i < depth_words.size(); ++i) {
                const float d = host_float ? std::clamp(std::bit_cast<float>(pixels[i]), 0.0f, 1.0f)
                                           : static_cast<float>(pixels[i] & 0xffffff) / 16777215.0f;
                const u32 d24 = r.float_depth ? float_to_20e4(d)
                                              : host_float ? static_cast<u32>(std::nearbyint(d * 16777215.0f)) : pixels[i] & 0xffffff;
                depth_words[i] = d24 << 8 | stencil[i];
            }
            pixels = depth_words.data();
            free_buffer(r.stencil);
        }
        if (r.traced && !r.wide && !r.pair32) dump_resolve(r, pixels);
        if (!in_ram) {
            if (deferred_error.empty()) deferred_error = "xenos renderer: a resolve's store is outside RAM";
        } else if (r.pair32) {
            // A 32:32 float target's two floats a pixel into 32:32 float (two words, 8-byte texels),
            // 32-bit float (red, 4-byte texels) or 16:16 float (red the low half of one word), each
            // word swapped by the endian mode, at the pixel's tiled place.
            const auto *words = static_cast<const u32 *>(r.data.mapped);
            const u32 format = (r.info >> 7) & 0x3f, mode = r.info & 3;
            const auto swapped = [&](u32 v) {
                switch (mode) {
                    case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                    case 2: return std::byteswap(v);
                    case 3: return (v << 16) | (v >> 16);
                    default: return v;
                }
            };
            const u32 log2b = format == 37 ? 3 : 2;
            for (u32 y = 0; y < r.rect_h; ++y)
                for (u32 x = 0; x < r.rect_w; ++x) {
                    const size_t i = size_t{y} * r.rect_w + x;
                    const size_t at = size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, log2b)} << log2b;
                    if (at + (size_t{1} << log2b) > size_t{r.extent}) continue;
                    if (format == 37) {
                        const u32 pair[2] = {swapped(words[2 * i]), swapped(words[2 * i + 1])};
                        std::memcpy(out + at, pair, 8);
                    } else {
                        const u32 word = format == 36 ? words[2 * i]
                                                      : float_to_half(std::bit_cast<float>(words[2 * i])) |
                                                            float_to_half(std::bit_cast<float>(words[2 * i + 1])) << 16;
                        const u32 w = swapped(word);
                        std::memcpy(out + at, &w, 4);
                    }
                }
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        } else if (r.wide) {
            // A half-float target's four halves a pixel (a 2:10:10:10 unsigned normalised target's
            // 10:10:10:2 word), each value times 2^bias, into 16:16:16:16 (unsigned or signed
            // normalised) or its float: x and y in the first 32-bit word (x the low half), z and w the
            // second, each word swapped by the endian mode, at the pixel's tiled place for 8-byte
            // texels; or into 2:10:10:10.
            const auto *halves = static_cast<const u16 *>(r.data.mapped);
            const auto *words = static_cast<const u32 *>(r.data.mapped);
            const auto *floats = static_cast<const float *>(r.data.mapped);
            const u32 format = (r.info >> 7) & 0x3f, number = (r.info >> 13) & 7, mode = r.info & 3;
            const float scale = std::ldexp(1.0f, static_cast<i32>(r.info << 10) >> 26);
            // Component k of pixel i, times 2^bias.
            // Red and blue exchanged where the resolve asks (RB_COPY_DEST_INFO bit 24).
            const bool swap_rb = (r.info >> 24) & 1;
            const auto value = [&](size_t i, u32 k) -> float {
                if (swap_rb && k != 1 && k != 3) k ^= 2;
                if (r.float32) return floats[4 * i + k] * scale;
                if (!r.packed10) return half_to_float(halves[4 * i + k]) * scale;
                const u32 w = words[i];
                return (k == 3 ? static_cast<float>(w >> 30) / 3.0f : static_cast<float>((w >> (10 * k)) & 0x3ff) / 1023.0f) * scale;
            };
            if (r.traced) {
                if (!r.packed10 && !r.float32) dump_wide_resolve(r, halves, scale);
                else {
                    std::vector<u16> as_halves(size_t{r.rect_w} * r.rect_h * 4);
                    for (size_t i = 0; i < as_halves.size() / 4; ++i)
                        for (u32 k = 0; k < 4; ++k) as_halves[4 * i + k] = static_cast<u16>(float_to_half(value(i, k) / scale));
                    dump_wide_resolve(r, as_halves.data(), scale);
                }
            }
            const auto component = [&](float v) -> u32 {
                if (format == 32 || format == 31 || format == 30) return float_to_half(v);
                // As integers (number 2 unsigned, 3 signed): each value rounded and clamped.
                if (number == 2) return static_cast<u32>(std::nearbyint(std::clamp(std::isnan(v) ? 0.0f : v, 0.0f, 65535.0f)));
                if (number == 3) return static_cast<u16>(static_cast<i16>(std::nearbyint(std::clamp(std::isnan(v) ? 0.0f : v, -32768.0f, 32767.0f))));
                if (number == 1) return static_cast<u16>(static_cast<i16>(std::nearbyint(std::clamp(std::isnan(v) ? 0.0f : v, -1.0f, 1.0f) * 32767.0f)));
                return static_cast<u32>(std::nearbyint(std::clamp(std::isnan(v) ? 0.0f : v, 0.0f, 1.0f) * 65535.0f));
            };
            const auto swapped = [&](u32 v) {
                switch (mode) {
                    case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                    case 2: return std::byteswap(v);
                    case 3: return (v << 16) | (v >> 16);
                    default: return v;
                }
            };
            u8 *const base = out;
            // A component into a field of so many bits by the number type (xenos_resolve.comp's field).
            const auto field = [&](float v, u32 bits) -> u32 {
                const u32 mask = (1u << bits) - 1;
                const float c = std::isnan(v) ? 0.0f : v, most = static_cast<float>(mask), half_most = static_cast<float>(mask >> 1);
                if (number == 0) return static_cast<u32>(std::nearbyint(std::clamp(c, 0.0f, 1.0f) * most));
                if (number == 2) return static_cast<u32>(std::nearbyint(std::clamp(c, 0.0f, most)));
                return static_cast<u32>(static_cast<i32>(std::nearbyint(number == 1 ? std::clamp(c, -1.0f, 1.0f) * half_most : std::clamp(c, -half_most - 1.0f, half_most)))) & mask;
            };
            if (format == 6 || format == 16 || format == 17) {
                // 8:8:8:8, 10:11:11 or 11:11:10: one word a texel, x from bit 0 up (10:11:11 x and y 11 bits, z 10; 11:11:10
                // x 10, y and z 11).
                for (u32 y = 0; y < r.rect_h; ++y)
                    for (u32 x = 0; x < r.rect_w; ++x) {
                        const size_t i = size_t{y} * r.rect_w + x;
                        const size_t at = 4 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 2)};
                        if (at + 4 > size_t{r.extent}) continue;
                        const u32 word = format == 6 ? field(value(i, 0), 8) | field(value(i, 1), 8) << 8 | field(value(i, 2), 8) << 16 | field(value(i, 3), 8) << 24
                                       : format == 16 ? field(value(i, 0), 11) | field(value(i, 1), 11) << 11 | field(value(i, 2), 10) << 22
                                                      : field(value(i, 0), 10) | field(value(i, 1), 11) << 10 | field(value(i, 2), 11) << 21;
                        const u32 out_word = swapped(word);
                        std::memcpy(base + at, &out_word, 4);
                    }
            } else if (format == 30 || format == 24) {
                // 16-bit float or 16 (normalised), red alone: its value at the texel's two bytes within its swapped word
                // (as a 32-bit float target's, below).
                for (u32 y = 0; y < r.rect_h; ++y)
                    for (u32 x = 0; x < r.rect_w; ++x) {
                        const size_t i = size_t{y} * r.rect_w + x;
                        const size_t at = 2 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 1)};
                        if ((at & ~size_t{3}) + 4 > size_t{r.extent}) continue;
                        const u32 shift = 8 * static_cast<u32>(at & 2), half = component(value(i, 0));
                        u32 word;
                        std::memcpy(&word, base + (at & ~size_t{3}), 4);
                        word = (word & ~swapped(0xffffu << shift)) | swapped(half << shift);
                        std::memcpy(base + (at & ~size_t{3}), &word, 4);
                    }
            } else if (format == 25 || format == 31) {
                // 16:16 (normalised) or its float: x the low half of one 32-bit word a texel.
                for (u32 y = 0; y < r.rect_h; ++y)
                    for (u32 x = 0; x < r.rect_w; ++x) {
                        const size_t i = size_t{y} * r.rect_w + x;
                        const size_t at = 4 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 2)};
                        if (at + 4 > size_t{r.extent}) continue;
                        const u32 word = swapped(component(value(i, 0)) | component(value(i, 1)) << 16);
                        std::memcpy(base + at, &word, 4);
                    }
            } else if (format == 7) {
                // 2:10:10:10: red bits 0-9, green 10-19, blue 20-29, alpha 30-31; one 32-bit word a pixel at its tiled
                // place (a 10:10:10:2 target's own word where no bias scales it and its numbers stay unsigned normalised).
                const bool as_is = r.packed10 && scale == 1.0f && !swap_rb && !number;
                for (u32 y = 0; y < r.rect_h; ++y)
                    for (u32 x = 0; x < r.rect_w; ++x) {
                        const size_t i = size_t{y} * r.rect_w + x;
                        const size_t at = 4 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 2)};
                        if (at + 4 > size_t{r.extent}) continue;
                        const u32 word = swapped(as_is ? words[i]
                                                       : field(value(i, 0), 10) | field(value(i, 1), 10) << 10 | field(value(i, 2), 10) << 20 | field(value(i, 3), 2) << 30);
                        std::memcpy(base + at, &word, 4);
                    }
            } else
            for (u32 y = 0; y < r.rect_h; ++y)
                for (u32 x = 0; x < r.rect_w; ++x) {
                    const size_t i = size_t{y} * r.rect_w + x;
                    const size_t at = 8 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 3)};
                    if (at + 8 > size_t{r.extent}) continue;
                    const u32 pair[2] = {swapped(component(value(i, 0)) | component(value(i, 1)) << 16), swapped(component(value(i, 2)) | component(value(i, 3)) << 16)};
                    std::memcpy(base + at, pair, 8);
                }
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        } else if (((r.info >> 7) & 0x3f) == 2) {
            // An 8:8:8:8 target into 8: its red byte (red after any red-blue swap) at the texel's
            // tiled place within its word as the endian mode swaps that word (xenos_resolve.comp's
            // kind 13).
            const u32 mode = r.info & 3;
            const auto swap = [&](u32 v) {
                switch (mode) {
                    case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                    case 2: return std::byteswap(v);
                    case 3: return (v << 16) | (v >> 16);
                    default: return v;
                }
            };
            for (u32 y = 0; y < r.rect_h; ++y)
                for (u32 x = 0; x < r.rect_w; ++x) {
                    const size_t at = size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 0)};
                    if ((at & ~size_t{3}) + 4 > size_t{r.extent}) continue;
                    const u32 v = pixels[size_t{y} * r.rect_w + x], red = swap_red_blue ? (v >> 16) & 0xff : v & 0xff;
                    const u32 shift = 8 * static_cast<u32>(at & 3);
                    u32 word;
                    std::memcpy(&word, out + (at & ~size_t{3}), 4);
                    word = (word & ~swap(0xffu << shift)) | swap(red << shift);
                    std::memcpy(out + (at & ~size_t{3}), &word, 4);
                }
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        } else if (((r.info >> 7) & 0x3f) == 7) {
            // An 8:8:8:8 target into 2:10:10:10, unsigned normalised: red, green and blue widened to 10
            // bits and alpha narrowed to 2 (c times its largest value / 255, to nearest), red and blue
            // swapped first where the resolve asks; one word a texel at its tiled place, swapped by the
            // endian mode (xenos_resolve.comp's kind 12, format 7).
            const u32 mode = r.info & 3;
            const auto swap = [&](u32 v) {
                switch (mode) {
                    case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                    case 2: return std::byteswap(v);
                    case 3: return (v << 16) | (v >> 16);
                    default: return v;
                }
            };
            const auto bits = [](u32 c, u32 n) { return (c * ((1u << n) - 1) + 127) / 255; };
            for (u32 y = 0; y < r.rect_h; ++y)
                for (u32 x = 0; x < r.rect_w; ++x) {
                    const size_t at = 4 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 2)};
                    if (at + 4 > size_t{r.extent}) continue;
                    u32 v = pixels[size_t{y} * r.rect_w + x];
                    if (swap_red_blue) v = (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu);
                    const u32 word = swap(bits(v & 0xff, 10) | bits((v >> 8) & 0xff, 10) << 10 | bits((v >> 16) & 0xff, 10) << 20 | bits(v >> 24, 2) << 30);
                    std::memcpy(out + at, &word, 4);
                }
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        } else if (const u32 df = (r.info >> 7) & 0x3f; df == 3 || df == 4 || df == 5 || df == 10 || df == 15) {
            // An 8:8:8:8 target into a 16-bit packed format: each component rounded to its bits
            // (c times its largest value / 255, to nearest), red and blue swapped first where the
            // resolve asks, the 16 bits at the texel's tiled place within its word as the endian
            // mode swaps that word (xenos_resolve.comp's kind 12; the layouts the decode reads).
            const u32 mode = r.info & 3;
            const auto swap = [&](u32 v) {
                switch (mode) {
                    case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                    case 2: return std::byteswap(v);
                    case 3: return (v << 16) | (v >> 16);
                    default: return v;
                }
            };
            const auto bits = [](u32 c, u32 n) { return (c * ((1u << n) - 1) + 127) / 255; };
            for (u32 y = 0; y < r.rect_h; ++y)
                for (u32 x = 0; x < r.rect_w; ++x) {
                    const size_t at = 2 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 1)};
                    if ((at & ~size_t{3}) + 4 > size_t{r.extent}) continue;
                    u32 v = pixels[size_t{y} * r.rect_w + x];
                    if (swap_red_blue) v = (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu);
                    const u32 cr = v & 0xff, cg = (v >> 8) & 0xff, cb = (v >> 16) & 0xff, ca = v >> 24;
                    const u32 h = df == 15 ? bits(cr, 4) | bits(cg, 4) << 4 | bits(cb, 4) << 8 | bits(ca, 4) << 12
                                : df == 3  ? bits(cr, 5) | bits(cg, 5) << 5 | bits(cb, 5) << 10 | bits(ca, 1) << 15
                                : df == 4  ? bits(cr, 5) | bits(cg, 6) << 5 | bits(cb, 5) << 11
                                : df == 5  ? bits(cr, 5) | bits(cg, 5) << 5 | bits(cb, 6) << 10
                                           : cr | cg << 8;
                    const u32 shift = 8 * static_cast<u32>(at & 2);
                    u32 word;
                    std::memcpy(&word, out + (at & ~size_t{3}), 4);
                    word = (word & ~swap(0xffffu << shift)) | swap(h << shift);
                    std::memcpy(out + (at & ~size_t{3}), &word, 4);
                }
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        } else if (((r.info >> 7) & 0x3f) == 30) {
            // A 32-bit float target into 16-bit float: each pixel's half at its tiled place (two bytes),
            // within its 32-bit word as the endian mode swaps that word (the decode reads it back so:
            // the word swapped, the half at the texel's byte offset within it).
            const u32 mode = r.info & 3;
            const auto swap = [&](u32 v) {
                switch (mode) {
                    case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                    case 2: return std::byteswap(v);
                    case 3: return (v << 16) | (v >> 16);
                    default: return v;
                }
            };
            for (u32 y = 0; y < r.rect_h; ++y)
                for (u32 x = 0; x < r.rect_w; ++x) {
                    const size_t at = 2 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 1)};
                    if ((at & ~size_t{3}) + 4 > size_t{r.extent}) continue;
                    const u32 shift = 8 * static_cast<u32>(at & 2), half = float_to_half(std::bit_cast<float>(pixels[size_t{y} * r.rect_w + x]));
                    u32 word;
                    std::memcpy(&word, out + (at & ~size_t{3}), 4);
                    word = (word & ~swap(0xffffu << shift)) | swap(half << shift);
                    std::memcpy(out + (at & ~size_t{3}), &word, 4);
                }
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        } else {
            // The rectangle's pixels straight into RAM at their tiled places; the destination's
            // other bytes are left as RAM has them.
            // Four 32-bit texels whose x is aligned to 4 lie together in the layout (bits 2-3 of
            // the offset are x's low two bits: xenos_tiling.h), so each such run takes one offset.
            // The swaps chosen once, outside the loop.
            u8 *const base = out;
            const size_t limit = size_t{r.extent};
            // Into a 3D texture's slice (RB_COPY_DEST_INFO bit 3, the slice in its group of four in
            // bits 4-5: xenos_draw.cpp): the 3D layout from the group's base.
            const bool slice3d = (r.info & 8) != 0;
            const u32 z3 = (r.info >> 4) & 7; // the slice in its eight; its group's 16 KB before the base
            const auto store = [&](auto convert) {
                for (u32 y = 0; y < r.rect_h; ++y) {
                    const u32 gy = r.rect_y + y;
                    const u32 *row = pixels + size_t{y} * r.rect_w;
                    for (u32 x = 0; x < r.rect_w;) {
                        const u32 gx = r.rect_x + x;
                        const u32 run = std::min<u32>(4 - (gx & 3), r.rect_w - x);
                        const size_t at = 4 * size_t{slice3d ? X::tiled_offset_3d_32(gx, gy, z3) - (z3 >> 2) * 4096 : X::tiled_offset_2d(gx, gy, r.pitch, 2)};
                        if (at + 4 * size_t{run} <= limit) {
                            u32 words[4];
                            for (u32 k = 0; k < run; ++k) words[k] = convert(row[x + k]);
                            std::memcpy(base + at, words, 4 * size_t{run});
                        }
                        x += run;
                    }
                }
            };
            const u32 mode = r.info & 3;
            const auto by_mode = [&](auto pre) {
                switch (mode) {
                    case 1: store([&](u32 v) { v = pre(v); return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu); }); break;
                    case 2: store([&](u32 v) { return std::byteswap(pre(v)); }); break;
                    case 3: store([&](u32 v) { v = pre(v); return (v << 16) | (v >> 16); }); break;
                    default: store([&](u32 v) { return pre(v); }); break;
                }
            };
            if (swap_red_blue) by_mode([](u32 v) { return (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu); });
            else by_mode([](u32 v) { return v; });
            // A store from this host thread, which the layer's protection does not see: noted.
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        }
        if (encoded) {
            if (in_ram) {
                const u32 differ = store_encoded(r, memory->ram + r.address, check.data());
                ++encode_checks[0];
                if (differ) {
                    ++encode_checks[1];
                    std::fprintf(stderr, "[xenos renderer] VERIFY_ENCODE: resolve %llu into %08x (%ux%u at %u,%u, info %08x%s%s): %u texels differ\n",
                                 static_cast<unsigned long long>(r.serial), r.address, r.rect_w, r.rect_h, r.rect_x, r.rect_y, r.info,
                                 r.depth ? ", depth" : "", r.wide ? ", 64-bit" : "", differ);
                }
                if (encode_checks[0] % 500 == 0)
                    std::fprintf(stderr, "[xenos renderer] VERIFY_ENCODE: %llu resolves checked, %llu differed\n",
                                 static_cast<unsigned long long>(encode_checks[0]), static_cast<unsigned long long>(encode_checks[1]));
            }
            free_buffer(r.encoded);
        }
        free_buffer(r.data);
    }
    // The command processor may read these destinations from RAM again (and stop counting them
    // pending) once it sees their numbers.
    u64 newest = 0;
    for (const auto &r : slot.readbacks) newest = std::max(newest, r.serial);
    if (newest && retired_out && newest > retired_out->load(std::memory_order_relaxed)) retired_out->store(newest, std::memory_order_release);
    slot.readbacks.clear();
    if (slot.queries && !slot.phases.empty()) {
        // XBOX360_RENDER_TIMES=5: the batch's intervals by kind (stamp 1 after the uploads, the
        // phases' from 2, the batch's end after them).
        const size_t k = slot.phases.size();
        std::vector<u64> ts(k + 2);
        vkGetQueryPoolResults(device, slot.queries, 0, static_cast<u32>(ts.size()), ts.size() * 8, ts.data(), 8, VK_QUERY_RESULT_64_BIT);
        const auto d = [&](size_t a, size_t b) { return ts[b] > ts[a] ? double(ts[b] - ts[a]) * times.period / 1e6 : 0.0; };
        times.uploads_gpu += d(0, 1);
        times.batches_gpu += d(0, k + 1);
        times.phase_ms[PHASE_OTHER] += d(0, 1);
        for (size_t i = 0; i < k; ++i) {
            const phase_note &p = slot.phases[i];
            const double t = d(1 + i, 2 + i);
            times.phase_ms[p.kind] += t;
            ++times.phase_n[p.kind];
            if (p.kind == PHASE_PASS || p.kind == PHASE_CLEAR || p.kind == PHASE_EDRAM) {
                auto &v = times.pass_ms[{p.width | (p.kind == PHASE_CLEAR ? 0x10000u : p.kind == PHASE_EDRAM ? 0x20000u : 0u), p.height, p.samples, p.formats,
                                         p.kind == PHASE_EDRAM ? p.count / 16 * 16 : p.count}];
                v.first += t;
                ++v.second;
            }
        }
        static FILE *log = [] { const char *p = test_env("XBOX360_BATCH_LOG"); return p ? std::fopen(p, "w") : nullptr; }();
        if (log) {
            const auto &m = slot.makeup;
            std::fprintf(log, "%.4f %.4f %u %u %u %u %u %u %u %u %u %llu\n", d(0, 1), d(0, k + 1), m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], slot.parts,
                         static_cast<unsigned long long>(slot.interp_cost));
        }
    } else if (slot.queries && !slot.kinds.empty()) {
        std::vector<u64> ts(slot.kinds.size() + 2);
        vkGetQueryPoolResults(device, slot.queries, 0, static_cast<u32>(ts.size()), ts.size() * 8, ts.data(), 8, VK_QUERY_RESULT_64_BIT);
        const auto d = [&](size_t a, size_t b) { return ts[b] > ts[a] ? double(ts[b] - ts[a]) * times.period / 1e6 : 0.0; };
        times.uploads_gpu += d(0, 1);
        if (times.whole) {
            times.batches_gpu += d(0, slot.kinds.size() + 1);
            gpu_busy_ns.fetch_add(static_cast<u64>(d(0, slot.kinds.size() + 1) * 1e6), std::memory_order_relaxed);
            // XBOX360_BATCH_LOG=path: each batch's GPU time and makeup, a line each.
            static FILE *log = [] { const char *p = test_env("XBOX360_BATCH_LOG"); return p ? std::fopen(p, "w") : nullptr; }();
            if (log) {
                const auto &k = slot.makeup;
                std::fprintf(log, "%.4f %.4f %u %u %u %u %u %u %u %u %u %llu\n", d(0, 1), d(0, slot.kinds.size() + 1), k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7],
                             slot.parts, static_cast<unsigned long long>(slot.interp_cost));
            }
        }
        // XBOX360_RENDER_TIMES=3: each traced batch's GPU time, its uploads and each command's.
        if (slot.traced && times.each) {
            std::fprintf(stderr, "[xenos batch] %zu commands, GPU %.3f ms (uploads %.3f):", slot.kinds.size(), d(0, slot.kinds.size() + 1), d(0, 1));
            for (size_t n = 0; n < slot.kinds.size(); ++n) std::fprintf(stderr, " %c%.3f", "drc"[slot.kinds[n]], d(n + 1, n + 2));
            std::fprintf(stderr, "\n");
        }
        for (size_t n = 0; n < slot.kinds.size() && !times.whole; ++n) {
            const double t = d(n + 1, n + 2);
            if (slot.kinds[n] == 0) {
                times.draws_gpu += t;
                ++times.draws;
                if (n < slot.draw_keys.size() && slot.draw_keys[n].ps) {
                    auto &v = times.by_shader[{slot.draw_keys[n].ps, slot.draw_keys[n].vs ^ (slot.draw_keys[n].ps_words >> 31)}]; // (its lowest bit: interpreted)
                    v.ms += t;
                    ++v.n;
                    v.longest = std::max(v.longest, t);
                    v.ps_words = slot.draw_keys[n].ps_words;
                }
            } else if (slot.kinds[n] == 1) {
                times.resolves_gpu += t;
            } else {
                times.clears_gpu += t;
            }
        }
    }
    slot.kinds.clear();
    free_made(slot.made);
    if (pool_idle && batch_number % POOL_TRIM_EVERY == 0) trim_pools();
    slot.used = false;
    completed = slot.number;
    finished_submission.store(completed, std::memory_order_release);
    // A composed picture's publication (present), once its batch is done.
    for (auto &ready : slot.on_retire) ready();
    slot.on_retire.clear();
    // The words waiting for this batch (and those before it).
    size_t done = 0;
    while (done < later_writes.size() && later_writes[done].after <= completed) {
        write_now(later_writes[done].at, later_writes[done].stored);
        ++done;
    }
    later_writes.erase(later_writes.begin(), later_writes.begin() + static_cast<std::ptrdiff_t>(done));
    const auto t2 = job_times::clock::now();
    job_now.results_ns += ns_between(t1, t2);
    if (times.on) {
        times.waited += job_times::ms(t0, t1);
        times.readback += job_times::ms(t1, t2);
    }
}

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

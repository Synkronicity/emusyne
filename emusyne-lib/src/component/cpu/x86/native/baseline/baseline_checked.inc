    // LDR/STR, unsigned immediate, unscaled immediate or register offset, any size and extension,
    // and LDP/STP of W or X registers with a signed offset. No writeback forms.
    struct checked_access_form {
        u8 size{};
        u8 rt{31}, rt2{31}, rn{31}, rm{31};
        u8 extend{}, shift{};
        u8 load_kind{};
        bool store{}, pair{}, register_offset{}, valid{};
        i64 offset{};
    };
    static checked_access_form decode_checked_access(u32 word) {
        checked_access_form f{};
        if ((word & 0x3a000000u) == 0x28000000u) {
            const u32 opc = word >> 30, mode = (word >> 23) & 3;
            if ((word & 0x04000000u) || mode != 2 || (opc != 0 && opc != 2)) return f;
            f.pair = true;
            f.size = opc == 2 ? 8 : 4;
            f.store = !(word & (1u << 22));
            f.offset = static_cast<i64>(static_cast<i32>(word << 10) >> 25) * f.size;
            f.rt = word & 31;
            f.rt2 = (word >> 10) & 31;
            f.rn = (word >> 5) & 31;
            f.valid = f.rn != 31;
            return f;
        }
        const bool unsigned_offset = (word & 0x3b000000u) == 0x39000000u;
        const bool unscaled = (word & 0x3b200c00u) == 0x38000000u;
        const bool register_offset = (word & 0x3b200c00u) == 0x38200800u;
        if ((!unsigned_offset && !unscaled && !register_offset) || (word & 0x04000000u))
            return f;
        const u32 size = word >> 30, opc = (word >> 22) & 3;
        f.size = static_cast<u8>(1u << size);
        f.rt = word & 31;
        f.rn = (word >> 5) & 31;
        if (opc == 0) f.store = true;
        else if (opc == 2) { if (size == 3) return f; f.load_kind = 1; }
        else if (opc == 3) { if (size >= 2) return f; f.load_kind = 2; }
        if (unsigned_offset) {
            f.offset = static_cast<i64>(((word >> 10) & 0xfffu) << size);
        } else if (unscaled) {
            f.offset = static_cast<i64>(static_cast<i32>(word << 11) >> 23);
        } else {
            f.register_offset = true;
            f.rm = (word >> 16) & 31;
            f.extend = (word >> 13) & 7;
            f.shift = (word & (1u << 12)) ? static_cast<u8>(size) : 0;
            if (f.extend != 2 && f.extend != 3 && f.extend != 6 && f.extend != 7) return f;
        }
        f.valid = f.rn != 31;
        return f;
    }

    static void note_checked_ram(C *cpu, const u32 *site) {
        auto &run = static_cast<state *>(cpu->native_state)->checked_ram_runs[checked_ram_slot(site)];
        if (run.site != site) run = {site, 0};
        if (++run.count == checked_demotion_run)
            cpu->native_queue_checked_demotion(reinterpret_cast<uintptr_t>(site));
    }

    static void forget_checked_ram(C *cpu, const u32 *site) {
        auto &run = static_cast<state *>(cpu->native_state)->checked_ram_runs[checked_ram_slot(site)];
        if (run.site == site) run.count = 0;
    }

    static u64 baseline_checked_access(C *cpu, u64 *image, const u32 *site) {
        const checked_access_form f = decode_checked_access(*site);
        if (!f.valid) std::abort();
        u64 address = image[f.rn] + static_cast<u64>(f.offset);
        if (f.register_offset) {
            const u64 index = image[f.rm];
            address += (f.extend == 2          ? static_cast<u64>(static_cast<u32>(index))
                        : f.extend == 6 ? static_cast<u64>(static_cast<i64>(static_cast<i32>(index)))
                        : index) << f.shift;
        }
        const u64 write_base = reinterpret_cast<uintptr_t>(cpu->host_mmu_write_window);
        const u64 read_base = reinterpret_cast<uintptr_t>(cpu->host_mmu_window);
        const bool write_window = write_base && write_base != read_base && address >= write_base &&
                                  address - write_base < (u64{1} << 32);
        const u64 base = write_window ? write_base : read_base;
        const u32 linear = static_cast<u32>(address - base);
        bool write = f.store || write_window;
        const u32 bytes = f.size * (f.pair ? 2u : 1u);
        if ((linear & 0xfffu) <= 0x1000u - bytes && cpu->host_mmu_mapping_flags && cpu->host_mmu_permissions &&
            cpu->host_mmu_physical_page) {
            u32 mapped;
            if (cpu->host_mmu_window_maps(linear, write, mapped) && cpu->ram_at(mapped, bytes)) {
                cpu->host_mmu_refresh_tlb_host_page(linear, mapped);
                note_checked_ram(cpu, site);
                return 1;
            }
            forget_checked_ram(cpu, site);
            bool decoded;
            if (f.store && cpu->host_mmu_code_page_store(linear, bytes, mapped, decoded)) {
                u8 *const host = cpu->ram_at(mapped, bytes);
                u8 next[16];
                for (u32 r = 0; r < (f.pair ? 2u : 1u); ++r) {
                    const u64 value = (r ? f.rt2 : f.rt) == 31 ? 0 : image[r ? f.rt2 : f.rt];
                    for (u32 b = 0; b < f.size; ++b) next[r * f.size + b] = static_cast<u8>(value >> (8 * b));
                }
                const bool changed = std::memcmp(host, next, bytes) != 0;
                if (!changed) return 0;
                if (!decoded) {
                    std::memcpy(host, next, bytes);
                    cpu->bump_code_page_span(mapped, bytes);
                    return 0;
                }
            }
        } else {
            forget_checked_ram(cpu, site);
        }
        cpu->host_mmu_fault_publish_pins(image, reinterpret_cast<uintptr_t>(site), linear, write);
#if defined(PC_CI_ONE_WINDOW)
        write = write || cpu->host_mmu_fault_cell_writes(linear);
#endif
        // Every page of the access translates before any byte moves.
        u32 part_linear[2]{linear, 0}, part_size[2]{bytes, 0}, physical[2]{};
        u32 parts = 1;
        if (const u32 first = 0x1000u - (linear & 0xfffu); bytes > first) {
            part_size[0] = first;
            part_linear[1] = linear + first;
            part_size[1] = bytes - first;
            parts = 2;
        }
        bool ram = true;
        for (u32 n = 0; n < parts; ++n) {
            physical[n] = cpu->checked_data_xlate(part_linear[n], part_size[n], write);
            ram &= cpu->ram_at(physical[n], part_size[n]) != nullptr;
        }
        const u8 registers[2]{f.rt, f.rt2};
        const auto extend = [&](u64 value) -> u64 {
            const u32 bits = f.size * 8;
            if (bits == 64) return value;
            if (f.load_kind == 0) return value & ((u64{1} << bits) - 1);
            const i64 wide = static_cast<i64>(value << (64 - bits)) >> (64 - bits);
            return f.load_kind == 1 ? static_cast<u64>(wide)
                                    : static_cast<u64>(static_cast<u32>(wide));
        };
        bool unaliased = false;
        for (u32 n = 0; ram && !write && n < parts; ++n)
            unaliased |= cpu->pending_ram(physical[n] & ~0xfffu, 0x1000u);
        if (ram && (write || unaliased)) {
            const auto byte_host = [&](u32 at) {
                return at < part_size[0] ? cpu->ram_at(physical[0] + at, 1)
                                         : cpu->ram_at(physical[1] + (at - part_size[0]), 1);
            };
            bool changed = false;
            for (u32 r = 0; r < (f.pair ? 2u : 1u); ++r) {
                const u32 at = r * f.size;
                if (f.store) {
                    const u64 value = registers[r] == 31 ? 0 : image[registers[r]];
                    for (u32 b = 0; b < f.size; ++b) {
                        u8 *const host = byte_host(at + b);
                        const u8 next = static_cast<u8>(value >> (8 * b));
                        changed |= *host != next;
                        *host = next;
                    }
                } else {
                    u64 value{};
                    for (u32 b = 0; b < f.size; ++b)
                        value |= static_cast<u64>(*byte_host(at + b)) << (8 * b);
                    if (registers[r] != 31) image[registers[r]] = extend(value);
                }
            }
            if (f.store && changed)
                for (u32 n = 0; n < parts; ++n)
                    cpu->bump_code_page_span(physical[n], part_size[n]);
            cpu->host_mmu_fault_resume_pins();
            return 0;
        }
        cpu->host_mmu_fault_resume_pins();
        if (ram) return 1;

        const auto byte_physical = [&](u32 at) {
            return at < part_size[0] ? physical[0] + at : physical[1] + (at - part_size[0]);
        };
        const auto read_part = [&](u32 at, u32 size) -> u64 {
            if (parts == 1) {
                const u32 p = physical[0] + at;
                return size == 1 ? cpu->template read_physical<u8>(p)
                     : size == 2  ? cpu->template read_physical<u16>(p)
                     : size == 4  ? cpu->template read_physical<u32>(p)
                                 : cpu->template read_physical<u64>(p);
            }
            u64 value{};
            for (u32 b = 0; b < size; ++b)
                value |= static_cast<u64>(cpu->template read_physical<u8>(byte_physical(at + b)))
                         << (8 * b);
            return value;
        };
        const auto write_part = [&](u32 at, u32 size, u64 value) {
            if (parts == 1) {
                const u32 p = physical[0] + at;
                if (size == 1) cpu->template write_physical<u8>(p, static_cast<u8>(value));
                else if (size == 2) cpu->template write_physical<u16>(p, static_cast<u16>(value));
                else if (size == 4) cpu->template write_physical<u32>(p, static_cast<u32>(value));
                else cpu->template write_physical<u64>(p, value);
                return;
            }
            for (u32 b = 0; b < size; ++b)
                cpu->template write_physical<u8>(byte_physical(at + b),
                                                 static_cast<u8>(value >> (8 * b)));
        };
        for (u32 r = 0; r < (f.pair ? 2u : 1u); ++r) {
            const u32 at = r * f.size;
            if (f.store) {
                write_part(at, f.size, registers[r] == 31 ? 0 : image[registers[r]]);
            } else {
                const u64 value = extend(read_part(at, f.size));
                if (registers[r] != 31) image[registers[r]] = value;
            }
        }
        return 0;
    }

    static bool derive_checked(const native_ci::instruction_template &raw, u8 mode,
                               native_ci::instruction_template &out, std::string &error) {
        using L = baseline_template_library;
        const auto code = raw.bytes();
        const size_t total = code.size() / 4, hot = raw.cold_offset() / 4;
        const size_t tail = raw.tail_offset() / 4;
        std::vector<u32> old(total);
        std::memcpy(old.data(), code.data(), code.size());
        struct insertion { size_t at, words; bool self_write; u8 cycle_register{UINT8_MAX}; };
        std::vector<insertion> insertions;
        bool store = false;
        for (const auto &site : raw.recovery_sites()) {
            const bool load = site.access == native_ci::fault_access::load;
            if (!((load && (mode & 1)) || (!load && (mode & 2)))) continue;
            const auto form = decode_checked_access(old[site.offset / 4]);
            if (!form.valid) {
                error = "Checked copied access has an unsupported instruction form";
                return false;
            }
            if (site.cycle_register != UINT8_MAX &&
                (site.cycle_register >= 30 || site.cycle_register == 18 || site.cycle_register == 19)) {
                error = "Checked copied REP count is not in a register the stub restores";
                return false;
            }
            store |= !load;
            insertions.push_back({site.offset / 4, 1, false, site.cycle_register});
        }
        constexpr size_t self_write_words = 6;
        if (store) insertions.push_back({tail, self_write_words, true});
        const auto before = [&](size_t index, bool inclusive) {
            size_t n = 0;
            for (const auto &insert : insertions)
                if (inclusive ? insert.at <= index : insert.at < index) n += insert.words;
            return n;
        };
        size_t count = 0;
        for (const auto &insert : insertions) count += insert.words;
        const auto moved = [&](size_t index) {
            return index < hot ? index + before(index, true) : index + count;
        };
        const auto target = [&](size_t index) {
            return index < hot ? index + before(index, false) : index + count;
        };
        std::vector<bool> owned(total);
        for (const auto &patch : raw.patches())
            if (patch.kind == native_ci::patch_kind::cold_link ||
                patch.kind == native_ci::patch_kind::edge ||
                patch.kind == native_ci::patch_kind::service_link)
                owned[patch.offset / 4] = true;

        std::vector<u32> words;
        words.reserve(total + count + insertions.size() * 80);
        for (size_t index = 0; index < total; ++index) {
            for (const auto &insert : insertions) {
                if (insert.at != index || index >= hot) continue;
                if (insert.self_write) {
                    // movz/movk x9; ldrb w9,[x19,x9]; cbnz w9
                    words.insert(words.end(), {0xd2800009u, 0xf2a00009u, 0xf2c00009u,
                                               0xf2e00009u, 0x38696a69u, 0x35000009u});
                } else {
                    words.push_back(0x14000000u); // b
                }
            }
            u32 word = old[index];
            if (!owned[index]) {
                i64 displacement{};
                bool relative = true;
                if ((word & 0x9f000000u) == 0x10000000u) {
                    const i64 bytes = static_cast<i64>(static_cast<i32>(
                        ((((word >> 5) & 0x7ffffu) << 2) | ((word >> 29) & 3u)) << 11) >> 11);
                    if (bytes % 4) { error = "Checked stencil ADR is not word aligned"; return false; }
                    displacement = bytes / 4;
                } else if ((word & 0xfc000000u) == 0x14000000u) {
                    displacement = static_cast<i32>(word << 6) >> 6;
                } else if ((word & 0xff000010u) == 0x54000000u ||
                           (word & 0x7e000000u) == 0x34000000u) {
                    displacement = static_cast<i32>(word << 8) >> 13;
                } else if ((word & 0x7e000000u) == 0x36000000u) {
                    displacement = static_cast<i32>(word << 13) >> 18;
                } else if ((word & 0x7c000000u) == 0x94000000u ||
                           (word & 0x9f000000u) == 0x90000000u ||
                           (word & 0x3b000000u) == 0x18000000u) {
                    error = "Checked stencil has an unsupported PC-relative instruction";
                    return false;
                } else {
                    relative = false;
                }
                if (relative) {
                    const i64 destination = static_cast<i64>(index) + displacement;
                    if (destination < 0 || destination > static_cast<i64>(total)) {
                        error = "Checked stencil branch leaves its template";
                        return false;
                    }
                    const i64 shifted = static_cast<i64>(target(static_cast<size_t>(destination))) -
                                        static_cast<i64>(moved(index));
                    if (!native_ci::relocate_branch(word, shifted * 4)) {
                        error = "Checked stencil branch is out of range";
                        return false;
                    }
                }
            }
            words.push_back(word);
        }
        std::vector<native_ci::patch> patches;
        for (auto patch : raw.patches()) {
            patch.offset = moved(patch.offset / 4) * 4;
            if (patch.kind == native_ci::patch_kind::cold_link)
                patch.initial_bits = target(patch.initial_bits / 4) * 4;
            patches.push_back(patch);
        }
        std::vector<native_ci::recovery_site> sites(raw.recovery_sites().begin(),
                                                    raw.recovery_sites().end());
        for (auto &site : sites) {
            site.offset = moved(site.offset / 4) * 4;
            site.first_visible_mutation = moved(site.first_visible_mutation / 4) * 4;
        }

        const u32 budget = baseline_host_register(X86_JIT_HR_BUDGET);
        const auto link = [&](size_t destination, bool cold) {
            patches.push_back({.kind = native_ci::patch_kind::cold_link,
                               .offset = (words.size() - 1) * 4,
                               .initial_bits = destination * 4, .reg = cold});
        };
        const auto constant_at = [&](size_t at, u32 reg, u64 parameter) {
            patches.push_back({.kind = native_ci::patch_kind::constant64,
                               .offset = at * 4, .parameter_id = parameter,
                               .reg = static_cast<u8>(reg)});
        };
        const auto constant = [&](u32 reg, u64 parameter) {
            constant_at(words.size(), reg, parameter);
            words.insert(words.end(), {0xd2800000u | reg, 0xf2a00000u | reg,
                                       0xf2c00000u | reg, 0xf2e00000u | reg});
        };
        const auto field = [&](u32 word, u64 parameter) {
            patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                               .offset = words.size() * 4, .parameter_id = parameter,
                               .scale_log2 = 3});
            words.push_back(word);
        };
        const auto restore = [&] {
            words.insert(words.end(), {0xf9407fea, 0xd51b420a}); // ldr x10,[sp,#248]; msr nzcv
            for (u32 r = 0; r < 18; r += 2) // ldp xR,xR+1,[sp,#8R]
                words.push_back(0xa9400000u | ((r) << 15) | ((r + 1) << 10) | (31u << 5) | r);
            words.push_back(0xf9404ff3u); // ldr x19,[sp,#152]
            for (u32 r = 20; r < 30; r += 2)
                words.push_back(0xa9400000u | ((r) << 15) | ((r + 1) << 10) | (31u << 5) | r);
            words.insert(words.end(), {0xf9407bfeu, 0x910403ffu}); // ldr x30; add sp,sp,#256
        };
        for (const auto &insert : insertions) {
            if (insert.self_write) {
                const size_t test = target(insert.at);
                constant_at(test, 9, L::P_SELF_WRITTEN);
                const size_t arm = words.size();
                patches.push_back({.kind = native_ci::patch_kind::cold_link,
                                   .offset = (test + self_write_words - 1) * 4,
                                   .initial_bits = arm * 4, .reg = 1});
                constant(9, L::P_SELF_WRITTEN);
                words.push_back(0x38296a7fu); // strb wzr,[x19,x9]
                if (!(mode & 4)) {
                    constant(10, L::P_GATE_EIP);
                    patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                       .offset = words.size() * 4,
                                       .parameter_id = L::P_EIP_BASE, .initial_bits = 20});
                    words.push_back(0x0b0a0294u); // add w20,wBase,w10
                }
                constant(9, L::P_GATE_CYCLES);
                words.push_back(0x8b090000u | (budget << 5) | budget); // add R,R,x9
                field(0xf940026au, L::P_DEADLINE);
                words.push_back(0x8b00014au | (budget << 16));
                field(0xf940026bu, L::P_CLOCK_BIAS);
                words.push_back(0x8b0b014au);
                field(0xf900026au, L::P_CYCLES);
                field(0xf900027fu, L::P_GATE_NBP);
                field(0xf900027fu, L::P_GATE_NBCI);
                words.push_back(0x52800029u); // mov w9,#1
                constant(10, L::P_VIRTUAL_END);
                words.insert(words.end(), {0x8b0a026au, 0x39000149u}); // strb w9
                patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                                   .offset = words.size() * 4,
                                   .parameter_id = L::P_RETURN_REG, .initial_bits = 15});
                field(0xf940026fu, L::P_FORCED_BOUNDARY); // ldr xRet
                words.push_back(0xd2800017u); // mov x23,#0
                patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                   .offset = words.size() * 4,
                                   .parameter_id = L::P_RETURN_REG, .initial_bits = 15});
                words.push_back(0xd61f01e0u); // br xRet
                continue;
            }
            const size_t check = target(insert.at), access = moved(insert.at);
            const size_t stub = words.size();
            patches.push_back({.kind = native_ci::patch_kind::cold_link, .offset = check * 4,
                               .initial_bits = stub * 4, .reg = 1});
            words.push_back(0xd10403ffu); // sub sp,sp,#256
            for (u32 r = 0; r < 30; r += 2) // stp xR,xR+1,[sp,#8R]
                words.push_back(0xa9000000u | (r << 15) | ((r + 1) << 10) | (31u << 5) | r);
            words.insert(words.end(), {0xf9007bfeu, // str x30,[sp,#240]
                                       0xd53b420au, 0xf9007feau}); // mrs x10,nzcv; str [sp,#248]
            constant(2, L::P_EXC_PREFIX);
            field(0xf940026au, L::P_DEADLINE); // ldr x10
            words.push_back(0x8b00014au | (budget << 16)); // add x10,x10,R
            field(0xf940026bu, L::P_MASTER); // ldr x11
            words.push_back(0xf900016au); // str x10,[x11]
            field(0xf940026bu, L::P_CLOCK_BIAS); // ldr x11
            words.insert(words.end(), {0x8b0b014au, 0x8b02014au});
            field(0xf900026au, L::P_CYCLES); // str x10
            words.insert(words.end(), {0xaa1303e0u, 0x910003e1u, // mov x0,x19; mov x1,sp
                                       0x10000002u}); // adr x2
            link(access, false);
            constant(9, L::P_CHECKED_SERVICE);
            words.push_back(0xd63f0120u); // blr x9
            field(0xf940026au, L::P_MASTER); // ldr x10
            words.push_back(0xf940014au); // ldr x10,[x10]
            field(0xf940026bu, L::P_DEADLINE); // ldr x11
            words.push_back(0xcb0b014au); // sub x10,x10,x11
            if (const u32 count = insert.cycle_register; count != UINT8_MAX) {
                words.insert(words.end(), {
                    0xf94003ebu | (budget << 10), // ldr x11,[sp,#8R]
                    0xcb0b014bu, // sub x11,x10,x11
                    0xf94003e9u | (count << 10), // ldr x9,[sp,#8C]
                    0x8b0b0129u, // add x9,x9,x11
                    0xf90003e9u | (count << 10)}); // str x9,[sp,#8C]
            }
            words.push_back(0xf90003eau | (budget << 10)); // str x10,[sp,#8R]
            const size_t branch = words.size();
            words.push_back(0xb5000000u); // cbnz x0
            restore();
            words.push_back(0x14000000u); // b
            link(access + 1, false);
            words[branch] |= static_cast<u32>((words.size() - branch) & 0x7ffffu) << 5;
            restore();
            words.push_back(0x14000000u); // b
            link(access, false);
        }
        return out.define_aarch64(words, patches, sites, error, raw.order(),
                                  (hot + count) * 4);
    }

    static const native_ci::instruction_template *baseline_checked_variant(
            const native_ci::instruction_template &raw, u8 mode, std::string &error) {
        struct entry {
            std::unique_ptr<native_ci::instruction_template> variant;
            std::string error;
        };
        static std::mutex lock;
        static std::map<std::pair<const native_ci::instruction_template *, u8>, entry> cache;
        std::lock_guard<std::mutex> guard(lock);
        auto &slot = cache[{&raw, mode}];
        if (!slot.variant && slot.error.empty()) {
            auto variant = std::make_unique<native_ci::instruction_template>();
            if (derive_checked(raw, mode, *variant, slot.error)) slot.variant = std::move(variant);
        }
        if (!slot.variant) error = slot.error;
        return slot.variant.get();
    }

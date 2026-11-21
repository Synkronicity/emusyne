#pragma once
#include "host_mmu.h"
#include "client.h"

namespace X86::host_mmu {
struct memory_layout {
    u32 ram_bytes{}, lfb_base{}, lfb_bytes{};
    bool lfb_active{}, legacy_hole{};
    bool (*settle_pending)(void *context, u32 physical, u32 bytes, bool write){};
    static constexpr u32 settle_bytes = 1;
    bool (*pending)(void *context, u32 physical, bool write){};
    bool pending_after_settle(u32 physical, bool write) const {
        return pending && pending(settle_context, physical, write);
    }
    void *settle_context{};
    bool is_lfb(u32 address) const {
        return lfb_active && address >= lfb_base && address - lfb_base < lfb_bytes;
    }

    bool is_hole(u32 address) const {
        return legacy_hole && address >= 0xa0000 && address < 0x100000;
    }
};
// The store may land in the very table that maps its own page, a self-mapped page table, as the
// Xbox kernel's PDE writes do.
template<class C> bool release_store_target(C &cpu, u32 linear, u32 physical) {
    const auto recorded = [&] {
        u32 table_page{};
        return visit_client_cpu(cpu, [&](auto &c) {
            return c.host_mmu_translation_table(linear, table_page);
        });
    };
    const bool recorded_before = recorded();
    (void)page_table_write_fault(physical);
    if (!recorded_before || recorded()) return true;
    u32 again{};
    return visit_client_cpu(cpu, [&](auto &c) { return c.host_mmu_translate(linear, true, again); }) &&
           again == physical;
}

template<class C> bool prepare_alias(C &cpu, const memory_layout &layout, u32 linear, u32 physical, bool write) {
    const bool direct_lfb = layout.is_lfb(physical);
    if (!direct_lfb && physical >= layout.ram_bytes) return false;
    if (layout.is_hole(physical)) return false;
    if (layout.settle_pending && !direct_lfb) (void)layout.settle_pending(layout.settle_context, physical, memory_layout::settle_bytes, write);
    if (!direct_lfb && layout.pending_after_settle(physical, write)) return false;

    const auto recorded = [&] {
        u32 table_page{};
        return visit_client_cpu(cpu, [&](auto &selected_cpu) {
            return selected_cpu.host_mmu_translation_table(linear, table_page);
        });
    };
    const bool recorded_before = write && !direct_lfb && recorded();
    if (write && !direct_lfb) {
        (void)page_table_write_fault(physical);
        if (visit_client_cpu(cpu, [physical](auto &selected_cpu) {
                return selected_cpu.host_mmu_physical_is_code(physical);
            }))
            return false;
    }
    // The store may land in the very table that maps its own page, a self-mapped page table, as
    // the Xbox kernel's PTE writes do.
    if (recorded_before && !recorded()) return false;
    if (context_cache_active()) {
        u32 table_page{};
        const bool found = visit_client_cpu(cpu, [&](auto &selected_cpu) {
            return selected_cpu.host_mmu_translation_table(linear, table_page);
        });
        if (found && !track_page_table(table_page)) return false;
    }
    if (!map_page(linear, physical, write)) return false;
    // A write translation has already established read permission and both A/D transitions.
    if (write && !map_page(linear, physical, false)) return false;
    return true;
}

template<class C> bool repair_fault(C &cpu, const memory_layout &layout, u32 linear, bool write, const u64 *host_gprs, u64 host_pc,
                          const u64 *host_vregs, u64 *resume_pc, bool aperture_overrun,
                          const u64 *host_flags = nullptr, const void *host_fxsave = nullptr) {
#if defined(EMUSYNE_X64_PARA)
#if defined(EMUSYNE_X64_PARA)
    visit_client_cpu(cpu, [host_gprs, host_pc, host_vregs, host_flags, host_fxsave](auto &selected_cpu) {
        selected_cpu.host_mmu_fault_publish_native(host_gprs, host_pc, host_vregs, host_flags, host_fxsave);
    });
#else
#endif
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    // Ordinary C frames are entitled to use x21-x28 for their own locals.
    visit_client_cpu(cpu, [host_gprs, host_pc, linear, write, host_vregs, host_flags](auto &selected_cpu) {
        selected_cpu.host_mmu_fault_publish_pins(host_gprs, host_pc, linear, write, host_vregs, host_flags);
    });
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    if (resume_pc && visit_client_cpu(cpu, [&](auto &selected_cpu) {
            if constexpr (std::remove_reference_t<decltype(selected_cpu)>::hot_slow)
                return selected_cpu.host_mmu_validation_fault_redirect(
                    host_pc, linear, write, *resume_pc);
            else
                return false;
        })) return true;
#endif
#else
#endif
    if (aperture_overrun || visit_client_cpu(cpu, [linear](auto &selected_cpu) {
            return selected_cpu.host_mmu_fault_needs_segment_check(linear);
        })) {
        note_bail(bail_kind::segment_tail);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
    u32 physical{};
#if defined(PC_CI_ONE_WINDOW)
    // A RMW's load: the instruction's fault is a write's, one fault with W=1 as the hardware's;
    // x86 has no page it may write and not read.
    const bool rmw_load = !write && X86::ci_fault::write_intent(host_pc);
    write |= rmw_load;
#endif
    if (!visit_client_cpu(cpu, [&](auto &c) { return c.host_mmu_translate(linear, write, physical); })) {
        note_bail(bail_kind::translation);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
    const bool direct_lfb = layout.is_lfb(physical);
    if (physical >= layout.ram_bytes && !direct_lfb) {
        if (resume_pc && visit_client_cpu(cpu, [&](auto &c) {
                return c.host_mmu_device_promote(host_pc, *resume_pc);
            })) {
            visit_client_cpu(cpu, [](auto &c) { c.host_mmu_fault_resume_native(); });
            return true;
        }
        note_device_bail(physical, write);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
    if (layout.is_hole(physical)) {
        note_bail(bail_kind::legacy_hole);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
    if (layout.settle_pending && !direct_lfb &&
        layout.settle_pending(layout.settle_context, physical, memory_layout::settle_bytes, write))
        note_pending_settle();
    if (!direct_lfb && layout.pending_after_settle(physical, write)) {
        note_bail(bail_kind::pending_ram);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
#if defined(PC_CI_ONE_WINDOW)
    if (rmw_load && !direct_lfb &&
        (write_alias_requires_fault(physical) ||
         visit_client_cpu(cpu, [physical](auto &c) { return c.host_mmu_physical_is_code(physical); })))
        write = false;
#endif
#if defined(EMUSYNE_X64_PARA)
    if (write && !direct_lfb && resume_pc &&
        visit_client_cpu(cpu, [physical](auto &c) { return c.host_mmu_physical_is_code(physical); })) {
        X86::host_fault::access access{};
        u32 first_linear{};
        const bool described = visit_client_cpu(cpu, [&](auto &c) {
            return c.host_mmu_fault_store_access(host_pc, host_gprs, host_flags ? *host_flags : 0,
                                                 host_fxsave, access) &&
                   c.host_mmu_write_access_linear(access, linear, first_linear);
        });
        std::array<X86::host_fault::span, 2> parts{};
        u8 count{};
        if (described && X86::host_fault::split_linear(first_linear, access.size, parts, count)) {
            std::array<u32, 2> targets{};
            std::array<X86::host_fault::backing_span, 2> backing{};
            bool ordinary_ram = true;
            // A no-op store still establishes write permission, performs A/D transitions and
            // faults on a read-only second page.
            for (u8 n = 0; n < count; ++n) {
                const bool translated = visit_client_cpu(cpu, [&](auto &c) {
                    return c.host_mmu_translate(parts[n].linear, true, targets[n]);
                });
                if (!translated || static_cast<u64>(targets[n]) + parts[n].size > layout.ram_bytes ||
                    layout.is_lfb(targets[n]) || layout.is_hole(targets[n])) {
                    ordinary_ram = false;
                    break;
                }
                backing[n] = {visit_client_cpu(cpu, [&](auto &c) {
                    return c.host_mmu_fault_ram(targets[n], parts[n].size);
                }), parts[n].size};
                if (!backing[n].bytes) { ordinary_ram = false; break; }
            }
            if (ordinary_ram && access.kind != X86::host_fault::access::form::store) {
                std::array<u8, 16> old{};
                for (u8 n = 0; n < count; ++n)
                    std::memcpy(old.data() + parts[n].offset, backing[n].bytes, parts[n].size);
                if (!X86::host_fault::complete_x64_access(access, old.data(), host_gprs,
                                                          host_flags ? *host_flags : 0))
                    ordinary_ram = false;
            }
            const auto resume_after = [&](bool promote = true) {
                auto *const gprs = const_cast<u64 *>(host_gprs);
                if (access.flags_written && host_flags)
                    *const_cast<u64 *>(host_flags) = access.flags;
                if (access.reg_write != 0xffu)
                    X86::host_fault::write_register(gprs, access.reg_write, access.reg_write_size,
                                                    access.reg_value, access.rex);
                if (access.string_step) {
                    gprs[X86::host_fault::rdi] = access.rdi;
                    gprs[X86::host_fault::rsi] = access.rsi;
                    gprs[X86::host_fault::rcx] = access.rcx;
                }
                *resume_pc = access.repeat ? host_pc : host_pc + access.length;
                if (access.fpu_image)
                    std::memcpy(const_cast<void *>(host_fxsave), access.fpu_after.data(), 512);
                if (promote && access.kind != X86::host_fault::access::form::load &&
                    access.kind != X86::host_fault::access::form::string)
                    visit_client_cpu(cpu, [](auto &c) { c.host_mmu_promote_code_store_cell(); });
                visit_client_cpu(cpu, [](auto &c) { c.host_mmu_fault_resume_native(); });
                return true;
            };
            if (ordinary_ram && access.kind == X86::host_fault::access::form::load) {
                note_code_store(code_store::load);
                return resume_after();
            }
            if (ordinary_ram && X86::host_fault::store_matches_validated_backing(
                    access, parts, count, backing, true)) {
                note_code_store(code_store::unchanged);
                if (access.kind == X86::host_fault::access::form::string)
                    for (u8 n = 0; n < count; ++n)
                        if (const auto release = repeated_string_code_store(targets[n] >> 12);
                            release != string_code_store::keep &&
                            visit_client_cpu(cpu, [&](auto &c) {
                                return c.host_mmu_release_inactive_code_page(targets[n]);
                            }))
                            note_fault_outcome(release == string_code_store::run
                                                   ? fault_outcome::code_string_release
                                                   : fault_outcome::code_string_early);
                return resume_after();
            }
            bool active_source = false, active_overlap = false;
            if (ordinary_ram)
                for (u8 n = 0; n < count; ++n) {
                    active_source |= visit_client_cpu(cpu, [&](auto &c) {
                        return c.host_mmu_active_source_page(targets[n]);
                    });
                    active_overlap |= visit_client_cpu(cpu, [&](auto &c) {
                        return c.host_mmu_active_source_overlap(targets[n], parts[n].size);
                    });
                }
            if (ordinary_ram && !active_source) {
                note_code_store(code_store::released);
                if (access.kind != X86::host_fault::access::form::string)
                    visit_client_cpu(cpu, [](auto &c) { c.host_mmu_promote_code_store_cell(); });
                for (u8 n = 0; n < count; ++n)
                    visit_client_cpu(cpu, [&](auto &c) {
                        (void)c.host_mmu_release_inactive_code_page(targets[n]);
                    });
            } else if (ordinary_ram && !active_overlap) {
                for (u8 n = 0; n < count; ++n) (void)page_table_write_fault(targets[n]);
                for (u8 n = 0; n < count; ++n)
                    visit_client_cpu(cpu, [&](auto &c) {
                        c.host_mmu_commit_offsource_store(
                            targets[n], access.bytes.data() + parts[n].offset, parts[n].size,
                            static_cast<u16>(access.mask >> parts[n].offset));
                    });
                note_code_store(code_store::offsource);
                return resume_after();
            } else if (ordinary_ram) {
                note_code_store(code_store::source);
                if (visit_client_cpu(cpu, [&](auto &c) { return c.host_mmu_set_source_exit(host_pc); })) {
                    for (u8 n = 0; n < count; ++n) (void)page_table_write_fault(targets[n]);
                    for (u8 n = 0; n < count; ++n)
                        visit_client_cpu(cpu, [&](auto &c) {
                            c.host_mmu_commit_source_store(
                                targets[n], access.bytes.data() + parts[n].offset, parts[n].size,
                                static_cast<u16>(access.mask >> parts[n].offset));
                        });
                    const bool resumed = resume_after(false);
                    // A #PF frame carries RF=1, which would suppress the breakpoint when it sits
                    // on the very next host instruction.
                    if (host_flags) *const_cast<u64 *>(host_flags) &= ~(u64{1} << 16);
                    return resumed;
                }
                if (visit_client_cpu(cpu, [](auto &c) { return c.host_mmu_fault_is_native(); })) {
                    note_bail(bail_kind::code_page);
                    visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(false); });
                }
            } else {
                note_code_store(code_store::undescribed, reinterpret_cast<const u8 *>(host_pc),
                            visit_client_cpu(cpu, [&](auto &c) {
                                return c.host_mmu_fault_store_origin(host_pc, host_gprs);
                            }));
            }
        } else {
            note_code_store(code_store::undescribed, reinterpret_cast<const u8 *>(host_pc),
                            visit_client_cpu(cpu, [&](auto &c) {
                                return c.host_mmu_fault_store_origin(host_pc, host_gprs);
                            }));
        }
    }
#endif
    if (write && !direct_lfb && !release_store_target(cpu, linear, physical)) {
        note_bail(bail_kind::translation);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
    if (write && !direct_lfb && visit_client_cpu(cpu, [physical](auto &selected_cpu) {
            return selected_cpu.host_mmu_physical_is_code(physical);
        })) {
#if defined(PC_CODE_WRITE_PROFILE)
        const bool hits_decoded_chunk = visit_client_cpu(cpu, [physical](auto &selected_cpu) {
            return selected_cpu.host_mmu_physical_hits_code_chunk(physical);
        });
        note_code_page_fault(physical, hits_decoded_chunk);
#endif
        note_bail(bail_kind::code_page);
        if (context_cache_active()) {
            u32 table_page{};
            const bool found = visit_client_cpu(cpu, [&](auto &selected_cpu) {
                return selected_cpu.host_mmu_translation_table(linear, table_page);
            });
            if (found && !track_page_table(table_page)) {
                note_bail(bail_kind::host_map);
                visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
            }
        }
        const bool transitioned = visit_client_cpu(cpu, [physical](auto &selected_cpu) {
            return selected_cpu.host_mmu_begin_code_write(physical);
        });
        const bool mapped = transitioned && map_page(linear, physical, true);
        if (!mapped) {
            if (transitioned)
                visit_client_cpu(cpu, [physical](auto &selected_cpu) {
                    selected_cpu.host_mmu_cancel_code_write(physical >> 12);
                });
            visit_client_cpu(cpu, [](auto &selected_cpu) -> void { selected_cpu.host_mmu_bail(); });
        }
        visit_client_cpu(cpu, [](auto &selected_cpu) -> void {
            selected_cpu.host_mmu_bail(false);
        });
    }
    // Proactively walking a neighbor would set A/D early.
    constexpr u32 max_batch = 16;
    u32 first_linear = linear & ~0xFFFu;
    u32 first_physical = physical & ~0xFFFu;
    u32 batch_pages = 1;
    const auto directly_mappable = [&](u32 candidate) {
        const bool candidate_lfb = layout.is_lfb(candidate);
        if (!candidate_lfb && candidate >= layout.ram_bytes) return false;
        if (layout.is_hole(candidate)) return false;
        if (layout.pending && !candidate_lfb && layout.pending(layout.settle_context, candidate, write)) return false;
        if (write && !candidate_lfb && (write_alias_requires_fault(candidate) || write_log_protected(candidate)))
            return false;
        if (write && !candidate_lfb && visit_client_cpu(cpu, [candidate](auto &selected_cpu) {
                return selected_cpu.host_mmu_physical_is_code(candidate);
            })) return false;
        return true;
    };
    const auto cached_as = [&](u32 candidate_linear, u32 candidate_physical) {
        u32 translated{};
        const bool cached = visit_client_cpu(cpu, [&](auto &selected_cpu) {
            return selected_cpu.host_mmu_cached_translate(candidate_linear, write, translated);
        });
        return cached && (translated & ~0xFFFu) == candidate_physical &&
               directly_mappable(candidate_physical);
    };
    for (u32 n = 1; n <= 3 && first_linear >= 0x1000u && first_physical >= 0x1000u; n++) {
        const u32 candidate_linear = first_linear - 0x1000u;
        const u32 candidate_physical = first_physical - 0x1000u;
        if (!cached_as(candidate_linear, candidate_physical)) break;
        first_linear = candidate_linear;
        first_physical = candidate_physical;
        batch_pages++;
    }
    while (batch_pages < max_batch) {
        const u64 candidate_linear = static_cast<u64>(first_linear) +
                                     static_cast<u64>(batch_pages) * 0x1000u;
        const u64 candidate_physical = static_cast<u64>(first_physical) +
                                       static_cast<u64>(batch_pages) * 0x1000u;
        if (candidate_linear > 0xFFFFF000ull || candidate_physical > 0xFFFFF000ull ||
            !cached_as(static_cast<u32>(candidate_linear),
                       static_cast<u32>(candidate_physical))) break;
        batch_pages++;
    }
    // A coalesced run can straddle a 4 MB PDE boundary.
    if (context_cache_active()) {
        u32 last_table = 0xFFFFF000u;
        for (u32 n = 0; n < batch_pages; n++) {
            const u32 candidate_linear = first_linear + n * 0x1000u;
            u32 table_page{};
            const bool found = visit_client_cpu(cpu, [&](auto &selected_cpu) {
                return selected_cpu.host_mmu_translation_table(candidate_linear, table_page);
            });
            if (found && table_page != last_table) {
                if (!track_page_table(table_page)) {
                    note_bail(bail_kind::host_map);
                    visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
                }
                last_table = table_page;
            }
        }
    }
    if (!map_pages(first_linear, first_physical, batch_pages, write)) {
        note_bail(bail_kind::host_map);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
#if !defined(PC_CI_ONE_WINDOW)
    // A write translation proves readable + writable and has completed both A and D.
    if (write)
        (void)map_pages(first_linear, first_physical, batch_pages, false);
#endif
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    // ucontext restores x21-x28.
    visit_client_cpu(cpu, [](auto &selected_cpu) { selected_cpu.host_mmu_fault_resume_pins(); });
#endif
#if defined(EMUSYNE_X64_PARA)
    visit_client_cpu(cpu, [](auto &selected_cpu) { selected_cpu.host_mmu_fault_resume_native(); });
#endif
    return true;
#else
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    // Ordinary C frames are entitled to use x21-x28 for their own locals.
    visit_client_cpu(cpu, [host_gprs, host_pc, linear, write, host_vregs, host_flags](auto &selected_cpu) {
        selected_cpu.host_mmu_fault_publish_pins(host_gprs, host_pc, linear, write, host_vregs, host_flags);
    });
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    if (resume_pc && visit_client_cpu(cpu, [&](auto &selected_cpu) {
            if constexpr (std::remove_reference_t<decltype(selected_cpu)>::hot_slow)
                return selected_cpu.host_mmu_validation_fault_redirect(
                    host_pc, linear, write, *resume_pc);
            else
                return false;
        })) {
        note_fault_outcome(fault_outcome::validation_redirect);
        return true;
    }
#endif
#else
#endif
    if (aperture_overrun || visit_client_cpu(cpu, [linear](auto &selected_cpu) {
            return selected_cpu.host_mmu_fault_needs_segment_check(linear);
        })) {
        note_bail(bail_kind::segment_tail);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
    u32 physical{};
#if defined(PC_CI_ONE_WINDOW)
    // A load may be the first touch of an instruction that writes: a denied one reports W=1, as the
    // hardware does.
    const bool write_intent = !write && visit_client_cpu(cpu, [linear](auto &c) {
        return c.host_mmu_fault_cell_writes(linear);
    });
#else
    constexpr bool write_intent = false;
#endif
    if (!visit_client_cpu(cpu, [&](auto &c) {
            return c.host_mmu_translate(linear, write || write_intent, physical);
        })) {
        note_bail(bail_kind::translation);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
    const bool direct_lfb = layout.is_lfb(physical);
    if (physical >= layout.ram_bytes && !direct_lfb) {
        note_device_bail(physical, write);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
    if (layout.is_hole(physical)) {
        note_bail(bail_kind::legacy_hole);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
    if (layout.settle_pending && !direct_lfb &&
        layout.settle_pending(layout.settle_context, physical, memory_layout::settle_bytes, write))
        note_pending_settle();
    if (!direct_lfb && layout.pending_after_settle(physical, write)) {
        note_bail(bail_kind::pending_ram);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
#if defined(PC_CI_ONE_WINDOW)
    if (write_intent && (direct_lfb || !visit_client_cpu(cpu, [physical](auto &c) {
            return c.host_mmu_physical_is_code(physical);
        })))
        write = true;
#endif
#if !defined(PC_CI_ONE_WINDOW)
    if (write && resume_pc) {
        X86::host_fault::access probe{};
        u32 first_linear{};
        const bool described = visit_client_cpu(cpu, [&](auto &c) {
            return c.host_mmu_fault_memory_access(host_pc, host_gprs, host_vregs, probe) &&
                   !probe.store && c.host_mmu_write_access_linear(probe, linear, first_linear);
        });
        std::array<X86::host_fault::span, 2> parts{};
        u8 count{};
        if (described) {
            if (!X86::host_fault::split_linear(first_linear, probe.size, parts, count)) {
                note_bail(bail_kind::physical_range);
                visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
            }
            std::array<u32, 2> targets{};
            for (u8 n = 0; n < count; ++n) {
                const bool translated = visit_client_cpu(cpu, [&](auto &c) {
                    return c.host_mmu_translate(parts[n].linear, true, targets[n]);
                });
                if (!translated || static_cast<u64>(targets[n]) + parts[n].size > layout.ram_bytes ||
                    layout.is_lfb(targets[n]) || layout.is_hole(targets[n])) {
                    note_bail(bail_kind::physical_range);
                    visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
                }
            }
            if (layout.settle_pending)
                for (u8 n = 0; n < count; ++n)
                    if (layout.settle_pending(layout.settle_context, targets[n], parts[n].size, true))
                        note_pending_settle();
            for (u8 n = 0; n < count; ++n)
                if (layout.pending_after_settle(targets[n], true)) {
                    note_bail(bail_kind::pending_ram);
                    visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
                }
            if (context_cache_active()) {
                for (u8 n = 0; n < count; ++n) {
                    u32 table_page{};
                    const bool found = visit_client_cpu(cpu, [&](auto &c) {
                        return c.host_mmu_translation_table(parts[n].linear, table_page);
                    });
                    if (found && !track_page_table(table_page)) {
                        note_bail(bail_kind::host_map);
                        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
                    }
                }
            }
            for (u8 n = 0; n < count; ++n) {
                const u32 guest_page = parts[n].linear & ~0xfffu;
                const u32 physical_page = targets[n] & ~0xfffu;
                const bool protected_page = write_alias_requires_fault(targets[n]) ||
                    visit_client_cpu(cpu, [&](auto &c) {
                        return c.host_mmu_physical_is_code(targets[n]);
                    });
                const bool mapped = protected_page
                    ? map_write_probe_page(guest_page, physical_page)
                    : map_page(guest_page, physical_page, true);
                if (!mapped) {
                    note_bail(bail_kind::host_map);
                    visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
                }
                (void)map_page(guest_page, physical_page, false);
            }
            note_fault_outcome(fault_outcome::write_probe);
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
            visit_client_cpu(cpu, [](auto &c) { c.host_mmu_fault_resume_pins(); });
#endif
            return true;
        }
    }
#endif
    if (write && !direct_lfb && resume_pc &&
        visit_client_cpu(cpu, [physical](auto &c) { return c.host_mmu_physical_is_code(physical); })) {
        X86::host_fault::access access{};
        u32 first_linear{};
        const bool described = visit_client_cpu(cpu, [&](auto &c) {
            return c.host_mmu_fault_memory_access(host_pc, host_gprs, host_vregs, access) &&
                   access.store && c.host_mmu_write_access_linear(access, linear, first_linear);
        });
        std::array<X86::host_fault::span, 2> parts{};
        u8 count{};
        if (described && X86::host_fault::split_linear(first_linear, access.size, parts, count)) {
            std::array<u32, 2> targets{};
            std::array<X86::host_fault::backing_span, 2> backing{};
            bool ordinary_ram = true;
            bool active_source = false;
            bool active_byte_overlap = false;
            // A no-op write must still establish write permission, perform A/D transitions and
            // fault on a read-only second page.
            for (u8 n = 0; n < count; ++n) {
                const bool translated = visit_client_cpu(cpu, [&](auto &c) {
                    return c.host_mmu_translate(parts[n].linear, true, targets[n]);
                });
                if (!translated) { ordinary_ram = false; break; }
                if (static_cast<u64>(targets[n]) + parts[n].size > layout.ram_bytes ||
                    layout.is_lfb(targets[n]) ||
                    layout.is_hole(targets[n])) { ordinary_ram = false; break; }
                backing[n] = {visit_client_cpu(cpu, [&](auto &c) {
                    return c.host_mmu_fault_ram(targets[n], parts[n].size);
                }), parts[n].size};
                if (!backing[n].bytes) { ordinary_ram = false; break; }
            }
            if (ordinary_ram && X86::host_fault::store_matches_validated_backing(
                    access, parts, count, backing, true)) {
                *resume_pc = host_pc + 4;
                note_fault_outcome(fault_outcome::code_unchanged);
                visit_client_cpu(cpu, [](auto &c) { c.host_mmu_note_code_store(); });
                visit_client_cpu(cpu, [](auto &c) { c.host_mmu_promote_code_store_cell(true); });
                if (visit_client_cpu(cpu, [](auto &c) { return c.host_mmu_fault_cell_is_string(); }))
                    for (u8 n = 0; n < count; ++n)
                        if (const auto release = repeated_string_code_store(targets[n] >> 12);
                            release != string_code_store::keep &&
                            visit_client_cpu(cpu, [&](auto &c) {
                                return c.host_mmu_release_inactive_code_page(targets[n]);
                            }))
                            note_fault_outcome(release == string_code_store::run
                                                   ? fault_outcome::code_string_release
                                                   : fault_outcome::code_string_early);
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
                visit_client_cpu(cpu, [](auto &c) { c.host_mmu_fault_resume_pins(); });
#endif
                return true;
            }
            if (ordinary_ram) {
                for (u8 n = 0; n < count; ++n) {
                    active_source |= visit_client_cpu(cpu, [&](auto &c) {
                        return c.host_mmu_active_source_page(targets[n]);
                    });
                    active_byte_overlap |= visit_client_cpu(cpu, [&](auto &c) {
                        return c.host_mmu_active_source_overlap(targets[n], parts[n].size);
                    });
                }
            }
            if (ordinary_ram && !active_source) {
                visit_client_cpu(cpu, [](auto &c) { c.host_mmu_promote_code_store_cell(true); });
                for (u8 n = 0; n < count; ++n)
                    visit_client_cpu(cpu, [&](auto &c) {
                        (void)c.host_mmu_release_inactive_code_page(targets[n]);
                    });
            } else if (ordinary_ram && active_source && !active_byte_overlap) {
                for (u8 n = 0; n < count; ++n)
                    (void)page_table_write_fault(targets[n]);
                u32 byte_offset = 0;
                for (u8 n = 0; n < count; ++n) {
                    visit_client_cpu(cpu, [&](auto &c) {
                        c.host_mmu_commit_offsource_store(
                            targets[n], access.bytes.data() + byte_offset, parts[n].size);
                    });
                    byte_offset += parts[n].size;
                }
                *resume_pc = host_pc + 4;
                note_fault_outcome(fault_outcome::code_offsource);
                visit_client_cpu(cpu, [](auto &c) { c.host_mmu_note_code_store(); });
                visit_client_cpu(cpu, [](auto &c) { c.host_mmu_promote_code_store_cell(true); });
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
                visit_client_cpu(cpu, [](auto &c) { c.host_mmu_fault_resume_pins(); });
#endif
                return true;
            } else if (ordinary_ram && active_byte_overlap) {
                if (visit_client_cpu(cpu, [](auto &c) { return c.host_mmu_fault_is_native(); })) {
                    note_bail(bail_kind::code_page);
                    visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(false); });
                }
                u64 committed_resume{};
                if (visit_client_cpu(cpu, [&](auto &c) {
                        return c.host_mmu_fault_source_store_resume(
                            host_pc, host_gprs, committed_resume);
                    })) {
                    for (u8 n = 0; n < count; ++n)
                        (void)page_table_write_fault(targets[n]);
                    for (u8 n = 0; n < count; ++n)
                        visit_client_cpu(cpu, [&](auto &c) {
                            c.host_mmu_commit_source_store(
                                targets[n], access.bytes.data() + parts[n].offset, parts[n].size);
                        });
                    visit_client_cpu(cpu, [&](auto &c) {
                        c.host_mmu_fault_source_store_committed(host_pc, host_gprs);
                    });
                    *resume_pc = committed_resume;
                    note_fault_outcome(fault_outcome::code_source);
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
                    visit_client_cpu(cpu, [](auto &c) { c.host_mmu_fault_resume_pins(); });
#endif
                    return true;
                }
            }
        }
    }
    if (write && !direct_lfb && visit_client_cpu(cpu, [physical](auto &selected_cpu) {
            return selected_cpu.host_mmu_physical_is_code(physical);
        })) {
#if defined(PC_CODE_WRITE_PROFILE)
        const bool hits_decoded_chunk = visit_client_cpu(cpu, [physical](auto &selected_cpu) {
            return selected_cpu.host_mmu_physical_hits_code_chunk(physical);
        });
        note_code_page_fault(physical, hits_decoded_chunk);
#endif
        note_bail(bail_kind::code_page);
#if defined(__aarch64__)
        return false;
#else
        (void)page_table_write_fault(physical);
        if (context_cache_active()) {
            u32 table_page{};
            const bool found = visit_client_cpu(cpu, [&](auto &selected_cpu) {
                return selected_cpu.host_mmu_translation_table(linear, table_page);
            });
            if (found && !track_page_table(table_page)) {
                note_bail(bail_kind::host_map);
                visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
            }
        }
        const bool transitioned = visit_client_cpu(cpu, [physical](auto &selected_cpu) {
            return selected_cpu.host_mmu_begin_code_write(physical);
        });
        const bool mapped = transitioned && map_page(linear, physical, true);
        if (!mapped) {
            if (transitioned)
                visit_client_cpu(cpu, [physical](auto &selected_cpu) {
                    selected_cpu.host_mmu_cancel_code_write(physical >> 12);
                });
            visit_client_cpu(cpu, [](auto &selected_cpu) -> void { selected_cpu.host_mmu_bail(); });
        }
        visit_client_cpu(cpu, [](auto &selected_cpu) -> void {
            selected_cpu.host_mmu_bail(false);
        });
#endif
    }
    if (write && !direct_lfb && !release_store_target(cpu, linear, physical)) {
        note_bail(bail_kind::translation);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
    // Proactively walking a neighbor would set A/D early.
    constexpr u32 max_batch = 16;
    u32 first_linear = linear & ~0xFFFu;
    u32 first_physical = physical & ~0xFFFu;
    u32 batch_pages = 1;
    const auto directly_mappable = [&](u32 candidate) {
        const bool candidate_lfb = layout.is_lfb(candidate);
        if (!candidate_lfb && candidate >= layout.ram_bytes) return false;
        if (layout.is_hole(candidate)) return false;
        if (layout.pending && !candidate_lfb && layout.pending(layout.settle_context, candidate, write)) return false;
        if (write && !candidate_lfb && (write_alias_requires_fault(candidate) || write_log_protected(candidate)))
            return false;
        if (write && !candidate_lfb && visit_client_cpu(cpu, [candidate](auto &selected_cpu) {
                return selected_cpu.host_mmu_physical_is_code(candidate);
            })) return false;
        return true;
    };
    const auto cached_as = [&](u32 candidate_linear, u32 candidate_physical) {
        u32 translated{};
        const bool cached = visit_client_cpu(cpu, [&](auto &selected_cpu) {
            return selected_cpu.host_mmu_cached_translate(candidate_linear, write, translated);
        });
        return cached && (translated & ~0xFFFu) == candidate_physical &&
               directly_mappable(candidate_physical);
    };
    for (u32 n = 1; n <= 3 && first_linear >= 0x1000u && first_physical >= 0x1000u; n++) {
        const u32 candidate_linear = first_linear - 0x1000u;
        const u32 candidate_physical = first_physical - 0x1000u;
        if (!cached_as(candidate_linear, candidate_physical)) break;
        first_linear = candidate_linear;
        first_physical = candidate_physical;
        batch_pages++;
    }
    while (batch_pages < max_batch) {
        const u64 candidate_linear = static_cast<u64>(first_linear) +
                                     static_cast<u64>(batch_pages) * 0x1000u;
        const u64 candidate_physical = static_cast<u64>(first_physical) +
                                       static_cast<u64>(batch_pages) * 0x1000u;
        if (candidate_linear > 0xFFFFF000ull || candidate_physical > 0xFFFFF000ull ||
            !cached_as(static_cast<u32>(candidate_linear),
                       static_cast<u32>(candidate_physical))) break;
        batch_pages++;
    }
    // A coalesced run can straddle a 4 MB PDE boundary.
    if (context_cache_active()) {
        u32 last_table = 0xFFFFF000u;
        for (u32 n = 0; n < batch_pages; n++) {
            const u32 candidate_linear = first_linear + n * 0x1000u;
            u32 table_page{};
            const bool found = visit_client_cpu(cpu, [&](auto &selected_cpu) {
                return selected_cpu.host_mmu_translation_table(candidate_linear, table_page);
            });
            if (found && table_page != last_table) {
                if (!track_page_table(table_page)) {
                    note_bail(bail_kind::host_map);
                    visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
                }
                last_table = table_page;
            }
        }
    }
    if (!map_pages(first_linear, first_physical, batch_pages, write)) {
        note_bail(bail_kind::host_map);
        visit_client_cpu(cpu, [](auto &c) { c.host_mmu_bail(); });
    }
#if !defined(PC_CI_ONE_WINDOW)
    // A write translation proves readable + writable and has completed both A and D.
    if (write)
        (void)map_pages(first_linear, first_physical, batch_pages, false);
#endif
    note_fault_outcome(write ? fault_outcome::map_write : fault_outcome::map_read);
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    // ucontext restores x21-x28.
    visit_client_cpu(cpu, [](auto &selected_cpu) { selected_cpu.host_mmu_fault_resume_pins(); });
#endif
    return true;
#endif
}

}


    static constexpr u8 baseline_host_register(std::string_view name) {
        u8 result{};
        for (char c : name.substr(1)) result = static_cast<u8>(result * 10 + (c - '0'));
        return result;
    }

    static u16 baseline_reconstruction_recipe(
        const native_block &artifact, u16 base, state &st, u8 cycle_register,
        u8 &cycle_slot) {
        const u32 key = (artifact.region ? 1u << 16 : 0u) | u32{base} << 8 | cycle_register;
        if (const auto found = st.copied_recipe_index.find(key);
            found != st.copied_recipe_index.end()) {
            cycle_slot = found->second.second;
            return found->second.first;
        }
        reconstruction_recipe recipe{};
        const auto hreg = [&](u8 reg) {
            auto &location = recipe.location[recipe.count++];
            location.kind = RL_HREG;
            location.reg = reg;
        };
        const auto constant = [&](u64 value) {
            auto &location = recipe.location[recipe.count++];
            location.kind = RL_CONSTANT;
            location.value = value;
        };
        hreg(static_cast<u8>(base));
        for (u8 reg : C::native_gpr_pin_hreg) hreg(reg);
        if (st.fault_flag_nzcv) {
            for (u8 reg : C::native_fault_flag_pack_hreg) hreg(reg);
        } else if (st.fault_flag_pin) {
            for (u8 reg : C::native_fault_flag_hreg) hreg(reg);
        }
        hreg(artifact.region ? 8 : baseline_host_register(X86_JIT_HR_PC));
        if (artifact.region) {
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            hreg(14);
#else
            constant(0);
#endif
        }
        cycle_slot = UINT8_MAX;
        if (cycle_register != UINT8_MAX) {
            cycle_slot = static_cast<u8>(recipe.count);
            hreg(cycle_register);
        }
        if (st.copied_recipes.size() >= UINT16_MAX) return UINT16_MAX;
        const u16 result = static_cast<u16>(st.copied_recipes.size());
        st.copied_recipes.push_back(recipe);
        st.copied_recipe_index.emplace(key, std::pair{result, cycle_slot});
        return result;
    }

    static u16 baseline_memory_access_recipe(
        native_block &artifact,
        const native_ci::sequence::bound_recovery_site &site) {
        const bool store = site.access == native_ci::fault_access::store;
        const bool pair = site.access_size == 16; // LDP/STP of two X registers
        if (!site.access_size || (site.access_size > 8 && !pair) ||
            site.memory.base >= 31 ||
            (site.memory.index != UINT16_MAX && site.memory.index >= 31) ||
            (store && !site.memory.constant_value && site.memory.value_register >= 32) ||
            (pair && store && (site.memory.constant_value || site.memory.value_register >= 31 ||
                               site.memory.value_register2 >= 31)))
            return UINT16_MAX;
        memory_access_recipe recipe{};
        recipe.displacement = site.memory.displacement;
        recipe.constant = site.memory.constant;
        recipe.base = site.memory.base;
        recipe.index = site.memory.index;
        recipe.scale = site.memory.scale;
        recipe.size = site.access_size;
        recipe.value_register = site.memory.value_register;
        recipe.value_register2 = site.memory.value_register2;
        recipe.store = store;
        recipe.constant_value = site.memory.constant_value;
        if (artifact.memory_access_recipes.size() >= UINT16_MAX) return UINT16_MAX;
        const u16 result = static_cast<u16>(artifact.memory_access_recipes.size());
        artifact.memory_access_recipes.push_back(recipe);
        return result;
    }

    static bool bind_baseline_recovery(
        state &st, native_block &artifact,
        const native_ci::sequence::publication &published, std::string &error) {
        if (!st.fault_site_meta || !st.fault_flag_pin ||
            artifact.cells.size() != static_cast<size_t>(artifact.icount) + 1) {
            error = "Baseline recovery requires fixed-bank exact-PC metadata";
            return false;
        }
        std::vector<u32> prefix;
        if (!artifact.region) {
            prefix.resize(artifact.icount + 1);
            for (u32 n = 0; n < artifact.icount; ++n)
                prefix[n + 1] = prefix[n] + artifact.cells[n].modeled_cycles;
            if (prefix.back() != artifact.modeled_sum) {
                error = "Baseline cycle inventory disagrees with its owner";
                return false;
            }
        }
        artifact.shared_recipes = &st.copied_recipes;
        const auto sites = published.recovery_sites();
        artifact.fault_sites.reserve(sites.size());
        artifact.fault_markers.reserve(sites.size());
        artifact.memory_access_recipes.reserve(sites.size());
        struct cached_recipe { u16 recipe{UINT16_MAX}; u8 cycle_slot{UINT8_MAX}; };
        std::array<cached_recipe, 32> recipe_by_base{};
        std::vector<std::pair<u16, cached_recipe>> recipe_by_cycle;
        for (const auto &bound : sites) {
            if (bound.cell >= artifact.icount) {
                error = "Baseline recovery names an invalid cell";
                return false;
            }
            const u16 access = baseline_memory_access_recipe(artifact, bound);
            u16 recipe = UINT16_MAX;
            u8 cycle_slot = UINT8_MAX;
            if (access != UINT16_MAX) {
                cached_recipe *cached = &recipe_by_base[bound.memory.base];
                if (bound.cycle_register != UINT8_MAX) {
                    const u16 key = static_cast<u16>(bound.memory.base << 8 |
                                                     bound.cycle_register);
                    auto it = std::find_if(recipe_by_cycle.begin(), recipe_by_cycle.end(),
                                           [&](const auto &entry) { return entry.first == key; });
                    if (it == recipe_by_cycle.end())
                        it = recipe_by_cycle.insert(recipe_by_cycle.end(), {key, {}});
                    cached = &it->second;
                }
                if (cached->recipe == UINT16_MAX)
                    cached->recipe = baseline_reconstruction_recipe(
                        artifact, bound.memory.base, st, bound.cycle_register,
                        cached->cycle_slot);
                recipe = cached->recipe;
                cycle_slot = cached->cycle_slot;
            }
            if (recipe == UINT16_MAX || access == UINT16_MAX) {
                error = "Baseline recovery recipe is not representable";
                return false;
            }
            const auto &cell = artifact.cells[bound.cell];
            const u32 site_index = static_cast<u32>(artifact.fault_sites.size());
            fault_site fault{};
            if (artifact.region) {
                const auto &site = artifact.region->sites[bound.cell];
                fault.guest_offset = site.guest_offset;
                fault.settle_prefix = site.local_cycles;
                fault.cell = static_cast<u16>(site.ci_cell);
                const u32 flag_count = st.fault_flag_nzcv ? 2u : 6u;
                const u32 slot = 1u + 8u + flag_count + 1u;
                if (slot > UINT8_MAX) {
                    error = "Baseline CFG recovery slot is not representable";
                    return false;
                }
                fault.region_recipe_slot = static_cast<u8>(slot);
            } else {
                fault.guest_offset = cell.pc_offset;
                fault.settle_prefix = prefix[bound.cell];
                fault.cell = static_cast<u16>(bound.cell);
            }
            const bool rep_string = (C::traits::timing_p5 || C::traits::timing_p6) &&
                cell.rep && !cell.has_modrm &&
                ((cell.opcode >= 0xa4 && cell.opcode <= 0xa7) ||
                 (cell.opcode >= 0xaa && cell.opcode <= 0xaf) ||
                 (cell.opcode >= 0x6c && cell.opcode <= 0x6f));
            const bool x87_memory = cell.has_modrm && !cell.ea.is_reg &&
                cell.opcode >= 0xd8 && cell.opcode <= 0xdf;
            fault.decoded_cycles = rep_string ? 0
                : static_cast<u16>(C::decoded_prefix_cycles(cell) + (x87_memory ? 10u : 0u));
            fault.recipe = recipe;
            fault.rep_cycle_recipe_slot = cycle_slot;
            fault.asize32 = static_cast<u8>(cell.asize32);
            fault.kind = static_cast<u8>(bound.access == native_ci::fault_access::store
                                              ? FSK_RAW_COMMIT : FSK_RAW_ACCESS);
            artifact.fault_sites.push_back(fault);
            artifact.fault_markers.push_back({bound.offset, site_index,
                                               bound.memory.base, recipe, access});
        }
        if (artifact.fault_sites.size() != published.recovery_sites().size() ||
            artifact.fault_markers.size() != published.recovery_sites().size()) {
            error = "Baseline recovery inventory is incomplete";
            return false;
        }
        return true;
    }

    static bool bind_baseline_helper_returns(
        state &st, native_block &artifact,
        const native_ci::sequence::publication &published, std::string &error) {
        const auto marks = published.helper_returns();
        if (marks.empty() || !st.fault_site_meta) return true;
        std::vector<size_t> taken;
        taken.reserve(artifact.fault_markers.size() + marks.size());
        for (const auto &marker : artifact.fault_markers) taken.push_back(marker.code_offset);
        std::sort(taken.begin(), taken.end());
        const auto is_taken = [&](size_t offset) {
            return std::binary_search(taken.begin(), taken.end(), offset);
        };
        u32 prefix = 0, prefixed = 0;
        for (auto &service : artifact.service_sites) {
            fault_site fault{};
            fault.kind = FSK_HELPER_RETURN;
            fault.guest_offset = service.guest_offset;
            fault.settle_prefix = service.prefix;
            fault.cell = service.ci_cell;
            fault.asize32 = service.cell->asize32;
            service.fault_site = static_cast<u32>(artifact.fault_sites.size());
            artifact.fault_sites.push_back(fault);
        }
        for (auto mark : marks) {
            if (mark.cell == native_ci::sequence::service_thunk_cell) {
                fault_site fault{};
                fault.kind = FSK_SERVICE_THUNK;
                size_t offset = mark.offset;
                while (is_taken(offset) && offset < mark.offset + 60) offset += 4;
                if (is_taken(offset)) {
                    error = "Baseline service thunk has no free marker word";
                    return false;
                }
                artifact.fault_markers.push_back({
                    .code_offset = offset,
                    .site = static_cast<u32>(artifact.fault_sites.size())});
                artifact.fault_sites.push_back(fault);
                continue;
            }
            if (mark.cell == artifact.icount && artifact.icount) mark.cell = artifact.icount - 1;
            if (mark.cell >= artifact.icount) {
                error = "Baseline helper return names an invalid cell";
                return false;
            }
            fault_site fault{};
            fault.kind = FSK_HELPER_RETURN;
            if (artifact.region) {
                const auto &site = artifact.region->sites[mark.cell];
                fault.guest_offset = site.guest_offset;
                fault.settle_prefix = site.local_cycles;
                fault.cell = static_cast<u16>(site.ci_cell);
            } else {
                if (mark.cell < prefixed) prefix = prefixed = 0;
                while (prefixed < mark.cell) prefix += artifact.cells[prefixed++].modeled_cycles;
                fault.guest_offset = artifact.cells[mark.cell].pc_offset;
                fault.settle_prefix = prefix;
                fault.cell = static_cast<u16>(mark.cell);
            }
            fault.asize32 = artifact.cells[mark.cell].asize32;
            size_t offset = mark.offset;
            while (is_taken(offset) && offset < mark.offset + 60) offset += 4;
            if (is_taken(offset)) {
                error = "Baseline helper return has no free marker word";
                return false;
            }
            artifact.fault_markers.push_back({
                .code_offset = offset,
                .site = static_cast<u32>(artifact.fault_sites.size())});
            artifact.fault_sites.push_back(fault);
        }
        return true;
    }

    static bool publish_baseline_image(
        MIR_context_t context, state *st, size_t context_index,
        native_block &artifact, block_t &owner, const native_ci::sequence &image,
        std::string &error) {
#if defined(__aarch64__) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if (!context || artifact.machine_code || artifact.async_entry ||
            artifact.baseline_publication || image.bodies().empty()) {
            error = "Baseline artifact is not in a publishable state";
            return false;
        }
        if (!owner.valid || owner.native_family != artifact.family ||
            C::logical_key_of(owner) != artifact.key ||
            owner.instruction_count != artifact.icount ||
            image.guest_count() != artifact.icount ||
            artifact.cells.size() != static_cast<size_t>(artifact.icount) + 1) {
            error = "Baseline artifact does not match its decoded owner";
            return false;
        }
        bool owner_matches = false;
        if (artifact.region) {
            std::vector<cell_t> cells;
            native_region_layout region;
            owner_matches = snapshot_native_region(owner, cells, region) &&
                region == *artifact.region && cells.size() == artifact.icount &&
                std::equal(cells.begin(), cells.end(), artifact.cells.begin(),
                           [](const cell_t &a, const cell_t &b) {
                               return !std::memcmp(&a, &b, sizeof(a));
                           });
        } else {
            owner_matches = !owner.region_data() && owner.cells.size() == artifact.cells.size() &&
                std::equal(owner.cells.begin(), owner.cells.end(), artifact.cells.begin(),
                           [](const cell_t &a, const cell_t &b) {
                               return !std::memcmp(&a, &b, sizeof(a));
                           });
        }
        if (!owner_matches) {
            error = "Baseline artifact changed after its decoded snapshot";
            return false;
        }
        if ((st && context_index >= state::CTX_MAX) ||
            (!image.recovery_sites().empty() && !st)) {
            error = "Baseline has no valid production code/recovery owner";
            return false;
        }
        const host_dispatch_prefix prefix{&owner, &C::cached_block_native_prefix_entry};
        const auto prefix_bytes = std::span<const u8>{
            reinterpret_cast<const u8 *>(&prefix), sizeof(prefix)};
        static_assert(sizeof(prefix) == 16);
        MIR_code_alloc *const code_alloc = native_code::allocator();
        if (st && code_alloc) st->copied_code.attach(code_alloc);
        auto published = st && code_alloc
            ? image.publish(st->copied_code, prefix_bytes, 16, error)
            : image.publish_thunk(context, prefix_bytes, error);
        if (!published || !published->block_entry()) return false;

        artifact.machine_code = published->block_entry();
        artifact.machine_code_len = published->size();
        artifact.code_context = context_index;
        artifact.fault_sites.clear();
        artifact.fault_markers.clear();
        artifact.reconstruction_recipes.clear();
        artifact.memory_access_recipes.clear();
        if ((!image.recovery_sites().empty() &&
             !bind_baseline_recovery(*st, artifact, *published, error)) ||
            (st && !bind_baseline_helper_returns(*st, artifact, *published, error))) {
            artifact.machine_code = nullptr;
            artifact.machine_code_len = 0;
            return false;
        }
        if (st) {
            note_code(st, artifact.machine_code, context_index, artifact.machine_code_len);
            if (!publish_fault_sites(st, &artifact)) {
                error = "Baseline exact-PC map publication failed";
                artifact.machine_code = nullptr;
                artifact.machine_code_len = 0;
                return false;
            }
        }

        artifact.async_entry = artifact.machine_code;
        artifact.baseline_publication = std::move(*published);
        st->baseline_cold_islands += image.cold_islands();
        artifact.copied_baseline = true;
        __atomic_store_n(&artifact.host_dispatch_owner_cell.owner, &owner, __ATOMIC_RELEASE);
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st) record_profile_block(st, &artifact, context_index);
#endif
        return true;
#else
        error = "Copy-and-patch baseline publication requires AArch64 HOT/SLOW dispatch";
        return false;
#endif
    }

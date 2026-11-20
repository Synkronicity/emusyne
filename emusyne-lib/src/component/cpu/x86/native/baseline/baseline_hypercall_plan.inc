    static bool build_hypercall_plan_body(native_ci::instruction_template &out,
                                          const native_hypercall_plan &plan, u32 eax_reg,
                                          u32 esp_reg, bool direct, i64 read_window, i64 area,
                                          std::string &error, i64 ss_base = -1) {
        const u32 ret = baseline_host_register(X86_JIT_HR_RET);
        std::vector<u32> w;
        std::vector<native_ci::recovery_site> recovery;
        const auto constant = [&](u32 reg, u64 value) {
            w.insert(w.end(), {0xd2800000u | (static_cast<u32>(value & 0xffff) << 5) | reg,
                               0xf2a00000u | (static_cast<u32>((value >> 16) & 0xffff) << 5) | reg,
                               0xf2c00000u | (static_cast<u32>((value >> 32) & 0xffff) << 5) | reg,
                               0xf2e00000u | (static_cast<u32>((value >> 48) & 0xffff) << 5) | reg});
        };
        const auto area_pointer = [&] {
            constant(11, static_cast<u64>(area));
            w.push_back(0x8b0b026bu);
        };
        const auto argument = [&](u32 index) {
            const u32 displacement = 4 + 4 * index;
            if (displacement >= 4096) return false;
            w.push_back(0x11000009u | (displacement << 10) | (esp_reg << 5)); // add w9,wESP,#d
            if (ss_base >= 0) {
                if (ss_base % 4 || ss_base / 4 >= 4096) return false;
                w.push_back(0xb940026au | (static_cast<u32>(ss_base / 4) << 10)); // ldr w10,[base]
                w.push_back(0x0b0a0129u); // add w9,w9,w10
            }
            if (direct) {
                w.push_back(0x2a0903eau); // mov w10,w9
            } else {
                if (read_window < 0 || read_window % 8 || read_window / 8 >= 4096) return false;
                w.push_back(0xf940026au | (static_cast<u32>(read_window / 8) << 10));
                w.push_back(0x8b29414au); // add x10,x10,w9,uxtw
            }
            recovery.push_back({.offset = w.size() * sizeof(u32), .access_size = 4,
                                .access = native_ci::fault_access::load,
                                .memory = {.base = {10}}});
            w.push_back(0xb9400149u); // ldr w9,[x10]
            return true;
        };
        const auto store_u32 = [&](u32 value_reg, u32 offset) {
            if (offset % 4 == 0) w.push_back(0xb9000160u | ((offset / 4) << 10) | value_reg);
            else w.push_back(0xb8000160u | ((offset & 0x1ff) << 12) | value_reg); // stur
        };
        const size_t skip = w.size();
        w.push_back(0x35000009u); // cbnz w9,done
        for (u32 n = 0; n < plan.stores; ++n) {
            const auto &store = plan.store[n];
            if (store.area_offset + 4u > native_hypercall_area::capacity ||
                !argument(store.argument)) {
                error = "Copied host-call plan store is not representable";
                return false;
            }
            area_pointer();
            if (store.kind == native_hypercall_store_kind::u32_value) {
                store_u32(9, store.area_offset);
            } else {
                if (store.kind == native_hypercall_store_kind::bool_value)
                    w.insert(w.end(), {0x7100013fu, 0x1a9f07e9u}); // cmp w9,#0; cset w9,ne
                w.push_back(0x39000169u | (static_cast<u32>(store.area_offset) << 10)); // strb
            }
        }
        const auto &lookup = plan.lookup;
        if (lookup.values) {
            if (!lookup.fields || lookup.fields > native_hypercall_plan::max_stores ||
                !lookup.rows || !lookup.valid_rows || lookup.valid_rows > lookup.rows ||
                lookup.default_row >= lookup.rows ||
                static_cast<u32>(lookup.area_offset) + lookup.fields * sizeof(u32) >
                    native_hypercall_area::capacity || !argument(lookup.argument)) {
                error = "Copied host-call lookup is not representable";
                return false;
            }
            w.push_back(0x7100013fu | (static_cast<u32>(lookup.valid_rows) << 10)); // cmp w9,#rows
            w.push_back(0x54000043u); // b.lo +2
            w.push_back(0x52800009u | (static_cast<u32>(lookup.default_row) << 5)); // mov w9,#def
            w.push_back(0x5280000au | (static_cast<u32>(lookup.fields * 4) << 5)); // mov w10
            w.push_back(0x1b0a7d29u); // mul w9,w9,w10
            constant(13, reinterpret_cast<u64>(lookup.values));
            w.push_back(0x8b2941adu); // add x13,x13,w9,uxtw
            area_pointer();
            for (u32 field = 0; field < lookup.fields; ++field) {
                w.push_back(0xb94001aau | (field << 10)); // ldr w10,[x13,#4*field]
                store_u32(10, lookup.area_offset + 4 * field);
            }
        }
        if (plan.eax_area_offset != UINT16_MAX) {
            if (static_cast<u32>(plan.eax_area_offset) + sizeof(u32) >
                native_hypercall_area::capacity) {
                error = "Copied host-call result is not representable";
                return false;
            }
            area_pointer();
            if (plan.eax_area_offset % 4 == 0)
                w.push_back(0xb9400169u | ((plan.eax_area_offset / 4u) << 10)); // ldr w9
            else
                w.push_back(0xb8400169u | ((plan.eax_area_offset & 0x1ffu) << 12)); // ldur w9
        } else {
            w.push_back(0x52800009u | ((plan.eax_value & 0xffff) << 5)); // mov w9,#lo
            w.push_back(0x72a00009u | ((plan.eax_value >> 16) << 5)); // movk w9,#hi,lsl 16
        }
        const size_t result = w.size() * sizeof(u32);
        w.push_back(0x2a0903e0u | eax_reg); // mov wEAX,w9
        for (auto &site : recovery) site.first_visible_mutation = result;
        const size_t tail = w.size();
        w[skip] |= static_cast<u32>((tail - skip) & 0x7ffff) << 5;
        w.push_back(0xd61f0000u | (ret << 5));
        const std::array patches{native_ci::patch{.kind = native_ci::patch_kind::terminal,
                                                  .offset = tail * sizeof(u32),
                                                  .reg = static_cast<u8>(ret)}};
        return out.define_aarch64(w, patches, recovery, error);
    }

                native_hypercall_plan plan{};
                const u8 selector = static_cast<u8>(c.immediate0);
                if (!st->native_hypercall_plan || !st->native_hypercall_plan(selector, plan) ||
                   plan.host_service || plan.stores > native_hypercall_plan::max_stores) return false;
                const auto within_area = [](u32 offset, u32 bytes) {
                    return offset <= native_hypercall_area::capacity &&
                           bytes <= native_hypercall_area::capacity - offset;
                };
                if (plan.eax_area_offset != UINT16_MAX && !within_area(plan.eax_area_offset, 4)) return false;
                for (u32 i = 0; i < plan.stores; ++i) {
                    const auto &store = plan.store[i];
                    if (store.kind != native_hypercall_store_kind::u32_value &&
                       store.kind != native_hypercall_store_kind::bool_value &&
                       store.kind != native_hypercall_store_kind::u8_value) return false;
                    if (!within_area(store.area_offset, store.kind == native_hypercall_store_kind::u32_value ? 4 : 1)) return false;
                }
                const auto &lookup = plan.lookup;
                if (lookup.values && (!lookup.fields || lookup.fields > native_hypercall_plan::max_stores ||
                    !lookup.rows || !lookup.valid_rows || lookup.valid_rows > lookup.rows ||
                    lookup.default_row >= lookup.rows || !within_area(lookup.area_offset, lookup.fields * 4))) return false;
                if ((plan.stores || lookup.values) && !admission(SEG_SS, false)) return false;
                const auto area = l.hypercall_acceleration;
                ci_exit invalid{{}, nb->ci_cell(n), offset, prefix, {}};
                invalid.flags.flags_written = body.flags_written;
                invalid.flags.df_written = body.df_written;
                body.byte(0x9c);
                body.load8(8, 15, area + offsetof(native_hypercall_header, registered));
                body.bytes({0x45, 0x85, 0xc0}); invalid.patches.push_back(body.branch(4));
                body.mem(0x8d, 8, 11, offset + c.length - 3);
                body.mem(0x03, 8, 15, l.segd + SEG_CS * l.segd_stride + l.sg_base);
                body.mem(0x2b, 8, 15, area + offsetof(native_hypercall_header, image_base));
                body.mem(0x3b, 8, 15, area + offsetof(native_hypercall_header, image_size));
                invalid.patches.push_back(body.branch(3));
                body.add_mem(15, area + offsetof(native_hypercall_header, calls), 1, true);
                body.store8(area + offsetof(native_hypercall_header, last_call), selector);
                body.byte(0x9d); ci_exits.push_back(std::move(invalid));
                const auto argument = [&](u8 index) {
                    body.mem(0x8d, 8, 12, 4 + u32(index) * 4);
                    segment_address(SEG_SS, false, 4); fault(false, 4);
                    body.mem(0x8b, 10, 8, 0);
                };

                for (u32 i = 0; i < plan.stores; ++i) {
                    const auto &store = plan.store[i]; argument(store.argument);
                    if (store.kind == native_hypercall_store_kind::bool_value) {
                        body.byte(0x9c); body.bytes({0x45, 0x85, 0xd2, 0x41, 0x0f, 0x95, 0xc2}); body.byte(0x9d);
                    }
                    body.mem(store.kind == native_hypercall_store_kind::u32_value ? 0x89 : 0x88,
                             10, 15, area + store.area_offset);
                }

                if (lookup.values) {
                    argument(lookup.argument);
                    body.byte(0x9c);
                    body.mov_imm(9, lookup.default_row);
                    body.bytes({0x41, 0x81, 0xfa}); body.imm32(lookup.valid_rows);
                    body.bytes({0x45, 0x0f, 0x43, 0xd1}); // cmovae r10d,r9d
                    body.bytes({0x45, 0x6b, 0xd2, u32(lookup.fields) * 4});
                    body.byte(0x9d);
                    body.mov64(8, reinterpret_cast<u64>(lookup.values));
                    body.bytes({0x4f, 0x8d, 0x04, 0x10}); // lea r8,[r8+r10]
                    for (u32 i = 0; i < lookup.fields; ++i) {
                        body.mem(0x8b, 9, 8, i * 4);
                        body.mem(0x89, 9, 15, area + lookup.area_offset + i * 4);
                    }
                }
                if (plan.eax_area_offset != UINT16_MAX) body.mem(0x8b, 0, 15, area + plan.eax_area_offset);
                else body.mov_imm(0, plan.eax_value);

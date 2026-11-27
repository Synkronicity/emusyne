#ifdef __APPLE__
#include <sys/clonefile.h>
#endif
#include "headless.h"
#include "miniz.h"

namespace headless {
#if EMUSYNE_HAS_CORE(pc)

namespace {

static bool emachine_store_seeds(const std::string &path, std::vector<std::vector<u8>> &seeds)
{
    seeds.clear();
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return false;
    const u64 file_size = static_cast<u64>(file.tellg());
    auto read_u64_le = [](const char *source) {
        u64 value = 0;
        for (u32 index = 0; index < 8; ++index)
            value |= static_cast<u64>(static_cast<u8>(source[index])) << (index * 8);
        return value;
    };
    char header[32]{};
    file.seekg(0);
    if (!file.read(header, sizeof header)) return false;
    static constexpr char header_magic[8] = {'E', 'M', 'A', 'C', 'H', 'N', '1', '\0'};
    const u64 disk_offset = read_u64_le(header + 16);
    const u64 disk_size = read_u64_le(header + 24);
    if (std::memcmp(header, header_magic, sizeof header_magic) || read_u64_le(header + 8) != 1 ||
        disk_offset < 65536 || disk_offset % 65536 || disk_size < 512 || disk_size % 512 ||
        disk_offset > file_size || disk_size > file_size - disk_offset)
        return false;

    const u64 metadata_start = disk_offset + disk_size;
    if (file_size <= metadata_start || file_size - metadata_start > (64ull << 20)) return false;
    std::vector<char> tail(static_cast<size_t>(file_size - metadata_start));
    file.seekg(static_cast<std::streamoff>(metadata_start));
    if (!file.read(tail.data(), static_cast<std::streamsize>(tail.size()))) return false;

    static constexpr char footer_magic[8] = {'E', 'M', 'M', 'E', 'T', 'A', '1', '\0'};
    constexpr size_t footer_size = 32;
    for (size_t footer = tail.size(); footer >= footer_size; --footer) {
        const size_t position = footer - footer_size;
        if (std::memcmp(tail.data() + position, footer_magic, sizeof footer_magic)) continue;
        const u64 payload_size = read_u64_le(tail.data() + position + 8);
        const u64 expected_hash = read_u64_le(tail.data() + position + 16);
        if (payload_size > position) continue;
        const char *payload = tail.data() + position - static_cast<size_t>(payload_size);
        u64 hash = 1469598103934665603ULL;
        for (u64 index = 0; index < payload_size; ++index) {
            hash ^= static_cast<u8>(payload[index]);
            hash *= 1099511628211ULL;
        }
        if (hash != expected_hash) continue;

        mz_zip_archive zip;
        mz_zip_zero_struct(&zip);
        if (!mz_zip_reader_init_mem(&zip, payload, static_cast<size_t>(payload_size), 0)) return false;
        for (size_t index = 0;; ++index) {
            char name[64];
            snprintf(name, sizeof name, "stores/%zu.bin", index);
            size_t store_size = 0;
            void *data = mz_zip_reader_extract_file_to_heap(&zip, name, &store_size, 0);
            if (!data) break;
            seeds.emplace_back(static_cast<u8 *>(data), static_cast<u8 *>(data) + store_size);
            mz_free(data);
        }
        mz_zip_reader_end(&zip);
        return !seeds.empty();
    }
    return false;
}

struct pc_lockstep_temp {
    std::filesystem::path root{};

    bool create() {
#ifdef _WIN32
        // Windows has no mkdtemp, and no /tmp: the first name of the time and a count its temp folder does not have.
        std::error_code error;
        const std::filesystem::path temp = std::filesystem::temp_directory_path(error);
        const std::string stamp = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        for (u32 n = 0; !error && n < 100; ++n) {
            const std::filesystem::path made = temp / ("emusyne-pc-lockstep-" + stamp + "-" + std::to_string(n));
            if (std::filesystem::create_directory(made, error)) {
                root = made;
                return true;
            }
        }
        printf("[pc-lockstep] cannot create private media directory in %s%s%s\n", temp.string().c_str(),
               error ? ": " : "", error ? error.message().c_str() : "");
        return false;
#else
        char pattern[] = "/tmp/emusyne-pc-lockstep-XXXXXX";
        char *made = mkdtemp(pattern);
        if (!made) {
            printf("[pc-lockstep] cannot create private media directory\n");
            return false;
        }
        root = made;
        return true;
#endif
    }

    std::string clone_media(const std::string &source_name, const char *side) const {
        const std::filesystem::path source(source_name);
        const std::filesystem::path directory = root / side;
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (error) return {};
        const std::filesystem::path destination = directory / source.filename();
#ifdef __APPLE__
        if (clonefile(source.c_str(), destination.c_str(), 0) != 0) return {};
#else
        if (!std::filesystem::copy_file(source, destination,
                std::filesystem::copy_options::none, error))
            return {};
#endif
        return destination.string();
    }

    ~pc_lockstep_temp() {
        if (root.empty()) return;
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }
};

struct pc_lockstep_side {
    headless_machine_owner machine{};
    audio_output_ring ring{};
    debugger_interface debugger{};
    std::vector<std::unique_ptr<multi_file_set>> resources{};
    headless_store_tracker stores{};
    std::vector<physical_io_device *> pads{};
    std::vector<physical_io_device *> keyboards{};
    std::vector<physical_io_device *> mice{};
    std::vector<physical_io_device *> touchscreens{};
    std::vector<physical_io_device *> displays{};

    PC::core *pc() const { return static_cast<PC::core *>(machine.system()); }
    ~pc_lockstep_side() {
        for (persistent_store *store : stores.active)
            store->dirty = false;
    }
};

static void pc_lockstep_collect_inputs(pc_lockstep_side &side) {
    for (physical_io_device *pio : live_pios(side.machine)) {
        if (pio->kind == HID_CONTROLLER) side.pads.push_back(pio);
        if (pio->kind == HID_KEYBOARD) side.keyboards.push_back(pio);
        if (pio->kind == HID_MOUSE) side.mice.push_back(pio);
        if (pio->kind == HID_TOUCHSCREEN) side.touchscreens.push_back(pio);
        if (pio->kind == HID_DISPLAY && !pio->display.auxiliary) side.displays.push_back(pio);
    }
}

static bool pc_lockstep_make(const run_config &cfg, pc_lockstep_side &side,
    const pc_lockstep_temp &temporary, const char *side_name, bool jit) {
    run_config construction = cfg;
    side.machine = construct_headless_machine(construction);
    jsm_system *sys = side.machine.system();
    if (!sys) {
        printf("[pc-lockstep] cannot construct side %s\n", side_name);
        return false;
    }

    if (!cfg.recorded_devices.empty() && side.machine.cataloged && side.machine.cataloged->devices) {
        input_record_header topology;
        topology.devices = cfg.recorded_devices;
        topology.relationships = cfg.recorded_relationships;
        session_error error;
        if (!input_record_apply_hardware_topology(*side.machine.cataloged->devices, topology, error)) {
            printf("[pc-lockstep] side %s topology: %s\n", side_name, error.message.c_str());
            return false;
        }
    }

    side.ring.init(1 << 15);
    if (physical_io_device *channel = find_live_io(side.machine, HID_AUDIO_CHANNEL))
        channel->audio_channel.ring = &side.ring;
    if (sys->has.set_audio_ring) sys->set_audio_ring(&side.ring);
    sys->audio_rings_ready();
    sys->setup_debugger_interface(side.debugger);

    std::vector<firmware_file_description> needed = bios_files(cfg);
    if (!needed.empty()) {
        if (cfg.bios_dir.empty()) {
            printf("[pc-lockstep] side %s needs a BIOS directory\n", side_name);
            return false;
        }
        multi_file_set bios;
        for (const firmware_file_description &file : needed) {
            const std::string filename(file.filename);
            const std::filesystem::path path = std::filesystem::path(cfg.bios_dir) / filename;
            if (!std::filesystem::is_regular_file(path)) {
                printf("[pc-lockstep] missing BIOS %s\n", path.string().c_str());
                return false;
            }
            bios.add(filename.c_str(), cfg.bios_dir.c_str());
        }
        sys->load_BIOS(bios);
    }

    const auto bind = [&](std::string_view slot, const std::string &original) {
        std::string isolated = original;
        if (slot == "hard_disk") {
            isolated = temporary.clone_media(original, side_name);
            if (isolated.empty()) {
                printf("[pc-lockstep] cannot make private disk clone for side %s: %s\n",
                       side_name, original.c_str());
                return false;
            }
        }
        return bind_headless_resource(*side.machine.cataloged, cfg, slot, isolated, CAP_power_on,
                                      side.resources);
    };
    for (const auto &binding : cfg.resource_values) {
        if (!launch_resource_description(cfg, binding.first)) {
            printf("[pc-lockstep] unknown resource slot %s\n", binding.first.c_str());
            return false;
        }
        if (!bind(binding.first, binding.second)) return false;
    }
    if (!cfg.rom_path.empty() && cfg.rom_path != "-") {
        const resource_reference_description *reference = launch_resource_for_path(cfg, cfg.rom_path);
        if (!reference || !launch_resource_description(cfg, reference->id.value)) {
            printf("[pc-lockstep] no launch resource accepts %s\n", cfg.rom_path.c_str());
            return false;
        }
        const auto duplicate = std::find_if(cfg.resource_values.begin(), cfg.resource_values.end(),
            [&](const auto &binding) { return binding.first == reference->id.value; });
        if (duplicate != cfg.resource_values.end()) {
            printf("[pc-lockstep] resource %.*s supplied twice\n",
                   static_cast<i32>(reference->id.value.size()), reference->id.value.data());
            return false;
        }
        if (!bind(reference->id.value, cfg.rom_path)) return false;
    }

    apply_live_rtc_epoch(side.machine, cfg.rtc_epoch);
    side.stores.rom_stem = headless_game_stem(cfg);
    reconcile_headless_stores(side.machine, cfg, side.stores);

    std::string container_path;
    if (machine_container::is_container_path(cfg.rom_path)) container_path = cfg.rom_path;
    for (const auto &binding : cfg.resource_values)
        if (machine_container::is_container_path(binding.second)) container_path = binding.second;
    if (!container_path.empty()) {
        std::vector<std::vector<u8>> seeds;
        if (!emachine_store_seeds(container_path, seeds)) {
            printf("[pc-lockstep] side %s: %s has no embedded store metadata\n",
                   side_name, container_path.c_str());
        } else {
            for (persistent_store *store : side.stores.active) {
                for (const std::vector<u8> &seed : seeds) {
                    if (!store->data || seed.size() != store->requested_size) continue;
                    memcpy(store->data, seed.data(), seed.size());
                    store->actual_size = seed.size();
                    store->dirty = false;
                    printf("[pc-lockstep] side %s: seeded %llu-byte store from container metadata\n",
                           side_name, static_cast<unsigned long long>(seed.size()));
                    break;
                }
            }
        }
    }

    if (!cfg.opt_rom.empty()) {
        FILE *file = fopen(cfg.opt_rom.c_str(), "rb");
        if (!file) {
            printf("[pc-lockstep] cannot open adapter ROM %s\n", cfg.opt_rom.c_str());
            return false;
        }
        PC::core *pc = side.pc();
        pc->opt_rom_size = static_cast<u32>(fread(pc->opt_rom, 1, sizeof pc->opt_rom, file));
        fclose(file);
    }
    if (!cfg.share_dir.empty() || !cfg.hdd_dir.empty()) {
        printf("[pc-lockstep] host folders are intentionally disabled: their external state is "
               "not a deterministic lockstep input\n");
        return false;
    }

    for (jsm_core_option &option : sys->options) {
        i32 value = run_option_value(cfg, option.key, option.value);
        option.value = value;
        if (option.consumer == COC_core && option.kind != jsm_core_option::OPTION_BUTTON)
            sys->option_changed(option.key, value);
    }
    for (const auto &entry : cfg.options) {
        if (run_option_description(cfg.kind, entry.first)) continue;
        sys->option_changed(entry.first.c_str(), entry.second);
    }
    side.pc()->set_host_mmu(false);
    i32 tier = jit ? 2 : 0;
    if (const char *forced = getenv(jit ? "PC_LOCKSTEP_TIER_B" : "PC_LOCKSTEP_TIER_A");
        forced && *forced)
        tier = static_cast<i32>(strtol(forced, nullptr, 10));
    sys->option_changed("x86_interp_mode", tier);
    printf("[pc-lockstep] side %s: x86 tier %d (%s)\n", side_name, tier,
           tier == 0 ? "ordinary interpreter" : tier == 1 ? "cached interpreter" :
           tier == 2                                ? "MIR JIT" : "other");
    if (const char *nofm = getenv("PC_LOCKSTEP_NOFM"); nofm && strchr(nofm, jit ? 'B' : 'A')) {
        side.pc()->fastmem_forced_off = true;
        side.pc()->refresh_fast_ram();
        printf("[pc-lockstep] side %s: fastmem disabled (bus-visible accesses)\n", side_name);
    }

    for (const auto &attachment : cfg.attachments) {
        session_error error;
        if (!side.machine.cataloged->devices->set_port_device_type(
                side.machine.cataloged->root_device_id, catalog_id{attachment.first.c_str()},
                catalog_id{attachment.second.c_str()}, error)) {
            printf("[pc-lockstep] side %s attachment %s=%s: %s\n", side_name,
                   attachment.first.c_str(), attachment.second.c_str(), error.message.c_str());
            return false;
        }
    }
    session_error power_error;
    if (!side.machine.cataloged->devices->power_on(power_error)) {
        printf("[pc-lockstep] side %s power-on: %s\n", side_name, power_error.message.c_str());
        return false;
    }

    for (persistent_store *store : side.stores.active)
        store->filename[0] = 0;
    pc_lockstep_collect_inputs(side);
    return true;
}

struct pc_cpu_snapshot {
    std::array<u64, 128> value{};
    size_t count{};
};

static pc_cpu_snapshot pc_lockstep_snapshot(PC::core &pc) {
    pc_cpu_snapshot out;
    auto put = [&](u64 value) { out.value[out.count++] = value; };
    pc.cpu.visit([&](auto &cpu) {
        const X86::REGS &r = cpu.regs;
        put(r.EAX); put(r.ECX); put(r.EDX); put(r.EBX);
        put(r.ESP); put(r.EBP); put(r.ESI); put(r.EDI);
        put(r.CS); put(r.DS); put(r.SS); put(r.ES); put(r.FS); put(r.GS);
        put(r.EIP); put(r.F.pack());
        put(r.CR0); put(r.CR2); put(r.CR3); put(r.CR4);
        put(r.DR0); put(r.DR1); put(r.DR2); put(r.DR3); put(r.DR6); put(r.DR7);
        put(r.GDTR.base); put(r.GDTR.limit); put(r.IDTR.base); put(r.IDTR.limit);
        put(r.LDTR.sel); put(r.LDTR.base); put(r.LDTR.limit);
        put(r.TR.sel); put(r.TR.base); put(r.TR.limit);
        for (const auto &segment : cpu.segd) {
            put(segment.base); put(segment.limit);
            put(segment.db | (static_cast<u64>(segment.wr) << 1) |
                (static_cast<u64>(segment.ed) << 2) | (static_cast<u64>(segment.pl) << 8));
        }
        for (u32 i = 0; i < 8; i++) {
            if (cpu.fpu.mode == 2) {
                put(X87::core::native_bits(cpu.fpu.st_d[i]));
                put(0);
            } else {
                put(cpu.fpu.st[i].low);
                put(cpu.fpu.st[i].high);
            }
        }
        for (u8 tag : cpu.fpu.tag) put(tag);
        put(cpu.fpu.cw); put(cpu.fpu.sw); put(cpu.fpu.top); put(cpu.fpu.opcode);
        put(cpu.fpu.ins_off); put(cpu.fpu.data_off); put(cpu.fpu.ins_sel); put(cpu.fpu.data_sel);
        put(cpu.cycles); put(cpu.halted); put(cpu.shutdown); put(cpu.interrupt_inhibit);
        put(cpu.rf_pending_clear); put(cpu.pin_INTR); put(cpu.pin_NMI); put(cpu.last_exception_type);
    });
    return out;
}

static const std::vector<std::string> &pc_lockstep_snapshot_names() {
    static const std::vector<std::string> names = [] {
        std::vector<std::string> result{
            "EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI",
            "CS", "DS", "SS", "ES", "FS", "GS", "EIP", "EFLAGS",
            "CR0", "CR2", "CR3", "CR4", "DR0", "DR1", "DR2", "DR3", "DR6", "DR7",
            "GDTR.base", "GDTR.limit", "IDTR.base", "IDTR.limit",
            "LDTR.sel", "LDTR.base", "LDTR.limit", "TR.sel", "TR.base", "TR.limit",
        };
        static constexpr const char *segments[] = {"ES", "CS", "SS", "DS", "FS", "GS"};
        for (const char *segment : segments) {
            result.emplace_back(std::string("segd.") + segment + ".base");
            result.emplace_back(std::string("segd.") + segment + ".limit");
            result.emplace_back(std::string("segd.") + segment + ".attrs");
        }
        for (u32 index = 0; index < 8; index++) {
            result.emplace_back("ST" + std::to_string(index) + ".low");
            result.emplace_back("ST" + std::to_string(index) + ".high");
        }
        for (u32 index = 0; index < 8; index++)
            result.emplace_back("ST" + std::to_string(index) + ".tag");
        result.insert(result.end(), {"FPU.cw", "FPU.sw", "FPU.top", "FPU.opcode",
            "FPU.ins_off", "FPU.data_off", "FPU.ins_sel", "FPU.data_sel",
            "cycles", "halted", "shutdown", "interrupt_inhibit", "rf_pending_clear",
            "pin_INTR", "pin_NMI", "last_exception_type"});
        return result;
    }();
    return names;
}

} // namespace

// the C0000-FFFFF shadow: the PAM bytes decide what the CPU reads under 1MB.
bool pc_dump_state(PC::core &pc, const std::string &dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto write = [&](const char *name, const void *data, size_t size) {
        FILE *f = fopen((dir + "/" + name).c_str(), "wb");
        if (!f) return false;
        const bool written = fwrite(data, 1, size, f) == size;
        return fclose(f) == 0 && written;
    };
    if (!write("ram.bin", pc.ram_at(0), pc.RAM_size) || !write("bios.bin", pc.BIOS, sizeof pc.BIOS))
        return false;
    // PRAMIN, the instance memory the GPU addresses through its own reversed mapping onto the top
    // of VRAM.
    if (PC::geforce3 *card = pc.agp_card.get()) {
#ifdef JSM_VULKAN
        g_gf3_live.settle(card->gpu, 0, 0xffffffffu);
#endif
        std::vector<u8> pramin(NVxx::regs::instance_bytes);
        for (u32 i = 0; i < pramin.size(); ++i) pramin[i] = card->vram[card->gpu.instance_address(i)];
        if (!write("vram.bin", card->vram.data(), card->vram.size()) ||
            !write("pramin.bin", pramin.data(), pramin.size()))
            return false;
        // The engines' interrupt, cache and pusher registers, and CACHE1's queued methods.
        // vblank: PCRTC, PMC bit 24.
        if (FILE *g = fopen((dir + "/gpu.txt").c_str(), "w")) {
            auto &gpu = pc.agp_card->gpu;
            const u32 offsets[] = {0x000100, 0x000140, 0x000200, 0x002100, 0x002140, 0x002210, 0x002214,
                0x002500, 0x002504, 0x002508, 0x003200, 0x003204, 0x003210, 0x003214, 0x003220, 0x003224,
                0x003228, 0x00322c, 0x003230, 0x003240, 0x003244, 0x003248, 0x003250, 0x003254, 0x003270,
                0x003280, 0x400100, 0x400108, 0x400140, 0x400700, 0x400704, 0x400708, 0x400720, 0x600100,
                0x600140, 0x600800, 0x600808};
            for (u32 offset : offsets) {
                u32 value = 0;
                const bool answered = gpu.read(offset, 4, value);
                fprintf(g, "%06x %08x%s\n", offset, value, answered ? "" : " (unanswered)");
            }
            for (u32 slot = 0; slot < 8; ++slot) {
                u32 method = 0, data = 0;
                gpu.read(0x003800 + slot * 8, 4, method);
                gpu.read(0x003804 + slot * 8, 4, data);
                fprintf(g, "cache1[%u] %08x %08x\n", slot, method, data);
            }
            fprintf(g, "card irq=%d line=%d pirq=%02x %02x %02x %02x\n", pc.bx6_card_irq, pc.bx6_card_irq_level,
                    pc.io.pci_pirq[0], pc.io.pci_pirq[1], pc.io.pci_pirq[2], pc.io.pci_pirq[3]);
            for (u32 i = 0; i < 2; ++i) {
                const auto &pic = pc.pic[i];
                fprintf(g, "pic%u irr=%02x isr=%02x imr=%02x level=%02x elcr=%02x init=%d vector=%02x aeoi=%d pending=%02x\n",
                        i, pic.irr, pic.isr, pic.imr, pic.level, pic.level_mask, pic.initialized, pic.vector_base,
                        pic.auto_eoi, pic.pending());
            }
            fclose(g);
        }
    }
    FILE *f = fopen((dir + "/cpu.txt").c_str(), "w");
    if (!f) return false;
    const pc_cpu_snapshot snapshot = pc_lockstep_snapshot(pc);
    const std::vector<std::string> &names = pc_lockstep_snapshot_names();
    for (size_t i = 0; i < snapshot.count && i < names.size(); i++)
        fprintf(f, "%s %llx\n", names[i].c_str(), static_cast<unsigned long long>(snapshot.value[i]));
    for (u32 i = 0; i < 7; i++) fprintf(f, "PAM%u %x\n", i, pc.io.pci_pam[i]);
    fprintf(f, "POST %x\n", pc.io.post_code); // the last port 80h checkpoint
    fprintf(f, "BIOS.base %x\n", pc.bios_base);
    return fclose(f) == 0;
}

namespace {

static void pc_lockstep_report_ram(PC::core &a, PC::core &b) {
    u32 shown = 0;
    u64 total = 0;
    const u32 size = std::min(a.RAM_size, b.RAM_size);
    for (u32 physical = 0; physical < size; physical += 4) {
        u32 av = 0, bv = 0;
        memcpy(&av, a.ram_at(physical), sizeof av);
        memcpy(&bv, b.ram_at(physical), sizeof bv);
        if (av == bv) continue;
        if (shown++ < 24)
            printf("    RAM %08x: A=%08x B=%08x\n", physical, av, bv);
        total++;
    }
    printf("    %llu diverging 32-bit RAM words\n", static_cast<unsigned long long>(total));
}

#if PC_LOCKSTEP_DIAG
static void pc_lockstep_report_accesses(const char *kind,
    const std::vector<PC::core::bus_access> &a, const std::vector<PC::core::bus_access> &b) {
    const size_t common = std::min(a.size(), b.size());
    for (size_t index = 0; index < common; index++) {
        if (a[index].address == b[index].address && a[index].value == b[index].value &&
            a[index].size == b[index].size)
            continue;
        printf("  first diverging %s #%zu:\n", kind, index);
        printf("    A addr=%08x value=%08x size=%u eip=%08x cycle=%llu\n",
               a[index].address, a[index].value, a[index].size, a[index].eip,
               static_cast<unsigned long long>(a[index].cycle));
        printf("    B addr=%08x value=%08x size=%u eip=%08x cycle=%llu\n",
               b[index].address, b[index].value, b[index].size, b[index].eip,
               static_cast<unsigned long long>(b[index].cycle));
        printf("    alignment: eip=%s cycle=%s\n",
               a[index].eip == b[index].eip ? "match" : "DIFF",
               a[index].cycle == b[index].cycle ? "match" : "DIFF");
        return;
    }
    if (a.size() != b.size())
        printf("  %s stream count differs: A=%zu B=%zu (common prefix agrees)\n",
               kind, a.size(), b.size());
}
#endif

} // namespace

i32 pc_lockstep(const run_config &cfg) {
#ifdef _WIN32
    _putenv_s("PC_HOST_MMU", "");
#else
    unsetenv("PC_HOST_MMU");
#endif
    if (::dbg.do_debug) {
        printf("[pc-lockstep] disabling emulator debugger dispatch for both sides\n");
        ::dbg.do_debug = false;
    }
    pc_lockstep_temp temporary;
    if (!temporary.create()) return 1;
    pc_lockstep_side a, b;
    struct resident_session_end {
        bool enabled;
        ~resident_session_end() {
            if (enabled && !el1::shutdown()) std::abort();
        }
    } resident_end{cfg.el1};
    if (!pc_lockstep_make(cfg, a, temporary, "A-reference", false) ||
        !pc_lockstep_make(cfg, b, temporary, "B-jit", true))
        return 1;
    PC::core *pc_a = a.pc();
    PC::core *pc_b = b.pc();
    if (pc_a->RAM_size != pc_b->RAM_size) {
        printf("[pc-lockstep] RAM size differs at construction\n");
        return 1;
    }

    const u64 maximum = cfg.frames ? cfg.frames : 1200;
    printf("[pc-lockstep] tier selection printed per side above; %u MiB RAM; "
           "private writable disk clones; frames 0..%llu\n",
           pc_a->RAM_size >> 20, static_cast<unsigned long long>(maximum));
#if !PC_LOCKSTEP_DIAG
    printf("[pc-lockstep] memory FIFOs are compiled out; configure with "
           "-DEMUSYNE_PC_LOCKSTEP_DIAG=ON for first-access diagnostics\n");
#endif

    run_config shot_cfg = cfg;
    shot_cfg.out_prefix = cfg.out_prefix + "_lockstepA";
    std::vector<u8> shot_rgba(static_cast<size_t>(MAX_DIM) * MAX_DIM * 4);

    std::vector<PC::core::bus_access> reads_a, reads_b, writes_a, writes_b;
    std::vector<X86::ad_write> ad_a, ad_b;
    static const bool irq_fifo_mode = getenv("PC_LOCKSTEP_IRQ_FIFO") != nullptr;
    static const u64 cmps_dbg_frame = [] {
        const char *v = getenv("PC_CMPS_DBG_FRAME");
        return v ? strtoull(v, nullptr, 0) : 0ull;
    }();
    pc_a->cpu.visit([](auto &cpu) { cpu.rep_dbg_side = 'A'; });
    pc_b->cpu.visit([](auto &cpu) { cpu.rep_dbg_side = 'B'; });
    std::vector<X86::irq_event> irq_sched;
    std::vector<X86::io_event> io_sched;
    std::unordered_set<u32> ad_pte_dwords;
    if (irq_fifo_mode)
        printf("[pc-lockstep] IRQ-FIFO mode: B masters the interrupt schedule and records port I/O; "
               "A follows IRQs but performs and compares its own I/O; frames cycle-aligned\n");
    for (u64 frame = 0; frame < maximum; frame++) {
        bool event_streams_equal = true;
        apply_inputs(a.pads, cfg, frame);
        apply_inputs(b.pads, cfg, frame);
        apply_aux_inputs(a.keyboards, a.mice, a.touchscreens, cfg, frame);
        apply_aux_inputs(b.keyboards, b.mice, b.touchscreens, cfg, frame);
        apply_replay_rtc(pc_a, cfg, frame);
        apply_replay_rtc(pc_b, cfg, frame);
        if (cmps_dbg_frame) {
            const bool on = frame + 3 >= cmps_dbg_frame && frame <= cmps_dbg_frame;
            pc_a->cpu.visit([on](auto &cpu) { cpu.rep_dbg_log = on; });
            pc_b->cpu.visit([on](auto &cpu) { cpu.rep_dbg_log = on; });
        }
#if PC_LOCKSTEP_DIAG
        reads_a.clear(); reads_b.clear(); writes_a.clear(); writes_b.clear();
        pc_a->lockstep_reads = &reads_a; pc_b->lockstep_reads = &reads_b;
        pc_a->lockstep_writes = &writes_a; pc_b->lockstep_writes = &writes_b;
        ad_a.clear(); ad_b.clear();
        pc_a->cpu.set_ad_fifo(&ad_a); pc_b->cpu.set_ad_fifo(&ad_b);
#endif
        if (irq_fifo_mode) {
            irq_sched.clear();
            io_sched.clear();
            pc_b->cpu.set_irq_record(&irq_sched);
            pc_b->cpu.set_io_record(&io_sched);
            pc_b->cpu.visit([](auto &cpu) { cpu.fpu.apply_host_control(); });
            pc_b->finish_frame();
            pc_b->cpu.set_irq_record(nullptr);
            pc_b->cpu.set_io_record(nullptr);

            pc_a->cpu.set_irq_replay(&irq_sched);
            pc_a->cpu.set_io_replay(&io_sched);
            pc_a->cpu.visit([](auto &cpu) { cpu.fpu.apply_host_control(); });
            pc_a->finish_frame();
            const u64 ta = pc_a->clock.master_cycles, tb = pc_b->clock.master_cycles;
            if (ta < tb) pc_a->step_master(static_cast<u32>(tb - ta));
            else if (tb < ta)
                printf("[pc-lockstep] note: A ahead of B by %llu cyc at frame %llu (align skipped)\n",
                       static_cast<unsigned long long>(ta - tb), static_cast<unsigned long long>(frame));
            if (pc_a->cpu.io_mismatch() || pc_a->cpu.io_underrun()) {
                event_streams_equal = false;
                char iobuf[160]; pc_a->cpu.io_first_mismatch(iobuf, sizeof iobuf);
                printf("[pc-lockstep] I/O-FIFO divergence at frame %llu: %llu mismatch(es)%s "
                       "(B recorded %zu accesses)\n    %s\n",
                       static_cast<unsigned long long>(frame), static_cast<unsigned long long>(pc_a->cpu.io_mismatch()),
                       pc_a->cpu.io_underrun() ? " + underrun" : "", io_sched.size(), iobuf);
            }
            if (pc_a->cpu.irq_replay_consumed() != irq_sched.size() ||
                pc_a->cpu.io_replay_consumed() != io_sched.size()) {
                event_streams_equal = false;
                printf("[pc-lockstep] event-stream count divergence at frame %llu: "
                       "IRQ A=%zu B=%zu, I/O A=%zu B=%zu\n",
                       static_cast<unsigned long long>(frame), pc_a->cpu.irq_replay_consumed(), irq_sched.size(),
                       pc_a->cpu.io_replay_consumed(), io_sched.size());
            }
            if (pc_a->cpu.irq_replay_mismatches()) {
                event_streams_equal = false;
                const auto [got, expected] = pc_a->cpu.irq_replay_first_mismatch();
                printf("[pc-lockstep] local PIC INTA divergence at frame %llu: "
                       "%llu mismatch(es), first A=%02x B=%02x\n",
                       static_cast<unsigned long long>(frame),
                       static_cast<unsigned long long>(pc_a->cpu.irq_replay_mismatches()), got, expected);
            }
            pc_a->cpu.set_irq_replay(nullptr);
            pc_a->cpu.set_io_replay(nullptr);
        } else {
        pc_a->cpu.visit([](auto &cpu) { cpu.fpu.apply_host_control(); });
        if (cfg.el1) {
            struct fr { PC::core *pc; };
            fr call{pc_a};
            const i32 r = el1::enter(
                [](void *q) -> i32 { static_cast<fr *>(q)->pc->finish_frame(); return 0; },
                &call);
            if (r < 0) { printf("[el1] in-guest frame failed at %llu\n",
                                static_cast<unsigned long long>(frame)); return 1; }
        } else {
            pc_a->finish_frame();
        }
        pc_a->cpu.visit([](auto &cpu) { cpu.fpu.apply_host_control(); });
        pc_b->finish_frame();
        }
        a.ring.drain();
        b.ring.drain();
#if PC_LOCKSTEP_DIAG
        pc_a->lockstep_reads = nullptr; pc_b->lockstep_reads = nullptr;
        pc_a->lockstep_writes = nullptr; pc_b->lockstep_writes = nullptr;
        pc_a->cpu.set_ad_fifo(nullptr); pc_b->cpu.set_ad_fifo(nullptr);
        {
            const size_t common = std::min(ad_a.size(), ad_b.size());
            size_t at = common;
            for (size_t i = 0; i < common; i++)
                if (ad_a[i].addr != ad_b[i].addr || ad_a[i].val != ad_b[i].val) { at = i; break; }
            if (at != common || ad_a.size() != ad_b.size()) {
                printf("\n==== A/D-FIFO DIVERGENCE frame %llu (A=%zu B=%zu writes) ====\n",
                       (unsigned long long)frame, ad_a.size(), ad_b.size());
                for (size_t i = (at > 3 ? at - 3 : 0); i < std::min(common, at + 2); i++)
                    printf("  [%zu]%s A: pte=%08x val=%02x eip=%08x cyc=%llu | B: pte=%08x val=%02x "
                           "eip=%08x cyc=%llu\n", i, i == at ? " <<<FIRST DIFF" : "",
                           ad_a[i].addr, ad_a[i].val, ad_a[i].eip, (unsigned long long)ad_a[i].cyc,
                           ad_b[i].addr, ad_b[i].val, ad_b[i].eip, (unsigned long long)ad_b[i].cyc);
            }
        }
#endif

        const pc_cpu_snapshot state_a = pc_lockstep_snapshot(*pc_a);
        const pc_cpu_snapshot state_b = pc_lockstep_snapshot(*pc_b);
        static const std::vector<std::string> &snap_names = pc_lockstep_snapshot_names();
        auto field_ignored = [&](size_t index) {
            if (!irq_fifo_mode) return false;
            const std::string &n = snap_names[index];
            return n == "cycles" || n == "pin_INTR" || n == "pin_NMI";
        };
        size_t first_state = state_a.count;
        for (size_t index = 0; index < state_a.count; index++)
            if (state_a.value[index] != state_b.value[index] && !field_ignored(index)) {
                first_state = index;
                break;
            }
        // PTE Accessed/Dirty: bits 5/6
        if (irq_fifo_mode) {
            for (const auto &w : ad_a) ad_pte_dwords.insert(w.addr & ~3u);
            for (const auto &w : ad_b) ad_pte_dwords.insert(w.addr & ~3u);
        }
        bool ram_equal = true;
        u32 ad_masked = 0;
        for (u32 physical = 0; physical < pc_a->RAM_size && ram_equal; physical += 0x1000) {
            const u8 *pa = pc_a->ram_at(physical), *pb = pc_b->ram_at(physical);
            if (!memcmp(pa, pb, 0x1000)) continue;
            if (!irq_fifo_mode) { ram_equal = false; break; }
            for (u32 off = 0; off < 0x1000; off += 4) {
                u32 av, bv;
                memcpy(&av, pa + off, 4); memcpy(&bv, pb + off, 4);
                if (av == bv) continue;
                const bool benign = ((av ^ bv) & ~0x60u) == 0 && ad_pte_dwords.count(physical + off);
                if (benign) { ad_masked++; continue; }
                ram_equal = false; break;
            }
        }
        const bool time_equal = pc_a->clock.master_cycles == pc_b->clock.master_cycles;
        if (first_state != state_a.count || !ram_equal || !time_equal || !event_streams_equal) {
            const X86::REGS &ra = pc_a->cpu.regs();
            const X86::REGS &rb = pc_b->cpu.regs();
            printf("\n==== PC LOCKSTEP DIVERGENCE frame %llu ====\n",
                   static_cast<unsigned long long>(frame));
            printf("  cycle A=%llu B=%llu; CS:EIP A=%04x:%08x B=%04x:%08x\n",
                   static_cast<unsigned long long>(pc_a->clock.master_cycles),
                   static_cast<unsigned long long>(pc_b->clock.master_cycles),
                   ra.CS, ra.EIP, rb.CS, rb.EIP);
            if (first_state != state_a.count) {
                const auto &names = pc_lockstep_snapshot_names();
                printf("  first CPU difference: %s A=%016llx B=%016llx\n",
                       names[first_state].c_str(),
                       static_cast<unsigned long long>(state_a.value[first_state]),
                       static_cast<unsigned long long>(state_b.value[first_state]));
                for (size_t index = 0; index < state_a.count; index++)
                    if (state_a.value[index] != state_b.value[index])
                        printf("    %-24s A=%016llx B=%016llx\n", names[index].c_str(),
                               static_cast<unsigned long long>(state_a.value[index]),
                               static_cast<unsigned long long>(state_b.value[index]));
            }
#if PC_LOCKSTEP_DIAG
            pc_lockstep_report_accesses("read", reads_a, reads_b);
            pc_lockstep_report_accesses("write", writes_a, writes_b);
#endif
            if (!ram_equal) pc_lockstep_report_ram(*pc_a, *pc_b);
            return 2;
        }
        if (ad_masked && irq_fifo_mode)
            printf("[pc-lockstep] frame %llu: masked %u A/D-bit PTE word diff(s) (benign tier artifact)\n",
                   static_cast<unsigned long long>(frame), ad_masked);
        if (frame >= cfg.lockstep_start && ((frame - cfg.lockstep_start) % 25) == 0)
            printf("[pc-lockstep] frame %llu OK cycle=%llu eip=%08x\n",
                   static_cast<unsigned long long>(frame),
                   static_cast<unsigned long long>(pc_a->clock.master_cycles),
                   pc_a->cpu.regs().EIP);
        static const u32 probe_phys = [] {
            const char *value = getenv("PC_LOCKSTEP_PROBE_PHYS");
            return value ? static_cast<u32>(strtoul(value, nullptr, 16)) : 0u;
        }();
        if (probe_phys && probe_phys + 4 <= pc_a->RAM_size) {
            u32 value_a, value_b;
            memcpy(&value_a, pc_a->ram_at(probe_phys), 4);
            memcpy(&value_b, pc_b->ram_at(probe_phys), 4);
            static u32 last_a = ~0u, last_b = ~0u;
            if (value_a != last_a || value_b != last_b)
                printf("[pc-lockstep] probe f%llu %08x: A=%08x B=%08x\n",
                       static_cast<unsigned long long>(frame), probe_phys, value_a, value_b);
            last_a = value_a;
            last_b = value_b;
        }
        const bool interval_shot = cfg.interval && frame && (frame % cfg.interval) == 0;
        const bool listed_shot =
            std::find(cfg.shots.begin(), cfg.shots.end(), frame) != cfg.shots.end();
        if ((interval_shot || listed_shot || frame + 1 == maximum) && !a.displays.empty()) {
            u32 shot_w = 0, shot_h = 0;
            save_shot(pc_a, a.displays, shot_cfg, frame, shot_rgba.data(), shot_w, shot_h);
        }
    }
    printf("[pc-lockstep] no divergence through frame %llu\n",
           static_cast<unsigned long long>(maximum));
    if (const char *dump = getenv("PC_LOCKSTEP_DUMP")) {
        u32 addr = 0, len = 0;
        if (sscanf(dump, "%x,%x", &addr, &len) == 2 && len && addr + len <= pc_a->RAM_size) {
            printf("[pc-lockstep] dump %08x+%x:", addr, len);
            for (u32 n = 0; n < len; n++) {
                if (!(n & 31)) printf("\n  %08x: ", addr + n);
                printf("%02x", *pc_a->ram_at(addr + n));
            }
            printf("\n");
        }
    }
    return 0;
}
#endif
} // namespace headless

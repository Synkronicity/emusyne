#include "system/xbox/xbox_bus.h"
#include "system/xbox/xbox_catalog.h"
#include "net/router.h"
#include "system/xbox/apu/voice/voice_render.h"
#include "component/cpu/dsp56300/jit.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include "component/cpu/x86/host_mmu/ram_watch.h"
#include "system/pc/pc_bus.h"
#include "helpers/machine_instance.h"
#include "helpers/machine_nvram.h"
#include "el1_host.h"
#include "pc_el1.h"
#include "raw_disc_source.h"
#include <source_location>
#include <cstdio>
#include <charconv>
#include <cstring>
#include <cctype>
#include <filesystem>
#include "audio_cd_folder.h"
#include <fstream>
#include <memory>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <thread>
#ifdef JSM_VULKAN
#include "render/vk_context.h"
#include "render/nvxx_renderer_vk.h"
#include "render/nvxx_render_worker_vk.h"
#endif

namespace {
// A board for a test: its memory cleared, which a console's is not at power-on, so that a test lays only what it means.
std::unique_ptr<XBOX::core> test_board(const system_config &config) {
    auto board = std::make_unique<XBOX::core>(config);
    std::fill(board->ram.begin(), board->ram.end(), u8{0});
    return board;
}

std::vector<u8> read_file(const char *path, size_t maximum = 1024 * 1024) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return {};
    const auto size = file.tellg();
    if (size <= 0 || static_cast<u64>(size) > maximum) return {};
    std::vector<u8> bytes(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(bytes.data()), bytes.size())) return {};
    return bytes;
}

struct context {
    XBOX::core *board{};
    u64 budget{100000};
    bool steps{};
    bool native{};
    u64 run_frames{};
#ifdef JSM_VULKAN
    u64 vk_shot{};
    std::string vk_frame_dir;
    std::vector<NVxx::graphics::render_command> vk_previous_commands;
    bool one_frame{};
#endif
};
#ifdef JSM_VULKAN
void dump_vk_frame(NVxx_renderer &renderer, const std::string &dir, u64 frame) {
    const u32 width = renderer.output_width(), height = renderer.output_height();
    if (!width || !height) return;
    std::vector<u32> pixels(static_cast<size_t>(width) * height);
    if (!renderer.read_rgba(pixels.data())) return;
    char path[512];
    std::snprintf(path, sizeof path, "%s/xbox_vk_%04llu.ppm", dir.c_str(), static_cast<unsigned long long>(frame));
    FILE *f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", width, height);
    u32 nonzero = 0;
    for (u32 pixel : pixels) {
        if (pixel & 0xffffff) ++nonzero;
        const u8 rgb[3] = {static_cast<u8>(pixel), static_cast<u8>(pixel >> 8), static_cast<u8>(pixel >> 16)};
        std::fwrite(rgb, 1, 3, f);
    }
    std::fclose(f);
    std::printf("Vulkan frame %llu -> %s (nonzero=%u)\n", static_cast<unsigned long long>(frame), path, nonzero);
}

void describe_vk_commands(const XBOX::core &b) {
    struct totals { u32 clears{}, draws{}; u64 vertices{}; u32 flags{}, color{}; };
    std::map<u32, totals> surfaces;
    const auto &commands = b.gpu.host.render_commands;
    for (size_t i = 0; i < commands.size(); ++i) {
        if (std::holds_alternative<NVxx::graphics::report_capture_t>(commands[i])) continue;
        const auto &surface = NVxx::command_surface(commands[i]);
        auto &t = surfaces[surface.color_offset];
        const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&commands[i]);
        if (!draw) {
            ++t.clears;
            t.flags = surface.clear_flags;
            t.color = surface.clear_color;
            continue;
        }
        const auto &c = *draw;
        ++t.draws;
        t.vertices += c.count;
        if (surface.color_offset == 0x032a4000) {
            std::printf("VK final[%zu] prim=%u n=%u tex0=%08x fmt=%08x mode=%u comb=%08x final=%08x/%08x mask=%08x cull=%u/%04x/%04x depth=%u/%u/%u stencil=%u\n",
                        i, c.prim, c.count, c.stages[0].offset, c.stages[0].format,
                        c.stage_program & 31, c.combiner_control, c.final0, c.final1, c.rs.color_mask,
                        c.rs.cull_enable, c.rs.cull_face, c.rs.front_face,
                        c.rs.depth_test_enable, c.rs.depth_func, c.rs.depth_mask,
                        c.rs.stencil_test_enable);
            const u32 stages = std::min(c.combiner_control & 0xffu, 8u);
            for (u32 stage = 0; stage < stages; ++stage)
                std::printf("VK final comb%u ci=%08x co=%08x ai=%08x ao=%08x c0=%08x c1=%08x\n",
                            stage, c.color_icw[stage], c.color_ocw[stage],
                            c.alpha_icw[stage], c.alpha_ocw[stage], c.factor0[stage], c.factor1[stage]);
        }
    }
    for (const auto &[address, t] : surfaces)
        std::printf("VK surface %08x clears=%u draws=%u vertices=%llu last-clear=%02x/%08x\n",
                    address, t.clears, t.draws, static_cast<unsigned long long>(t.vertices), t.flags, t.color);
}

void dump_vk_surface(NVxx_renderer &renderer, const std::string &dir, u32 address) {
    std::vector<u32> pixels;
    u32 width{}, height{};
    if (!renderer.read_surface_rgba(address, pixels, width, height)) return;
    char path[512];
    std::snprintf(path, sizeof path, "%s/xbox_vk_surface_%08x.ppm", dir.c_str(), address);
    FILE *f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", width, height);
    for (u32 value : pixels) {
        const u8 rgb[3] = {static_cast<u8>(value), static_cast<u8>(value >> 8), static_cast<u8>(value >> 16)};
        std::fwrite(rgb, 1, 3, f);
    }
    std::fclose(f);
}
#endif
// The machine's host work, its disk reads and writes among them, leaves the VM: a disk's image
// and the overlay a run-only disk writes into are host memory the VM does not map.
i32 host_call(i32 (*fn)(void *), void *context) {
    el1::host_call_request request{fn, context};
    return el1::call_host_service(el1::host_service::host_call, &request);
}

i32 payload(void *ptr) {
    auto &c = *static_cast<context *>(ptr);
    if (c.native) c.board->cpu.set_native_enabled(true);
    if (c.run_frames) {
        c.board->describe_io();
        while (c.board->frames < c.run_frames && !c.board->stopped.valid) {
            c.board->finish_frame();
#ifdef JSM_VULKAN
            if (c.one_frame) return 0;
            if (c.vk_shot > 1 && c.board->frames + 1 == c.vk_shot)
                c.vk_previous_commands = std::move(c.board->gpu.host.render_commands);
            if (c.vk_shot && c.board->frames == c.vk_shot) {
                std::printf("Vulkan capture frame %llu: commands=%zu pcrtc=%08x surface=%08x %ux%u\n",
                            static_cast<unsigned long long>(c.board->frames),
                            c.board->gpu.host.render_commands.size(), c.board->gpu.pcrtc.start,
                            c.board->gpu.pgraph.surface.color_offset,
                            c.board->gpu.pgraph.surface.clip_w, c.board->gpu.pgraph.surface.clip_h);
                return 0;
            }
#endif
        }
        return 0;
    }
#if XBOX_BOOT_DIAG
    if (c.steps) {
        for (u64 n = 0; n < c.budget && !c.board->stopped.valid && !c.board->cpu.halted; ++n) {
            if (n == 0 || c.board->cpu.regs.EIP == 0x9024c || c.board->cpu.regs.EIP == 0x40061d)
                c.board->diagnostics.checkpoint(c.board->cpu.regs.EIP);
            c.board->diagnostic_step();
        }
    } else
#endif
        c.board->run_cycles(c.budget);
    return 0;
}

void dump(const XBOX::core &b) {
    const auto &r = b.cpu.regs;
    std::printf("Xbox CS:EIP=%04x:%08x CR0=%08x CR3=%08x CR4=%08x ticks=%llu halted=%u shutdown=%u\n",
        r.CS, r.EIP, r.CR0, r.CR3, r.CR4, static_cast<unsigned long long>(b.master_cycles), b.cpu.halted, b.cpu.shutdown);
    std::printf("PFIFO ramht=%08x ramfc=%08x ramro=%08x put=%08x get=%08x dma-put/get=%08x/%08x state=%08x dcount=%u methods=%llu caches=%u pgraph-tbl=%08x fb-write=%u exec=%u p0=%u p1=%08x dp=%u inst=%04x\n",
        b.gpu.pfifo.ramht, b.gpu.pfifo.ramfc, b.gpu.pfifo.ramro, b.gpu.pfifo.cache.put, b.gpu.pfifo.cache.get,
        b.gpu.pfifo.cache.dma_put, b.gpu.pfifo.cache.dma_get, b.gpu.pfifo.cache.dma_state, b.gpu.pfifo.cache.dcount,
        static_cast<unsigned long long>(b.gpu.pgraph.evidence.methods), b.gpu.pfifo.cache.caches, static_cast<u32>(b.gpu.pgraph.table_written), b.gpu.pfb.written,
        b.gpu.pfifo.cache.execution, b.gpu.pfifo.cache.push0, b.gpu.pfifo.cache.push1, b.gpu.pfifo.cache.dma_push, b.gpu.pfifo.cache.dma_instance);
    std::printf("PGRAPH last method=%04x subch=%u sem=%08x semoff=%08x semh=%08x ntf=%08x ntfh=%08x trap=%08x nsrc=%u pending=%08x\n",
        b.gpu.pgraph.evidence.last_method, b.gpu.pgraph.evidence.last_subchannel, b.gpu.pgraph.dma_semaphore,
        b.gpu.pgraph.semaphore_offset, b.gpu.pgraph.evidence.semaphore_handle, b.gpu.pgraph.dma_notifies,
        b.gpu.pgraph.evidence.notifies_handle, b.gpu.pgraph.trapped_addr, b.gpu.pgraph.nsource, b.gpu.pgraph.pending);
    std::printf("PGRAPH semhandles:");
    for (u32 i = 0; i < b.gpu.pgraph.evidence.semaphore_handle_count; ++i) std::printf(" %x", b.gpu.pgraph.evidence.semaphore_handles[i]);
    std::printf("\nPGRAPH trap data=%08x enable=%08x pmc intr/en=%08x/%08x\n", b.gpu.pgraph.trapped_data, b.gpu.pgraph.enable, b.gpu.pmc.software, b.gpu.pmc.enable);
    if (b.gpu.pgraph.dma_notifies) {
        const u32 inst = b.gpu.pgraph.dma_notifies;
        std::printf("NOTIFY object @%05x:", inst);
        for (u32 i = 0; i < 4; ++i) {
            const u32 p = b.gpu.instance_address(inst + i * 4);
            const u32 w = static_cast<u32>(b.ram_data()[p]) | (static_cast<u32>(b.ram_data()[p + 1]) << 8) | (static_cast<u32>(b.ram_data()[p + 2]) << 16) | (static_cast<u32>(b.ram_data()[p + 3]) << 24);
            std::printf(" %08x", w);
        }
        std::puts("");
        const u32 fb = b.ram_backing_address(0x03fb3000);
        if (fb <= XBOX::core::ram_size - 64) {
            std::printf("WAIT region @03fb3000:");
            for (u32 i = 0; i < 16; ++i) {
                u32 w;
                std::memcpy(&w, b.ram_data() + fb + i * 4, 4);
                std::printf(" %08x", w);
            }
            std::puts("");
        }
#if XBOX_BOOT_DIAG
        std::printf("WAIT watch:");
        for (u32 i = 0; i < b.diagnostics.wait_watch_count; ++i) std::printf(" v=%08x eip=%08x", b.diagnostics.wait_watch[i].value, b.diagnostics.wait_watch[i].eip);
        std::puts("");
        std::printf("GET watch:");
        for (u32 i = 0; i < b.diagnostics.get_watch_count; ++i) std::printf(" v=%08x eip=%08x", b.diagnostics.get_watch[i].value, b.diagnostics.get_watch[i].eip);
        std::puts("");
        std::printf("IRQ counts: irq3=%u irq6=%u\n", b.diagnostics.irq3_count, b.diagnostics.irq6_count);
#endif
    }
    {
        const u32 ramht = b.gpu.pfifo.ramht;
        const u32 base = (ramht & 0x1f0u) << 8;
        std::printf("RAMHT reg=%08x base=%06x", ramht, base);
        for (u32 i = 0; i < 64; ++i) {
            u32 w0 = 0, w1 = 0;
            const u32 entry = base + i * 8;
            if (entry + 4 <= NVxx::regs::instance_bytes) {
                const u32 p0 = b.gpu.instance_address(entry), p1 = b.gpu.instance_address(entry + 4);
                w0 = static_cast<u32>(b.ram_data()[p0]) | (static_cast<u32>(b.ram_data()[p0 + 1]) << 8) | (static_cast<u32>(b.ram_data()[p0 + 2]) << 16) | (static_cast<u32>(b.ram_data()[p0 + 3]) << 24);
                w1 = static_cast<u32>(b.ram_data()[p1]) | (static_cast<u32>(b.ram_data()[p1 + 1]) << 8) | (static_cast<u32>(b.ram_data()[p1 + 2]) << 16) | (static_cast<u32>(b.ram_data()[p1 + 3]) << 24);
            }
            if (w0 || w1) std::printf(" [%03x]=%08x/%08x", i, w0, w1);
        }
        std::puts("");
        u32 shown = 0;
        std::printf("RAMIN nonzero:");
        for (u32 off = 0; off < NVxx::regs::instance_bytes && shown < 40; off += 4) {
            const u32 p = b.gpu.instance_address(off);
            const u32 w = static_cast<u32>(b.ram_data()[p]) | (static_cast<u32>(b.ram_data()[p + 1]) << 8) | (static_cast<u32>(b.ram_data()[p + 2]) << 16) | (static_cast<u32>(b.ram_data()[p + 3]) << 24);
            if (w) {
                std::printf(" %06x=%08x", off, w);
                ++shown;
            }
        }
        std::puts("");
    }
    {
        const u32 base = b.ram_backing_address(0x03881300);
        if (base <= XBOX::core::ram_size - 64) {
            std::printf("PUSH tail @03881300:");
            for (u32 i = 0; i < 16; ++i) {
                u32 w;
                std::memcpy(&w, b.ram_data() + base + i * 4, 4);
                std::printf(" %08x", w);
            }
            std::puts("");
        }
    }
#if XBOX_BOOT_DIAG
    for (u32 i = 0; i < b.diagnostics.gpu_write_count; ++i) {
        const auto &w = b.diagnostics.gpu_writes[i];
        std::printf("GPU write offset=%06x value=%08x before-get/put=%08x/%08x state=%08x\n", w.offset, w.value, w.get, w.put, w.state);
    }
    if (b.diagnostics.gpu_command_fault.valid) {
        const auto &f = b.diagnostics.gpu_command_fault;
        std::printf("GPU command fault instance=%08x object=%08x limit=%08x frame=%08x address=%08x get/put=%08x/%08x word=%08x\n", f.instance, f.object, f.limit, f.frame, f.address, f.get, f.put, f.word);
    }
#endif
    std::printf("PFIFO DMA descriptor:");
    for (u32 i = 0; i < 4; ++i) {
        u32 word;
        std::memcpy(&word, b.ram_data() + b.gpu.instance_address((b.gpu.pfifo.cache.dma_instance << 4) + i * 4), 4);
        std::printf(" %08x", word);
    }
    std::puts("");
    if ((r.EIP & 0xfc000000u) == 0x80000000u) {
        const u32 start = (r.EIP & 0x03ffffffu) & ~31u;
        std::printf("CPU code %08x:", start);
        for (u32 i = 0; i < 96; ++i) std::printf(" %02x", b.ram_data()[start + i]);
        std::puts("");
    }
    std::printf("PFB tiles:");
    for (u32 i = 0; i < 15; ++i) {
        u32 base, limit;
        b.gpu.pfb.tiles.read(i * 16, base);
        b.gpu.pfb.tiles.read(i * 16 + 4, limit);
        if (base || limit) std::printf(" [%u]=%08x/%08x", i, base, limit);
    }
    std::puts("");
    std::printf("MCPX ROM visible=%u\n", b.mcpx_visible);
    std::printf("PROVISIONAL IRQ route reset zero: system=%08x external=%08x internal=%08x sources=%04x\n",
        b.lpc.irq_routes.system, b.lpc.irq_routes.external, b.lpc.irq_routes.internal, static_cast<u32>(b.lpc.device_irqs.IF));
    std::printf("PROVISIONAL LPC81=%02x written=%u (zero reset unmeasured; bit3 effects unknown)\n",
        b.lpc.control81.value, b.lpc.control81.written);
    std::printf("IDE command=%04x BAR4=%08x channels=%02x timing=%08x/%08x/%08x\n",
        b.ide_pci.command, b.ide_pci.dma_bar, b.ide_pci.channels, b.ide_pci.data_timing,
        b.ide_pci.command_timing, b.ide_pci.udma_timing);
    if (b.ide_pci.profile_read) std::puts("PROVISIONAL IDE vendor-config reset profile: zero controls/timing, 4C=00000900; unmeasured reset");
    std::printf("NIC command=%04x BAR0=%08x BAR1=%08x line=%02x (no cable: the PHY's link is down)\n",
        b.net_pci.command, b.net_pci.memory_bar, b.net_pci.io_bar, b.net_pci.interrupt_line);
    if (b.net_pci.profile_read) std::puts("PROVISIONAL NIC vendor-config reset profile: zero controls, 4C=04; unmeasured reset");
    if (b.aci_pci.profile_read || b.apu_pci.profile_read) {
        std::printf("AUDIO PCI: ACI command=%04x BARs=%08x/%08x/%08x line=%u 4C=%08x; APU command=%04x BAR0=%08x line=%u\n",
            b.aci_pci.command, b.aci_pci.bars[0], b.aci_pci.bars[1], b.aci_pci.bars[2], b.aci_pci.interrupt_line,
            b.aci_pci.control4c, b.apu_pci.command, b.apu_pci.memory_bar, b.apu_pci.interrupt_line);
        std::puts("PROVISIONAL audio config reset profiles: ACI4C=00010106, APU4C=050A/tail=00020001; reset unmeasured, engines pending");
    }
    std::printf("APU voice context: selected=%u locked=%zu writes=%llu activations=%llu rendered-frames=%llu", b.apu.front_end.voices.selected, b.apu.front_end.voices.locked.count(), static_cast<unsigned long long>(b.apu.front_end.voices.writes), static_cast<unsigned long long>(b.apu.front_end.voices.activations), static_cast<unsigned long long>(b.apu.front_end.voices.rendered_frames));
#if XBOX_BOOT_DIAG
    std::printf(" mix-frames=%llu nonzero-frames=%llu nonzero-words=%llu peak=%u", static_cast<unsigned long long>(b.apu.voice_stats.frames), static_cast<unsigned long long>(b.apu.voice_stats.nonzero_frames), static_cast<unsigned long long>(b.apu.voice_stats.nonzero_words), b.apu.voice_stats.peak);
#endif
    std::puts("");
    std::printf("APU FE: control=%08x method=%04x param=%08x pending=%08x ists=%08x ien=%08x femem=%07x\n",
        b.apu.front_end.control, b.apu.front_end.decoded_method, b.apu.front_end.decoded_parameter,
        b.apu.front_end.pending_events, b.apu.interrupt_status, b.apu.interrupt_enable, b.apu.femem_address);
    std::printf("IRQ source asserts(gpu,usb0,usb1,nic,apu,aci,ide,sci,smbus):");
    for (u8 s = 0; s < static_cast<u8>(XBOX::irq_source::count); ++s) std::printf(" %llu", static_cast<unsigned long long>(b.lpc.irq_source_asserts[s]));
    std::puts("");
    if (b.apu.voice_tables[0]) {
        const u64 address = static_cast<u64>(b.apu.voice_tables[0]) + static_cast<u64>(b.apu.front_end.voices.selected) * 128;
        if (address + 128 <= 0x100000000ull) {
            const u32 physical = b.ram_backing_address(static_cast<u32>(address));
            if (physical <= XBOX::core::ram_size - 128) {
                std::printf("APU selected voice record at=%08x:", physical);
                for (u32 offset = 0; offset < 128; offset += 4) {
                    u32 value;
                    std::memcpy(&value, b.ram_data() + physical + offset, 4);
                    std::printf(" %08x", value);
                }
                std::puts("");
            }
        }
    }
    if (b.apu.front_end.boot_methods_written) std::printf("PROVISIONAL APU method setup: initialized mask=%02x; effects unmeasured\n", b.apu.front_end.boot_methods_written);
    if (b.apu.front_end.setup_1148_written) std::printf("PROVISIONAL APU output mapping: pages=%08x/%08x initialized=%x; internal backing unmeasured\n", b.apu.front_end.output_pages[0], b.apu.front_end.output_pages[1], b.apu.front_end.output_pages_written);
    std::printf("APU tables: voiceSGE=%08x GP scratch/FIFO=%08x/%08x max=%x/%x EP scratch/FIFO=%08x/%08x max=%x/%x reset=%x/%x program-revision=%llu/%llu\n", b.apu.voice_tables[1], b.apu.gp.scratch_table, b.apu.gp.fifo_table, b.apu.gp.scratch_max_sge, b.apu.gp.fifo_max_sge, b.apu.ep.scratch_table, b.apu.ep.fifo_table, b.apu.ep.scratch_max_sge, b.apu.ep.fifo_max_sge, b.apu.gp.reset_control, b.apu.ep.reset_control, static_cast<unsigned long long>(b.apu.gp.program_revision), static_cast<unsigned long long>(b.apu.ep.program_revision));
    for (const auto *dsp : {&b.apu.gp, &b.apu.ep}) if (dsp->cpu.booted || dsp->cpu.bootstrap_pending) {
        std::printf("DSP %s execution: booted=%u pending=%u PC=%06x SR=%06x SP=%u instructions=%llu fault=%u word=%06x; timing provisional\n", dsp == &b.apu.gp ? "GP" : "EP", dsp->cpu.booted, dsp->cpu.bootstrap_pending, dsp->cpu.pc, dsp->cpu.sr, dsp->cpu.sp, static_cast<unsigned long long>(dsp->cpu.instructions), static_cast<u32>(dsp->cpu.stopped), dsp->cpu.fault_word);
        std::printf("DSP %s decode cache: hits=%llu misses=%llu replacements=%llu\n", dsp == &b.apu.gp ? "GP" : "EP", static_cast<unsigned long long>(dsp->decode_cache_stats.hits), static_cast<unsigned long long>(dsp->decode_cache_stats.misses), static_cast<unsigned long long>(dsp->decode_cache_stats.replacements));
        const u32 first = dsp->cpu.pc > 8 ? dsp->cpu.pc - 8 : 0;
        std::printf("DSP %s code @%06x:", dsp == &b.apu.gp ? "GP" : "EP", first);
        for (u32 address = first; address <= dsp->cpu.pc + 8; ++address) {
            u32 word{};
            if (dsp->read_program(address, word)) std::printf(" %06x", word);
            else std::printf(" ??????");
        }
        std::puts("");
        std::printf("DSP %s stack:", dsp == &b.apu.gp ? "GP" : "EP");
        for (u32 index = 0; index < dsp->cpu.sp; ++index)
            std::printf(" [%u]=%06x/%06x", index, dsp->cpu.stack[index].ssh, dsp->cpu.stack[index].ssl);
        std::puts("");
        std::printf("DSP %s FIFOs:", dsp == &b.apu.gp ? "GP" : "EP");
        for (u32 index = 0; index < dsp->fifos.size(); ++index) {
            const auto &fifo = dsp->fifos[index];
            if (fifo.base || fifo.end || fifo.current)
                std::printf(" [%u]=%06x/%06x/%06x", index, fifo.base, fifo.end, fifo.current);
        }
        std::puts("");
        std::printf("DSP %s FIFO SGEs:", dsp == &b.apu.gp ? "GP" : "EP");
        if (dsp->fifo_table) for (u32 index = 0; index <= dsp->fifo_max_sge; ++index) {
            const u32 physical = b.ram_backing_address(dsp->fifo_table + index * 8);
            if (physical > XBOX::core::ram_size - 4) break;
            u32 page{};
            std::memcpy(&page, b.ram_data() + physical, 4);
            std::printf(" [%u]=%08x", index, page);
        }
        std::puts("");
#if XBOX_BOOT_DIAG
        const auto &dma_stats = b.diagnostics.dsp_dma_stats[dsp == &b.apu.ep];
        for (u32 direction = 0; direction < 2; ++direction) {
            std::printf("DSP %s DMA lifetime %s:", dsp == &b.apu.gp ? "GP" : "EP", direction ? "out" : "in");
            for (u32 buffer = 0; buffer < 16; ++buffer) if (dma_stats.words[direction][buffer])
                std::printf(" b%u=%llu/%llu", buffer,
                    static_cast<unsigned long long>(dma_stats.nonzero[direction][buffer]),
                    static_cast<unsigned long long>(dma_stats.words[direction][buffer]));
            std::puts("");
        }
#endif
    }
    for (u8 n : {static_cast<u8>(XBOX::ACI::core::pcm_out), static_cast<u8>(XBOX::ACI::core::spdif_out)}) {
        const auto &stream = b.aci.streams[n];
        std::printf("ACI %s: control=%02x status=%04x CIV=%u LVI=%u remaining=%u DMA-words=%llu",
            n == XBOX::ACI::core::pcm_out ? "PCM" : "SPDIF", stream.control, stream.status, stream.current, stream.last, stream.remaining,
            static_cast<unsigned long long>(stream.transferred_words));
#if XBOX_BOOT_DIAG
        std::printf(" output-words=%llu nonzero=%llu peak=%u", static_cast<unsigned long long>(b.aci.outputs[n].words),
            static_cast<unsigned long long>(b.aci.outputs[n].nonzero_words), b.aci.outputs[n].peak);
#endif
        std::puts("");
        const u32 descriptor = b.ram_backing_address(stream.descriptor_base + static_cast<u32>(stream.current) * 8);
        if (descriptor <= XBOX::core::ram_size - 8) {
            u32 address{}, flags{};
            std::memcpy(&address, b.ram_data() + descriptor, 4);
            std::memcpy(&flags, b.ram_data() + descriptor + 4, 4);
            u64 nonzero = 0;
            u32 peak = 0;
            const u32 words = static_cast<u16>(flags);
            for (u32 word = 0; word < words; ++word) {
                const u32 physical = b.ram_backing_address(address + word * 2);
                if (physical > XBOX::core::ram_size - 2) break;
                i16 sample{};
                std::memcpy(&sample, b.ram_data() + physical, 2);
                if (sample) ++nonzero;
                const i32 signed_sample = sample;
                peak = std::max(peak, static_cast<u32>(signed_sample < 0 ? -signed_sample : signed_sample));
            }
            std::printf("ACI %s BDL: base=%08x entry=%08x/%08x resident-nonzero=%llu/%u peak=%u\n",
                n == XBOX::ACI::core::pcm_out ? "PCM" : "SPDIF", stream.descriptor_base, address, flags,
                static_cast<unsigned long long>(nonzero), words, peak);
        }
    }
    for (const auto *dsp : {&b.apu.gp, &b.apu.ep}) if (dsp->cpu.booted)
        std::printf("DSP %s DMA: control=%02x next=%04x nodes=%llu words=%llu frame-wait=%u\n",
            dsp == &b.apu.gp ? "GP" : "EP", dsp->dma.control, dsp->dma.next,
            static_cast<unsigned long long>(dsp->dma.nodes), static_cast<unsigned long long>(dsp->dma.words), dsp->cpu.frame_wait);
    if (b.aci.setup_17c_written) std::printf("PROVISIONAL ACI setup: 17C=%08x; identity/output effects unmeasured\n", b.aci.setup_17c);
    if (b.apu.gp.host_setup_written || b.apu.ep.host_setup_written) std::printf("PROVISIONAL DSP host setup: GP=%x EP=%x; host register effects unmeasured\n", b.apu.gp.host_setup_written, b.apu.ep.host_setup_written);
    if (b.apu.setup_written) std::printf("PROVISIONAL APU halted setup: initialized mask=%08x; field roles/reset unmeasured\n", b.apu.setup_written);
    if (b.apu.boot_control_read) std::puts("PROVISIONAL APU1510: bit0 control retained; producer/reset unmeasured");
    u32 alternate_gpio = 0;
    for (u8 pin = 0; pin < 26; ++pin)
        if (b.acpi.gpio_control(pin) & 8) alternate_gpio |= 1u << pin;
    if (alternate_gpio) std::printf("GPIO alternate mux mask=%08x (pad producers/wiring pending; level reads unsupported)\n", alternate_gpio);
    if (b.agp.profile_read) std::puts("PROVISIONAL AGP vendor config profile: post-boot constants; reset and undriven header fields unmeasured");
    std::printf("AGP commands host=%08x GPU=%08x (link controls; request engine pending)\n", b.host_agp.command, b.gpu_port.agp.command);
    if (b.gpu_port.pci.profile_read) {
        std::printf("NV2A PCI command=%04x BARs=%08x/%08x/%08x line=%u legacy=%u\n",
            b.gpu_port.pci.command, b.gpu_port.pci.mmio_bar, b.gpu_port.pci.ram_bar, b.gpu_port.pci.bar2,
            b.gpu_port.pci.interrupt_line, b.gpu_port.pci.legacy_decode);
        std::puts("PROVISIONAL NV2A config: vendor58/5C/80 post-boot profile; reset unmeasured, BAR2 mapping unknown");
    }
    std::printf("P6 APIC_BASE=%08x present=%u (control only; APIC MMIO/delivery pending)\n",
        b.cpu.apic_base.value, b.cpu.apic_present);
    std::printf("PROVISIONAL healthy HT link: host64=%08x LPC54=%08x (training/packet timing not modeled)\n",
        b.host_link.read(), b.lpc_link.read());
    std::printf("PROVISIONAL host setup: 6C=%08x (reset assumed zero) 80=%08x written=%u (retention only; link-reset/GART effects pending)\n",
        b.host_boot.control_6c, b.host_boot.aperture_control, b.host_boot.written);
    std::printf("CPU EAX=%08x EBX=%08x ECX=%08x EDX=%08x ESI=%08x EDI=%08x EBP=%08x ESP=%08x MTRR-default=%016llx PAT=%016llx\n",
        r.EAX, r.EBX, r.ECX, r.EDX, r.ESI, r.EDI, r.EBP, r.ESP, static_cast<unsigned long long>(b.cpu.mtrr.default_type), static_cast<unsigned long long>(b.cpu.pat.value));
    for (const u32 va : {r.ECX, r.ECX + 8u, r.ESI}) {
        u32 phys = 0;
        if (b.cpu.peek_translate(va, phys)) std::printf("VA %08x -> phys %08x\n", va, phys);
        else std::printf("VA %08x unmapped\n", va);
    }
    std::printf("IRQ routes ext=%08x int=%08x sys=%08x levels=%llx\n",
        b.lpc.irq_routes.external, b.lpc.irq_routes.internal, b.lpc.irq_routes.system, static_cast<unsigned long long>(b.lpc.device_irqs.IF));
    {
        const auto read_dword = [&](u32 p) {
            u32 v = 0;
            for (u32 i = 0; i < 4; ++i) v |= static_cast<u32>(b.ram_data()[b.ram_backing_address(p + i)]) << (i * 8);
            return v;
        };
        const u32 cr3 = r.CR3 & ~0xfffu;
        const u32 pde = read_dword(cr3 + (((0xd0008000u >> 22) & 0x3ff) * 4));
        std::printf("PDE[d0008000]=%08x", pde);
        if (pde & 1) std::printf(" PTE=%08x", read_dword((pde & ~0xfffu) + (((0xd0008000u >> 12) & 0x3ff) * 4)));
        std::printf("\n");
        std::printf("RAM 0x1350..0x1380:");
        for (u32 p = 0x1350; p <= 0x1380; p += 4) std::printf(" %08x", read_dword(p));
        std::printf("\n");
    }
    std::printf("INT state: EFLAGS=%08x IF=%u PIC imr=%02x/%02x irr=%02x/%02x isr=%02x/%02x PIT0 out=%u configured=%u APIC_BASE=%08x pit-obs=%llu\n",
        r.F.pack(), static_cast<u32>(r.F.pack() & 0x200) != 0, b.lpc.pic[0].imr, b.lpc.pic[1].imr, b.lpc.pic[0].irr, b.lpc.pic[1].irr, b.lpc.pic[0].isr, b.lpc.pic[1].isr,
        b.pit.chip.ch[0].out, b.pit.chip.ch[0].configured, b.cpu.apic_base.value, static_cast<unsigned long long>(b.pit.observed[0]));
#if XBOX_BOOT_DIAG
    {
        const u32 begin = b.diagnostics.recent_access_count > 256 ? b.diagnostics.recent_access_count - 256 : 0;
        for (u32 i = begin; i < b.diagnostics.recent_access_count; ++i) {
            const auto &a = b.diagnostics.recent_access[i & 255];
            const char kind = a.address >> 28 == 1 ? 'R' : a.address >> 28 == 2 ? 'I' : 'M';
            if (kind == 'R') std::printf("  IRQ%u vec=%02x eip=%08x\n", a.address & 15, a.value, a.eip);
            else std::printf("  %c %s %08x w=%u v=%08x eip=%08x\n", kind, a.write ? "W" : "R", a.address, a.width, a.value, a.eip);
        }
    }
#endif
    const u32 wait_object = b.ram_backing_address(r.ESI);
    if (wait_object <= XBOX::core::ram_size - 32) {
        std::printf("WAIT object @%08x:", wait_object);
        for (u32 i = 0; i < 32; ++i) std::printf(" %02x", b.ram_data()[wait_object + i]);
        std::puts("");
    }
    {
        FILE *kd = fopen("/tmp/xbox_kernel.bin", "wb");
        if (kd) {
            const u32 base = b.ram_backing_address(0x00010000);
            fwrite(b.ram_data() + base, 1, 2u << 20, kd);
            fclose(kd);
        }
    }
    {
        const u32 fb = b.ram_backing_address(0x03620000);
        u32 sum = 0;
        for (u32 y = 0; y < 480; ++y) for (u32 x = 0; x < 640; ++x) sum = sum * 33 + b.ram_data()[fb + y * 2560 + x * 4];
        std::printf("FRONTBUFFER @03620000 checksum=%08x\n", sum);
        FILE *fp = fopen("/tmp/xbox_fb.ppm", "wb");
        if (fp) {
            std::fprintf(fp, "P6\n640 480\n255\n");
            for (u32 y = 0; y < 480; ++y) for (u32 x = 0; x < 640; ++x) {
                const u32 at = fb + y * 2560 + x * 4;
                const u8 rgb[3] = {b.ram_data()[at + 2], b.ram_data()[at + 1], b.ram_data()[at]};
                fwrite(rgb, 1, 3, fp);
            }
            fclose(fp);
        }
    }
    if (b.chain_unavailable) std::printf("STOP host: Xbox dispatch aperture is not installed; normal execution unavailable\n");
    std::printf("PROVISIONAL unpopulated DRAM 04000000-07ffffff reads=%02x, writes discarded (bus sample unmeasured)\n", b.absent_ram_byte);
    if (b.smbus.smc.population_written || b.smbus.smc.failures_written)
        std::printf("SMC RAM report: population=%02x failures=%02x submitted=%u passed=%u (LED/power timing pending)\n",
            b.smbus.smc.ram_population, b.smbus.smc.ram_failures, b.smbus.smc.ram_report_submitted, b.smbus.smc.ram_report_passed);
    std::printf("SMC challenge=%02x%02x%02x%02x response=%02x%02x submitted=%u state=%u (0=RAM wait,1=challenge,2=passed,3=failed,4=timeout)\n",
        b.smbus.smc.challenge[0], b.smbus.smc.challenge[1], b.smbus.smc.challenge[2], b.smbus.smc.challenge[3],
        b.smbus.smc.response[0], b.smbus.smc.response[1], b.smbus.smc.response_submitted, static_cast<u32>(b.smbus.smc.boot));
    std::printf("ATA selected=%u command=%02x commands=%llu disk=%llu disc=%llu status=%02x/%02x error=%02x/%02x\n",
        b.ata.selected, b.ata.last_command, b.ata.commands, b.ata.drives[0].image_size, b.ata.disc.size(),
        b.ata.drives[0].status, b.ata.drives[1].status, b.ata.drives[0].error, b.ata.drives[1].error);
    std::printf("ATA features=%02x/%02x count=%02x/%02x\n", b.ata.drives[0].features, b.ata.drives[1].features, b.ata.drives[0].sec_count, b.ata.drives[1].sec_count);
    std::printf("EEPROM loaded=%u dirty=%u programming=%u (session memory; source image unchanged)\n", b.smbus.eeprom.loaded, b.smbus.eeprom.dirty, static_cast<bool>(b.smbus.eeprom.program.count));
    std::printf("SMC AV mode pins=%u (cold-boot standard composite cable; scanout pending)\n", b.smbus.smc.av_pins);
    if (b.smbus.io.bar2_written) std::printf("PROVISIONAL SMBus BAR2 control=%02x (clock formula unknown; modeled bus 100 kHz)\n", b.smbus.io.bar2_control);
    if (b.smbus.io.pending) std::printf("SMBus pending: slave=%02x read=%u command=%02x type=%u data=%04x due=%llu\n",
        b.smbus.io.request.address >> 1, b.smbus.io.request.address & 1, b.smbus.io.request.command, b.smbus.io.request.type,
        b.smbus.io.request.data, static_cast<unsigned long long>(b.smbus.io.due));
    if (b.smbus.encoder.registers != decltype(b.smbus.encoder.registers){}) {
        std::printf("SMBus Xcalibur encoder registers:");
        for (u32 n = 0; n < b.smbus.encoder.registers.size(); ++n) if (b.smbus.encoder.registers[n])
            std::printf(" %02x=%02x", n, b.smbus.encoder.registers[n]);
        std::puts("");
    }
    if (b.gpu.nvpll.coefficient_written || b.gpu.nvpll.select_written)
        std::printf("NVPLL coefficient=%08x selected=%08x core-clock=%llu Hz (TV routing/PLL settling pending)\n",
            b.gpu.nvpll.coefficient, b.gpu.nvpll.select, static_cast<unsigned long long>(b.gpu.core_clock_hz()));
    std::printf("PROVISIONAL GPU power-on straps=%08x; override=%u effective=%08x (reset dump/electrical effects unverified)\n",
        b.gpu.provisional_reset_straps, b.gpu.straps.overridden, b.gpu.straps.overridden ? b.gpu.straps.value : b.gpu.provisional_reset_straps);
    if (b.provisional_pci) std::printf("PROVISIONAL PCI effects: AGP4C=%u host84=%u (observed configuration readback only)\n",
        static_cast<bool>(b.provisional_pci & 1), static_cast<bool>(b.provisional_pci & 2));
    std::printf("PROVISIONAL LPC PCI60/B4 reset=0 (retail reset state unverified)\n");
    if (b.lpc_boot.written || b.dram_pci.written) {
        std::printf("PROVISIONAL chipset PCI controls (retention only; clock/electrical effects pending):\n");
        for (u32 n = 0; n < b.lpc_boot_offsets.size(); ++n) if (b.lpc_boot.written & (1u << n))
            std::printf("  LPC %02x=%08x\n", b.lpc_boot_offsets[n], b.lpc_boot.controls[n]);
        for (u32 n = 0; n < b.dram_boot_offsets.size(); ++n) if (b.dram_pci.written & (1u << n))
            std::printf("  DRAM %02x=%08x\n", b.dram_boot_offsets[n], b.dram_pci.controls[n]);
    }
    std::printf("USB PCI interrupt-line bytes=%02x,%02x\n", b.usb_pci[0].interrupt_line, b.usb_pci[1].interrupt_line);
    for (u8 unit = 0; unit < 2; ++unit) {
        const auto &config = b.usb_pci[unit];
        const auto &usb = b.usb[unit];
        if (config.profile_read || config.control50_written)
            std::printf("PROVISIONAL USB%u config: command=%04x BAR0=%08x 50=%08x; zero reset controls and 4C=%u unmeasured; 50 effects unknown\n",
                unit, config.command, config.memory_bar, config.boot_control50, 2 + unit);
        if (config.command & 2) {
            std::printf("OHCI%u control=%08x command=%08x interrupt=%08x/%08x HCCA=%08x heads=%08x/%08x frame=%u ports=",
                unit, usb.control, usb.command, usb.interrupt_status, usb.interrupt_enable, usb.hcca,
                usb.control_head, usb.bulk_head, usb.frame_number);
            for (u8 port = 0; port < usb.port_count; ++port) std::printf("%s%08x", port ? "/" : "", usb.ports[port].status | 0x100);
            std::printf("\n");
        }
    }
    if (b.gpu.pbus.written) {
        std::printf("PROVISIONAL PBUS calibration: selectors 0..3=74, 4..7=93 (unmeasured nominal inputs; settling/electrical effects pending)\n");
        std::printf("PROVISIONAL PBUS effects (configuration retention only):\n");
        for (u32 n = 0; n < b.gpu.pbus_boot_offsets.size(); ++n) if (b.gpu.pbus.written & (1u << n))
            std::printf("  %04x=%08x\n", b.gpu.pbus_boot_offsets[n], b.gpu.pbus.controls[n]);
    }
    if (b.gpu.pfb.written) {
        std::printf("PROVISIONAL PFB effects (configuration retention only):\n");
        for (u32 n = 0; n < b.gpu.pfb_boot_offsets.size(); ++n) if (b.gpu.pfb.written & (1u << n))
            std::printf("  %06x=%08x\n", b.gpu.pfb_boot_offsets[n], b.gpu.pfb.controls[n]);
    }
    if (b.gpu.straps.overridden) std::printf("PROVISIONAL strap effects: override=%08x (readback only; reset straps unknown)\n", b.gpu.straps.value);
    if (b.refusal.valid && (b.refusal.kind == XBOX::access_kind::memory_read || b.refusal.kind == XBOX::access_kind::memory_write)) {
        u32 offset;
        if (b.gpu_memory_offset(b.refusal.address, b.refusal.width, false, offset))
            std::printf("GPU MMIO offset=%08x (register behavior not implemented)\n", offset);
    }
    if (b.refusal.valid && b.refusal.address >= 0xcfc && b.refusal.address <= 0xcff)
        std::printf("PCI selector=%08x bus=%u device=%u function=%u register=%02x\n", b.pci_address,
            (b.pci_address >> 16) & 255, (b.pci_address >> 11) & 31, (b.pci_address >> 8) & 7, b.pci_address & 252);
    if (b.refusal.valid) {
        const auto &s = b.stopped;
        std::printf("STOP kind=%u address=%08x width=%u value=%08x CS:EIP=%04x:%08x CR0=%08x CR3=%08x CR4=%08x\n",
            static_cast<u32>(s.kind), s.address, s.width, s.value, s.cs, s.eip, s.cr0, s.cr3, s.cr4);
    }
#if XBOX_BOOT_DIAG
    constexpr u32 kernel_physical = 0x10000;
    const auto *memory = b.ram_data();
    const auto word = [&](u32 at) {
        u16 v;
        std::memcpy(&v, memory + at, 2);
        return v;
    };
    const auto dword = [&](u32 at) {
        u32 v;
        std::memcpy(&v, memory + at, 4);
        return v;
    };
    for (const auto *dsp : {&b.apu.gp, &b.apu.ep}) {
        const char *name = dsp == &b.apu.gp ? "GP" : "EP";
        for (const auto table : {dsp->scratch_table, dsp->fifo_table}) {
            if (!table) continue;
            const u32 physical = b.ram_backing_address(table);
            if (physical > b.ram_size - 16) continue;
            std::printf("DSP %s table=%08x entries=%08x/%08x %08x/%08x\n", name, table, dword(physical), dword(physical + 4), dword(physical + 8), dword(physical + 12));
            if (table != dsp->scratch_table) continue;
            const u32 source = b.ram_backing_address(dword(physical) & 0xfffff000u);
            if (source > b.ram_size - 2048) continue;
            std::printf("DSP %s scratch boot head at=%08x:", name, source);
            for (u32 n = 0; n < 512; ++n) std::printf(" %08x", dword(source + n * 4));
            std::printf("\n");
        }
    }
    const u32 pe_offset = dword(kernel_physical + 0x3c);
    if (word(kernel_physical) == 0x5a4d && pe_offset < 0x1000 && dword(kernel_physical + pe_offset) == 0x4550) {
        const u32 pe = kernel_physical + pe_offset, opt = pe + 24;
        const u32 image_base = dword(opt + 28), image_size = dword(opt + 56);
        const u32 sections = word(pe + 6), table = opt + word(pe + 20);
        if (word(pe + 4) == 0x14c && word(opt) == 0x10b && word(pe + 20) >= 64 &&
           image_size <= b.ram_size - kernel_physical && sections <= 96 &&
           u64(table) + sections * 40 <= b.ram_size) {
            std::printf("Loaded PE at RAM=%08x base=%08x entry=%08x size=%08x sections=%u\n",
                kernel_physical, image_base, image_base + dword(opt + 16), image_size, sections);
            if (word(pe + 20) >= 104 && image_size >= 96) {
                const u32 exports = dword(opt + 96);
                if (exports && exports <= image_size - 40) {
                    const u32 directory = kernel_physical + exports;
                    const u32 base = dword(directory + 16), count = dword(directory + 20);
                    const u32 functions = dword(directory + 28);
                    if (u64(functions) + u64(count) * 4 <= image_size) {
                        for (u32 ordinal : {126u, 127u}) if (ordinal >= base && ordinal - base < count) {
                            const u32 rva = dword(kernel_physical + functions + (ordinal - base) * 4);
                            if (rva && rva <= image_size - 96) {
                                std::printf("Kernel export ordinal=%u VA=%08x bytes=", ordinal, image_base + rva);
                                for (u32 n = 0; n < 96; ++n) std::printf("%02x", memory[kernel_physical + rva + n]);
                                std::printf("\n");
                            }
                        }
                    }
                }
            }
            for (u32 n = 0; n < sections; ++n) {
                const u32 s = table + n * 40, va = dword(s + 12), size = dword(s + 8);
                char name[9]{};
                std::memcpy(name, memory + s, 8);
                std::printf("  PE section %s RVA=%08x size=%08x flags=%08x current-eip=%u\n",
                    name, va, size, dword(s + 36), u64(r.EIP) >= u64(image_base) + va && u64(r.EIP) < u64(image_base) + va + size);
            }
        }
    }
    const auto ram_translate = [&](u32 linear, u32 &physical) {
        if (r.CR0 & 0x80000000u) {
            const u64 pde_at = u64(r.CR3 & 0xfffff000u) + ((linear >> 22) * 4);
            if (pde_at + 4 > b.ram_size) return false;
            const u32 pde = dword(u32(pde_at));
            if (!(pde & 1)) return false;
            if (!b.cpu.large_page(pde)) {
                const u64 pte_at = u64(pde & 0xfffff000u) + (((linear >> 12) & 1023) * 4);
                if (pte_at + 4 > b.ram_size) return false;
            }
        }
        return b.cpu.peek_translate(linear, physical) && physical < b.ram_size;
    };
    const auto context = [&](const char *name, u32 linear, u32 size) {
        std::printf("RAM context %s linear=%08x bytes=", name, linear);
        for (u32 n = 0; n < size; ++n) {
            u32 physical;
            if (!ram_translate(linear + n, physical)) break;
            std::printf("%02x", memory[physical]);
        }
        std::printf("\n");
    };
    context("current", b.cpu.segd[X86::SEG_CS].base + r.EIP - 64, 192);
    context("stack", b.cpu.segd[X86::SEG_SS].base + r.ESP, 64);
    const auto &log = b.diagnostics.capture;
    for (size_t i = 0; i < log.size; ++i) {
        const auto &e = log.at(i);
        if (e.kind == XBOX::event_kind::fault && e.cs == r.CS)
            context("fault", b.cpu.segd[X86::SEG_CS].base + e.eip - 16, 48);
        std::printf("BOOT kind=%u tick=%llu CS:EIP=%04x:%08x address=%08x width=%u value=%08x count=%llu\n",
            u32(e.kind), static_cast<unsigned long long>(e.cycle), e.cs, e.eip,
            e.address, e.width, e.value, static_cast<unsigned long long>(e.repeats));
    }
    std::printf("capture recent-events=%zu older-events-overwritten=%llu serial-bytes=%zu serial-dropped=%llu\n",
        log.size, static_cast<unsigned long long>(log.dropped), log.serial_size,
        static_cast<unsigned long long>(log.serial_dropped));
    if (log.serial_size) {
        std::printf("serial-hex:");
        for (size_t i = 0; i < log.serial_size; ++i) std::printf(" %02x", log.serial[i]);
        std::printf("\n");
    }
#endif
}

std::array<u8, 512> test_rom() {
    std::array<u8, 512> rom{};
    std::vector<u8> p{0xfa}; // CLI
    const auto out = [&](u16 port, u8 value) {
        p.insert(p.end(), {0xba, static_cast<u8>(port), static_cast<u8>(port >> 8), 0xb0, value, 0xee});
    };
    out(0x80, 0x42);
    out(0x2e, 0x55);
    out(0x2e, 7);
    out(0x2f, 4);
    out(0x2e, 0x60);
    out(0x2f, 3);
    out(0x2e, 0x61);
    out(0x2f, 0xf8);
    out(0x2e, 0x30);
    out(0x2f, 1);
    out(0x2e, 0xaa);
    out(0x3fb, 0x80); out(0x3f8, 1); out(0x3f9, 0); // DLAB: never serial bytes
    out(0x3fb, 3);
    out(0x3f8, 0x30);
    out(0x3f8, 0x30);
    out(0x3f8, 0);
    // RDTSC, CPUID descriptors, then REP STOSB.
    p.insert(p.end(), {0x0f, 0x31, 0x66, 0xa3, 0x00, 0x10,
        0x66, 0xb8, 2, 0, 0, 0, 0x0f, 0xa2, 0x66, 0x89, 0x16, 0x04, 0x10,
        0x66, 0xb8, 1, 0, 0, 0, 0x0f, 0xa2, 0x66, 0x89, 0x1e, 0x08, 0x10,
        0xbf, 0x00, 0x20, 0xb9, 0x64, 0x00, 0xb0, 0xa5, 0xfc, 0xf3, 0xaa,
        0x0f, 0x31, 0x66, 0xa3, 0x0c, 0x10});
    out(0xf123, 0x5a);
    if (p.size() > 0xf0) std::abort();
    std::copy(p.begin(), p.end(), rom.begin() + 0x100);
    rom[0x1f0] = 0xe9; rom[0x1f1] = 0x0d; rom[0x1f2] = 0xff; // reset -> FFFF:FF00
    return rom;
}

bool pci_test(XBOX::core &b) {
    auto select = [&](u32 address) { b.write_io(0xcf8, address, 4); };
    select(0x80000800);
    if (b.read_io(0xcfc, 4) != 0x01b210de || b.read_io(0xcfc, 2) != 0x10de ||
        b.read_io(0xcfe, 2) != 0x01b2 || b.read_io(0xcff, 1) != 1) return false;
    b.write_io(0xcfc, 0, 4);
    if (b.read_io(0xcfc, 4) != 0x01b210de) return false;
    select(0x80000810);
    b.write_io(0xcfc, 0xffffffff, 4);
    if (b.read_io(0xcfc, 4) != 0xffffff01) return false;
    b.write_io(0xcfc, 0x8123, 4);
    if (b.read_io(0xcfc, 4) != 0x8101) return false;
    b.write_io(0xcfd, 0x92, 1);
    if (b.read_io(0xcfc, 4) != 0x9201) return false;
    select(0x80000804);
    b.write_io(0xcfc, 3, 2);
    if (b.read_io(0xcfc, 2) != 3) return false;
    b.write_io(0xcfc, 0, 1);
    if (b.read_io(0xcfc, 2) != 0 || b.refusal.valid) return false;
    select(0x00000810);
    b.write_io(0xcfc, 0, 4);
    if (b.read_io(0xcfc, 4) != 0xffffffff || b.read_io(0xcff, 1) != 0xff || b.refusal.valid) return false;
    select(0x80000810);
    if (b.read_io(0xcfc, 4) != 0x9201) return false;
    // 84h shows the power management base too, as a later console reads it.
    select(0x80000884);
    if (b.read_io(0xcfc, 4) != 0x9201 || b.refusal.valid) return false;
    b.reset();
    select(0x8000088c);
    (void)b.read_io(0xcfc, 4);
    if (!b.refusal.valid) return false;
    b.reset();
    select(0x8000088c);
    b.write_io(0xcff, 0x40, 1);
    if (!b.refusal.valid) return false;
    b.reset();
    select(0x8000088c);
    b.write_io(0xcfc, 0x40000000, 4);
    if (b.refusal.valid || b.read_io(0xcfc, 4) != 0x40000000) return false;
    b.write_io(0xcff, 0x48, 1); // later Cromwell update, preserving other lanes
    if (b.refusal.valid || b.read_io(0xcfc, 4) != 0x48000000 || b.read_io(0xcfe, 2) != 0x4800) return false;
    select(0x80000890);
    (void)b.read_io(0xcfc, 4);
    if (!b.refusal.valid) return false;
    // The selector alone does not hide ROM. All low-lane access widths do.
    for (u8 width : {1, 2, 4}) {
        b.reset();
        select(0x80000880);
        if (!b.mcpx_visible) return false;
        b.write_io(0xcfc, 0, width);
        if (!b.mcpx_visible || b.refusal.valid) return false;
        b.write_io(0xcfc, 2, width);
        if (b.mcpx_visible || b.refusal.valid) return false;
        b.write_io(0xcfc, 2, width);
        if (b.mcpx_visible || b.refusal.valid) return false;
    }
    b.reset();
    select(0x00000880);
    b.write_io(0xcfc, 2, 1);
    if (!b.mcpx_visible || b.refusal.valid) return false;
    select(0x80000880);
    b.write_io(0xcfd, 2, 1);
    if (!b.refusal.valid || !b.mcpx_visible) return false;
    // Byte81 control is separate from ROM hide.
    b.reset();
    select(0x80000880);
    if (b.read_io(0xcfd, 1) != 0 || b.refusal.valid) return false;
    b.write_io(0xcfd, b.read_io(0xcfd, 1) | 8, 1);
    if (b.read_io(0xcfd, 1) != 8 || !b.mcpx_visible || b.refusal.valid) return false;
    b.write_io(0xcfc, 2, 1);
    if (b.mcpx_visible || b.read_io(0xcfd, 1) != 8 || b.refusal.valid) return false;
    b.write_io(0xcfd, 0, 1);
    if (b.mcpx_visible || b.read_io(0xcfd, 1) != 0 || b.refusal.valid) return false;
    b.write_io(0xcfd, 8, 1);
    b.write_io(0xcfc, 0, 2);
    if (!b.refusal.valid || b.mcpx_visible || b.lpc.control81.value != 8) return false;
    for (u8 lane : {0, 2, 3}) {
        b.stopped = b.refusal = {};
        (void)b.read_io(0xcfc + lane, 1);
        if (!b.refusal.valid) return false;
    }
    b.stopped = b.refusal = {};
    (void)b.read_io(0xcfc, 4);
    if (!b.refusal.valid) return false;
    b.stopped = b.refusal = {};
    (void)b.read_io(0xcfc, 2);
    if (!b.refusal.valid) return false;
    b.stopped = b.refusal = {};
    b.write_io(0xcfd, 0x18, 1);
    if (!b.refusal.valid || b.lpc.control81.value != 8) return false;
    b.reset();
    select(0x80000880);
    if (b.read_io(0xcfd, 1) != 0 || b.lpc.control81.written || !b.mcpx_visible) return false;
    // MCPX IDE identity and its sole 16-byte bus-master BAR.
    b.reset();
    select(0x80004800);
    if (b.read_io(0xcfc, 4) != 0x01bc10de || b.read_io(0xcfe, 2) != 0x01bc) return false;
    b.write_io(0xcfc, 0, 4);
    if (b.read_io(0xcfc, 4) != 0x01bc10de) return false;
    select(0x80004808);
    if (b.read_io(0xcfc, 4) != 0x01018ab1) return false;
    b.write_io(0xcfd, 0, 1);
    if (b.read_io(0xcfc, 4) != 0x01018ab1) return false;
    select(0x80004820);
    if (b.read_io(0xcfc, 4) != 1) return false;
    b.write_io(0xcfc, 0xffffffff, 4);
    if (b.read_io(0xcfc, 4) != 0xfffffff1) return false;
    b.write_io(0xcfc, 0xff6e, 4);
    if (b.read_io(0xcfc, 4) != 0xff61) return false;
    b.write_io(0xcfd, 0xc0, 1);
    if (b.read_io(0xcfc, 4) != 0xc061) return false;
    for (u8 offset : {0x10, 0x14, 0x18, 0x1c, 0x24}) {
        select(0x80004800 | offset);
        b.write_io(0xcfc, 0xffffffff, 4);
        if (b.read_io(0xcfc, 4) != 0) return false;
    }
    select(0x80004804);
    b.write_io(0xcfc, 5, 2);
    if (b.read_io(0xcfc, 2) != 5 || b.refusal.valid) return false;
    b.write_io(0xcfc, 2, 1);
    if (!b.refusal.valid || b.ide_pci.command != 5) return false;
    b.stopped = b.refusal = {};
    b.write_io(0xcfc, 0, 2);
    if (b.read_io(0xcfc, 2) != 0 || b.refusal.valid) return false;
    if (b.read_io(0xcfe, 2) != 0x00b0) return false;
    b.write_io(0xcfc, 0xffff0005, 4);
    if (b.read_io(0xcfc, 4) != 0x00b00005 || b.refusal.valid) return false;
    select(0x80004834);
    if (b.read_io(0xcfc, 4) != 0x44) return false;
    b.write_io(0xcfc, 0, 4);
    if (b.read_io(0xcfc, 4) != 0x44) return false;
    select(0x8000483c);
    b.write_io(0xcfc, 0xffffffff, 4);
    if (b.read_io(0xcfc, 4) != 0x010300ff || b.lpc.irq_routes.internal) return false;
    b.reset();
    select(0x80004808);
    b.write_io(0xcfd, 0x8b, 1);
    if (!b.refusal.valid) return false;
    b.reset();
    select(0x80004820);
    if (b.read_io(0xcfc, 4) != 1 || b.ide_pci.command) return false;
    (void)b.read_io(0x1f7, 1);
    if (!b.refusal.valid) return false;
    b.reset();
    select(0x80004844);
    if (b.read_io(0xcfc, 4) != 0x00020001) return false;
    select(0x80004850);
    b.write_io(0xcfc, 2, 4);
    if (b.read_io(0xcfc, 4) != 2) return false;
    b.write_io(0xcfc, 3, 1);
    if (b.read_io(0xcfc, 4) != 3) return false;
    b.write_io(0xcfd, 1, 1);
    if (!b.refusal.valid || b.ide_pci.channels != 3) return false;
    b.stopped = b.refusal = {};
    select(0x80004858);
    b.write_io(0xcfc, 0x20202020, 4);
    b.write_io(0xcff, 0x31, 1);
    if (b.read_io(0xcfc, 4) != 0x31202020) return false;
    select(0x8000485c);
    b.write_io(0xcfc, 0xffff00ff, 4);
    if (b.read_io(0xcfc, 4) != 0xffff00ff) return false;
    b.write_io(0xcfd, 1, 1);
    if (!b.refusal.valid || b.ide_pci.command_timing != 0xffff00ff) return false;
    b.stopped = b.refusal = {};
    select(0x80004860);
    b.write_io(0xcfc, 0xc0c0c0c0, 4);
    b.write_io(0xcff, 0xc5, 1);
    if (b.read_io(0xcfc, 4) != 0xc5c0c0c0) return false;
    b.write_io(0xcfc, 0x08, 1);
    if (!b.refusal.valid || b.ide_pci.udma_timing != 0xc5c0c0c0) return false;
    b.stopped = b.refusal = {};
    select(0x80004848);
    b.write_io(0xcfc, 3, 2);
    if (!b.refusal.valid) return false;
    b.reset();
    for (u32 offset = 0; offset < 0x100; offset += 4) {
        select(0x80004800 | offset);
        const u32 value = b.read_io(0xcfc, 4);
        b.write_io(0xcfc, value, 4);
    }
    if (b.refusal.valid || !b.ide_pci.profile_read || b.ide_pci.channels ||
       b.ide_pci.data_timing || b.ide_pci.command_timing || b.ide_pci.udma_timing) return false;
    select(0x80004864);
    b.write_io(0xcfc, 1, 4);
    if (!b.refusal.valid) return false;
    b.reset();
    select(0x80002000);
    if (b.read_io(0xcfc, 4) != 0x01c310de) return false;
    select(0x80002010);
    b.write_io(0xcfc, 0xffffffff, 4);
    if (b.read_io(0xcfc, 4) != 0xfffffc00) return false;
    b.write_io(0xcfc, 0xfef003ff, 4);
    if (b.read_io(0xcfc, 4) != 0xfef00000) return false;
    b.write_io(0xcfd, 0x12, 1);
    if (b.read_io(0xcfc, 4) != 0xfef01000) return false;
    select(0x80002014);
    b.write_io(0xcfc, 0xffffffff, 4);
    if (b.read_io(0xcfc, 4) != 0xfffffff9) return false;
    b.write_io(0xcfc, 0xe006, 4);
    if (b.read_io(0xcfc, 4) != 0xe001) return false;
    select(0x80002004);
    b.write_io(0xcfc, 0x00b00007, 4);
    if (b.read_io(0xcfc, 4) != 0x00b00007) return false;
    b.write_io(0xcfc, 8, 1);
    if (!b.refusal.valid || b.net_pci.command != 7) return false;
    b.stopped = b.refusal = {};
    select(0x8000203c);
    b.write_io(0xcfc, 0xffffffff, 4);
    if (b.read_io(0xcfc, 4) != 0x140101ff || b.lpc.irq_routes.internal) return false;
    b.reset();
    for (u32 offset = 0; offset < 0x100; offset += 4) {
        select(0x80002000 | offset);
        const u32 value = b.read_io(0xcfc, 4);
        b.write_io(0xcfc, value, 4);
    }
    if (b.refusal.valid || !b.net_pci.profile_read || b.net_pci.memory_bar ||
       b.net_pci.io_bar != 1 || b.net_pci.command || b.net_pci.interrupt_line) return false;
    select(0x80002048);
    b.write_io(0xcfc, 0x100, 2);
    if (!b.refusal.valid) return false;
    // The controller's registers decode once memory space is on. No cable is attached: an MII read
    // of the PHY's status completes at once with the link down, and the DMA engines read idle.
    b.reset();
    select(0x80002010);
    b.write_io(0xcfc, 0xfef00000, 4);
    select(0x80002004);
    b.write_io(0xcfc, 7, 2);
    if (b.read_memory(0xfef00000, 4) || b.refusal.valid) return false; // no interrupt pending
    b.write_memory(0xfef00190, (1u << 5) | 1, 4);
    if ((b.read_memory(0xfef00190, 4) & 0x8000) || (b.read_memory(0xfef00194, 4) & 4)) return false;
    if (!(b.read_memory(0xfef00144, 4) & 8) || b.refusal.valid) return false;
    (void)b.read_memory(0xfef00400, 4); // past the 1 KiB BAR: nothing decodes it
    if (!b.refusal.valid) return false;
    b.reset();
    for (u8 unit = 0; unit < 2; ++unit) {
        const u32 device = unit ? 0x80001800 : 0x80001000;
        auto usb_select = [&](u8 offset) { select(device | offset); };
        usb_select(0x00);
        if (b.read_io(0xcfc, 4) != 0x01c210de) return false;
        usb_select(0x3c);
        b.write_io(0xcfc, unit ? 0x5a : 0xa5, 1);
        usb_select(0x10);
        b.write_io(0xcfc, 0xffffffff, 4);
        if (b.read_io(0xcfc, 4) != 0xfffff000) return false;
        const u32 base = unit ? 0xfed08000 : 0xfed00000;
        b.write_io(0xcfc, base | 0xfff, 4);
        if (b.read_io(0xcfc, 4) != base) return false;
        usb_select(0x04);
        b.write_io(0xcfc, 0x00b00007, 4);
        if (b.read_io(0xcfc, 4) != 0x00b00006) return false;
        usb_select(0x50);
        b.write_io(0xcfc, unit ? 0x30 : 0x0f, 4);
        for (u32 offset = 0; offset < 0x100; offset += 4) {
            usb_select(offset);
            const u32 value = b.read_io(0xcfc, 4);
            b.write_io(0xcfc, value, 4);
        }
        usb_select(0x3c);
        if (b.read_io(0xcfc, 4) != (0x01030100u | (unit ? 0x5au : 0xa5u)) || b.refusal.valid) return false;
        usb_select(0x50);
        b.write_io(0xcfc, unit ? 0x0f : 0x30, 4);
        if (!b.refusal.valid || b.usb_pci[unit].boot_control50 != (unit ? 0x30u : 0x0fu)) return false;
        b.stopped = b.refusal = {};
        usb_select(0x48);
        b.write_io(0xcfc, 3, 2);
        if (!b.refusal.valid) return false;
        b.stopped = b.refusal = {};
        // USB0 has four root ports and USB1 two, always powered. USB0's first carries the
        // console's internal hub: connected, its connect change latched.
        if (b.read_memory(base, 4) != 0x10 || b.read_memory(base + 0x34, 4) != 0x27782edf ||
           b.read_memory(base + 0x48, 4) != (unit ? 0x202u : 0x204u) ||
           b.read_memory(base + 0x54, 4) != (unit ? 0x100u : 0x10101u) || b.refusal.valid) return false;
        b.write_memory(base + 0x18, 0x12345678, 4);
        b.write_memory(base + 0x20, 0x0012345f, 4);
        if (b.read_memory(base + 0x18, 4) != 0x12345600 || b.read_memory(base + 0x20, 4) != 0x00123450) return false;
        b.write_memory(base + 0x08, 1, 4);
        if (b.read_memory(base + 0x18, 4) || b.read_memory(base + 0x20, 4) ||
           b.read_memory(base + 0x34, 4) != 0x27782edf) return false;
    }
    if (b.usb_pci[0].interrupt_line != 0xa5 || b.usb_pci[1].interrupt_line != 0x5a ||
       b.usb_pci[0].memory_bar != 0xfed00000 || b.usb_pci[1].memory_bar != 0xfed08000 ||
       b.lpc.irq_routes.internal) return false;
    b.reset();
    for (const auto &usb : b.usb_pci)
        if (usb.command || usb.memory_bar || usb.boot_control50 || usb.interrupt_line ||
           usb.profile_read || usb.control50_written) return false;
    for (u32 device : {0x80003000u, 0x80002800u}) {
        for (u32 offset = 0; offset < 0x100; offset += 4) {
            select(device | offset);
            const u32 value = b.read_io(0xcfc, 4);
            b.write_io(0xcfc, value, 4);
        }
        if (b.refusal.valid) return false;
    }
    select(0x80003000);
    if (b.read_io(0xcfc, 4) != 0x01b110de) return false;
    select(0x80002800);
    if (b.read_io(0xcfc, 4) != 0x01b010de) return false;
    const u32 aci_masks[]{0xffffff01, 0xffffff81, 0xfffff000};
    const u32 aci_bases[]{0xd001, 0xd201, 0xfec00000};
    for (u32 n = 0; n < 3; ++n) {
        select(0x80003010 + n * 4);
        b.write_io(0xcfc, 0xffffffff, 4);
        if (b.read_io(0xcfc, 4) != aci_masks[n]) return false;
        b.write_io(0xcfc, aci_bases[n], 4);
        if (b.read_io(0xcfc, 4) != aci_bases[n]) return false;
    }
    select(0x8000304c);
    b.write_io(0xcff, 1, 1);
    if (b.read_io(0xcfc, 4) != 0x01010106) return false;
    b.write_io(0xcff, 0, 1);
    if (b.read_io(0xcfc, 4) != 0x00010106) return false;
    b.write_io(0xcfc, 0x107, 4);
    if (b.read_io(0xcfc, 4) != 0x107) return false;
    b.write_io(0xcfc, 0xffffffff, 4);
    if (!b.refusal.valid || b.aci_pci.control4c != 0x107) return false;
    b.stopped = b.refusal = {};
    select(0x80002810);
    b.write_io(0xcfc, 0xffffffff, 4);
    if (b.read_io(0xcfc, 4) != 0xfff80000) return false;
    b.write_io(0xcfc, 0xfe87ffff, 4);
    if (b.read_io(0xcfc, 4) != 0xfe800000) return false;
    select(0x800028fc);
    if (b.read_io(0xcfc, 4) != 0x20001) return false;
    b.write_io(0xcfc, 0, 4);
    if (!b.refusal.valid) return false;
    b.stopped = b.refusal = {};
    select(0x80003004);
    b.write_io(0xcfc, 7, 2);
    if (b.read_io(0xcfc, 4) != 0x00b00007) return false;
    select(0x80002804);
    b.write_io(0xcfc, 7, 2);
    if (b.read_io(0xcfc, 4) != 0x00b00006) return false;
    select(0x8000303c);
    b.write_io(0xcfc, 6, 1);
    select(0x8000283c);
    b.write_io(0xcfc, 5, 1);
    if (b.lpc.irq_routes.internal || b.aci_pci.interrupt_line != 6 || b.apu_pci.interrupt_line != 5) return false;
    for (u32 address : {0xfec00000u, 0xfe800000u}) {
        b.stopped = b.refusal = {};
        (void)b.read_memory(address, 4);
        if (!b.refusal.valid) return false;
    }
    b.reset();
    if (b.aci_pci.bars != std::array<u32, 3>{1, 1, 0} || b.aci_pci.command ||
       b.aci_pci.interrupt_line || b.aci_pci.control4c != 0x10106 || b.aci_pci.profile_read ||
       b.apu_pci.memory_bar || b.apu_pci.command || b.apu_pci.interrupt_line || b.apu_pci.profile_read) return false;
    b.reset();
    select(0x80000890);
    b.write_io(0xcfc, 2, 4);
    if (!b.refusal.valid || !b.mcpx_visible) return false;
    b.reset();
    select(0x80000a00);
    (void)b.read_io(0xcfc, 4);
    if (!b.refusal.valid) return false;
    b.reset();
    return true;
}
#include "xbox_pbus_tests.inc"
#include "xbox_gpu_irq_tests.inc"
#include "xbox_ptimer_tests.inc"
#include "xbox_engine_tests.inc"
#include "xbox_pll_tests.inc"
#include "xbox_pfifo_tests.inc"
#include "xbox_pramin_tests.inc"
#include "xbox_crtc_tests.inc"
#include "xbox_pvideo_tests.inc"
#include "xbox_graph_context_tests.inc"
#include "xbox_graph_control_tests.inc"
#include "xbox_pfifo_pull_tests.inc"
#include "xbox_tile_tests.inc"
i32 northbridge_test() {
    auto board = test_board(system_config{});
    auto &b = *board;
    if (!pci_test(b)) return 1;
    u32 checks = 0;
    const auto check = [&](bool good, const std::source_location &at = std::source_location::current()) {
        ++checks;
        if (!good) std::printf("Xbox PCI check %u FAIL (%s:%u)\n", checks, at.file_name(), static_cast<unsigned>(at.line()));
        return good;
    };

        const auto read = [&](u32 selector) {
            b.write_io(0xcf8, selector, 4);
            return b.read_io(0xcfc, 4);
        };
    const auto write = [&](u32 selector, u32 value) {
        b.write_io(0xcf8, selector, 4);
        b.write_io(0xcfc, value, 4);
    };
    // HT control/config: immutable capability, masked writes and W1C errors.
    for (u32 selector : {0x80000064u, 0x80000854u}) {
        auto &link = selector == 0x80000064 ? b.host_link : b.lpc_link;
        if (!check(read(selector) == 0x00880020 && !b.refusal.valid)) return 1;
        write(selector, read(selector) | 0x88000000);
        if (!check(read(selector) == 0x88880020 && !b.refusal.valid)) return 1;
        b.write_io(0xcff, 8, 1); // keep input enable, clear output enable
        if (!check(read(selector) == 0x08880020)) return 1;
        b.write_io(0xcfe, 0xff, 1); // low config byte is entirely read-only
        if (!check(read(selector) == 0x08880020)) return 1;
        b.write_io(0xcfc, 0, 2); // clearing RO Init has no effect
        if (!check(read(selector) == 0x08880020)) return 1;
        link.errors = 0x110;
        b.write_io(0xcfd, 1, 1);
        if (!check(read(selector) == 0x08880030)) return 1;
        b.write_io(0xcfc, 0x10, 1);
        if (!check(read(selector) == 0x08880020)) return 1;
        link.errors = 0x110;
        write(selector, 0x00880020); // W1C zero preserves errors, clears mode
        if (!check(read(selector) == 0x00880130)) return 1;
        write(selector, read(selector) | 0x88000000);
        if (!check(read(selector) == 0x88880020)) return 1;
        for (u32 invalid : {0x01000000u, 0x10000000u, 0x80u, 0x40u, 8u, 4u, 2u, 0x1000u}) {
            write(selector, invalid);
            if (!check(b.refusal.valid && link.read() == 0x88880020)) return 1;
            b.stopped = b.refusal = {};
        }
    }
    write(0x80000064, 0);
    if (!check(read(0x80000854) == 0x88880020 && read(0x80000064) == 0x00880020)) return 1;
    b.reset();
    if (!check(read(0x80000854) == 0x00880020 && read(0x80000064) == 0x00880020)) return 1;
    if (!check(read(0x8000006c) == 0 && !b.refusal.valid)) return 1;
    write(0x8000006c, 0x0f0f0f21);
    write(0x8000006c, read(0x8000006c) & ~1u);
    if (!check(read(0x8000006c) == 0x0f0f0f20 && !b.refusal.valid)) return 1;
    b.write_io(0xcfc, 0x21, 1);
    if (!check(read(0x8000006c) == 0x0f0f0f21)) return 1;
    (void)read(0x80000080);
    if (!check(b.refusal.valid)) return 1;
    b.stopped = b.refusal = {};
    b.write_io(0xcfd, 1, 1);
    if (!check(b.refusal.valid && !(b.host_boot.written & 2))) return 1;
    b.stopped = b.refusal = {};
    write(0x80000080, 0x100);
    if (!check(read(0x80000080) == 0x100 && b.host_boot.written == 3 && !b.refusal.valid)) return 1;
    write(0x80000080, 0x101);
    if (!check(b.refusal.valid && b.host_boot.aperture_control == 0x100)) return 1;
    b.stopped = b.refusal = {};
    b.write_io(0xcfd, 0, 1);
    if (!check(read(0x80000080) == 0 && !b.refusal.valid)) return 1;
    write(0x80000080, 0x100);
    (void)b.read_memory(0x40000000, 4);
    if (!check(b.refusal.valid && b.refusal.address == 0x40000000)) return 1;
    b.reset();
    if (!check(!b.host_boot.written && !b.host_boot.control_6c && !b.host_boot.aperture_control)) return 1;
    // A retail board has no development Super I/O to latch a configuration sequence.
    for (u8 index : {7, 0x20, 0x30, 0x60, 0x61}) {
        b.write_io(0x2e, 0x55, 1);
        b.write_io(0x2e, index, 1);
        b.write_io(0x2f, 0x42, 1);
        if (!check(b.read_io(0x2e, 1) == 0xff && b.read_io(0x2f, 1) == 0xff && !b.refusal.valid)) return 1;
        b.write_io(0x2e, 0xaa, 1);
    }
    b.write_io(0x2e, 0x55, 2);
    if (!check(b.refusal.valid)) return 1;
    b.stopped = b.refusal = {};
    (void)b.read_io(0x2d, 1);
    if (!check(b.refusal.valid)) return 1;
    b.reset();
    // NMI controls are masks/acknowledgements, not ordinary writable status.
    b.lpc.legacy_nmi.status = 0xc0;
    b.write_io(0x61, 8, 1);
    if (!check(!b.refusal.valid && b.lpc.legacy_nmi.disable == 8 && b.lpc.legacy_nmi.status == 0x80)) return 1;
    b.write_io(0x61, 0xc0, 1);
    if (!check(!b.refusal.valid && !b.lpc.legacy_nmi.disable && b.lpc.legacy_nmi.status == 0x80)) return 1;
    b.write_io(0x61, 4, 1);
    if (!check(!b.refusal.valid && b.lpc.legacy_nmi.disable == 4 && !b.lpc.legacy_nmi.status)) return 1;
    b.lpc.legacy_nmi.status = 0xc0;
    b.write_io(0x61, 12, 1);
    if (!check(b.lpc.legacy_nmi.disable == 12 && !b.lpc.legacy_nmi.status)) return 1;
    for (u8 width : {1, 2, 4}) {
        b.stopped = b.refusal = {};
        b.write_io(0x61, width == 1 ? 3 : 0, width);
        if (!check(b.refusal.valid && b.lpc.legacy_nmi.disable == 12)) return 1;
    }
    b.stopped = b.refusal = {};
    (void)b.read_io(0x61, 1);
    if (!check(b.refusal.valid)) return 1;
    b.reset();
    if (!check(!b.lpc.legacy_nmi.disable && !b.lpc.legacy_nmi.status)) return 1;
    {
        const auto owner = std::make_unique<NVxx::core>(NVxx::nv2a, 64 * 1024 * 1024);
        auto &gpu = *owner;
        gpu.reset();
        u32 sample = 0;
        if (!check(!gpu.read(0x121c, 4, sample))) return 1;
        gpu.write(0x1228, 4, 0x40004);
        if (!check(!gpu.read(0x121c, 4, sample))) return 1;
        gpu.write(0x1220, 4, 0xf0f0f);
        for (u32 selector : {4, 5, 6, 7, 0, 1, 2, 3, 7, 0}) {
            gpu.write(0x1228, 4, 0x40000 | selector);
            if (!check(gpu.read(0x121c, 4, sample) && sample == (selector < 4 ? 74u : 93u))) return 1;
        }
        for (u32 selector : {0u, 7u, 0x40008u, 0x80000u, 0xffffffffu}) {
            gpu.write(0x1228, 4, selector);
            if (!check(!gpu.read(0x121c, 4, sample))) return 1;
        }
        gpu.write(0x1228, 4, 0x40004);
        // Byte and word reads take the sample's lanes: the bus reads registers a dword at a time.
        for (u8 width : {1, 2}) if (!check(gpu.read(0x121c, width, sample) && sample == 93)) return 1;
        if (!check(gpu.read(0x121d, 1, sample) && sample == 0)) return 1;
        if (!check(!gpu.write(0x121c, 4, 123) && gpu.read(0x121c, 4, sample) && sample == 93)) return 1;
        for (u32 enable : {0u, 0xf0fu, 0xffffffffu}) {
            gpu.write(0x1220, 4, enable);
            if (!check(!gpu.read(0x121c, 4, sample))) return 1;
        }
        gpu.write(0x1220, 4, 0xf0f0f);
        gpu.reset();
        if (!check(!gpu.read(0x121c, 4, sample))) return 1;
    }
    b.write_memory(0x00555548, 0x12345678, 4);
    for (u8 width : {1, 2, 4}) for (u32 address : {0x04000000u, 0x04555548u, 0x06555548u, 0x07fffffcu}) {
        b.write_memory(address, 0x5a5a5a5a, width);
        const u32 expected = width == 4 ? 0xffffffff : (1u << (8 * width)) - 1;
        if (!check(b.read_memory(address, width) == expected && b.read_memory(0x00555548, 4) == 0x12345678 && !b.refusal.valid)) return 1;
    }
    b.write_memory(0x03fffffe, 0x1234abcd, 4);
    if (!check(b.read_memory(0x03fffffe, 4) == 0xffffabcd && !b.refusal.valid && b.ram.size() == 0x04000000)) return 1;
    (void)b.read_memory(0x08000000, 4);
    if (!check(b.refusal.valid && b.refusal.address == 0x08000000)) return 1;
    b.reset();
    b.write_memory(0x08000000, 0, 4);
    if (!check(b.refusal.valid)) return 1;
    b.reset();
    if (!check(read(0x80000860) == 0 && read(0x800008b4) == 0 && !b.refusal.valid)) return 1;
    (void)read(0x8000084c);
    if (!check(b.refusal.valid && !b.lpc_boot.written)) return 1;
    b.stopped = b.refusal = {};
    write(0x80000860, read(0x80000860) | 0x400);
    write(0x800008b4, (read(0x800008b4) & 0xfffff0ff) | 0xf00);
    write(0x8000084c, 0xfdde);
    write(0x8000089c, 0x871cc707);
    if (!check(read(0x80000860) == 0x400 && read(0x800008b4) == 0xf00 &&
              read(0x8000084c) == 0xfdde && read(0x8000089c) == 0x871cc707 && b.lpc_boot.written == 15)) return 1;
    b.write_io(0xcf8, 0x800008b4, 4);
    b.write_io(0xcfc, 0x12, 1);
    b.write_io(0xcfe, 1, 2);
    if (!check(read(0x800008b4) == 0x00010f12 && read(0x80000860) == 0x400 && !b.refusal.valid)) return 1;
    if (!check(read(0x80000300) == 0x02a610de && read(0x80000308) == 0x050000a1 && read(0x8000030c) == 0x00800000)) return 1;
    write(0x80000300, 0xffffffff);
    if (!check(read(0x80000300) == 0x02a610de)) return 1;
    (void)read(0x80000340);
    if (!check(b.refusal.valid && !b.dram_pci.written)) return 1;
    b.stopped = b.refusal = {};
    b.write_io(0xcfc, 0xff, 1);
    if (!check(b.refusal.valid && !b.dram_pci.written)) return 1;
    b.stopped = b.refusal = {};
    write(0x80000340, 0xf0f0c0c0);
    write(0x80000344, 0x00c00000);
    write(0x8000035c, 0x04070000);
    write(0x8000036c, 0x00230801);
    write(0x8000036c, 0x01230801);
    if (!check(read(0x80000340) == 0xf0f0c0c0 && read(0x80000344) == 0xc00000 &&
              read(0x8000035c) == 0x04070000 && read(0x8000036c) == 0x01230801 && b.dram_pci.written == 15)) return 1;
    b.write_io(0xcfd, 0xab, 1);
    if (!check(read(0x8000036c) == 0x0123ab01 && read(0x8000035c) == 0x04070000 && b.ram.size() == 0x04000000)) return 1;
    for (u32 selector : {0x80001000u, 0x80001800u}) {
        if (!check(read(selector) == 0x01c210de && read(selector + 8) == 0x0c0310b1 && read(selector + 0xc) == 0)) return 1;
        write(selector + 0x3c, 0xffffffff);
        if (!check(read(selector + 0x3c) == 0x010301ff)) return 1;
        b.write_io(0xcfd, 0, 1);
        b.write_io(0xcfe, 0, 2);
        if (!check(b.read_io(0xcfc, 4) == 0x010301ff)) return 1;
        b.write_io(0xcfc, 0x35, 1);
        if (!check(read(selector + 0x3c) == 0x01030135 && !b.refusal.valid)) return 1;
    }
    write(0x8000103c, 0xa5);
    if (!check(read(0x8000103c) == 0x010301a5 && read(0x8000183c) == 0x01030135)) return 1;
    for (u32 selector : {0x80000870u, 0x80000368u, 0x80000100u, 0x80000200u, 0x80001110u, 0x80001904u}) {
        b.stopped = b.refusal = {};
        (void)read(selector);
        if (!check(b.refusal.valid)) return 1;
    }
    b.reset();
    if (!check(!b.lpc_boot.written && !b.dram_pci.written && read(0x80000860) == 0 && read(0x800008b4) == 0 &&
              read(0x8000103c) == 0x01030100 && read(0x8000183c) == 0x01030100 && !b.refusal.valid)) return 1;
    if (!check(read(0x80000900) == 0x01b410de && read(0x80000908) == 0x0c0500b1 &&
              read(0x80000904) == 0 && read(0x8000090c) == 0x00800000)) return 1;
    for (u32 n = 0; n < 3; ++n) {
        write(0x80000910 + n * 4, 0xffffffff);
        if (!check(read(0x80000910 + n * 4) == (n == 2 ? 0xffffffe1 : 0xfffffff1))) return 1;
    }
    write(0x80000914, 0xc001);
    write(0x80000918, 0xc201);
    write(0x80000904, 1);
    if (!check(read(0x80000914) == 0xc001 && read(0x80000918) == 0xc201 && read(0x80000904) == 1 && !b.refusal.valid)) return 1;
    write(0x80000914, 0x1234c00f);
    if (!check(read(0x80000914) == 0x1234c001 && read(0x80000918) == 0xc201)) return 1;
    b.write_io(0xcf8, 0x80000914, 4);
    b.write_io(0xcfd, 0xd0, 1);
    if (!check(b.read_io(0xcfc, 4) == 0x1234d001)) return 1;
    b.reset();
    if (!check(read(0x80000904) == 0 && read(0x80000910) == 1 && read(0x80000914) == 1 && read(0x80000918) == 1)) return 1;
    if (!check(read(0x80000000) == 0x02a510de && read(0x8000f000) == 0x01b710de &&
              read(0x8000f008) == 0x060400a1 && (read(0x8000f00c) & 0xff0000) == 0x10000)) return 1;
    for (u32 reg = 0; reg < 256; reg += 4) write(0x8000f000 | reg, read(0x8000f000 | reg));
    if (!check(!b.refusal.valid && read(0x8000f004) == 0x02200000 &&
              read(0x8000f01c) == 0x02a000f0 && read(0x8000f034) == 0)) return 1;
    for (u32 reg : {0x10u, 0x14u, 0x28u, 0x2cu, 0x30u, 0x38u}) {
        write(0x8000f000 | reg, 0xffffffff);
        if (!check(read(0x8000f000 | reg) == 0 && !b.refusal.valid)) return 1;
    }
    write(0x8000f00c, 0xffffffff);
    if (!check(read(0x8000f00c) == 0x0001ffff)) return 1;
    write(0x8000f01c, 0xffffffff);
    if (!check(read(0x8000f01c) == 0x02a0f0f0)) return 1;
    b.write_io(0xcfd, 0x20, 1);
    if (!check(b.read_io(0xcfc, 4) == 0x02a020f0)) return 1;
    write(0x8000f03c, 0x00800006);
    if (!check(read(0x8000f03c) == 0x00800006)) return 1;
    write(0x8000f03c, 0x00400009);
    if (!check(b.refusal.valid && b.agp.bridge_control == 0x80 && b.agp.interrupt_line == 6)) return 1;
    b.stopped = b.refusal = {};
    write(0x8000f044, 0);
    if (!check(b.refusal.valid && read(0x8000f044) == 0x80000000)) return 1;
    b.stopped = b.refusal = {};
    write(0x8000f004, 0xffff0007);
    if (!check(!b.refusal.valid && read(0x8000f004) == 0x02200007)) return 1;
    write(0x8000f004, 0x100);
    if (!check(b.refusal.valid && b.agp.command == 7)) return 1;
    b.reset();
    if (!check(read(0x8000f00c) == 0x10000 && read(0x8000f01c) == 0x02a000f0 &&
              read(0x8000f03c) == 0 && !b.agp.profile_read)) return 1;
    if (!check(read(0x80010000) == 0xffffffff)) return 1;
    write(0x80010010, 0xfd000000); // no bus yet: GPU must not receive this
    write(0x8000f018, 0x00010100);
    if (!check(read(0x80010000) == 0x02a010de && read(0x80010010) == 0 && read(0x80010100) == 0xffffffff)) return 1;
    for (u32 reg = 0; reg < 256; reg += 4) write(0x80010000 | reg, read(0x80010000 | reg));
    if (!check(!b.refusal.valid && read(0x80010004) == 0x02b00000 &&
              read(0x80010034) == 0x60 && read(0x80010060) == 0x24401)) return 1;
    write(0x80010018, 0xffffffff);
    if (!check(read(0x80010018) == 0xfff80008)) return 1;
    write(0x80010018, 0xfe07ffff);
    if (!check(read(0x80010018) == 0xfe000008)) return 1;
    b.write_io(0xcff, 0xfc, 1);
    if (!check(b.read_io(0xcfc, 4) == 0xfc000008)) return 1;
    write(0x8001000c, 0xffffffff);
    if (!check(read(0x8001000c) == 0xffff)) return 1;
    write(0x80010040, 0x11223344);
    write(0x8001002c, 0xffffffff);
    if (!check(read(0x8001002c) == 0x11223344 && read(0x80010040) == 0x11223344)) return 1;
    write(0x8001003c, 0xffffffff);
    if (!check(read(0x8001003c) == 0x010501ff && b.lpc.irq_routes.external == 0)) return 1;
    write(0x80010054, 0);
    if (!check(read(0x80010054) == 0)) return 1;
    write(0x80010054, 2);
    if (!check(b.refusal.valid && b.gpu_port.pci.legacy_decode == 0)) return 1;
    b.stopped = b.refusal = {};
    write(0x80010054, 1);
    write(0x80010064, 3);
    if (!check(b.refusal.valid && read(0x80010064) == 0)) return 1;
    b.stopped = b.refusal = {};
    write(0x80010058, 0);
    if (!check(b.refusal.valid && read(0x80010058) == 0x23d6ce)) return 1;
    b.stopped = b.refusal = {};
    write(0x80010004, 0xffff0007);
    if (!check(!b.refusal.valid && read(0x80010004) == 0x02b00007)) return 1;
    write(0x8000f004, 2);
    write(0x8000f020, 0xfc00fc00);
    (void)b.read_memory(0xfc000000, 4);
    if (!check(b.refusal.valid)) return 1;
    b.reset();
    write(0x8000f018, 0x10100);
    if (!check(read(0x80010018) == 8 && read(0x80010004) == 0x02b00000 &&
              read(0x8001000c) == 0 && read(0x8001002c) == 0 &&
              read(0x8001003c) == 0x01050100 && b.gpu_port.pci.legacy_decode == 1 && !b.gpu_port.pci.profile_read)) return 1;
    if (!check(read(0x80000040) == 0x00206002 && read(0x80000044) == 0x1f000217 &&
              read(0x80010044) == 0x00200002 && read(0x80010048) == 0x1f000017 &&
              read(0x80000048) == 0 && read(0x8001004c) == 0)) return 1;
    write(0x80000044, 0);
    write(0x80010048, 0);
    if (!check(read(0x80000044) == 0x1f000217 && read(0x80010048) == 0x1f000017)) return 1;
    for (u32 rate : {1u, 2u, 4u}) {
        write(0x80000048, 0x110 | rate);
        write(0x8001004c, 0x1f000110 | rate);
        if (!check(!b.refusal.valid && read(0x80000048) == (0x110 | rate) &&
                  read(0x8001004c) == (0x1f000110 | rate))) return 1;
    }
    b.write_io(0xcff, 7, 1); // GPU request depth byte, independent of host
    if (!check(b.read_io(0xcfc, 4) == 0x07000114 && b.host_agp.command == 0x114)) return 1;
    write(0x80000048, 0xfffffdfc); // reserved bits and target request depth ignore writes
    if (!check(read(0x80000048) == 0x114 && !b.refusal.valid)) return 1;
    write(0x8001004c, 0x07000334); // unsupported SBA/64-bit fields stay zero
    if (!check(read(0x8001004c) == 0x07000114)) return 1;
    for (u32 bad : {0x100u, 0x113u, 0x20000114u}) {
        write(0x8001004c, bad);
        if (!check(b.refusal.valid && b.gpu_port.agp.command == 0x07000114)) return 1;
        b.stopped = b.refusal = {};
    }
    write(0x8001004c, 0x07000014);
    write(0x80000048, 0x14);
    if (!check(!b.refusal.valid && read(0x80000048) == 0x14 && read(0x8001004c) == 0x07000014)) return 1;
    write(0x80000048, 0x314);
    if (!check(read(0x80000048) == 0x314 && b.gpu_port.agp.command == 0x07000014)) return 1;
    write(0x80000048, 0x14);
    write(0x8000f04c, 1);
    write(0x80000084, 0x07ffffff);
    if (!check(read(0x8000f04c) == 1 && read(0x80000084) == 0x07ffffff && b.provisional_pci == 3)) return 1;
    write(0x80000084, 0x03ffffff);
    if (!check(read(0x80000084) == 0x03ffffff && b.ram.size() == 64 * 1024 * 1024 && !b.refusal.valid)) return 1;
    write(0x80010010, 0xffffffff);
    write(0x80010014, 0xffffffff);
    if (!check(read(0x80010010) == 0xff000000 && read(0x80010014) == 0xfc000008)) return 1;
    write(0x80010010, 0x0f000000);
    write(0x80010014, 0xf0000000);
    write(0x8000f020, 0x0ff00f00);
    write(0x8000f024, 0xf7f0f000);
    u32 offset = 0xdeadbeef;
    if (!check(!b.gpu_memory_offset(0x0f0010b0, 4, false, offset))) return 1;
    write(0x80010004, 7);
    if (!check(!b.gpu_memory_offset(0x0f0010b0, 4, false, offset))) return 1;
    write(0x8000f004, 7);
    if (!check(b.gpu_memory_offset(0x0f0010b0, 4, false, offset) && offset == 0x10b0)) return 1;
    if (!check(b.read_memory(0x0f000000, 4) == 0x02a000a3 && b.read_memory(0x0f000000, 1) == 0xa3 &&
              b.read_memory(0x0f000002, 2) == 0x02a0 && !b.refusal.valid)) return 1;
    b.write_memory(0x0f000000, 0xffffffff, 4);
    if (!check(b.read_memory(0x0f000000, 4) == 0x02a000a3 && !b.refusal.valid)) return 1;
    if (!check(b.gpu_memory_offset(0x0fffffff, 1, false, offset) && offset == 0xffffff &&
              !b.gpu_memory_offset(0x0fffffff, 2, false, offset) && !b.gpu_memory_offset(0x10000000, 1, false, offset))) return 1;
    if (!check(b.gpu_memory_offset(0xf3fffffc, 4, true, offset) && offset == 0x3fffffc &&
              !b.gpu_memory_offset(0xf4000000, 1, true, offset) && !b.gpu_memory_offset(0xffffffff, 4, true, offset))) return 1;
    // Prefetch window cannot capture non-prefetchable MMIO.
    write(0x8000f020, 0x0000fff0);
    write(0x8000f024, 0x0ff00f00);
    if (!check(!b.gpu_memory_offset(0x0f0010b0, 4, false, offset))) return 1;
    write(0x8000f020, 0xf3f0f000);
    if (!check(b.gpu_memory_offset(0xf0001234, 4, true, offset) && offset == 0x1234)) return 1;
    write(0x80010004, 0);
    if (!check(!b.gpu_memory_offset(0xf0001234, 4, true, offset))) return 1;
    // Changing bus numbers moves configuration routing; it does not reset BARs.
    write(0x8000f018, 0x00020200);
    if (!check(read(0x80010000) == 0xffffffff && read(0x80020010) == 0x0f000000)) return 1;
    write(0x80020010, 0xfd000000);
    if (!check(read(0x80020010) == 0xfd000000)) return 1;
    b.write_io(0xcff, 0xfe, 1);
    if (!check(b.read_io(0xcfc, 4) == 0xfe000000)) return 1;
    write(0x8000f018, 0x00010200);
    if (!check(read(0x80020000) == 0xffffffff && !b.refusal.valid)) return 1;
    b.reset();
    write(0x8000f04c, 2);
    if (!check(b.refusal.valid && b.agp.boot_control_4c == 0 && !b.provisional_pci)) return 1;
    b.reset();
    write(0x80000084, 0xffffffff);
    if (!check(b.refusal.valid && b.host_dram_84 == 0 && !b.provisional_pci)) return 1;
    b.reset();
    if (!check(read(0x8000f018) == 0 && read(0x8000f020) == 0xfff0 && read(0x8000f024) == 0xfff0 &&
              !b.provisional_pci && !b.refusal.valid && !b.host_agp.command && !b.gpu_port.agp.command)) return 1;
    write(0x8000f018, 0x00010100);
    write(0x80010010, 0xfd000000);
    write(0x80010004, 2);
    write(0x8000f004, 2);
    write(0x8000f020, 0xfdf0fd00);
    if (!check(b.read_memory(0xfd000000, 4) == 0x02a000a3 && !b.refusal.valid)) return 1;
    (void)b.read_memory(0xfd0010b0, 4);
    if (!check(b.refusal.valid && !b.gpu.pbus.written)) return 1;
    b.stopped = b.refusal = {};
    b.write_memory(0xfd0010b0, 0x07633461, 4);
    b.write_memory(0xfd0010cc, 0x66660000, 4);
    if (!check(b.read_memory(0xfd0010b0, 4) == 0x07633461 && b.read_memory(0xfd0010cc, 4) == 0x66660000 &&
              b.gpu.pbus.written == 3 && !b.refusal.valid)) return 1;
    b.write_memory(0xfd0010b0, 0x01000010, 4);
    if (!check(b.read_memory(0xfd0010b0, 4) == 0x01000010 && b.read_memory(0xfd0010cc, 4) == 0x66660000)) return 1;
    b.write_memory(0xfd0010b0, 0xff, 1);
    if (!check(b.refusal.valid && b.gpu.pbus.controls[0] == 0x01000010)) return 1;
    b.stopped = b.refusal = {};
    b.write_memory(0xfd0010c0, 0, 4);
    if (!check(b.refusal.valid && b.gpu.pbus.written == 3)) return 1;
    b.stopped = b.refusal = {};
    constexpr u32 more_controls[]{0x10b8, 0x10d4, 0x10b4, 0x10bc, 0x10c4, 0x10c8, 0x10d8, 0x10dc, 0x10e8, 0x1220, 0x1228, 0x1264, 0x1210, 0x1214, 0x122c, 0x1230, 0x1234, 0x1238, 0x123c, 0x1240, 0x1244, 0x1248, 0x124c, 0x1250, 0x1218};
    for (u32 offset : more_controls) {
        (void)b.read_memory(0xfd000000 + offset, 4);
        if (!check(b.refusal.valid)) return 1;
        b.stopped = b.refusal = {};
        b.write_memory(0xfd000000 + offset, offset ^ 0x5a5a1234, 4);
    }
    for (u32 offset : more_controls)
        if (!check(b.read_memory(0xfd000000 + offset, 4) == (offset ^ 0x5a5a1234) && !b.refusal.valid)) return 1;
    if (!check(b.gpu.pbus.written == 0x7ffffff && b.read_memory(0xfd0010b0, 4) == 0x01000010 &&
              b.read_memory(0xfd0010cc, 4) == 0x66660000)) return 1;
    b.write_memory(0xfd001220, 0xf0f0f, 4);
    b.write_memory(0xfd001228, 0x40004, 4);
    if (!check(b.read_memory(0xfd00121c, 4) == 93 && !b.refusal.valid)) return 1;
    b.write_memory(0xfd001228, 0x40000, 4);
    if (!check(b.read_memory(0xfd00121c, 4) == 74 && !b.refusal.valid)) return 1;
    constexpr u32 pfb_controls[]{0x100200, 0x100330, 0x10032c, 0x100328, 0x100338, 0x1002d4, 0x1002c4, 0x1002cc, 0x1002c0, 0x1002c8, 0x1002d0, 0x100210, 0x100228, 0x100204};
    for (u32 offset : pfb_controls) {
        (void)b.read_memory(0xfd000000 + offset, 4);
        if (!check(b.refusal.valid)) return 1;
        b.stopped = b.refusal = {};
        b.write_memory(0xfd000000 + offset, offset ^ 0x5a5a1234, 4);
    }
    for (u32 offset : pfb_controls)
        if (!check(b.read_memory(0xfd000000 + offset, 4) == (offset ^ 0x5a5a1234) && !b.refusal.valid)) return 1;
    if (!check(b.gpu.pfb.written == 16383 && b.read_memory(0xfd10020c, 4) == 0x04000000)) return 1;
    b.stopped = b.refusal = {};
    b.write_memory(0xfd100410, 0x18000, 4);
    if (!check(!b.refusal.valid && b.read_memory(0xfd100410, 4) == 0)) return 1;
    // USER is PFIFO's channel-control aperture, not generic storage. Channel
    // zero becomes a DMA channel only after MODE and CACHE1 select it.
    b.stopped = b.refusal = {};
    b.write_memory(0xfd800040, 0x03880000, 4);
    if (!check(b.refusal.valid && !b.gpu.pfifo.cache.dma_put)) return 1;
    b.stopped = b.refusal = {};
    b.gpu.pfifo.cache.channel_mode = 1;
    b.gpu.pfifo.cache.push1 = 0x100;
    b.write_memory(0xfd800040, 0x03880000, 4);
    if (!check(!b.refusal.valid && b.gpu.pfifo.cache.dma_put == 0x03880000 &&
              b.read_memory(0xfd800040, 4) == 0x03880000)) return 1;
    b.write_memory(0xfd800043, 0x5a, 1);
    if (!check(b.refusal.valid && b.gpu.pfifo.cache.dma_put == 0x03880000)) return 1;
    b.stopped = b.refusal = {};
    b.write_memory(0xfda00040, 4, 4); // stride 32: channel 0 again, by the channel's low 5 bits
    if (!check(!b.refusal.valid && b.gpu.pfifo.cache.dma_put == 4)) return 1;
    b.stopped = b.refusal = {};
    b.write_memory(0xfd10020c, 0x08000000, 4);

    if (!check(b.read_memory(0xfd10020c, 4) == 0x04000000 && b.ram.size() == 0x04000000 && !b.refusal.valid)) return 1;
    b.write_memory(0xfd100200, 0, 1);
    if (!check(b.refusal.valid && b.gpu.pfb.controls[0] == (0x100200 ^ 0x5a5a1234))) return 1;
    b.stopped = b.refusal = {};
    b.write_memory(0xfd100380, 0, 4);
    if (!check(b.refusal.valid && b.gpu.pfb.written == 16383)) return 1;
    b.stopped = b.refusal = {};
    b.write_memory(0xfd100334, 0x1234, 4);
    if (!check(!b.refusal.valid && b.read_memory(0xfd100334, 4) == 0x1234 && b.gpu.pfb.written == 16383)) return 1;
    b.stopped = b.refusal = {};
    if (!check(b.read_memory(0xfd101000, 4) == 0 && !b.refusal.valid && !b.gpu.straps.overridden)) return 1;
    b.stopped = b.refusal = {};
    b.write_memory(0xfd101000, 0x803d4401, 4);
    if (!check(b.read_memory(0xfd101000, 4) == 0x803d4401 && !b.refusal.valid)) return 1;
    b.write_memory(0xfd101000, 0x80004000, 4);
    if (!check(b.read_memory(0xfd101000, 4) == 0x80004000 && !b.refusal.valid)) return 1;
    b.write_memory(0xfd101000, 0, 4);
    if (!check(!b.refusal.valid && !b.gpu.straps.overridden && b.read_memory(0xfd101000, 4) == 0)) return 1;
    b.stopped = b.refusal = {};
    if (!check(b.gpu.core_clock_hz() == 0)) return 1;
    (void)b.read_memory(0xfd680500, 4);
    if (!check(b.refusal.valid && !b.gpu.nvpll.coefficient_written)) return 1;
    b.stopped = b.refusal = {};
    b.write_memory(0xfd680500, 0x00011c01, 4);
    if (!check(b.read_memory(0xfd680500, 4) == 0x00011c01 && b.gpu.core_clock_hz() == 0)) return 1;
    b.write_memory(0xfd68050c, 0x000a0400, 4);
    if (!check(b.read_memory(0xfd68050c, 4) == 0x000a0400 && b.gpu.core_clock_hz() == 233333333 && !b.refusal.valid)) return 1;
    b.write_memory(0xfd680500, 0x00021802, 4);
    if (!check(b.gpu.core_clock_hz() == 50000000)) return 1;
    b.write_memory(0xfd68050c, 0x000a0000, 4);
    if (!check(b.gpu.core_clock_hz() == 0)) return 1;
    b.write_memory(0xfd68050c, 0x400, 4);
    b.write_memory(0xfd680500, 0x1c00, 4);
    if (!check(b.gpu.core_clock_hz() == 0 && !b.refusal.valid)) return 1;
    b.write_memory(0xfd680500, 0x00011c01, 4);
    b.write_memory(0xfd680500, 0x80011c01, 4);
    if (!check(b.refusal.valid && b.gpu.nvpll.coefficient == 0x00011c01)) return 1;
    b.stopped = b.refusal = {};
    b.write_memory(0xfd68050c, 0x200, 4);
    if (!check(b.refusal.valid && b.gpu.nvpll.select == 0x400)) return 1;
    b.stopped = b.refusal = {};
    b.write_memory(0xfd680503, 0, 2);
    if (!check(b.refusal.valid && b.gpu.nvpll.coefficient == 0x00011c01)) return 1;
    b.stopped = b.refusal = {};
    b.write_memory(0xfd680510, 0, 4);
    if (!check(!b.refusal.valid && b.read_memory(0xfd680510, 4) == 0 && b.gpu.core_clock_hz() == 233333333)) return 1;
    b.stopped = b.refusal = {};
    (void)b.read_memory(0xfd000003, 2);
    if (!check(b.refusal.valid && b.refusal.address == 0xfd000003)) return 1;
    for (u32 address : {0xfd00120cu, 0xfd10120cu, 0xfd681500u, 0xfd000fffu, 0xfd100fffu}) {
        b.stopped = b.refusal = {};
        (void)b.read_memory(address, (address & 1) ? 2 : 4);
        if (!check(b.refusal.valid && b.refusal.address == address)) return 1;
    }
    if (!check(b.gpu.pbus.controls[0] == 0x01000010 && b.gpu.core_clock_hz() == 233333333)) return 1;
    b.reset();
    if (!check(!b.gpu.pbus.written && b.gpu.pbus.controls == decltype(b.gpu.pbus.controls){})) return 1;
    if (!check(!b.gpu.pfb.written && b.gpu.pfb.controls == decltype(b.gpu.pfb.controls){} && !b.gpu.straps.overridden)) return 1;
    if (!check(!b.gpu.nvpll.coefficient_written && !b.gpu.nvpll.select_written && b.gpu.core_clock_hz() == 0)) return 1;
    if (!pbus_pci_tests(b, check) || !gpu_irq_tests(b, check) || !ptimer_tests(b, check) || !gpu_engine_tests(b, check) || !gpu_pll_tests(check) || !gpu_fifo_tests(b, check) || !gpu_instance_tests(b, check) || !gpu_crtc_tests(check) || !gpu_video_tests(check) || !gpu_graph_context_tests(check) || !gpu_graph_control_tests(check) || !gpu_tile_tests(check) || !gpu_pfifo_pull_tests(b, check)) return 1;
    std::printf("Xbox PCI topology/window checks=%u PASS\n", checks);
    return 0;
}

i32 nic_test() {
    using mac = XBOX::NVNET::mac;
    auto board = test_board(system_config{});
    auto &b = *board;
    u32 checks = 0;
    const auto check = [&](bool good) {
        ++checks;
        if (!good) std::printf("Xbox NIC check %u FAIL\n", checks);
        return good;
    };
    constexpr u32 nic = 0xfef00000, rx_ring = 0x100000, rx_buffers = 0x110000, tx_ring = 0x120000, frame_at = 0x130000;
    const auto pci = [&](u32 reg, u32 value) {
        b.write_io(0xcf8, 0x80002000 | reg, 4);
        b.write_io(0xcfc, value, 4);
    };
    const auto mii = [&](u8 reg) {
        b.write_memory(nic + 0x190, (mac::phy_address << 5) | reg, 4);
        return b.read_memory(nic + 0x194, 4);
    };
    const auto put32 = [&](u32 at, u32 value) { b.device_write(at, &value, 4); };
    const auto get32 = [&](u32 at) {
        u32 value;
        b.device_read(at, &value, 4);
        return value;
    };
    const auto network = [&](i32 mode) {
        b.option_changed("xbox_network", mode);
        b.apply_network_request();
    };
    NET::router far(b.nic_link);
    if (!check(far.start())) return 1;
    b.reset();
    pci(0x10, nic);
    pci(4, 7);
    b.write_memory(nic + 0x004, mac::irq_rx | mac::irq_tx_ok | mac::irq_link, 4);
    if (!check(!(mii(1) & 4) && !b.read_memory(nic, 4) && !b.nic_link.plugged)) return 1;
    network(1);
    if (!check(b.nic_link.plugged && !b.nic_link.dns_server && (mii(1) & 4) && mii(5) == 0x41e1 && (b.read_memory(nic, 4) & mac::irq_link) && b.net.irq())) return 1;
    b.write_memory(nic, mac::irq_link, 4);
    if (!check(!b.read_memory(nic, 4) && !b.net.irq())) return 1;
    for (u32 i = 0; i < 4; ++i) {
        put32(rx_ring + i * 8, rx_buffers + i * 0x800);
        put32(rx_ring + i * 8 + 4, mac::rx_avail | 0x600);
    }
    b.write_memory(nic + 0x100, tx_ring, 4);
    b.write_memory(nic + 0x104, rx_ring, 4);
    b.write_memory(nic + 0x108, (3u << 16) | 3u, 4);
    b.write_memory(nic + 0x094, 1, 4);
    b.write_memory(nic + 0x084, 1, 4);
    std::vector<u8> f(14 + 20 + 8 + 300);
    const auto be16 = [&](size_t at, u32 v) {
        f[at] = static_cast<u8>(v >> 8);
        f[at + 1] = static_cast<u8>(v);
    };
    std::memset(f.data(), 0xff, 6);
    constexpr u8 console[6]{0x00, 0x50, 0xf2, 0x12, 0x34, 0x56};
    std::memcpy(&f[6], console, 6);
    be16(12, 0x0800);
    f[14] = 0x45;
    be16(16, 20 + 8 + 300);
    f[22] = 64;
    f[23] = 17;
    std::memset(&f[30], 0xff, 4);
    u32 sum = 0;
    for (size_t i = 14; i < 34; i += 2) sum += static_cast<u32>(f[i]) << 8 | f[i + 1];
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    be16(24, ~sum & 0xffff);
    be16(34, 68);
    be16(36, 67);
    be16(38, 8 + 300);
    u8 *d = &f[42];
    d[0] = 1;
    d[1] = 1;
    d[2] = 6;
    d[4] = 0xa5;
    std::memcpy(d + 28, console, 6);
    d[236] = 0x63;
    d[237] = 0x82;
    d[238] = 0x53;
    d[239] = 0x63;
    d[240] = 53;
    d[241] = 1;
    d[242] = 1;
    d[243] = 255;
    b.device_write(frame_at, f.data(), static_cast<u32>(f.size()));
    put32(tx_ring, frame_at);
    put32(tx_ring + 4, mac::tx_valid | mac::tx_lastpacket | static_cast<u32>(f.size() - 1));
    b.write_memory(nic + 0x144, mac::txrx_kick, 4);
    if (!check(!(get32(tx_ring + 4) & mac::tx_valid) && (b.read_memory(nic, 4) & mac::irq_tx_ok) && !b.refusal.valid)) return 1;
    b.write_memory(nic, mac::irq_tx_ok, 4);
    for (i32 tries = 0; tries < 200 && (get32(rx_ring + 4) & mac::rx_avail); ++tries) {
        b.advance_devices(1);
        if (get32(rx_ring + 4) & mac::rx_avail) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const u32 flags = get32(rx_ring + 4), length = flags & 0xffff;
    if (!check(!(flags & mac::rx_avail) && (flags & mac::rx_descriptor_valid) && length >= 14 + 20 + 8 + 240 && length <= 0x600)) return 1;
    std::vector<u8> r(length);
    b.device_read(rx_buffers, r.data(), length);
    const u8 *offer = &r[42];
    u8 type = 0;
    for (u32 i = 240; i + 1 < length - 42 && offer[i] != 255; i += 2 + offer[i + 1]) if (offer[i] == 53) type = offer[i + 2];
    constexpr u8 everyone[6]{0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    if (!check((!std::memcmp(r.data(), console, 6) || !std::memcmp(r.data(), everyone, 6)) && r[23] == 17 && r[37] == 68 && type == 2 &&
              offer[16] == 10 && offer[17] == 0 && offer[18] == 89 && offer[19] == 100)) return 1;
    if (!check((b.read_memory(nic, 4) & mac::irq_rx) && b.net.irq() && (get32(rx_ring + 12) & mac::rx_avail) &&
              far.stats().frames_from_guest == 1)) return 1;
    b.write_memory(nic, mac::irq_rx, 4);
    for (u32 i = 1; i < 4; ++i) put32(rx_ring + i * 8 + 4, 0);
    put32(tx_ring + 8, frame_at);
    put32(tx_ring + 12, mac::tx_valid | mac::tx_lastpacket | static_cast<u32>(f.size() - 1));
    b.write_memory(nic + 0x144, mac::txrx_kick, 4);
    for (i32 tries = 0; tries < 200 && b.nic_link.to_guest.empty(); ++tries) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    b.advance_devices(1);
    b.advance_devices(1);
    if (!check(!b.nic_link.to_guest.empty() && !get32(rx_ring + 12) && !(b.read_memory(nic, 4) & mac::irq_rx))) return 1;
    put32(rx_ring + 12, mac::rx_avail | 0x600);
    b.advance_devices(1);
    if (!check(b.nic_link.to_guest.empty() && (get32(rx_ring + 12) & mac::rx_descriptor_valid) &&
              (b.read_memory(nic, 4) & mac::irq_rx))) return 1;
    b.write_memory(nic, mac::irq_rx, 4);
    network(0);
    if (!check(!b.nic_link.plugged && !(mii(1) & 4) && (b.read_memory(nic, 4) & mac::irq_link))) return 1;
    network(2);
    b.reset();
    pci(0x10, nic);
    pci(4, 7);
    if (!check(b.nic_link.plugged && b.nic_link.dns_server == 0x2e6540af && (mii(1) & 4) && !b.refusal.valid)) return 1;
    std::printf("Xbox NIC checks=%u PASS\n", checks);
    return 0;
}

i32 smbus_test() {
    auto board = test_board(system_config{});
    auto &b = *board;
    u32 checks = 0;
    const auto check = [&](bool good) {
        ++checks;
        if (!good) std::printf("Xbox SMBus check %u FAIL\n", checks);
        return good;
    };
    const auto pci = [&](u32 reg, u32 value) {
        b.write_io(0xcf8, 0x80000900 | reg, 4);
        b.write_io(0xcfc, value, 4);
    };
    const auto setup = [&]() {
        b.reset();
        pci(0x14, 0xc001);
        pci(0x18, 0xc201);
        pci(4, 1);
    };
    setup();
    b.write_io(0xc200, 0x70, 1);
    if (!check(b.read_io(0xc200, 1) == 0x70 && b.smbus.io.bar2_written && !b.refusal.valid)) return 1;
    pci(0x18, 0xd201);
    b.write_io(0xc200, 0x70, 1);
    if (!check(b.refusal.valid)) return 1;
    b.stopped = b.refusal = {};
    if (!check(b.read_io(0xd200, 1) == 0x70 && !b.refusal.valid)) return 1;
    pci(0x18, 0x1000d201);
    (void)b.read_io(0xd200, 1);
    if (!check(b.refusal.valid)) return 1;
    setup();
    b.write_io(0xc200, 0x71, 1);
    if (!check(b.refusal.valid && !b.smbus.io.bar2_written)) return 1;
    setup();
    pci(4, 0);
    (void)b.read_io(0xc000, 1);
    if (!check(b.refusal.valid)) return 1;
    for (u8 type = 0; type < 4; ++type) for (bool read : {false, true}) {
        setup();
        b.write_io(0xc004, 0xcc | read, 1);
        b.write_io(0xc008, 0x5a, 1);
        b.write_io(0xc006, 0x1234, 2);
        b.write_io(0xc007, 0xab, 1);
        if (!check(b.read_io(0xc006, 2) == 0xab34 && b.read_io(0xc007, 1) == 0xab)) return 1;
        b.write_io(0xc002, 8 | type, 1);
        const u64 due = b.smbus.io.due;
        constexpr u32 write_bits[]{11, 20, 29, 38}, read_bits[]{11, 20, 38, 47};
        if (!check(due == (read ? read_bits[type] : write_bits[type]) * XBOX::SMBUS::bit_ticks)) return 1;
        if (!check(b.smbus.io.pending && b.read_io(0xc000, 2) == 8 && b.read_io(0xc002, 2) == type && due > 0)) return 1;
        b.write_io(0xc000, 0xffff, 2);
        if (!check(b.read_io(0xc000, 2) == 8)) return 1;
        // Writes while busy cannot alter the in-flight transaction or restart it.
        b.write_io(0xc004, 0x20, 1);
        b.write_io(0xc006, 0xffff, 2);
        b.write_io(0xc008, 0x11, 1);
        b.write_io(0xc002, 0xb, 1);
        if (!check(b.smbus.io.due == due && b.smbus.io.request.address == (0xcc | read) &&
                  b.smbus.io.request.command == 0x5a && b.smbus.io.request.data == 0xab34 && b.smbus.io.request.type == type)) return 1;
        b.advance_devices(due - 1);
        if (!check(b.read_io(0xc000, 1) == 8 && !b.smbus.io.transactions)) return 1;
        b.advance_devices(due);
        if (!check(!b.smbus.io.pending && b.read_io(0xc000, 1) == 4 && b.smbus.io.transactions == 1 && !b.refusal.valid)) return 1;
        b.advance_devices(due + 100);
        b.write_io(0xc000, 0x10, 1);
        if (!check(b.read_io(0xc000, 1) == 4 && b.smbus.io.transactions == 1)) return 1;
        b.write_io(0xc000, 4, 1);
        if (!check(b.read_io(0xc000, 1) == 0)) return 1;
    }
    setup();
    b.write_io(0xc004, 0xcc, 1);
    b.write_io(0xc002, 0xa, 1);
    const u64 due = b.smbus.io.due;
    b.write_io(0xc002, 0x20, 1);
    b.advance_devices(due);
    if (!check(!b.smbus.io.pending && b.read_io(0xc000, 2) == 1 && !b.smbus.io.transactions)) return 1;
    b.write_io(0xc000, 1, 2);
    if (!check(b.read_io(0xc000, 2) == 0)) return 1;
    setup();
    b.write_io(0xc002, 0x4a, 1);
    if (!check(b.refusal.valid && !b.smbus.io.pending)) return 1;
    setup();
    b.write_io(0xc004, 0x8a, 1);
    b.write_io(0xc008, 0xba, 1);
    b.write_io(0xc006, 0x3f, 1);
    b.write_io(0xc002, 0xa, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.refusal.valid && !b.smbus.io.pending && b.smbus.io.transactions == 1 &&
              b.read_io(0xc000, 1) == 0x10 && b.smbus.encoder.registers[0xba] == 0x3f)) return 1;
    b.write_io(0xc000, 0x10, 1);
    b.write_io(0xc004, 0x8b, 1);
    b.write_io(0xc006, 0xab00, 2);
    b.write_io(0xc002, 0xa, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(b.read_io(0xc006, 2) == 0xab3f && b.smbus.io.transactions == 2 && !b.refusal.valid)) return 1;
    b.write_io(0xc004, 0x8a, 1);
    b.write_io(0xc006, 0x80, 1);
    b.write_io(0xc002, 0xa, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.refusal.valid && !b.smbus.io.pending && b.smbus.io.transactions == 3 &&
              b.smbus.encoder.registers[0xba] == 0x80)) return 1;
    b.reset();
    if (!check(!b.smbus.io.pending && !b.smbus.io.bar2_written && !b.smbus.io.status)) return 1;
    setup();
    const auto version_start = [&](bool read, u8 data = 0, u8 type = 2) {
        b.write_io(0xc000, 0x37, 1);
        b.write_io(0xc004, read ? 0x21 : 0x20, 1);
        b.write_io(0xc008, 1, 1);
        b.write_io(0xc006, 0xab00 | data, 2);
        b.write_io(0xc002, 8 | type, 1);
    };
    for (u8 expected : {'P', '0', '1', 'P', '0'}) {
        version_start(true);
        const auto index = b.smbus.smc.version_index;
        b.advance_devices(b.smbus.io.due - 1);
        if (!check(b.smbus.smc.version_index == index && b.read_io(0xc006, 2) == 0xab00)) return 1;
        b.advance_devices(b.smbus.io.due);
        if (!check(!b.refusal.valid && b.read_io(0xc000, 1) == 0x10 && b.read_io(0xc006, 2) == (0xab00 | expected))) return 1;
    }
    version_start(false);
    b.advance_devices(b.smbus.io.due - 1);
    if (!check(b.smbus.smc.version_index == 2)) return 1;
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.refusal.valid && b.smbus.smc.version_index == 0 && b.smbus.io.transactions == 6)) return 1;
    version_start(true);
    b.write_io(0xc002, 0x20, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(b.smbus.smc.version_index == 0 && b.smbus.io.transactions == 6)) return 1;
    version_start(true);
    b.advance_devices(b.smbus.io.due);
    if (!check(b.read_io(0xc006, 2) == 0xab50 && b.smbus.smc.version_index == 1)) return 1;
    version_start(false, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(b.refusal.valid && !b.smbus.io.pending && b.read_io(0xc000, 1) == 4 && b.smbus.smc.version_index == 1 && b.smbus.io.transactions == 8)) return 1; // not acknowledged
    setup();
    version_start(true, 0, 3);
    b.advance_devices(b.smbus.io.due);
    if (!check(b.refusal.valid && b.smbus.smc.version_index == 0 && b.read_io(0xc000, 1) == 4 && b.smbus.io.transactions == 1)) return 1;
    b.reset();
    if (!check(b.smbus.smc.version_index == 0)) return 1;
    // Tray state: closed on an empty drive, and closed on a disc once one is in.
    for (const bool disc : {false, true}) {
        std::string error;
        if (disc && !check(b.ata.mount_disc(std::vector<u8>(2048), error))) return 1;
        setup();
        b.write_io(0xc004, 0x21, 1);
        b.write_io(0xc008, 3, 1);
        b.write_io(0xc002, 0xa, 1);
        b.advance_devices(b.smbus.io.due);
        if (!check(!b.refusal.valid && b.smbus.io.transactions == 1 && b.read_io(0xc000, 1) == 0x10 &&
                  (b.read_io(0xc006, 2) & 255) == (disc ? 0x60 : 0x40))) return 1;
    }
    b.ata.optical.close();
    b.ata.disc = {};
    const auto report_start = [&](bool read, u8 command, u8 data) {
        b.write_io(0xc000, 0x37, 1);
        b.write_io(0xc004, read ? 0x21 : 0x20, 1);
        b.write_io(0xc008, command, 1);
        b.write_io(0xc006, 0xab00 | data, 2);
        b.write_io(0xc002, 0xa, 1);
    };
    // Retail P01 command behavior, including FF/00 population acceptance and invalid combinations.
    struct report_case { u8 population, failures; bool passed; };
    for (const report_case c : {report_case{0x0f, 0xf0, true}, {0x0f, 0, false}, {0x0f, 0xf1, false},
                            {0xff, 0, true}, {0xff, 0xff, true}, {0, 0xf0, true}, {0xf0, 0x0f, false}}) {
        setup();
        report_start(false, 0x13, c.population);
        b.advance_devices(b.smbus.io.due - 1);
        if (!check(!b.smbus.smc.population_written && !b.smbus.smc.ram_report_submitted)) return 1;
        b.advance_devices(b.smbus.io.due);
        if (!check(b.smbus.smc.population_written && b.smbus.smc.ram_population == c.population && !b.smbus.smc.ram_report_submitted && !b.refusal.valid)) return 1;
        report_start(false, 0x12, c.failures);
        // Host register changes must not replace the latched report.
        b.write_io(0xc006, c.failures ^ 0xff, 1);
        b.write_io(0xc008, 0x13, 1);
        b.advance_devices(b.smbus.io.due - 1);
        if (!check(!b.smbus.smc.ram_report_submitted)) return 1;
        b.advance_devices(b.smbus.io.due);
        if (!check(b.smbus.smc.ram_report_submitted && b.smbus.smc.ram_report_passed == c.passed && b.smbus.smc.ram_failures == c.failures && !b.refusal.valid)) return 1;
        report_start(true, 0x14, 0);
        b.advance_devices(b.smbus.io.due);
        if (!check(b.read_io(0xc006, 2) == (0xab00 | c.failures) && !b.refusal.valid)) return 1;
        report_start(true, 0x15, 0);
        b.advance_devices(b.smbus.io.due);
        if (!check(b.read_io(0xc006, 2) == (0xab00 | c.population) && !b.refusal.valid)) return 1;
    }
    setup();
    report_start(false, 0x19, 0x00);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.refusal.valid && b.smbus.smc.reset_on_eject == 0 && b.smbus.io.transactions == 1)) return 1;
    report_start(false, 0x19, 0x01);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.refusal.valid && b.smbus.smc.reset_on_eject == 1)) return 1;
    report_start(false, 0x1a, 0x01);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.refusal.valid && b.smbus.smc.interrupt_enable == 1)) return 1;
    report_start(false, 0x05, 0x02);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.refusal.valid && b.smbus.smc.fan_mode == 2)) return 1;
    b.smbus.smc.interrupt_reasons = 0x08;
    report_start(false, 0x0d, 0x08);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.refusal.valid && b.smbus.smc.interrupt_reasons == 0)) return 1;
    report_start(false, 0x0e, 0x5a);
    b.advance_devices(b.smbus.io.due);
    report_start(true, 0x0f, 0);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.refusal.valid && (b.read_io(0xc006, 2) & 255) == 0x5a)) return 1;
    setup();
    report_start(false, 0x13, 0x0f);
    b.advance_devices(b.smbus.io.due);
    report_start(false, 0x12, 0xf0);
    b.write_io(0xc002, 0x20, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.smbus.smc.ram_report_submitted && !b.smbus.smc.failures_written && b.smbus.io.transactions == 1)) return 1;
    for (u8 command : {0x12, 0x13}) {
        setup();
        report_start(true, command, 0);
        b.advance_devices(b.smbus.io.due);
        if (!check(b.refusal.valid && b.read_io(0xc000, 1) == 4 && b.smbus.io.transactions == 1)) return 1;
    }
    setup();
    report_start(true, 0x14, 0);
    b.advance_devices(b.smbus.io.due);
    if (!check(b.refusal.valid)) return 1;
    b.reset();
    if (!check(!b.smbus.smc.failures_written && !b.smbus.smc.population_written && !b.smbus.smc.ram_report_submitted && !b.smbus.smc.ram_report_passed)) return 1;
    // Fixed arithmetic vectors traced through retail P01 0BF6..0C32.
    struct challenge_case { std::array<u8, 4> bytes; std::array<u8, 2> answer; };
    for (const challenge_case c : {challenge_case{{0, 0, 0, 0}, {0xae, 0xd7}},
            {{255, 255, 255, 255}, {0x17, 0x7d}}, {{0x52, 0x72, 0xea, 0x46}, {0x40, 0x7d}},
            {{1, 2, 4, 8}, {0x4b, 0x85}}, {{0x80, 0x7f, 0xfe, 1}, {0xc1, 0x65}}}) {
        XBOX::SMC::core smc;
        smc.challenge = c.bytes;
        smc.ram_report_submitted = smc.ram_report_passed = true;
        smc.advance(0);
        for (u8 n = 0; n < 4; ++n) { u8 data = 0;
            if (!check(smc.transfer(true, 0x1c + n, data) && data == c.bytes[n])) return 1;
        }
        u8 first = c.answer[0], second = c.answer[1];
        if (!check(smc.transfer(false, 0x20, first))) return 1;
        smc.advance(1);
        if (!check(smc.boot == XBOX::SMC::core::boot_state::challenge && !smc.response_submitted)) return 1;
        if (!check(smc.transfer(false, 0x21, second))) return 1;
        smc.advance(2);
        if (!check(smc.boot == XBOX::SMC::core::boot_state::passed)) return 1;
        smc.advance(smc.challenge_due + 1);
        if (!check(smc.boot == XBOX::SMC::core::boot_state::passed)) return 1;
    }
    for (u32 answer = 0; answer < 65536; ++answer) {
        XBOX::SMC::core smc;
        smc.ram_report_submitted = smc.ram_report_passed = true;
        smc.response = {static_cast<u8>(answer), static_cast<u8>(answer >> 8)};
        smc.response_submitted = true;
        smc.advance(0);
        if (!check(smc.boot == (answer == 0x7d40 ? XBOX::SMC::core::boot_state::passed : XBOX::SMC::core::boot_state::failed))) return 1;
    }
    // The SMBus transaction latches the response and commits only at completion.
    setup();
    report_start(false, 0x13, 0x0f);
    b.advance_devices(b.smbus.io.due);
    report_start(false, 0x12, 0xf0);
    b.advance_devices(b.smbus.io.due);
    if (!check(b.smbus.smc.boot == XBOX::SMC::core::boot_state::challenge)) return 1;
    report_start(false, 0x20, 0x40);
    b.advance_devices(b.smbus.io.due);
    report_start(false, 0x21, 0x7d);
    b.write_io(0xc002, 0x20, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.smbus.smc.response_submitted && b.smbus.smc.boot == XBOX::SMC::core::boot_state::challenge)) return 1;
    report_start(false, 0x21, 0x7d);
    b.write_io(0xc006, 0, 1);
    b.write_io(0xc008, 0x20, 1);
    b.advance_devices(b.smbus.io.due - 1);
    if (!check(!b.smbus.smc.response_submitted)) return 1;
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.refusal.valid && b.smbus.smc.boot == XBOX::SMC::core::boot_state::passed)) return 1;
    b.advance_devices(b.smbus.smc.challenge_due);
    if (!check(!b.refusal.valid)) return 1;
    for (bool timely : {false, true}) {
        setup();
        b.smbus.smc.ram_report_submitted = b.smbus.smc.ram_report_passed = true;
        b.advance_devices(0);
        report_start(false, 0x20, 0x40);
        b.advance_devices(b.smbus.io.due);
        report_start(false, 0x21, 0x7d);
        b.smbus.smc.challenge_due = timely ? b.smbus.io.due + 1 : b.smbus.io.due - 1;
        b.advance_devices(b.smbus.io.due + 100);
        if (!check(b.refusal.valid == !timely && b.smbus.smc.boot == (timely ?
            XBOX::SMC::core::boot_state::passed : XBOX::SMC::core::boot_state::timed_out))) return 1;
    }
    setup();
    b.smbus.smc.ram_report_submitted = b.smbus.smc.ram_report_passed = true;
    b.advance_devices(1000);
    const u64 deadline = b.smbus.smc.challenge_due;
    b.advance_devices(deadline - 1);
    if (!check(!b.refusal.valid && b.smbus.smc.boot == XBOX::SMC::core::boot_state::challenge)) return 1;
    b.advance_devices(deadline);
    if (!check(b.refusal.valid && b.refusal.kind == XBOX::access_kind::smc_boot && b.smbus.smc.boot == XBOX::SMC::core::boot_state::timed_out)) return 1;
    setup();
    b.smbus.smc.ram_report_submitted = b.smbus.smc.ram_report_passed = true;
    b.advance_devices(0);
    report_start(false, 0x20, 0x41);
    b.advance_devices(b.smbus.io.due);
    report_start(false, 0x21, 0x7d);
    b.advance_devices(b.smbus.io.due);
    if (!check(b.refusal.valid && b.smbus.smc.boot == XBOX::SMC::core::boot_state::failed && !b.smbus.io.pending)) return 1;
    b.reset();
    if (!check(b.smbus.smc.boot == XBOX::SMC::core::boot_state::waiting_ram && !b.smbus.smc.response_submitted)) return 1;
    // IRQ11 is a routed level, separate from SCI; W1C deasserts only the host source.
    const auto irq_setup = [&] {
        setup();
        for (u16 p : {0x20, 0xa0}) {
            b.write_io(p, 0x11, 1);
            b.write_io(p + 1, p == 0x20 ? 0x30 : 0x38, 1);
            b.write_io(p + 1, p == 0x20 ? 4 : 2, 1);
            b.write_io(p + 1, 1, 1);
        }
        b.write_io(0x4d1, 0x28, 1); // IRQ11 and relocation IRQ13 level
        b.write_io(0xcf8, 0x80000864, 4);
        b.write_io(0xcfc, 0x0b0c, 2);
        b.write_io(0xcf8, 0x80000810, 4);
        b.write_io(0xcfc, 0x8001, 4);
        b.write_io(0xcf8, 0x80000804, 4);
        b.write_io(0xcfc, 1, 2);
    };
    const auto irq = [&] { return static_cast<bool>(b.lpc.pic[1].level & 8); };
    irq_setup();
    b.write_io(0xc004, 0x21, 1);
    b.write_io(0xc008, 1, 1);
    b.write_io(0xc002, 0x1a, 1);
    const auto irq_due = b.smbus.io.due;
    if (!check(b.smbus.io.pending && b.read_io(0xc002, 1) == 0x12 && !irq() && !b.refusal.valid)) return 1;
    b.advance_devices(irq_due - 1);
    if (!check(b.read_io(0xc000, 1) == 8 && !irq())) return 1;
    b.advance_devices(irq_due);
    if (!check(irq() && b.cpu.pin_INTR && b.read_io(0xc006, 1) == 'P' &&
              b.read_io(0xc000, 1) == 0x10 && b.read_io(0x8028, 2) == 0x800 && b.lpc.acknowledge_irq() == 0x3b)) return 1;
    b.write_io(0xa0, 0x20, 1);
    b.write_io(0x20, 0x20, 1);
    if (!check(irq() && b.cpu.pin_INTR)) return 1;
    b.write_io(0x8029, 8, 1);
    b.write_io(0xc000, 4, 1);
    if (!check(irq() && b.read_io(0x8028, 2) == 0x800)) return 1;
    b.write_io(0xc002, 2, 1);
    if (!check(!irq() && b.read_io(0xc000, 1) == 0x10 && !b.read_io(0x8028, 2))) return 1;
    b.write_io(0xc002, 0x12, 1);
    if (!check(irq() && b.smbus.io.transactions == 1 && !b.smbus.io.pending)) return 1;
    b.write_io(0xcf8, 0x80000864, 4);
    b.write_io(0xcfd, 13, 1);
    if (!check(!irq() && (b.lpc.pic[1].level & 0x20))) return 1;
    // BAR decode changes do not clear a live device interrupt.
    pci(4, 0);
    if (!check(b.lpc.pic[1].level & 0x20)) return 1;
    pci(0x14, 0xd001);
    pci(4, 1);
    b.write_io(0xd000, 0x10, 2);
    if (!check(!(b.lpc.pic[1].level & 0x20) && !b.read_io(0x8028, 2))) return 1;
    b.advance_devices(irq_due + 100000);
    if (!check(b.smbus.io.transactions == 1 && !b.smbus.io.pending)) return 1;
    // Every terminal status is gated.
    for (u8 status : {1, 2, 4, 8, 0x10, 0x20}) {
        irq_setup();
        b.smbus.io.status = status;
        b.write_io(0xc002, 0x10, 1);
        if (!check(irq() == (status != 8))) return 1;
        b.write_io(0xc000, status, 1);
        if (!check(!irq() && b.read_io(0xc000, 1) == (status == 8 ? 8 : 0))) return 1;
    }
    irq_setup();
    b.write_io(0xc004, 0xcc, 1);
    b.write_io(0xc002, 0x1a, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(irq() && b.smbus.io.status == 4 && b.smbus.io.transactions == 1)) return 1;
    irq_setup();
    b.write_io(0xc004, 0x21, 1);
    b.write_io(0xc008, 1, 1);
    b.write_io(0xc002, 0x1a, 1);
    const auto abort_due = b.smbus.io.due;
    b.write_io(0xc002, 0x32, 1);
    if (!check(irq() && b.smbus.io.status == 1 && !b.smbus.io.pending && b.smbus.io.control == 0x12)) return 1;
    b.write_io(0xc000, 1, 1);
    b.advance_devices(abort_due);
    if (!check(!irq() && !b.smbus.io.transactions)) return 1;
    irq_setup();
    b.write_io(0xc004, 0xcc, 1);
    b.write_io(0xc002, 0xa, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(!irq() && b.smbus.io.status == 4)) return 1;
    b.write_io(0xc002, 0x10, 1);
    if (!check(irq() && !b.smbus.io.pending)) return 1;
    b.reset();
    if (!check(!b.lpc.device_irqs.IF && !b.smbus.io.control && !b.smbus.io.status)) return 1;
    // Cable sense is physical board input, not writable SMC register storage.
    for (u8 pins = 0; pins < 8; ++pins) {
        XBOX::SMC::core smc;
        smc.av_pins = pins;
        u8 result = 0xff;
        if (!check(smc.transfer(true, 4, result) && result == pins)) return 1;
        result = 0xff;
        if (!check(smc.transfer(true, 4, result) && result == pins)) return 1;
        result = pins ^ 7;
        if (!check(!smc.transfer(false, 4, result) && smc.av_pins == pins)) return 1;
    }
    irq_setup();
    b.write_io(0xc004, 0x21, 1);
    b.write_io(0xc008, 4, 1);
    b.write_io(0xc006, 0xabcd, 2);
    b.write_io(0xc002, 0x1a, 1);
    const auto av_due = b.smbus.io.due;
    b.advance_devices(av_due - 1);
    if (!check(b.smbus.io.pending && b.smbus.io.data == 0xabcd && !irq())) return 1;
    b.advance_devices(av_due);
    if (!check(!b.refusal.valid && !b.smbus.io.pending && b.smbus.io.data == 0xab06 &&
              b.smbus.io.status == 0x10 && irq())) return 1;
    b.reset();
    if (!check(b.smbus.smc.av_pins == 6)) return 1;
    for (u32 value = 0; value < 256; ++value) {
        XBOX::SMC::core smc;
        smc.interrupt_reasons = value;
        u8 data = 0xff;
        if (!check(smc.transfer(true, 0x11, data) && data == value && !smc.interrupt_reasons)) return 1;
        if (!check(smc.transfer(true, 0x11, data) && !data)) return 1;
        data = value;
        if (!check(smc.transfer(false, 0x1b, data))) return 1;
        data = 0;
        if (!check(smc.transfer(true, 0x1b, data) && data == value)) return 1;
        data = 0;
        if (!check(smc.transfer(true, 0x1b, data) && data == value)) return 1;
    }
    irq_setup();
    b.smbus.smc.interrupt_reasons = 0x28;
    b.acpi.latch_event(2);
    b.write_io(0xc004, 0x21, 1);
    b.write_io(0xc008, 0x11, 1);
    b.write_io(0xc002, 0x1a, 1);
    b.advance_devices(b.smbus.io.due - 1);
    if (!check(b.smbus.smc.interrupt_reasons == 0x28 && !irq())) return 1;
    b.write_io(0xc002, 0x22, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(b.smbus.smc.interrupt_reasons == 0x28 && !b.smbus.io.transactions)) return 1;
    b.write_io(0xc000, 0x37, 1);
    b.write_io(0xc002, 0x1a, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(b.smbus.io.data == 0x28 && !b.smbus.smc.interrupt_reasons && irq() &&
              b.read_io(0x8020, 2) == 2)) return 1;
    // Device reason, host completion, and ACPI event are independent latches.
    b.write_io(0xc000, 0x10, 1);
    if (!check(!irq() && b.read_io(0x8020, 2) == 2)) return 1;
    b.write_io(0xc004, 0x20, 1);
    b.write_io(0xc008, 0x1b, 1);
    b.write_io(0xc006, 0xa5, 1);
    b.write_io(0xc002, 0xa, 1);
    b.advance_devices(b.smbus.io.due - 1);
    if (!check(!b.smbus.smc.scratch)) return 1;
    b.write_io(0xc002, 0x22, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.smbus.smc.scratch)) return 1;
    b.write_io(0xc000, 0x37, 1);
    b.write_io(0xc002, 0xa, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(b.smbus.smc.scratch == 0xa5 && !b.refusal.valid)) return 1;
    b.reset();
    if (!check(!b.smbus.smc.scratch && !b.smbus.smc.interrupt_reasons)) return 1;
    // Retail P01 tests only bit0 of command0B. The request is committed at
    // SMBus completion, never at START or on an aborted transaction.
    for (u32 value = 0; value < 256; ++value) {
        XBOX::SMC::core smc;
        u8 data = value;
        if (!check(smc.transfer(false, 0x0b, data) && smc.audio_clamp_requested == static_cast<bool>(value & 1))) return 1;
    }
    irq_setup();
    b.write_io(0xc004, 0x20, 1);
    b.write_io(0xc008, 0x0b, 1);
    b.write_io(0xc006, 0, 1);
    b.write_io(0xc002, 0x1a, 1);
    const auto clamp_due = b.smbus.io.due;
    b.advance_devices(clamp_due - 1);
    if (!check(b.smbus.smc.audio_clamp_requested && !irq())) return 1;
    b.write_io(0xc002, 0x22, 1);
    b.advance_devices(clamp_due);
    if (!check(b.smbus.smc.audio_clamp_requested && !b.smbus.io.transactions)) return 1;
    b.write_io(0xc000, 0x37, 1);
    b.write_io(0xc002, 0x1a, 1);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.smbus.smc.audio_clamp_requested && irq() && !b.refusal.valid)) return 1;
    b.reset();
    if (!check(b.smbus.smc.audio_clamp_requested)) return 1;
    // Command 02h takes a value, not a bitfield: 01h reset, 40h power cycle, 80h power off.
    // A reset keeps the scratch register, a power cycle clears it.
    for (u32 value = 0; value < 256; ++value) {
        XBOX::SMC::core smc;
        u8 data = value;
        const bool known = value == 0x01 || value == 0x40 || value == 0x80;
        if (!check(smc.transfer(false, 0x02, data) == known && smc.power_request == (known ? value : 0))) return 1;
    }
    for (const u8 request : {XBOX::SMC::core::power_reset, XBOX::SMC::core::power_cycle, XBOX::SMC::core::power_off}) {
        setup();
        report_start(false, 0x1b, 0x05);
        b.advance_devices(b.smbus.io.due);
        report_start(false, 0x02, request);
        b.advance_devices(b.smbus.io.due);
        if (!check(!b.refusal.valid && b.smbus.smc.power_request == request && b.smbus.io.transactions == 2)) return 1;
        b.apply_power_request();
        framevars vars;
        b.get_framevars(vars);
        const bool off = request == XBOX::SMC::core::power_off;
        if (!check(!b.smbus.smc.power_request && vars.power_off_requested == off && b.smbus.io.transactions == (off ? 2u : 0u) &&
                  b.smbus.smc.scratch == (request == XBOX::SMC::core::power_cycle ? 0 : 5))) return 1;
        b.reset();
        b.get_framevars(vars);
        if (!check(!vars.power_off_requested)) return 1;
    }
    // Reset on eject (19h: 0 enables it, 1 disables it): a tray that opens while it is enabled holds a
    // system reset until flag 08h of command 0Dh releases it; disabling it drops the hold.
    {
        XBOX::SMC::core smc;
        u8 data = 0;
        smc.tray_moved(false);
        if (!check(!smc.eject_reset_held)) return 1;
        smc.tray_moved(true);
        if (!check(smc.eject_reset_held)) return 1;
        data = 0x04;
        if (!check(smc.transfer(false, 0x0d, data) && smc.eject_reset_held && !smc.power_request)) return 1;
        data = 0x08;
        if (!check(smc.transfer(false, 0x0d, data) && !smc.eject_reset_held &&
                   smc.power_request == XBOX::SMC::core::power_reset)) return 1;
        smc.power_request = 0;
        data = 0x08;
        if (!check(smc.transfer(false, 0x0d, data) && !smc.power_request)) return 1;
        smc.tray_moved(true);
        data = 0x01;
        if (!check(smc.transfer(false, 0x19, data) && !smc.eject_reset_held)) return 1;
        data = 0x08;
        if (!check(smc.transfer(false, 0x0d, data) && !smc.power_request)) return 1;
        smc.tray_moved(true);
        if (!check(!smc.eject_reset_held)) return 1;
    }
    // The tray opens, the kernel answers 0Dh 08h, and the board restarts with the tray still open
    // and the scratch register kept.
    setup();
    report_start(false, 0x19, 0x00);
    b.advance_devices(b.smbus.io.due);
    report_start(false, 0x1b, 0x04);
    b.advance_devices(b.smbus.io.due);
    b.master_cycles = b.smbus.io.due;
    b.move_tray(true);
    if (!check(!b.refusal.valid && b.smbus.smc.tray_open && b.smbus.smc.eject_reset_held &&
              (b.smbus.smc.interrupt_reasons & XBOX::SMC::core::reason_tray_opening))) return 1;
    report_start(false, 0x0d, 0x08);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.refusal.valid && b.smbus.smc.power_request == XBOX::SMC::core::power_reset)) return 1;
    b.apply_power_request();
    if (!check(!b.master_cycles && !b.smbus.io.transactions && b.smbus.smc.tray_open && b.ata.optical.tray_open &&
              b.smbus.smc.scratch == 4 && !b.smbus.smc.eject_reset_held && !b.smbus.smc.power_request)) return 1;
    // The dashboard's setting: the tray opens and nothing is held.
    setup();
    report_start(false, 0x19, 0x01);
    b.advance_devices(b.smbus.io.due);
    b.master_cycles = b.smbus.io.due;
    b.move_tray(false);
    b.move_tray(true);
    report_start(false, 0x0d, 0x08);
    b.advance_devices(b.smbus.io.due);
    if (!check(!b.refusal.valid && b.smbus.smc.tray_open && !b.smbus.smc.eject_reset_held && !b.smbus.smc.power_request)) return 1;
    // Port CF9: the kernel's reboot writes 0Eh after the SMC's 02h 01h; the kind bits read back,
    // and RST_CPU restarts the board, keeping the SMC's scratch register.
    setup();
    report_start(false, 0x1b, 0x05);
    b.advance_devices(b.smbus.io.due);
    b.master_cycles = b.smbus.io.due;
    b.write_io(0xcf9, 0x0a, 1);
    if (!check(!b.refusal.valid && b.read_io(0xcf9, 1) == 0x0a && b.master_cycles)) return 1;
    b.apply_power_request();
    if (!check(b.master_cycles)) return 1; // the kind bits alone start nothing
    b.write_io(0xcf9, 0x0e, 1);
    if (!check(!b.refusal.valid)) return 1;
    b.apply_power_request();
    if (!check(!b.master_cycles && b.smbus.smc.scratch == 5 && !b.read_io(0xcf9, 1))) return 1;
    b.master_cycles = 1;
    b.apply_power_request();
    if (!check(b.master_cycles == 1)) return 1;
    std::printf("Xbox SMBus checks=%u PASS\n", checks);
    return 0;
}

i32 pm_test() {
    auto board = test_board(system_config{});
    auto &b = *board;
    const auto configure = [&](u32 bar = 0x8001, u16 command = 1) {
        b.reset();
        b.write_io(0xcf8, 0x80000810, 4);
        b.write_io(0xcfc, bar, 4);
        b.write_io(0xcf8, 0x80000804, 4);
        b.write_io(0xcfc, command, 2);
    };
    const auto halted = [&](u16 base) {
        return b.read_io(base + 0x48, 2) == 0x800 && b.read_io(base + 0x48, 1) == 0 && b.read_io(base + 0x49, 1) == 8;
    };
    u32 checks = 0;
    const auto check = [&](bool good) {
        ++checks;
        if (!good) std::printf("Xbox PM check %u FAIL\n", checks);
        return good;
    };
    configure();
    if (!check(b.read_io(0x8048, 2) == 0 && !b.refusal.valid)) return 1;
    b.write_io(0x8049, 8, 1);
    b.write_io(0x8048, 0, 1); // low-byte write preserves high-byte halt
    if (!check(halted(0x8000) && !b.refusal.valid)) return 1;
    configure(0x9201);
    b.write_io(0x9248, 0x800, 2);
    if (!check(halted(0x9200) && !b.refusal.valid)) return 1;
    b.write_io(0x8049, 8, 1);
    if (!check(b.refusal.valid && b.refusal.address == 0x8049 && halted(0x9200))) return 1;
    for (u32 bar : {0x8001u, 0x18001u, 0xffffffffu}) {
        configure(bar, bar == 0x8001 ? 0 : 1);
        b.write_io(bar == 0xffffffff ? 0xff49 : 0x8049, 8, 1);
        if (!check(b.refusal.valid)) return 1;
    }
    for (u16 base : {0x8000, 0xff00}) {
        configure(base | 1);
        b.write_io(base + 0x49, 8, 1);
        if (!check(halted(base) && !b.refusal.valid)) return 1;
    }
    struct access { u16 port; u32 value; u8 width; };
    for (auto a : {access{0x8049, 0, 1}, {0x8049, 9, 1}, {0x8049, 10, 1},
                   {0x8049, 12, 1}, {0x8048, 1, 1}, {0x8048, 0x801, 2},
                   {0x8047, 0, 1}, {0x804a, 0, 1}, {0x8048, 0x800, 4}, {0x8049, 8, 2}}) {
        configure();
        b.write_io(0x8049, 8, 1);
        b.write_io(a.port, a.value, a.width);
        if (!check(b.refusal.valid && b.refusal.address == a.port && halted(0x8000))) return 1;
    }
    for (auto a : {access{0x8047, 0, 1}, {0x804a, 0, 1}, {0x8048, 0, 4}, {0x8049, 0, 2}}) {
        configure();
        (void)b.read_io(a.port, a.width);
        if (!check(b.refusal.valid && b.refusal.kind == XBOX::access_kind::io_read)) return 1;
    }
    configure();
    if (!check(b.read_io(0x8048, 2) == 0 && !b.refusal.valid)) return 1;
    // Resume-enable byte lanes and reserved fields.
    if (!check(b.read_io(0x8004, 2) == 0 && !b.refusal.valid)) return 1;
    b.write_io(0x8004, 1, 1);
    b.write_io(0x8005, 0x1c, 1);
    if (!check(b.read_io(0x8004, 2) == 0x1c01 && b.read_io(0x8004, 1) == 1 &&
              b.read_io(0x8005, 1) == 0x1c && !b.cpu.pin_INTR)) return 1;
    b.write_io(0x8004, 3, 1);
    if (!check(b.read_io(0x8004, 2) == 0x1c03)) return 1;
    for (u32 bad : {0x2001u, 0x1c07u, 0x8000u}) {
        b.write_io(0x8004, bad, 2);
        if (!check(b.refusal.valid && b.read_io(0x8004, 2) == 0x1c03)) return 1;
        b.stopped = b.refusal = {};
    }
    b.write_io(0x8004, 0, 2);
    if (!check(b.read_io(0x8004, 2) == 0 && !b.refusal.valid)) return 1;
    configure(0x9201);
    b.write_io(0x9204, 1, 2);
    if (!check(b.read_io(0x9204, 2) == 1 && !b.refusal.valid)) return 1;
    configure();
    if (!check(b.read_io(0x8004, 2) == 0 && !b.refusal.valid)) return 1;
    if (!check(b.read_io(0x8026, 2) == 0x2200)) return 1;
    b.write_io(0x8026, 1, 1);
    if (!check(b.read_io(0x8026, 2) == 0x2201 && b.read_io(0x8027, 1) == 0x22 && !b.refusal.valid)) return 1;
    b.write_io(0x8027, 0x7f, 1);
    b.write_io(0x8026, 0xf, 1);
    if (!check(b.read_io(0x8026, 2) == 0x7f0f && !b.refusal.valid)) return 1;
    b.write_io(0x8026, 0x80, 1);
    if (!check(b.refusal.valid && b.read_io(0x8026, 2) == 0x7f0f)) return 1;
    configure();
    b.write_io(0x8026, 0, 2);
    if (!check(!b.refusal.valid && b.read_io(0x8026, 2) == 0)) return 1;
    for (u8 pin = 0; pin < 26; ++pin) {
        configure();
        const u16 port = 0x80c0 + pin;
        bool active;
        b.acpi.set_gpio_input(pin, true);
        b.write_io(port, 0, 1);
        if (!check(b.read_io(port, 1) == 0x20 && b.acpi.gpio_output(pin) == -1 &&
                   b.acpi.gpio_input_active(pin, active) && !active && !b.refusal.valid)) return 1;
        b.acpi.set_gpio_input(pin, false);
        if (!check(b.read_io(port, 1) == 0x40 && b.acpi.gpio_input_active(pin, active) && active)) return 1;
        b.write_io(port, 0x42, 1); // select latch, W1C while level remains active
        if (!check(b.read_io(port, 1) == 2 && b.acpi.gpio_input_active(pin, active) && !active)) return 1;
        b.acpi.set_gpio_input(pin, true);
        b.acpi.set_gpio_input(pin, false);
        b.acpi.set_gpio_input(pin, true);
        if (!check(b.read_io(port, 1) == 0x62 && b.acpi.gpio_input_active(pin, active) && active)) return 1;
        b.write_io(port, 0x41, 1); // active high, clear latch
        if (!check(b.read_io(port, 1) == 0x21 && b.acpi.gpio_input_active(pin, active) && active)) return 1;
        b.write_io(port, 0x44, 1);
        if (!check(b.read_io(port, 1) == 4 && b.acpi.gpio_output(pin) == 0)) return 1;
        b.write_io(port, 0x45, 1);
        if (!check(b.read_io(port, 1) == 0x25 && b.acpi.gpio_output(pin) == 1 && !b.refusal.valid)) return 1;
        b.acpi.set_gpio_input(pin, false);
        b.write_io(port, 0x41, 1); // release output
        if (!check(b.read_io(port, 1) == 1 && b.acpi.gpio_output(pin) == -1 && !b.refusal.valid)) return 1;
    }
    // GPIO0 with no input given: the TV encoder's field pin. It holds however often it is read, and turns with each vertical blank.
    configure();
    for (u32 blank = 0; blank < 6; ++blank) {
        const u32 pin = b.read_io(0x80c0, 1);
        if (!check(b.read_io(0x80c0, 1) == pin && b.read_io(0x80c0, 1) == pin)) return 1;
        b.gpu.vblank();
        if (!check((b.read_io(0x80c0, 1) ^ pin) == 0x20 && !b.refusal.valid)) return 1;
    }
    // Alternate selection releases the GPIO driver.
    for (u8 pin = 0; pin < 26; ++pin) for (u8 mode = 8; mode < 16; ++mode) {
        configure();
        const u16 port = 0x80c0 + pin;
        bool active;
        b.acpi.set_gpio_input(pin, false);
        b.write_io(port, 0x45, 1);
        const auto deadline = b.next_deadline;
        b.write_io(port, mode | 0x40, 1);
        if (!check(!b.refusal.valid && b.acpi.gpio_control(pin) == mode &&
                  b.acpi.gpio_output(pin) == -1 &&
                  b.next_deadline == deadline && !b.acpi.gpio_input_active(pin, active))) return 1;
        b.acpi.set_gpio_input(pin, true);
        b.acpi.set_gpio_input(pin, false);
        (void)b.read_io(port, 1);
        if (!check(b.refusal.valid && b.refusal.kind == XBOX::access_kind::io_read)) return 1;
        b.stopped = b.refusal = {};
        b.write_io(port, 1, 1); // preserve latch
        if (!check(b.read_io(port, 1) == 1 && !b.refusal.valid && b.acpi.gpio_output(pin) == -1 &&
                  b.acpi.gpio_input_active(pin, active) && !active)) return 1;
    }
    for (u8 value : {6, 7, 16, 24, 128, 136}) {
        configure();
        b.acpi.set_gpio_input(25, true);
        b.write_io(0x80d9, value, 1);
        if (!check(b.refusal.valid && b.read_io(0x80d9, 1) == 0x20 && b.acpi.gpio_output(25) == -1)) return 1;
    }
    configure();
    (void)b.read_io(0x80d9, 1);
    if (!check(b.refusal.valid)) return 1;
    configure();
    b.write_io(0x80d9, 0, 1);
    if (!check(!b.refusal.valid)) return 1;
    configure(0x9201);
    b.write_io(0x92d9, 5, 1);
    b.write_io(0x9226, 1, 1);
    if (!check(!b.refusal.valid && (b.read_io(0x92d9, 1) & 0x3f) == 0x25 && b.read_io(0x9226, 2) == 0x2201)) return 1;
    configure();
    if (!check(b.read_io(0x8026, 2) == 0x2200 && b.acpi.gpio_output(25) == -1)) return 1;
    std::printf("Xbox PM/GPIO checks=%u PASS\n", checks);
    return 0;
}

struct imul_context { XBOX::core *board; bool native; u32 checks{}, failures{}; };
i32 imul_payload(void *p) {
    auto &t = *static_cast<imul_context *>(p);
    auto &b = *t.board;
    auto &cpu = b.cpu;
    if (t.native) cpu.set_native_enabled(true);
    constexpr u32 values[] = {0, 1, 0xffffffff, 0x7fff, 0x8000, 0x7fffffff, 0x80000000};
    for (u32 form = 0; form < 3; ++form) for (bool word : {false, true}) for (bool memory : {false, true}) {
        const u32 entry = 0x14000 + (form * 4 + word * 2 + memory) * 256;
        const auto before = cpu.native_debug().entries_native;
        for (u32 left : values) for (u32 right : values) for (u32 pattern = 0; pattern < 16; ++pattern) {
            const u32 flags = 2 | ((pattern & 1) ? 4 : 0) | ((pattern & 2) ? 16 : 0) | ((pattern & 4) ? 64 : 0) | ((pattern & 8) ? 128 : 0);
            cpu.regs.EIP = entry;
            cpu.regs.ESP = 0x80000;
            cpu.regs.ESI = left;
            cpu.regs.EBX = right;
            cpu.regs.F.unpack(flags);
            std::memcpy(b.ram_data() + 0x300000, &right, 4);
            cpu.native_mask_refresh();
            b.run_cycles(100'000);
            const i64 x = word ? static_cast<i16>(form ? right : left) : static_cast<i32>(form ? right : left);
            const i64 y = form ? -1 : word ? static_cast<i16>(right) : static_cast<i32>(right);
            const i64 product = x * y;
            const u32 low = word ? static_cast<u16>(product) : static_cast<u32>(product);
            const bool overflow = product != (word ? static_cast<i64>(static_cast<i16>(low)) : static_cast<i64>(static_cast<i32>(low)));
            u32 actual{}, actual_flags{};
            std::memcpy(&actual, b.ram_data() + 0x310000, 4);
            std::memcpy(&actual_flags, b.ram_data() + 0x310004, 4);
            ++t.checks;
            if (b.refusal.valid || actual != (word ? (left & 0xffff0000) | low : low) ||
               (actual_flags & 0x8d5) != ((flags | (overflow ? 0x801 : 0)) & 0x8d5)) {
                ++t.failures;
                return 1;
            }
        }
        if (t.native && cpu.native_debug().entries_native == before) {
            ++t.failures;
            return 1;
        }
    }
    // One-operand MUL/IMUL: the full product and preserved undefined P6 flags, including
    // byte/word register preservation.
    for (u32 size = 0; size < 3; ++size) for (bool sign : {false, true}) for (bool memory : {false, true}) {
        const u32 width = 8u << size, mask = width == 32 ? ~0u : (1u << width) - 1;
        const u32 entry = 0x16000 + (size * 4 + sign * 2 + memory) * 256;
        const auto before = cpu.native_debug().entries_native;
        const auto signed_value = [&](u32 v) -> i64 { return width == 8 ? static_cast<i8>(v) : width == 16 ? static_cast<i16>(v) : static_cast<i32>(v); };
        for (u32 left : values) for (u32 right : values) for (u32 pattern = 0; pattern < 16; ++pattern) {
            const u32 flags = 2 | ((pattern & 1) ? 4 : 0) | ((pattern & 2) ? 16 : 0) | ((pattern & 4) ? 64 : 0) | ((pattern & 8) ? 128 : 0);
            constexpr u32 old_dx = 0x12345678;
            cpu.regs.EIP = entry;
            cpu.regs.ESP = 0x80000;
            cpu.regs.ESI = left;
            cpu.regs.EDI = old_dx;
            cpu.regs.EBX = right;
            cpu.regs.F.unpack(flags);
            std::memcpy(b.ram_data() + 0x300000, &right, 4);
            cpu.native_mask_refresh();
            b.run_cycles(100'000);
            const u64 product = sign ? static_cast<u64>(signed_value(left) * signed_value(right)) : static_cast<u64>(left & mask) * (right & mask);
            const u32 low = static_cast<u32>(product) & mask, high = static_cast<u32>(product >> width) & mask;
            const bool overflow = sign ? static_cast<i64>(product) != signed_value(low) : high != 0;
            const u32 expected_ax = width == 8 ? (left & 0xffff0000) | static_cast<u16>(product) : width == 16 ? (left & 0xffff0000) | low : low;
            const u32 expected_dx = width == 8 ? old_dx : width == 16 ? (old_dx & 0xffff0000) | high : high;
            u32 actual[3]{};
            std::memcpy(actual, b.ram_data() + 0x310000, sizeof actual);
            ++t.checks;
            if (b.refusal.valid || actual[0] != expected_ax || actual[2] != expected_dx ||
                (actual[1] & 0x8d5) != ((flags | (overflow ? 0x801 : 0)) & 0x8d5)) {
                ++t.failures;
                return 1;
            }
        }
        if (t.native && cpu.native_debug().entries_native == before) {
            ++t.failures;
            return 1;
        }
    }
    return 0;
}
#include "xbox_pic_tests.inc"
#include "xbox_irq_route_tests.inc"
#include "xbox_acpi_tests.inc"
#include "xbox_eeprom_tests.inc"
#include "xbox_titles_tests.inc"
#include "xbox_ata_tests.inc"
#include "xbox_apu_tests.inc"
#include "xbox_dsp_jit_tests.inc"
#include "xbox_aci_tests.inc"
#include "xbox_pit_tests.inc"
#include "xbox_rtc_tests.inc"
#include "xbox_idiv_tests.inc"
#include "xbox_fpe_tests.inc"
#include "xbox_mtrr_tests.inc"
#include "xbox_pse_tests.inc"
#include "xbox_bar1_tests.inc"
#include "xbox_cpl0_tests.inc"
i32 dsp_rom_probe(std::span<const u8> image) {
    DSP56300::core dsp{DSP56300::kind::encoder};
    if (!dsp.load_encoder_rom(image) || !dsp.write_reset(3)) return 2;
    constexpr u64 limit = 10'000'000;
    bool injected_frame = false;
    while (dsp.cpu.instructions < limit && !dsp.dma.pending && dsp.cpu.stopped == DSP56300::core::fault::none) {
        if (dsp.cpu.frame_wait) {
            if (injected_frame) break;
            dsp.cpu.peripheral_status |= 2;
            dsp.cpu.frame_wait = false;
            injected_frame = true;
        }
        dsp.execute_one();
    }
    u32 opcode{};
    dsp.read_program(dsp.cpu.pc, opcode);
    std::printf("EP ROM probe instructions=%llu PC=%06x opcode=%06x fault=%u word=%06x frame-wait=%u injected-frame=%u dma-pending=%u\n",
        static_cast<unsigned long long>(dsp.cpu.instructions), dsp.cpu.pc, opcode,
        static_cast<u32>(dsp.cpu.stopped), dsp.cpu.fault_word, dsp.cpu.frame_wait, injected_frame, dsp.dma.pending);
    return dsp.cpu.stopped == DSP56300::core::fault::none ? 0 : 1;
}

constexpr u64 tsc_test_loop_cycles = 3186;
// The Xbox's TSC counts its CPU's cycles.
struct tsc_context { XBOX::core *board; };
i32 tsc_payload(void *p) {
    auto &b = *static_cast<tsc_context *>(p)->board;
    for (u32 pass = 0; pass < 3; ++pass) {
        b.cpu.regs.EIP = 0x10000;
        b.cpu.native_mask_refresh();
        b.run_cycles(10'000'000);
        if (b.refusal.valid) return 1;
    }
    return 0;
}

i32 tsc_test(bool native) {
    system_config config{};
    config.pc_execution.native = native;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    auto b = test_board(config);
    std::vector<u8> flash(256 * 1024, 0xff);
    if (!b->load_firmware(flash, test_rom()) || !b->install_aperture() || !el1::install_pc_memory()) return 3;
    const auto put = [&](u32 a, u32 v) { std::memcpy(b->ram_data() + a, &v, 4); };
    put(0x1000, 0x2007);
    for (u32 n = 0; n < 1024; ++n) put(0x2000 + n * 4, (n << 12) | 7);
    const u8 code[] = {
        0x0f, 0x31, 0xa3, 0x00, 0x00, 0x0a, 0x00, 0x89, 0x15, 0x04, 0x00, 0x0a, 0x00, // rdtsc; mov [a0000h],eax/edx
        0xb9, 0xe8, 0x03, 0x00, 0x00, 0x49, 0x75, 0xfd, // mov ecx,1000; dec ecx; jnz
        0x0f, 0x31, 0xa3, 0x08, 0x00, 0x0a, 0x00, 0x89, 0x15, 0x0c, 0x00, 0x0a, 0x00, // rdtsc; mov [a0008h],eax/edx
        0xeb, 0xfe};
    std::memcpy(b->ram_data() + 0x10000, code, sizeof code);
    auto &cpu = b->cpu;
    cpu.regs = X86::REGS{};
    cpu.regs.CR0 = 0x80000001;
    cpu.regs.CR3 = 0x1000;
    cpu.regs.CR4 = 0x600;
    cpu.regs.EIP = 0x10000;
    cpu.regs.CS = 0x1b;
    cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = 0x23;
    cpu.regs.ESP = 0x80000;
    for (auto &d : cpu.segd) {
        d.base = 0;
        d.limit = 0xffffffff;
        d.db = d.wr = d.valid = d.flat = d.flat_write = true;
        d.pl = 3;
    }
    cpu.native_mask_refresh();
    X86::host_mmu::flush();
    tsc_context t{b.get()};
    const i32 status = el1::enter(tsc_payload, &t);
    u64 first{}, second{};
    std::memcpy(&first, b->ram_data() + 0xa0000, 8);
    std::memcpy(&second, b->ram_data() + 0xa0008, 8);
    const u64 delta = second - first;
    const auto entries = cpu.native_debug().entries_native;
    const bool shutdown = el1::shutdown();
    el1::remove_pc_memory();
    const bool good = !status && shutdown && delta == tsc_test_loop_cycles && (!native || entries);
    std::printf("Xbox TSC jit-enabled=%u delta=%llu (want %llu) native-entries=%llu %s\n", native,
                static_cast<unsigned long long>(delta), static_cast<unsigned long long>(tsc_test_loop_cycles),
                static_cast<unsigned long long>(entries), good ? "PASS" : "FAIL");
    return good ? 0 : 1;
}

constexpr u64 io_clock_test_due = 110026;
i32 io_clock_test(bool native) {
    system_config config{};
    config.pc_execution.native = native;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    auto b = test_board(config);
    std::vector<u8> flash(256 * 1024, 0xff);
    if (!b->load_firmware(flash, test_rom()) || !b->install_aperture() || !el1::install_pc_memory()) return 3;
    const auto put = [&](u32 a, u32 v) { std::memcpy(b->ram_data() + a, &v, 4); };
    put(0x1000, 0x2007);
    for (u32 n = 0; n < 1024; ++n) put(0x2000 + n * 4, (n << 12) | 7);
    b->write_io(0xcf8, 0x80000914, 4); b->write_io(0xcfc, 0xc001, 4); // the SMBus I/O BAR at C000h
    b->write_io(0xcf8, 0x80000904, 4);
    b->write_io(0xcfc, 1, 4);
    const u8 code[] = {
        0x66, 0xba, 0x04, 0xc0, 0xb0, 0xcc, 0xee, // address CCh (no slave answers)
        0x0f, 0xaf, 0xc3, 0x0f, 0xaf, 0xc3, 0x0f, 0xaf, 0xc3, // imul eax,ebx x6
        0x0f, 0xaf, 0xc3, 0x0f, 0xaf, 0xc3, 0x0f, 0xaf, 0xc3,
        0x66, 0xba, 0x02, 0xc0, 0xb0, 0x08, 0xee, // start a quick transaction
        0xeb, 0xfe};
    std::memcpy(b->ram_data() + 0x10000, code, sizeof code);
    auto &cpu = b->cpu;
    cpu.regs = X86::REGS{};
    cpu.regs.CR0 = 0x80000001;
    cpu.regs.CR3 = 0x1000;
    cpu.regs.CR4 = 0x600;
    cpu.regs.EIP = 0x10000;
    cpu.regs.CS = 0x1b;
    cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = 0x23;
    cpu.regs.ESP = 0x80000;
    cpu.regs.F.IOPL = 3; // port I/O at CPL 3
    for (auto &d : cpu.segd) {
        d.base = 0;
        d.limit = 0xffffffff;
        d.db = d.wr = d.valid = d.flat = d.flat_write = true;
        d.pl = 3;
    }
    cpu.native_mask_refresh();
    X86::host_mmu::flush();
    tsc_context t{b.get()};
    const i32 status = el1::enter(+[](void *p) {
        auto &board=*static_cast<tsc_context *>(p)->board;
        board.run_cycles(10'000'000);
        return board.refusal.valid?1:0;
    }, &t);
    const u64 due = b->smbus.io.due, transactions = b->smbus.io.transactions;
    const auto entries = cpu.native_debug().entries_native;
    const bool shutdown = el1::shutdown();
    el1::remove_pc_memory();
    const bool good = !status && shutdown && transactions == 1 && due == io_clock_test_due && (!native || entries);
    std::printf("Xbox I/O clock jit-enabled=%u due=%llu (want %llu) transactions=%llu native-entries=%llu %s\n",
                native, static_cast<unsigned long long>(due), static_cast<unsigned long long>(io_clock_test_due),
                static_cast<unsigned long long>(transactions), static_cast<unsigned long long>(entries), good ? "PASS" : "FAIL");
    return good ? 0 : 1;
}

struct device_write_context { XBOX::core *board; u32 first[2]{}, second[2]{}; u8 watchers[2]{}; };
i32 device_write_payload(void *p) {
    auto &t = *static_cast<device_write_context *>(p);
    auto &b = *t.board;
    const auto get = [&](u32 a) {
        u32 v;
        std::memcpy(&v, b.ram_data() + a, 4);
        return v;
    };
    b.run_cycles(100'000);
    t.first[0] = get(0x50000);
    t.first[1] = get(0x50004);
    t.watchers[0] = b.ram_watchers(0x20000, 11);
    t.watchers[1] = b.ram_watchers(0x2000 + 0x40 * 4, 4);
    const u8 function[] = {0xc7, 0x05, 0x04, 0x00, 0x05, 0x00, 0x02, 0, 0, 0, 0xc3}; // mov dword [50004h],2; ret
    const u32 pte = 0x31007;
    b.device_write(0x20000, function, sizeof function);
    b.device_write(0x2000 + 0x40 * 4, &pte, 4);
    b.cpu.regs.EIP = 0x10000;
    b.run_cycles(100'000);
    t.second[0] = get(0x50000);
    t.second[1] = get(0x50004);
    return b.refusal.valid ? 1 : 0;
}

i32 device_write_test(bool native) {
    system_config config{};
    config.pc_execution.native = native;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    auto b = test_board(config);
    std::vector<u8> flash(256 * 1024, 0xff);
    if (!b->load_firmware(flash, test_rom()) || !b->install_aperture() || !el1::install_pc_memory()) return 3;
    const auto put = [&](u32 a, u32 v) { std::memcpy(b->ram_data() + a, &v, 4); };
    put(0x1000, 0x2007);
    for (u32 n = 0; n < 1024; ++n) put(0x2000 + n * 4, (n << 12) | 7);
    put(0x2000 + 0x40 * 4, 0x30007); // linear 40000h: physical 30000h
    put(0x30000, 0x11111111);
    put(0x31000, 0x22222222);
    u8 code[] = {
        0x0f, 0x20, 0xd8, 0x0f, 0x22, 0xd8, // mov eax,cr3; mov cr3,eax
        0xa1, 0x00, 0x00, 0x04, 0x00, // mov eax,[40000h]
        0xa3, 0x00, 0x00, 0x05, 0x00, // mov [50000h],eax
        0xe8, 0, 0, 0, 0, // call 20000h
        0xeb, 0xfe}; // jmp $
    const u32 call = 0x20000 - (0x10000 + 21);
    std::memcpy(code + 17, &call, 4);
    std::memcpy(b->ram_data() + 0x10000, code, sizeof code);
    const u8 function[] = {0xc7, 0x05, 0x04, 0x00, 0x05, 0x00, 0x01, 0, 0, 0, 0xc3}; // mov dword [50004h],1; ret
    std::memcpy(b->ram_data() + 0x20000, function, sizeof function);
    auto &cpu = b->cpu;
    cpu.regs = X86::REGS{};
    cpu.regs.CR0 = 0x80000001;
    cpu.regs.CR3 = 0x1000;
    cpu.regs.CR4 = 0x600;
    cpu.regs.EIP = 0x10000;
    cpu.regs.CS = 8;
    cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = 0x10;
    cpu.regs.ESP = 0x80000;
    for (auto &d : cpu.segd) {
        d.base = 0;
        d.limit = 0xffffffff;
        d.db = d.wr = d.valid = d.flat = d.flat_write = true;
        d.pl = 0;
    }
    cpu.native_mask_refresh();
    X86::host_mmu::flush();
    device_write_context t{b.get()};
    const i32 status = el1::enter(device_write_payload, &t);
    const auto entries = cpu.native_debug().entries_native;
    const bool shutdown = el1::shutdown();
    el1::remove_pc_memory();
    const bool watched = (t.watchers[0] & X86::host_mmu::watch_code) && (t.watchers[1] & X86::host_mmu::watch_table);
    const bool good = !status && shutdown && watched && t.first[0] == 0x11111111 && t.first[1] == 1 &&
                    t.second[0] == 0x22222222 && t.second[1] == 2 && (!native || entries);
    std::printf("Xbox device write jit-enabled=%u watched=%x/%x first=%08x/%u second=%08x/%u native-entries=%llu %s\n",
                native, t.watchers[0], t.watchers[1], t.first[0], t.first[1], t.second[0], t.second[1],
                static_cast<unsigned long long>(entries), good ? "PASS" : "FAIL");
    return good ? 0 : 1;
}

// PTIMER counts at 233 MHz from bit 5 on: the loop's own cycles, and 70 counts for each read's 300 ns on the bus (xbox_bus.cpp).
constexpr u32 mmio_clock_read = 70 << 5;
constexpr u32 mmio_clock_test_times[3] = {0xc0 + mmio_clock_read, 0x1a0 + 2 * mmio_clock_read, 0x2a0 + 3 * mmio_clock_read};
i32 mmio_clock_test(bool native) {
    system_config config{};
    config.pc_execution.native = native;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    auto b = test_board(config);
    std::vector<u8> flash(256 * 1024, 0xff);
    if (!b->load_firmware(flash, test_rom()) || !b->install_aperture() || !el1::install_pc_memory()) return 3;
    const auto put = [&](u32 a, u32 v) { std::memcpy(b->ram_data() + a, &v, 4); };
    put(0x1000, 0x2007);
    put(0x1000 + (0xfd000000u >> 22) * 4, 0x3007);
    for (u32 n = 0; n < 1024; ++n) {
        put(0x2000 + n * 4, (n << 12) | 7);
        put(0x3000 + n * 4, (0xfd000000u + (n << 12)) | 7);
    }
    const auto pci = [&](u32 offset, u32 data) {
        b->write_io(0xcf8, 0x80000000 | offset, 4);
        b->write_io(0xcfc, data, 4);
    };
    const auto gpu = [&](u32 offset, u32 data) { b->write_memory(0xfd000000 + offset, data, 4); };
    pci(0xf018, 0x10100); pci(0xf020, 0xfdf0fd00); pci(0x10010, 0xfd000000); // the NV2A's registers at FD000000h
    pci(0xf004, 2);
    pci(0x10004, 2);
    pci(0x868, 5u << 16);
    gpu(0x680500, 0x11c01); gpu(0x68050c, 0x400); gpu(0x9200, 1); gpu(0x9210, 1); // PTIMER at its 233 MHz source
    std::vector<u8> code = {0xb9, 0x03, 0x00, 0x00, 0x00, 0xbf, 0x00, 0x00, 0x0a, 0x00, 0xeb, 0x00}; // mov ecx,3; mov edi,A0000h; jmp
    const size_t loop = code.size();
    for (i32 n = 0; n < 16; ++n) code.insert(code.end(), {0x0f, 0xaf, 0xc3}); // imul eax,ebx
    code.insert(code.end(), {0xa1, 0x00, 0x94, 0x00, 0xfd, 0x89, 0x07, 0x83, 0xc7, 0x04, 0x49, 0x75}); // mov eax,[FD009400h];
    code.push_back(static_cast<u8>(loop - (code.size() + 1))); // mov [edi],eax; add edi,4;
    code.insert(code.end(), {0xeb, 0xfe}); // dec ecx; jnz; jmp $
    std::memcpy(b->ram_data() + 0x10000, code.data(), code.size());
    auto &cpu = b->cpu;
    cpu.regs = X86::REGS{};
    cpu.regs.CR0 = 0x80000001;
    cpu.regs.CR3 = 0x1000;
    cpu.regs.CR4 = 0x600;
    cpu.regs.EIP = 0x10000;
    cpu.regs.CS = 0x1b;
    cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = 0x23;
    cpu.regs.ESP = 0x80000;
    for (auto &d : cpu.segd) {
        d.base = 0;
        d.limit = 0xffffffff;
        d.db = d.wr = d.valid = d.flat = d.flat_write = true;
        d.pl = 3;
    }
    cpu.native_mask_refresh();
    X86::host_mmu::flush();
    tsc_context t{b.get()};
    const i32 status = el1::enter(+[](void *p) {
        auto &board=*static_cast<tsc_context *>(p)->board;
        board.run_cycles(10'000'000);
        return board.refusal.valid?1:0;
    }, &t);
    u32 times[3];
    std::memcpy(times, b->ram_data() + 0xa0000, sizeof times);
    const auto entries = cpu.native_debug().entries_native;
    const bool shutdown = el1::shutdown();
    el1::remove_pc_memory();
    const bool good = !status && shutdown && !std::memcmp(times, mmio_clock_test_times, sizeof times) &&
                    (!native || entries);
    std::printf("Xbox MMIO clock jit-enabled=%u PTIMER %08x %08x %08x (want %08x %08x %08x) native-entries=%llu %s\n",
                native, times[0], times[1], times[2], mmio_clock_test_times[0], mmio_clock_test_times[1],
                mmio_clock_test_times[2], static_cast<unsigned long long>(entries), good ? "PASS" : "FAIL");
    return good ? 0 : 1;
}

// The Xbox kernel's boot-time code segment ends at BFFFFFFFh.
constexpr u32 rep_map_test_tsc = 100;
i32 rep_map_test(bool native) {
    system_config config{};
    config.pc_execution.native = native;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    auto b = test_board(config);
    std::vector<u8> flash(256 * 1024, 0xff);
    if (!b->load_firmware(flash, test_rom()) || !b->install_aperture() || !el1::install_pc_memory()) return 3;
    const auto put = [&](u32 a, u32 v) { std::memcpy(b->ram_data() + a, &v, 4); };
    put(0x1000, 0x2007);
    for (u32 n = 0; n < 1024; ++n) put(0x2000 + n * 4, (n << 12) | 7);
    for (u32 n = 0; n < 64; ++n) put(0x200000 + n * 4, 0x51000000u + n);
    const u8 code[]{0xbe, 0, 0, 0x20, 0, 0xbf, 0x04, 0x0f, 0x30, 0, 0xb9, 0x40, 0, 0, 0, // esi=200000h; edi=300F04h; ecx=64
        0x0f, 0x31, 0x89, 0xc3, 0xf3, 0xa5, 0x0f, 0x31, 0x29, 0xd8, // rdtsc; mov ebx,eax; rep movsd; rdtsc; sub eax,ebx
        0xa3, 0, 0, 0x31, 0, 0xeb, 0xfe}; // mov [310000h],eax; jmp $
    std::memcpy(b->ram_data() + 0x10000, code, sizeof code);
    auto &cpu = b->cpu;
    cpu.regs = X86::REGS{};
    cpu.regs.CR0 = 0x80000001;
    cpu.regs.CR3 = 0x1000;
    cpu.regs.CR4 = 0x600;
    cpu.regs.EIP = 0x10000;
    cpu.regs.CS = 8;
    cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = 0x10;
    cpu.regs.ESP = 0x80000;
    for (auto &d : cpu.segd) {
        d.base = 0;
        d.limit = 0xffffffff;
        d.db = d.wr = d.valid = d.flat = d.flat_write = true;
        d.pl = 0;
    }
    cpu.segd[X86::SEG_CS].limit = 0xbfffffff;
    cpu.segd[X86::SEG_CS].flat = cpu.segd[X86::SEG_CS].flat_write = false;
    cpu.native_mask_refresh();
    X86::host_mmu::flush();
    tsc_context t{b.get()};
    const i32 status = el1::enter(+[](void *p) {
        auto &board=*static_cast<tsc_context *>(p)->board;
        board.run_cycles(10'000'000);
        return board.refusal.valid?1:0;
    }, &t);
    u32 tsc;
    std::memcpy(&tsc, b->ram_data() + 0x310000, 4);
    const bool copied = !std::memcmp(b->ram_data() + 0x300f04, b->ram_data() + 0x200000, 256);
    const auto entries = cpu.native_debug().entries_native;
    const bool shutdown = el1::shutdown();
    el1::remove_pc_memory();
    const bool good = !status && shutdown && copied && tsc == rep_map_test_tsc && (!native || entries);
    std::printf("Xbox REP mapping retry jit-enabled=%u TSC across the copy=%u (want %u) copied=%u native-entries=%llu %s\n",
                native, tsc, rep_map_test_tsc, copied, static_cast<unsigned long long>(entries), good ? "PASS" : "FAIL");
    return good ? 0 : 1;
}

constexpr u32 deadline_test_ecx = 0x39917;
i32 deadline_test(bool native) {
    system_config config{};
    config.pc_execution.native = native;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    auto b = test_board(config);
    std::vector<u8> flash(256 * 1024, 0xff);
    if (!b->load_firmware(flash, test_rom()) || !b->install_aperture() || !el1::install_pc_memory()) return 3;
    const auto put = [&](u32 a, u32 v) { std::memcpy(b->ram_data() + a, &v, 4); };
    put(0x1000, 0x2007);
    put(0x1000 + (0xfd000000u >> 22) * 4, 0x3007);
    for (u32 n = 0; n < 1024; ++n) {
        put(0x2000 + n * 4, (n << 12) | 7);
        put(0x3000 + n * 4, (0xfd000000u + (n << 12)) | 7);
    }
    const auto pci = [&](u32 offset, u32 data) {
        b->write_io(0xcf8, 0x80000000 | offset, 4);
        b->write_io(0xcfc, data, 4);
    };
    const auto gpu = [&](u32 offset, u32 data) { b->write_memory(0xfd000000 + offset, data, 4); };
    pci(0xf018, 0x10100); pci(0xf020, 0xfdf0fd00); pci(0x10010, 0xfd000000); // the NV2A's registers at FD000000h
    pci(0xf004, 2); pci(0x10004, 2); pci(0x868, 5u << 16); // its interrupt on IRQ5
    gpu(0x680500, 0x11c01); gpu(0x68050c, 0x400); gpu(0x9200, 1); gpu(0x9210, 1); // PTIMER at its 233 MHz source
    gpu(0x9140, 1); gpu(0x140, 1); // the alarm interrupts
    const u64 descriptors[]{0, 0x00cf9a000000ffffull, 0x00cf92000000ffffull};
    std::memcpy(b->ram_data() + 0x4000, descriptors, sizeof descriptors);
    const u64 gate = 0x00008e0000006000ull | (static_cast<u64>(8) << 16); // vector 35h: the handler at 6000h, ring 0
    std::memcpy(b->ram_data() + 0x5000 + 0x35 * 8, &gate, 8);
    const u8 handler[]{0x89, 0x0d, 0, 0, 0x31, 0, // mov [310000h],ecx
        0xc7, 0x05, 0, 0x91, 0, 0xfd, 1, 0, 0, 0, // acknowledge the alarm
        0x50, 0xb0, 0x20, 0xe6, 0x20, 0x58, 0xcf}; // push eax; EOI; pop eax; iret
    std::memcpy(b->ram_data() + 0x6000, handler, sizeof handler);
    const u8 code[]{0xbe, 0xe0, 0xff, 0xff, 0xff, 0xbd, 0x10, 0, 0, 0, 0xbb, 2, 0, 0, 0, // esi=far alarm; ebp=16; ebx=2
        0x89, 0x35, 0x20, 0x94, 0, 0xfd, // L: mov [FD009420h],esi
        0x31, 0xc0, 0xbf, 0, 0, 0x10, 0, 0x89, 0xe9, 0xf3, 0xab, // eax=0; edi=100000h; ecx=ebp; rep stosd
        0xbe, 0x00, 0x4e, 0x04, 0, 0xbd, 0, 0, 4, 0, // esi=44E00h (38 us in); ebp=40000h
        0x4b, 0x75, 0xe2, // dec ebx; jnz L
        0x89, 0x0d, 4, 0, 0x31, 0, 0xeb, 0xfe}; // mov [310004h],ecx; jmp $
    std::memcpy(b->ram_data() + 0x10000, code, sizeof code);
    put(0x310000, 0xffffffff);
    put(0x310004, 0xffffffff);
    std::memset(b->ram_data() + 0x100000, 0xff, 0x100000);
    for (u16 port : {0x20, 0xa0}) {
        b->write_io(port, 0x11, 1);
        b->write_io(port + 1, port == 0x20 ? 0x30 : 0x38, 1);
        b->write_io(port + 1, port == 0x20 ? 4 : 2, 1);
        b->write_io(port + 1, 1, 1);
        b->write_io(port + 1, port == 0x20 ? 0xdf : 0xff, 1); // IRQ5 alone
    }
    b->write_io(0x70, 11, 1); b->write_io(0x71, 2, 1); // RTC sources masked
    auto &cpu = b->cpu;
    cpu.regs = X86::REGS{};
    cpu.regs.CR0 = 0x80000001;
    cpu.regs.CR3 = 0x1000;
    cpu.regs.CR4 = 0x600;
    cpu.regs.GDTR.base = 0x4000;
    cpu.regs.GDTR.limit = 0x17;
    cpu.regs.IDTR.base = 0x5000;
    cpu.regs.IDTR.limit = 0x1ff;
    cpu.regs.EIP = 0x10000;
    cpu.regs.CS = 8;
    cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = 0x10;
    cpu.regs.ESP = 0x80000;
    cpu.regs.F.IF = 1;
    for (auto &d : cpu.segd) {
        d.base = 0;
        d.limit = 0xffffffff;
        d.db = d.wr = d.valid = d.flat = d.flat_write = true;
        d.pl = 0;
    }
    cpu.native_mask_refresh();
    X86::host_mmu::flush();
    tsc_context t{b.get()};
    const i32 status = el1::enter(+[](void *p) {
        auto &board=*static_cast<tsc_context *>(p)->board;
        board.run_cycles(100'000'000);
        return board.refusal.valid?1:0;
    }, &t);
    u32 counts[2];
    std::memcpy(counts, b->ram_data() + 0x310000, sizeof counts);
    u32 filled = 0;
    for (u32 n = 0; n < 0x100000; n += 4) filled += !std::memcmp(b->ram_data() + 0x100000 + n, "\0\0\0", 4);
    const auto entries = cpu.native_debug().entries_native;
    const bool shutdown = el1::shutdown();
    el1::remove_pc_memory();
    const bool good = !status && shutdown && counts[0] == deadline_test_ecx && counts[1] == 0 && filled == 0x40000 &&
                    (!native || entries);
    std::printf("Xbox mid-slice deadline jit-enabled=%u ECX at IRQ5=%x (want %x) after=%x filled=%x native-entries=%llu %s\n",
                native, counts[0], deadline_test_ecx, counts[1], filled, static_cast<unsigned long long>(entries), good ? "PASS" : "FAIL");
    return good ? 0 : 1;
}

i32 aperture_test(bool native, bool imul = false, bool smbus = false, bool idiv = false, bool mtrr = false, bool pse = false, bool pic = false, bool rtc = false, bool pit = false, bool bar1 = false, bool cpl0 = false, bool ata = false, bool fpe = false) {
    system_config config{};
    config.pc_execution.hot_threshold = 0;
#if defined(PC_CI_RUNTIME_PROFILES)
    config.pc_execution.profiles.division = idiv;
#endif
    auto b = test_board(config);
    b->cpu.set_native_enabled(false);
    b->cpu.set_native_async(false);
    std::vector<u8> flash(256 * 1024, 0xff);
    if (!b->load_firmware(flash, test_rom()) || !b->install_aperture() || !el1::install_pc_memory()) return 3;
    const auto put = [&](u32 a, u32 v) { std::memcpy(b->ram_data() + a, &v, 4); };
    put(0x1000, 0x2007);
    for (u32 n = 0; n < 1024; ++n) put(0x2000 + n * 4, (n << 12) | 7);
    // This is ordinary Xbox RAM, including the range occupied by VGA on a PC.
    const u8 code[] = {0xb9, 0x10, 0x27, 0, 0, 0x31, 0xc0, 0x83, 0xc0, 1,
        0xa3, 0, 0, 0x0a, 0, 0x49, 0x75, 0xf5, 0xa3, 0, 0, 0x11, 0, 0xeb, 0xfe};
    std::memcpy(b->ram_data() + 0x10000, code, sizeof code);
    if (imul) for (u32 form = 0; form < 3; ++form) for (bool word : {false, true}) for (bool memory : {false, true}) {
        std::vector<u8> code{0x89, 0xf0}; // reset EAX from ESI without changing flags
        const auto imm = [&](u32 v, u32 bytes = 4) {for (u32 n=0;n<bytes;++n)code.push_back(v>>(n*8)); };
        if (word) code.push_back(0x66);
        if (!form) {
            code.push_back(0x0f);
            code.push_back(0xaf);
        } else code.push_back(form == 1 ? 0x69 : 0x6b);
        code.push_back(memory ? 5 : 0xc3);
        if (memory) imm(0x300000);
        if (form) imm(0xffffffff, form == 2 ? 1 : word ? 2 : 4);
        code.insert(code.end(), {0xa3});
        imm(0x310000);
        code.insert(code.end(), {0x9c, 0x5a, 0x89, 0x15});
        imm(0x310004);
        code.push_back(0xe9);
        imm(-static_cast<i32>(code.size() + 4));
        std::memcpy(b->ram_data() + 0x14000 + (form * 4 + word * 2 + memory) * 256, code.data(), code.size());
    }
    if (imul) for (u32 size = 0; size < 3; ++size) for (bool sign : {false, true}) for (bool memory : {false, true}) {
        std::vector<u8> code{0x89, 0xf0, 0x89, 0xfa}; // EAX=ESI; EDX=EDI; flags unchanged
        const auto imm = [&](u32 v) {for (u32 n=0;n<4;++n)code.push_back(v>>(n*8)); };
        if (size == 1) code.push_back(0x66);
        code.push_back(size ? 0xf7 : 0xf6);
        code.push_back((sign ? 5 : 4) * 8 + (memory ? 5 : 0xc3));
        if (memory) imm(0x300000);
        code.push_back(0xa3);
        imm(0x310000);
        code.insert(code.end(), {0x89, 0x15});
        imm(0x310008);
        code.insert(code.end(), {0x9c, 0x5a, 0x89, 0x15});
        imm(0x310004);
        code.push_back(0xe9);
        imm(-static_cast<i32>(code.size() + 4));
        std::memcpy(b->ram_data() + 0x16000 + (size * 4 + sign * 2 + memory) * 256, code.data(), code.size());
    }
    if (idiv) prepare_idiv(*b);
    if (fpe) prepare_fpe(*b);
    if (mtrr) prepare_mtrr(*b);
    if (pse) prepare_pse(*b);
    if (pic) prepare_pic(*b);
    if (rtc) prepare_rtc(*b);
    if (pit) prepare_pit(*b);
    if (bar1) prepare_bar1(*b);
    if (cpl0) prepare_cpl0(*b);
    if (ata) prepare_ata_cpu(*b);
    auto &cpu = b->cpu;
    cpu.regs = X86::REGS{};
    cpu.regs.CR0 = 0x80000001;
    cpu.regs.CR3 = 0x1000;
    cpu.regs.CR4 = 0x600;
    cpu.regs.EIP = 0x10000;
    cpu.regs.CS = 0x1b;
    cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = 0x23;
    cpu.regs.ESP = 0x80000;
    for (auto &d : cpu.segd) {
        d.base = 0;
        d.limit = 0xffffffff;
        d.db = d.wr = d.valid = d.flat = d.flat_write = true;
        d.pl = 3;
    }
    if (idiv || fpe) {
        cpu.regs.GDTR.base = 0x4000;
        cpu.regs.GDTR.limit = 0x27;
        cpu.regs.IDTR.base = 0x5000;
        cpu.regs.IDTR.limit = fpe ? 20 * 8 - 1 : 7;
    }
    cpu.native_mask_refresh();
    X86::host_mmu::flush();
    if (ata) {
        ata_cpu_context t{b.get(), native};
        const i32 status = el1::enter(ata_cpu_payload, &t);
        std::printf("Xbox ATA CPU jit-enabled=%u checks=%u failures=%u\n", native, t.checks, t.failures);
        const bool shutdown = el1::shutdown();
        el1::remove_pc_memory();
        return status || !shutdown || t.failures ? 1 : 0;
    }
    if (cpl0) {
        cpl0_context t{b.get(), native};
        const i32 status = el1::enter(cpl0_payload, &t);
        std::printf("Xbox CPL0 jit-enabled=%u checks=%u failures=%u\n", native, t.checks, t.failures);
        const bool shutdown = el1::shutdown();
        el1::remove_pc_memory();
        return status || !shutdown || t.failures ? 1 : 0;
    }
    if (bar1) {
        bar1_context t{b.get(), native};
        const i32 status = el1::enter(bar1_payload, &t);
        std::printf("Xbox BAR1 jit-enabled=%u checks=%u failures=%u\n", native, t.checks, t.failures);
        const bool shutdown = el1::shutdown();
        el1::remove_pc_memory();
        return status || !shutdown || t.failures ? 1 : 0;
    }
    if (pit) {
        pit_context t{b.get(), native};
        const i32 status = el1::enter(pit_payload, &t);
        std::printf("Xbox PIT CPU jit-enabled=%u checks=%u failures=%u\n", native, t.checks, t.failures);
        const bool shutdown = el1::shutdown();
        el1::remove_pc_memory();
        return status || !shutdown || t.failures ? 1 : 0;
    }
    if (rtc) {
        rtc_context t{b.get(), native};
        const i32 status = el1::enter(rtc_payload, &t);
        std::printf("Xbox RTC CPU jit-enabled=%u checks=%u failures=%u\n", native, t.checks, t.failures);
        const bool shutdown = el1::shutdown();
        el1::remove_pc_memory();
        return status || !shutdown || t.failures ? 1 : 0;
    }
    if (pic) {
        pic_context t{b.get(), native};
        const i32 status = el1::enter(pic_payload, &t);
        std::printf("Xbox PIC CPU jit-enabled=%u checks=%u failures=%u\n", native, t.checks, t.failures);
        const bool shutdown = el1::shutdown();
        el1::remove_pc_memory();
        return status || !shutdown || t.failures ? 1 : 0;
    }
    if (fpe) {
        fpe_context t{b.get(), native};
        const i32 status = el1::enter(fpe_payload, &t);
        std::printf("Xbox FPE native=%u checks=%u failures=%u\n", native, t.checks, t.failures);
        const bool shutdown = el1::shutdown();
        el1::remove_pc_memory();
        return status || !shutdown || t.failures ? 1 : 0;
    }
    if (idiv) {
        idiv_context t{b.get(), native};
        const i32 status = el1::enter(idiv_payload, &t);
        std::printf("Xbox IDIV native=%u checks=%u failures=%u\n", native, t.checks, t.failures);
        const bool shutdown = el1::shutdown();
        el1::remove_pc_memory();
        return status || !shutdown || t.failures ? 1 : 0;
    }
    if (pse) {
        pse_context t{b.get(), native};
        const i32 status = el1::enter(pse_payload, &t);
        std::printf("Xbox PSE jit-enabled=%u checks=%u failures=%u\n", native, t.checks, t.failures);
        const bool shutdown = el1::shutdown();
        el1::remove_pc_memory();
        return status || !shutdown || t.failures ? 1 : 0;
    }
    if (mtrr) {
        mtrr_context t{b.get(), native};
        const i32 status = el1::enter(mtrr_payload, &t);
        std::printf("Xbox MTRR/PAT/APIC jit-enabled=%u checks=%u failures=%u (MSRs use CI)\n", native, t.checks, t.failures);
        const bool shutdown = el1::shutdown();
        el1::remove_pc_memory();
        return status || !shutdown || t.failures ? 1 : 0;
    }
    if (imul) {
        imul_context t{b.get(), native};
        const i32 status = el1::enter(imul_payload, &t);
        std::printf("Xbox IMUL native=%u checks=%u failures=%u\n", native, t.checks, t.failures);
        const bool shutdown = el1::shutdown();
        el1::remove_pc_memory();
        return status || !shutdown || t.failures ? 1 : 0;
    }
    if (smbus) {
        b->write_io(0xcf8, 0x80000914, 4);
        b->write_io(0xcfc, 0xc001, 4);
        b->write_io(0xcf8, 0x80000904, 4);
        b->write_io(0xcfc, 1, 4);
        b->write_io(0xc004, 0xcc, 1); b->write_io(0xc002, 8, 1); // quick cycle to absent slave
    }
    context c{b.get(), smbus ? 20'000'000ull : 8'000'000ull, false, native};
    i32 status = el1::enter(payload, &c);
    u32 first_low{}, first_high{};
    std::memcpy(&first_low, b->ram_data() + 0xa0000, 4);
    std::memcpy(&first_high, b->ram_data() + 0x110000, 4);
    const bool first_good = !status && !b->refusal.valid && first_low == 10000 && first_high == 10000;
    if (first_good) {
        cpu.regs.EIP = 0x10000;
        status = el1::enter(payload, &c);
    }
    const auto debug = cpu.native_debug();
    u32 low{}, high{};
    std::memcpy(&low, b->ram_data() + 0xa0000, 4);
    std::memcpy(&high, b->ram_data() + 0x110000, 4);
    const auto *flags = X86::host_mmu::mapping_flags();
    bool good = first_good && !status && !b->refusal.valid && low == 10000 && high == 10000 &&
        (flags[0xa0] & 2) && (flags[0x110] & 2) && (!native || debug.entries_native > 0) &&
        (!smbus || (!b->smbus.io.pending && b->smbus.io.status == 4 && b->smbus.io.transactions == 1 &&
                    b->smbus.io.completed_at >= b->smbus.io.due && b->smbus.io.completed_at - b->smbus.io.due < 5000));
    if (smbus) std::printf("Xbox non-polling SMBus native=%u transactions=%llu status=%02x pending=%u %s\n",
        native, static_cast<unsigned long long>(b->smbus.io.transactions), b->smbus.io.status, b->smbus.io.pending, good ? "PASS" : "FAIL");
    std::printf("Xbox aperture native=%u low=%u high=%u write-aliases=%u/%u native-entries=%llu %s\n",
        native, low, high, flags[0xa0], flags[0x110], static_cast<unsigned long long>(debug.entries_native), good ? "PASS" : "FAIL");
    if (smbus && good) {
        b->smbus.smc.ram_report_submitted = b->smbus.smc.ram_report_passed = true;
        b->advance_devices(b->master_cycles);
        const u64 due = b->smbus.smc.challenge_due = b->master_cycles + 10'000;
        c.budget = 100'000;
        const i32 timeout_status = el1::enter(payload, &c);
        good = !timeout_status && b->refusal.valid && b->refusal.kind == XBOX::access_kind::smc_boot &&
            b->smbus.smc.boot == XBOX::SMC::core::boot_state::timed_out &&
            b->master_cycles >= due && b->master_cycles - due < 5000;
        std::printf("Xbox non-polling SMC watchdog native=%u lateness=%llu %s\n", native,
            static_cast<unsigned long long>(b->master_cycles - due), good ? "PASS" : "FAIL");
    }
    if (!good) dump(*b);
    const bool shutdown = el1::shutdown();
    el1::remove_pc_memory();
    return good && shutdown ? 0 : 1;
}

struct io_stop_context { XBOX::core *board; bool native; u32 checks{}; };
i32 io_stop_payload(void *p) {
    auto &t = *static_cast<io_stop_context *>(p);
    auto &b = *t.board;
    auto &cpu = b.cpu;
    if (t.native) cpu.set_native_enabled(true);
    for (u8 op : {0xe4, 0xe5, 0xe6, 0xe7, 0xec, 0xed, 0xee, 0xef}) for (bool word : {false, true}) {
        if (word && !(op & 1)) continue;
        const u32 entry = 0x10000 + t.checks * 256;
        // MOV EDX,F123; MOV EAX,12345678; IN/OUT; INC [20000]; spin.
        std::vector<u8> code{0xba, 0x23, 0xf1, 0, 0, 0xb8, 0x78, 0x56, 0x34, 0x12};
        const u32 instruction = entry + code.size();
        if (word) code.push_back(0x66);
        code.push_back(op);
        if (op < 0xec) code.push_back(0x23);
        const u32 next = entry + code.size();
        code.insert(code.end(), {0xff, 0x05, 0, 0, 2, 0, 0xeb, 0xfe});
        std::memcpy(b.ram_data() + entry, code.data(), code.size());
        cpu.regs = X86::REGS{};
        cpu.regs.CR0 = 1;
        cpu.regs.CS = 8;
        cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = 16;
        cpu.regs.EIP = entry;
        for (auto &d : cpu.segd) {
            d.base = 0;
            d.limit = 0xffffffff;
            d.db = d.wr = d.valid = d.flat = d.flat_write = true;
            d.pl = 0;
        }
        cpu.native_mask_refresh();
        b.stopped = b.refusal = {};
        const u64 before = b.cpu_ticks;
        b.run_cycles(100000);
        u32 suffix{};
        std::memcpy(&suffix, b.ram_data() + 0x20000, 4);
        const u32 width = (op & 1) ? (word ? 2 : 4) : 1;
        const u32 mask = width == 4 ? 0xffffffff : (1u << (width * 8)) - 1;
        const u32 eax = (0x12345678 & ~mask) | mask;
        // No port answers: it is noted, a read is all ones, and the program goes on to the INC and its spin.
        const bool good = b.refusal.valid && !b.stopped.valid &&
            b.refusal.address == (op < 0xec ? 0x23 : 0xf123) && b.refusal.width == width &&
            cpu.regs.EIP == next + 6 && suffix == t.checks + 1 && b.cpu_ticks - before >= 100000 &&
            ((op & 2) ? b.refusal.value == (0x12345678 & mask) : cpu.regs.EAX == eax)
#if XBOX_BOOT_DIAG
            && b.refusal.eip == instruction
#endif
            ;
        ++t.checks;
        if (!good) return 1;
    }
    return 0;
}
#include "xbox_rom_tests.inc"
i32 io_stop_test(bool native) {
    auto b = test_board(system_config{});
    b->cpu.set_native_enabled(false);
    b->cpu.set_native_async(false);
    std::vector<u8> flash(256 * 1024, 0xff);
    if (!b->load_firmware(flash, test_rom()) || !b->install_aperture() || !el1::install_pc_memory()) return 3;
    io_stop_context t{b.get(), native};
    const i32 status = el1::enter(io_stop_payload, &t);
    std::printf("Xbox I/O stop native=%u checks=%u %s\n", native, t.checks, status ? "FAIL" : "PASS");
    if (status) dump(*b);
    const bool shutdown = el1::shutdown();
    el1::remove_pc_memory();
    return status || !shutdown ? 1 : 0;
}

i32 self_test(bool chain, bool native) {
#if !XBOX_BOOT_DIAG
    std::fprintf(stderr, "Xbox synthetic execution requires a diagnostic build.\n");
    return 2;
#endif
    i32 failures = 0;
    auto &catalog = get_hardware_catalog();
    machine_construction_request request;
    configuration_error error;
    const configuration_assignment settings[] = {
        {"memory_overhead_percent", make_integer_value(17)}, {"debug_serial", make_boolean_value(true)}};
    if (!make_machine_construction_request(catalog, {"xbox"}, {"xbox.lle"}, settings, request, error)) return 1;
    system_config selected;
    if (!xbox_system_config_from_request(request, selected, error) ||
        selected.xbox_memory_overhead_percent != 17 || !selected.xbox_debug_serial) return 1;
    const auto *mode = catalog.find_core_mode({"xbox.lle"});
    if (!mode || mode->in_development || !mode->firmware || mode->firmware->files.size() != 4 ||
        !mode->firmware->files[2].optional || !mode->firmware->files[3].optional) return 1;
    for (u32 percent : {0u, 5u, 17u, 100u}) {
        if (chain && percent != 5) continue;
        for (bool steps : {!chain}) {
#if !XBOX_BOOT_DIAG
            if (steps) continue;
#endif
            system_config config{};
            config.xbox_debug_serial = true;
            config.xbox_memory_overhead_percent = percent;
            auto b = test_board(config);
            b->cpu.set_native_enabled(false);
            b->cpu.set_native_async(false);
            std::vector<u8> flash(256 * 1024, 0xff);
            const auto rom = test_rom();
            if (!b->load_firmware(flash, rom) || !pci_test(*b)) return 1;
            b->write_io(0xcf8, 0xffffffff, 4);
            if (b->read_io(0xcf8, 4) != 0x80fffffc || b->refusal.valid) return 1;
            b->reset();
            b->run_cycles(1000);
            if (!b->chain_unavailable || b->master_cycles) return 1;
            b->reset();
            if (chain && (!b->install_aperture() || !el1::install_pc_memory())) return 1;
            context c{b.get(), 10'000'000, steps, native};
            i32 status = el1::enter(payload, &c);
            u32 tsc = 0, tsc_after = 0;
            std::memcpy(&tsc, b->ram_data() + 0x1000, 4);
            std::memcpy(&tsc_after, b->ram_data() + 0x100c, 4);
            u32 l2 = 0, leaf1_ebx = 0;
            std::memcpy(&l2, b->ram_data() + 0x1004, 4);
            std::memcpy(&leaf1_ebx, b->ram_data() + 0x1008, 4);
            bool good = l2 == 0x0c040841 && leaf1_ebx == 0 && !status && b->refusal.valid && b->refusal.address == 0xf123 &&
                b->refusal.value == 0x5a && b->uart.divisor == 1;
            for (u32 i = 0; i < 100; ++i) good &= b->ram_data()[0x2000 + i] == 0xa5;
            good &= b->ram_data()[0x2064] == 0;
#if XBOX_BOOT_DIAG
            good &= b->diagnostics.capture.serial_size == 3 && b->diagnostics.capture.serial[0] == 0x30 &&
                b->diagnostics.capture.serial[1] == 0x30 && b->diagnostics.capture.serial[2] == 0;
#endif
            good &= tsc == 183 * (100 + percent) / 100 && tsc_after == 396 * (100 + percent) / 100 &&
                b->master_cycles == 438 * (100 + percent) && b->cpu.cpu_clock() == b->master_cycles &&
                b->cpu.regs.EIP == b->refusal.eip + 1;
            std::printf("Xbox synthetic percent=%u adapter=%s ticks=%llu tsc=%u after=%u cpu=%llu %s\n", percent,
                steps ? "step" : "chain", static_cast<unsigned long long>(b->master_cycles), tsc, tsc_after, static_cast<unsigned long long>(b->cpu.cpu_clock()), good ? "PASS" : "FAIL");
            if (!good) {
                ++failures;
                dump(*b);
            }
            if (chain) {
                if (!el1::shutdown()) return 1;
                el1::remove_pc_memory();
            }
        }
    }
#if XBOX_BOOT_DIAG
    XBOX::boot_capture log;
    for (size_t i = 0; i < log.capacity + 7; ++i) log.append({.address = u32(i), .kind = XBOX::event_kind::post});
    if (log.size != log.capacity || log.dropped != 7) ++failures;
    log = {};
    for (u32 i = 0; i < 100; ++i) log.append({.address = 0x3fd, .value = 0x60, .kind = XBOX::event_kind::io_read});
    if (log.size != 1 || log.events[0].repeats != 100) ++failures;
    for (size_t i = 0; i < log.serial.size() + 3; ++i) log.transmit(0x30);
    if (log.serial_size != log.serial.size() || log.serial_dropped != 3) ++failures;
#endif
    if (!el1::shutdown()) return 1;
    return failures ? 1 : 0;
}
}

int main(int argc, char **argv) {
    std::vector<u8> console_eeprom, disc_image, dolby_image;
    std::string hdd_path;
    for (i32 n = 1; n < argc; ++n) if (!std::strcmp(argv[n], "--hdd") || !std::strcmp(argv[n], "--disc")) {
        const bool hdd = !std::strcmp(argv[n], "--hdd");
        if ((hdd ? !hdd_path.empty() : !disc_image.empty()) || n + 1 >= argc) {
            std::fprintf(stderr, "media option requires one image\n");
            return 2;
        }
        if (hdd) hdd_path = argv[n + 1];
        else {
            disc_image = read_file(argv[n + 1], 1ull << 30);
            if (disc_image.empty()) {
                std::fprintf(stderr, "Could not read media image (limit 1GiB source bytes)\n");
                return 2;
            }
        }
        for (i32 at = n; at + 2 < argc; ++at) argv[at] = argv[at + 2];
        argc -= 2;
        argv[argc] = nullptr;
        --n;
    }
    for (i32 n = 1; n < argc; ++n) if (!std::strcmp(argv[n], "--eeprom")) {
        if (!console_eeprom.empty() || n + 1 >= argc) {
            std::fprintf(stderr, "--eeprom requires one 256-byte image\n");
            return 2;
        }
        console_eeprom = read_file(argv[n + 1]);
        if (console_eeprom.size() != 256) {
            std::fprintf(stderr, "EEPROM image must contain exactly 256 bytes\n");
            return 2;
        }
        for (i32 at = n; at + 2 < argc; ++at) argv[at] = argv[at + 2];
        argc -= 2;
        argv[argc] = nullptr;
        --n;
    }
    for (i32 n = 1; n < argc; ++n) if (!std::strcmp(argv[n], "--dolby-ep")) {
        if (!dolby_image.empty() || n + 1 >= argc) {
            std::fprintf(stderr, "--dolby-ep requires one 29056-byte image\n");
            return 2;
        }
        dolby_image = read_file(argv[n + 1]);
        if (dolby_image.size() != 29056) {
            std::fprintf(stderr, "Dolby encoder image must contain exactly 29056 bytes\n");
            return 2;
        }
        for (i32 at = n; at + 2 < argc; ++at) argv[at] = argv[at + 2];
        argc -= 2;
        argv[argc] = nullptr;
        --n;
    }
    u64 run_frames = 0;
#ifdef JSM_VULKAN
    u64 vk_shot = 0, vk_every = 0;
    std::string vk_frame_dir;
#endif
    for (i32 n = 1; n < argc; ++n) if (!std::strcmp(argv[n], "--run-frames")) {
        if (run_frames || n + 1 >= argc || !std::isdigit(static_cast<u8>(argv[n + 1][0]))) {
            std::fprintf(stderr, "--run-frames requires a frame count\n");
            return 2;
        }
        run_frames = std::strtoull(argv[n + 1], nullptr, 0);
        for (i32 at = n; at + 2 < argc; ++at) argv[at] = argv[at + 2];
        argc -= 2;
        argv[argc] = nullptr;
        --n;
    }
#ifdef JSM_VULKAN
    for (i32 n = 1; n < argc; ++n) if (!std::strcmp(argv[n], "--vk-shot")) {
        if (vk_shot || n + 2 >= argc || !std::isdigit(static_cast<u8>(argv[n + 1][0]))) {
            std::fprintf(stderr, "--vk-shot requires a frame number and output directory\n");
            return 2;
        }
        vk_shot = std::strtoull(argv[n + 1], nullptr, 0);
        vk_frame_dir = argv[n + 2];
        for (i32 at = n; at + 3 < argc; ++at) argv[at] = argv[at + 3];
        argc -= 3;
        argv[argc] = nullptr;
        --n;
    }
    for (i32 n = 1; n < argc; ++n) if (!std::strcmp(argv[n], "--vk-every")) {
        if (vk_every || vk_shot || n + 2 >= argc || !std::isdigit(static_cast<u8>(argv[n + 1][0])) ||
           !std::strtoull(argv[n + 1], nullptr, 0)) {
            std::fprintf(stderr, "--vk-every requires a frame interval and output directory, without --vk-shot\n");
            return 2;
        }
        vk_every = std::strtoull(argv[n + 1], nullptr, 0);
        vk_frame_dir = argv[n + 2];
        for (i32 at = n; at + 3 < argc; ++at) argv[at] = argv[at + 3];
        argc -= 3;
        argv[argc] = nullptr;
        --n;
    }
    if (vk_every && !run_frames) {
        std::fprintf(stderr, "--vk-every requires --run-frames\n");
        return 2;
    }
#endif
    if (argc == 2 && !std::strcmp(argv[1], "--irq-route-test")) return irq_route_test();
    if (argc == 2 && !std::strcmp(argv[1], "--pit-pc-test")) {
        if (!el1::prepare_pc_memory()) return 3;
        return pit_pc_test();
    }
    if (argc == 2 && !std::strcmp(argv[1], "--pit-test")) return pit_test();
    if (argc == 2 && !std::strcmp(argv[1], "--rtc-test")) return rtc_test();
    if (argc == 2 && !std::strcmp(argv[1], "--pic-test")) return pic_test();
    if (argc == 2 && !std::strcmp(argv[1], "--pci-test")) return northbridge_test();
    if (argc == 2 && !std::strcmp(argv[1], "--smbus-test")) return smbus_test();
    if (argc == 2 && !std::strcmp(argv[1], "--nic-test")) return nic_test();
    if (argc == 2 && !std::strcmp(argv[1], "--aci-test")) return aci_test();
    if (argc == 2 && !std::strcmp(argv[1], "--apu-test")) return apu_test();
    if ((argc == 3 || argc == 4) && !std::strcmp(argv[1], "--dsp-jit-fuzz"))
        return dsp_jit_fuzz(std::strtoull(argv[2], nullptr, 10), argc == 4 ? std::strtoull(argv[3], nullptr, 10) : 1);
    if (argc == 2 && !std::strcmp(argv[1], "--dsp-sc-test")) return dsp_sc_peripheral_test();
    if (argc == 2 && !std::strcmp(argv[1], "--dsp-rom-probe")) {
        if (dolby_image.empty()) {
            std::fprintf(stderr, "--dsp-rom-probe requires --dolby-ep IMAGE\n");
            return 2;
        }
        return dsp_rom_probe(dolby_image);
    }
    if (argc == 2 && !std::strcmp(argv[1], "--ata-test")) return ata_test();
    if (argc == 2 && !std::strcmp(argv[1], "--eeprom-test")) return eeprom_test();
    if (argc == 2 && !std::strcmp(argv[1], "--titles-test")) return titles_test();
    if (argc == 2 && !std::strcmp(argv[1], "--acpi-test")) return acpi_test();
    if (argc == 2 && !std::strcmp(argv[1], "--pm-test")) return pm_test();
    const bool tsc = argc == 2 && (!std::strcmp(argv[1], "--tsc-ci") || !std::strcmp(argv[1], "--tsc-jit"));
    const bool io_clock = argc == 2 && (!std::strcmp(argv[1], "--io-clock-ci") || !std::strcmp(argv[1], "--io-clock-jit"));
    const bool mmio_clock = argc == 2 && (!std::strcmp(argv[1], "--mmio-clock-ci") || !std::strcmp(argv[1], "--mmio-clock-jit"));
    const bool device_write = argc == 2 && (!std::strcmp(argv[1], "--device-write-ci") || !std::strcmp(argv[1], "--device-write-jit"));
    const bool deadline = argc == 2 && (!std::strcmp(argv[1], "--deadline-ci") || !std::strcmp(argv[1], "--deadline-jit"));
    const bool rep_map = argc == 2 && (!std::strcmp(argv[1], "--rep-map-ci") || !std::strcmp(argv[1], "--rep-map-jit"));
    const bool ata = argc == 2 && (!std::strcmp(argv[1], "--ata-ci") || !std::strcmp(argv[1], "--ata-jit"));
    const bool rom = argc == 2 && (!std::strcmp(argv[1], "--rom-ci") || !std::strcmp(argv[1], "--rom-jit"));
    const bool io_stop = argc == 2 && (!std::strcmp(argv[1], "--io-stop-ci") || !std::strcmp(argv[1], "--io-stop-jit"));
    const bool imul = argc == 2 && (!std::strcmp(argv[1], "--imul-ci") || !std::strcmp(argv[1], "--imul-jit"));
    const bool smbus = argc == 2 && (!std::strcmp(argv[1], "--smbus-ci") || !std::strcmp(argv[1], "--smbus-jit"));
    const bool idiv = argc == 2 && (!std::strcmp(argv[1], "--idiv-ci") || !std::strcmp(argv[1], "--idiv-jit"));
    const bool fpe = argc == 2 && (!std::strcmp(argv[1], "--fpe-ci") || !std::strcmp(argv[1], "--fpe-jit"));
    const bool pse = argc == 2 && (!std::strcmp(argv[1], "--pse-ci") || !std::strcmp(argv[1], "--pse-jit"));
    const bool mtrr = argc == 2 && (!std::strcmp(argv[1], "--mtrr-ci") || !std::strcmp(argv[1], "--mtrr-jit"));
    const bool pic = argc == 2 && (!std::strcmp(argv[1], "--pic-ci") || !std::strcmp(argv[1], "--pic-jit"));
    const bool rtc = argc == 2 && (!std::strcmp(argv[1], "--rtc-ci") || !std::strcmp(argv[1], "--rtc-jit"));
    const bool pit = argc == 2 && (!std::strcmp(argv[1], "--pit-ci") || !std::strcmp(argv[1], "--pit-jit"));
    const bool bar1 = argc == 2 && (!std::strcmp(argv[1], "--bar1-ci") || !std::strcmp(argv[1], "--bar1-jit"));
    const bool cpl0 = argc == 2 && (!std::strcmp(argv[1], "--cpl0-ci") || !std::strcmp(argv[1], "--cpl0-jit"));
    const bool aperture = ata || cpl0 || bar1 || pit || rtc || pic || imul || smbus || idiv || fpe || mtrr || pse || (argc == 2 && (!std::strcmp(argv[1], "--aperture-ci") || !std::strcmp(argv[1], "--aperture-jit")));
    const bool chain_test = argc == 2 && (!std::strcmp(argv[1], "--self-test-ci") || !std::strcmp(argv[1], "--self-test-jit"));
    const bool native = argc >= 2 && (!std::strcmp(argv[1], "--ata-jit") || !std::strcmp(argv[1], "--cpl0-jit") || !std::strcmp(argv[1], "--bar1-jit") || !std::strcmp(argv[1], "--pit-jit") || !std::strcmp(argv[1], "--rtc-jit") || !std::strcmp(argv[1], "--pic-jit") || !std::strcmp(argv[1], "--rom-jit") || !std::strcmp(argv[1], "--self-test-jit") || !std::strcmp(argv[1], "--aperture-jit") || !std::strcmp(argv[1], "--imul-jit") || !std::strcmp(argv[1], "--idiv-jit") || !std::strcmp(argv[1], "--fpe-jit") || !std::strcmp(argv[1], "--io-stop-jit") || !std::strcmp(argv[1], "--smbus-jit") || !std::strcmp(argv[1], "--mtrr-jit") || !std::strcmp(argv[1], "--pse-jit") || !std::strcmp(argv[1], "--tsc-jit") || !std::strcmp(argv[1], "--io-clock-jit") || !std::strcmp(argv[1], "--mmio-clock-jit") || !std::strcmp(argv[1], "--device-write-jit") || !std::strcmp(argv[1], "--deadline-jit") || !std::strcmp(argv[1], "--rep-map-jit") || !std::strcmp(argv[1], "--jit"));
    const bool step = argc >= 2 && !std::strcmp(argv[1], "--step");
    const bool test = rom || io_stop || aperture || tsc || io_clock || mmio_clock || device_write || deadline || rep_map || chain_test || (argc == 2 && !std::strcmp(argv[1], "--self-test"));
    const i32 first = (native || step) && !test ? 2 : 1;
    if (!test && argc != first + 2 && (step || argc != first + 3)) {
        std::fprintf(stderr, "frames: --run-frames N [--vk-shot FRAME DIR | --vk-every N DIR] (Vulkan renders)\n");
        std::fprintf(stderr, "usage: xbox-boot --cpl0-{ci,jit} | --bar1-{ci,jit} | --rom-{ci,jit} | --pit-test | --pit-{ci,jit} | --rtc-test | --rtc-{ci,jit} | --pic-test | --pic-{ci,jit} | --pci-test | --acpi-test | --pm-test | --smbus-test | --nic-test | --self-test[-ci|-jit] | --aperture-{ci,jit} | --imul-{ci,jit} | --idiv-{ci,jit} | --fpe-{ci,jit} | --mtrr-{ci,jit} | --pse-{ci,jit} | --io-stop-{ci,jit} | --tsc-{ci,jit} | --io-clock-{ci,jit} | --mmio-clock-{ci,jit} | --device-write-{ci,jit} | --deadline-{ci,jit} | --rep-map-{ci,jit} | [--jit] [--eeprom eeprom.bin] [--dolby-ep dolby_ep.bin] [--hdd disk.qcow2] [--disc title.iso] flash.bin mcpx.bin [ticks] | --step flash.bin mcpx.bin\n");
        return 2;
    }
    u64 boot_ticks = 1'000'000'000;
    if (!test && argc == first + 3) {
        const char *begin = argv[first + 2], *end = begin + std::strlen(begin);
        const auto parsed = std::from_chars(begin, end, boot_ticks);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !boot_ticks) {
            std::fprintf(stderr, "ticks must be a positive decimal integer\n");
            return 2;
        }
    }
    std::vector<u8> bios, mcpx;
    if (!test) {
        bios = read_file(argv[first]);
        mcpx = read_file(argv[first + 1]);
        if (bios.empty() || mcpx.size() != 512) return 2;
    }
    if (!el1::prepare_pc_memory()) return 3;
    i32 result = 1;
    std::thread worker([&] {
        if (rom) {
            result = rom_test(native);
            return;
        }
        if (io_stop) {
            result = io_stop_test(native);
            return;
        }
        if (aperture) {
            result = aperture_test(native, imul, smbus, idiv, mtrr, pse, pic, rtc, pit, bar1, cpl0, ata, fpe);
            return;
        }
        if (tsc) {
            result = tsc_test(native);
            return;
        }
        if (io_clock) {
            result = io_clock_test(native);
            return;
        }
        if (mmio_clock) {
            result = mmio_clock_test(native);
            return;
        }
        if (device_write) {
            result = device_write_test(native);
            return;
        }
        if (deadline) {
            result = deadline_test(native);
            return;
        }
        if (rep_map) {
            result = rep_map_test(native);
            return;
        }
        if (test) {
            result = self_test(chain_test, native);
            return;
        }
        auto b = std::make_unique<XBOX::core>(system_config{});
        if (!b->load_firmware(bios, mcpx)) {
            result = 2;
            return;
        }
        if (!console_eeprom.empty() && !b->smbus.eeprom.load(console_eeprom)) {
            result = 2;
            return;
        }
        if (!dolby_image.empty() && !b->apu.ep.load_encoder_rom(dolby_image)) {
            result = 2;
            return;
        }
        std::string media_error;
        if (!hdd_path.empty()) {
            multi_file_set disk;
            const std::filesystem::path file(hdd_path);
            const std::filesystem::path folder = file.has_parent_path() ? file.parent_path() : std::filesystem::path(".");
            disk.add_reference(file.filename().string().c_str(), folder.string().c_str());
            std::string note;
            if (!qcow2_disk_attach(&disk, hdd_path.c_str(), "hard disk", true, note, media_error)) {
                result = 2;
                return;
            }
            b->describe_io();
            auto &drive = b->pios.hard_disk;
            drive.disc_drive.insert_disc(b.get(), drive, disk);
            if (!drive.disc_drive.media_present) {
                std::fprintf(stderr, "Storage: the hard disk was not attached\n");
                result = 2;
                return;
            }
        }
        if (!disc_image.empty() && !b->ata.mount_disc(std::move(disc_image), media_error)) {
            std::fprintf(stderr, "Storage: %s\n", media_error.c_str());
            result = 2;
            return;
        }
        b->cpu.set_native_enabled(false);
        b->cpu.set_native_async(false);
        if (!step && (!b->install_aperture() || !el1::install_pc_memory())) {
            result = 3;
            return;
        }
        if (!el1::set_host_service(el1::host_service::host_call,
                                   {nullptr, sizeof(el1::host_call_request), +[](void *, void *request) noexcept {
                                       const auto &call = *static_cast<el1::host_call_request *>(request);
                                       return call.fn(call.context);
                                   }})) {
            std::fprintf(stderr, "[el1] could not install the host-call service\n");
            result = 3;
            return;
        }
        b->host_call = &host_call;
        context c{b.get(), step ? 100000ull : boot_ticks, step, native, run_frames
#ifdef JSM_VULKAN
                  , vk_shot, vk_frame_dir
#endif
        };
#ifdef JSM_VULKAN
        if (vk_shot || vk_every) b->gpu.host.capture_render_commands = true;
        if (vk_every) {
            vk_context vk;
            NVxx_render_worker worker;
            NVxx::render_source source;
            if (!vk.init(nullptr, false) || !worker.start(&vk)) {
                std::fprintf(stderr, "Xbox Vulkan renderer setup failed\n");
                result = 3;
            } else {
                c.one_frame = true;
                result = 0;
                while (!result && b->frames < run_frames && !b->stopped.valid) {
                    result = el1::enter(payload, &c);
                    if (result) break;
                    NVxx::render_batch batch = source.take(b->gpu, true);
                    const size_t commands = batch.commands.size();
                    worker.render(std::move(batch));
                    if (b->frames % vk_every == 0) {
                        worker.settle();
                        std::printf("frame %llu: commands=%zu pcrtc=%08x\n", static_cast<unsigned long long>(b->frames),
                                    commands, b->gpu.pcrtc.start);
                        dump_vk_frame(worker.settled_renderer(), vk_frame_dir, b->frames);
                    }
                }
                worker.stop();
                vk.destroy();
            }
        } else
#endif
        result = el1::enter(payload, &c);
#ifdef JSM_VULKAN
        if (!result && vk_shot && b->frames == vk_shot) {
            describe_vk_commands(*b);
            vk_context vk;
            NVxx_renderer renderer;
            if (!vk.init(nullptr, false) || !renderer.setup(&vk)) {
                std::fprintf(stderr, "Xbox Vulkan renderer setup failed\n");
                result = 3;
            } else {
                auto current_commands = std::move(b->gpu.host.render_commands);
                if (!c.vk_previous_commands.empty()) {
                    b->gpu.host.render_commands = std::move(c.vk_previous_commands);
                    renderer.render(b->gpu);
                }
                b->gpu.host.render_commands = std::move(current_commands);
                renderer.render(b->gpu);
                std::printf("Vulkan result: ready=%u view=%p size=%ux%u\n",
                            static_cast<u32>(renderer.ready()), static_cast<void *>(renderer.output_view()),
                            renderer.output_width(), renderer.output_height());
                dump_vk_frame(renderer, vk_frame_dir, b->frames);
                for (u32 address : {0x02c06000u, 0x02e06000u, 0x032a4000u, 0x03628000u})
                    dump_vk_surface(renderer, vk_frame_dir, address);
                renderer.teardown();
                vk.destroy();
            }
        }
#endif
        b->smbus.eeprom.advance(b->master_cycles);
        dump(*b);
        if (!el1::shutdown()) result = 1;
        if (!step) el1::remove_pc_memory();
        if (!result && b->stopped.valid) result = 4;
        if (!result && b->chain_unavailable) result = 5;
        if (!result && b->cpu.shutdown) result = 6;
    });
    worker.join();
    return result;
}

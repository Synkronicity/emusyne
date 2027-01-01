cmake_minimum_required(VERSION 3.21)

project(emusyne-lib C CXX ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(SOURCE_LIST
        "src/component/controller/sms/sms_gamepad.cpp"
        "src/system/sms_gg/sms_gg.cpp"
        "src/system/sms_gg/sms_gg.h"
        "src/system/sms_gg/sms_gg_clock.cpp"
        "src/system/sms_gg/sms_gg_clock.h"
        "src/system/sms_gg/sms_gg_io.cpp"
        "src/system/sms_gg/sms_gg_io.h"
        "src/system/sms_gg/sms_gg_mapper_sega.cpp"
        "src/system/sms_gg/sms_gg_mapper_sega.h"
        "src/system/sms_gg/sms_gg_serialize.cpp"
        "src/system/sms_gg/sms_gg_serialize.h"
        "src/system/sms_gg/sms_gg_vdp.h"
        "src/system/sms_gg/sms_gg_vdp.cpp"
        "src/system/sms_gg/smsgg_debugger.h"
        "src/system/sms_gg/smsgg_debugger.cpp"
        "src/component/controller/nes/nes_joypad.cpp"
        "src/component/controller/nes/nes_joypad.h"
        "src/component/controller/snes/snes_joypad.cpp"
        "src/component/controller/snes/snes_joypad.h"
        "src/component/audio/gb_apu/gb_apu.cpp"
        "src/component/audio/gb_apu/gb_apu.h"
        "src/component/cpu/sh4/fsca.cpp"
        "src/component/cpu/sh4/fsca.h"
        "src/component/cpu/sh4/fsca_table.h"
        "src/component/cpu/sh4/sh4.cpp"
        "src/component/cpu/sh4/diagnostics/profiler.cpp"
        "src/component/cpu/sh4/sh4.h"
        "src/component/cpu/sh4/interpreter/decode.cpp"
        "src/component/cpu/sh4/interpreter/decode.h"
        "src/component/cpu/sh4/interrupts.cpp"
        "src/component/cpu/sh4/interrupts.h"
        "src/component/cpu/sh4/cached/low_chunk.cpp"
        "src/component/cpu/r3000/gte.cpp"
        "src/component/cpu/r3000/gte.h"
        "src/component/cpu/r3000/r3000.cpp"
        "src/component/cpu/r3000/r3000.h"
        "src/component/cpu/r3000/r3000_disassembler.cpp"
        "src/component/cpu/r3000/r3000_disassembler.h"
        "src/component/cpu/r3000/r3000_instructions.cpp"
        "src/component/cpu/r3000/r3000_instructions.h"
        "src/component/cpu/r3000/r3000_multiplier.cpp"
        "src/component/cpu/r3000/r3000_multiplier.h"
        "src/component/cpu/dsp56300/dsp56300.h"
        "src/component/cpu/dsp56300/dsp56300.cpp"
        "src/component/cpu/dsp56300/decode.cpp"
        "src/component/cpu/dsp56300/execute.cpp"
        "src/component/cpu/dsp56300/disassemble.cpp"
        "src/system/xbox/apu/dsp/dsp_memory_map.cpp"
        "src/component/cpu/dsp56300/jit_window.cpp"
        "src/component/cpu/dsp56300/jit.h"
        "src/component/cpu/dsp56300/jit.cpp"
        "src/component/cpu/dsp56300/jit_compile.cpp"
        "src/system/pc/pc.cpp"
        "src/system/pc/pc_bx6.cpp"
        "src/system/pc/pc_geforce3.h"
        "src/system/pc/pc_geforce3.cpp"
        "src/system/pc/pc_geforce3_vga.cpp"
        "src/system/pc/pc_bx6.h"
        "src/system/pc/pc_cmos.cpp"
        "src/system/pc/pc_debugger.cpp"
        "src/system/pc/pc.h"
        "src/component/audio/ac97/codec.h"
        "src/component/audio/ac97/ich.h"
        "src/component/audio/ac97/ich.cpp"
        "src/component/audio/ac97/ich_dma.cpp"
        "src/system/xbox/apu/xbox_aci.h"
        "src/system/xbox/apu/xbox_aci.cpp"
        "src/system/xbox/apu/aci_dma.cpp"
        "src/system/xbox/apu/dsp_worker.cpp"
        "src/system/xbox/apu/xbox_apu.cpp"
        "src/system/xbox/apu/dsp/dsp_census.cpp"
        "src/system/xbox/apu/voice/voice_frame.cpp"
        "src/system/xbox/apu/dsp/dsp_dma_memory.cpp"
        "src/system/xbox/apu/surround_tap.cpp"
        "src/system/xbox/apu/host.h"
        "src/system/xbox/apu/host_thread.cpp"
        "src/system/xbox/apu/xbox_apu.h"
        "src/system/xbox/apu/dsp/dsp_host.cpp"
        "src/system/xbox/apu/dsp/dsp_dma.cpp"
        "src/system/xbox/apu/dsp/dsp_ep_y_rom.cpp"
        "src/system/xbox/apu/voice/voice_methods.h"
        "src/system/xbox/apu/voice/voice_methods.cpp"
        "src/system/xbox/apu/voice/voice_on.cpp"
        "src/system/xbox/apu/voice/voice_render.h"
        "src/system/xbox/apu/voice/voice_render.cpp"
        "src/system/xbox/apu/front_end.h"
        "src/system/xbox/apu/front_end.cpp"
        "src/system/xbox/xbox_ide.h"
        "src/system/xbox/xbox_ide.cpp"
        "src/system/xbox/xbox_media.cpp"
        "src/system/xbox/xbox_new_machine.h"
        "src/system/xbox/xbox_new_machine.cpp"
        "src/system/xbox/xbox_titles.cpp"
        "src/system/xbox/usb/xbox_usb.cpp"
        "src/system/xbox/usb/xbox_xid.h"
        "src/system/xbox/usb/xbox_xid.cpp"
        "src/system/xbox/usb/xbox_controller.h"
        "src/system/xbox/usb/xbox_controller.cpp"
        "src/system/xbox/usb/xbox_memory_unit.h"
        "src/system/xbox/usb/xbox_memory_unit.cpp"
        "src/system/xbox/usb/xbox_communicator.h"
        "src/system/xbox/usb/xbox_communicator.cpp"
        "src/system/xbox/usb/xbox_steel_battalion.h"
        "src/system/xbox/usb/xbox_steel_battalion.cpp"
        "src/component/usb/device.h"
        "src/component/usb/device.cpp"
        "src/component/usb/hub.h"
        "src/component/usb/hub.cpp"
        "src/component/usb/ohci.h"
        "src/component/usb/ohci.cpp"
        "src/component/usb/ehci.h"
        "src/component/usb/ehci.cpp"
        "src/component/net/link.h"
        "src/system/xbox/xbox.cpp"
        "src/system/xbox/xbox_firmware.cpp"
        "src/system/xbox/xbox_options.cpp"
        "src/system/xbox/xbox_timing.cpp"
        "src/system/xbox/xbox_timing_switch.cpp"
        "src/system/xbox/xbox_frame_stats.h"
        "src/system/xbox/xbox_frame_stats.cpp"
        "src/system/xbox/xbox_diagnostics.h"
        "src/system/xbox/xbox_diagnostics.cpp"
        "src/system/xbox/xbox.h"
        "src/system/xbox/xbox_bus.h"
        "src/system/xbox/xbox_boot_diag.h"
        "src/system/xbox/xbox_bus.cpp"
        "src/system/xbox/xbox_nic.cpp"
        "src/system/xbox/xbox_pci.cpp"
        "src/system/xbox/gpu/xbox_gpu.h"
        "src/system/xbox/gpu/xbox_gpu.cpp"
        "src/system/xbox/gpu/timing.cpp"
        "src/system/xbox/gpu/scan_out.cpp"
        "src/system/xbox/gpu/pull_job.cpp"
        "src/system/xbox/gpu/memory.cpp"
        "src/system/xbox/xbox_lpc.h"
        "src/system/xbox/xbox_lpc.cpp"
        "src/system/xbox/xbox_acpi.h"
        "src/system/xbox/xbox_acpi.cpp"
        "src/system/xbox/xbox_rtc.h"
        "src/system/xbox/xbox_rtc.cpp"
        "src/system/xbox/xbox_pit.h"
        "src/system/xbox/xbox_pit.cpp"
        "src/system/xbox/xbox_smbus.h"
        "src/system/xbox/xbox_smbus.cpp"
        "src/system/xbox/xbox_smc.cpp"
        "src/system/xbox/xbox_smc.h"
        "src/system/xbox/xbox_eeprom.h"
        "src/system/xbox/xbox_eeprom.cpp"
        "src/component/gpu/coherence/board.h"
        "src/component/gpu/coherence/host_copies.h"
        "src/component/gpu/coherence/page_set.h"
        "src/component/gpu/coherence/source_check.h"
        "src/component/gpu/coherence/source_check.cpp"
        "src/component/gpu/nvxx/nvxx.h"
        "src/component/gpu/nvxx/nvxx.cpp"
        "src/component/gpu/nvxx/chip.h"
        "src/component/gpu/nvxx/dma_object.h"
        "src/component/gpu/nvxx/dma_object.cpp"
        "src/component/gpu/nvxx/regs.h"
        "src/component/gpu/nvxx/pmc.cpp"
        "src/component/gpu/nvxx/display/pramdac.cpp"
        "src/component/gpu/nvxx/display/prmvio.cpp"
        "src/component/gpu/nvxx/pfb.cpp"
        "src/component/gpu/nvxx/display/pcrtc.cpp"
        "src/component/gpu/nvxx/display/prmcio.h"
        "src/component/gpu/nvxx/display/scanout.h"
        "src/component/gpu/nvxx/display/prmcio.cpp"
        "src/component/gpu/nvxx/ptimer.h"
        "src/component/gpu/nvxx/ptimer.cpp"
        "src/component/gpu/nvxx/display/pvideo.h"
        "src/component/gpu/nvxx/display/pvideo.cpp"
        "src/component/gpu/nvxx/tile_bank.h"
        "src/component/gpu/nvxx/tile_bank.cpp"
        "src/component/gpu/nvxx/pfifo/pfifo.h"
        "src/component/gpu/nvxx/pfifo/pfifo.cpp"
        "src/component/gpu/nvxx/pfifo/cache.h"
        "src/component/gpu/nvxx/pfifo/cache.cpp"
        "src/component/gpu/nvxx/pfifo/push_ring.cpp"
        "src/component/gpu/nvxx/pfifo/channels.cpp"
        "src/component/gpu/nvxx/pbus.cpp"
        "src/component/gpu/nvxx/completions.cpp"
        "src/component/gpu/nvxx/pfifo/puller.cpp"
        "src/component/gpu/nvxx/pgraph/pgraph.h"
        "src/component/gpu/nvxx/pgraph/pgraph.cpp"
        "src/component/gpu/nvxx/pgraph/method_dispatch.cpp"
        "src/component/gpu/nvxx/pgraph/draw.cpp"
        "src/component/gpu/nvxx/pgraph/transform_methods.cpp"
        "src/component/gpu/nvxx/pgraph/render_state_methods.cpp"
        "src/component/gpu/nvxx/pgraph/fixed_function.h"
        "src/component/gpu/nvxx/pgraph/fixed_function.cpp"
        "src/component/gpu/nvxx/pgraph/2d.h"
        "src/component/gpu/nvxx/pgraph/2d.cpp"
        "src/component/gpu/nvxx/pgraph/context_switch.h"
        "src/component/gpu/nvxx/pgraph/context_switch.cpp"
        "src/component/gpu/nvxx/pgraph/debug_registers.h"
        "src/component/gpu/nvxx/pgraph/debug_registers.cpp"
        "src/component/gpu/nvxx/pgraph/memory_config.h"
        "src/component/gpu/nvxx/pgraph/memory_config.cpp"
        "src/component/gpu/nvxx/pgraph/rdi.h"
        "src/component/gpu/nvxx/pgraph/rdi.cpp"
        "src/component/gpu/nvxx/pgraph/vsh.h"
        "src/component/gpu/nvxx/pgraph/vsh.cpp"
        "src/component/gpu/nvxx/texture/swizzle.h"
        "src/component/gpu/nvxx/texture/format.h"
        "src/component/gpu/nvxx/texture/format.cpp"
        "src/component/gpu/nvxx/render_batch.h"
        "src/component/gpu/nvxx/render_batch.cpp"
        "src/component/gpu/nvxx/render_record.cpp"
        "src/component/gpu/nvxx/inspect.h"
        "src/component/gpu/nvxx/inspect.cpp"
        "src/component/gpu/nvxx/pgraph/target_blend.h"
        "src/component/gpu/nvxx/pgraph/target_blend.cpp"
        "src/system/xbox/gpu/pci.h"
        "src/system/xbox/xbox_catalog.cpp"
        "src/system/xbox/xbox_catalog.h"
        "src/system/pc/pc_bus.cpp"
        "src/system/pc/pc_bus.h"
        "src/component/cpu/x86/host_mmu/host_mmu.cpp"
        "src/component/cpu/x86/host_mmu/host_mmu.h"
        "src/system/pc/pc_guestmem.cpp"
        "src/system/pc/pc_glide.cpp"
        "src/system/pc/pc_isapnp.cpp"
        "src/system/pc/pc_sb16.cpp"
        "src/system/pc/pc_catalog.cpp"
        "src/system/pc/pc_catalog.h"
        "src/system/pc/pc_device_interfaces.h"
        "src/system/pc/pc_input_devices.cpp"
        "src/system/pc/pc_input_devices.h"
        "src/system/apple2/apple2_catalog.cpp"
        "src/system/apple2/apple2_catalog.h"
        "src/system/apple2/apple2_input_devices.cpp"
        "src/system/apple2/apple2_input_devices.h"
        "src/system/atari2600/atari2600_catalog.cpp"
        "src/system/atari2600/atari2600_catalog.h"
        "src/system/dreamcast/dc_catalog.cpp"
        "src/system/dreamcast/dc_catalog.h"
        "src/system/dreamcast/maple/dc_peripheral_devices.cpp"
        "src/system/dreamcast/maple/dc_peripheral_devices.h"
        "src/system/nes/nes_catalog.cpp"
        "src/system/nes/nes_catalog.h"
        "src/system/ps1/ps1_catalog.cpp"
        "src/system/ps1/ps1_catalog.h"
        "src/system/gb/gb_catalog.cpp"
        "src/system/gb/gb_catalog.h"
        "src/system/gba/gba_catalog.cpp"
        "src/system/gba/gba_catalog.h"
        "src/system/nds/nds_catalog.cpp"
        "src/system/nds/nds_catalog.h"
        "src/system/snes/snes_catalog.cpp"
        "src/system/snes/snes_catalog.h"
        "src/system/sms_gg/sms_gg_catalog.cpp"
        "src/system/sms_gg/sms_gg_catalog.h"
        "src/system/pv1000/pv1000_catalog.cpp"
        "src/system/pv1000/pv1000_catalog.h"
        "src/system/cosmac_vip/cosmac_vip_catalog.cpp"
        "src/system/cosmac_vip/cosmac_vip_catalog.h"
        "src/system/neogeo/neogeo_catalog.cpp"
        "src/system/neogeo/neogeo_catalog.h"
        "src/system/ngp/ngp_catalog.cpp"
        "src/system/ngp/ngp_catalog.h"
        "src/system/tg16/tg16_catalog.cpp"
        "src/system/tg16/tg16_catalog.h"
        "src/system/tg16/tg16_multitap.cpp"
        "src/system/tg16/tg16_multitap.h"
        "src/system/genesis/genesis_catalog.cpp"
        "src/system/genesis/genesis_catalog.h"
        "src/system/mac/mac_catalog.cpp"
        "src/system/mac/mac_catalog.h"
        "src/system/mac/mac_input_devices.cpp"
        "src/system/mac/mac_input_devices.h"
        "src/helpers/catalog_hid_common.h"
        "src/system/pc/pc_clock.h"
        "src/system/pc/pc_hostdir.cpp"
        "src/system/pc/pc_shfs.cpp"
        "src/system/pc/pc_vga.h"
        "src/component/audio/ymf262/ymf262.cpp"
        "src/component/audio/ymf262/ymf262.h"
        "src/component/misc/pic8259/pic8259.h"
        "src/component/misc/pit8254/pit8254.h"
        "src/component/misc/kbc8042/kbc8042.h"
        "src/component/misc/mc146818/mc146818.h"
        "src/component/misc/dma8237/dma8237.h"
        "src/component/misc/fdc82077/fdc82077.h"
        "src/component/misc/uart8250/uart8250.h"
        "src/component/misc/uart8250/serial_mouse.h"
        "src/component/misc/ata/ata.h"
        "src/component/misc/ata/ata.cpp"
        "src/component/misc/ata/bus_master.h"
        "src/component/misc/ata/bus_master.cpp"
        "src/component/misc/ata/sata_link.h"
        "src/component/misc/piix4/smbus.h"
        "src/component/misc/piix4/smbus.cpp"
        "src/component/misc/piix4/spd.h"
        "src/component/cpu/x86/x86.cpp"
        "src/component/cpu/x86/x86_8086.cpp"
        "src/component/cpu/x86/x86_286.cpp"
        "src/component/cpu/x86/x86_386.cpp"
        "src/component/cpu/x86/x86_486.cpp"
        "src/component/cpu/x86/x86_p5.cpp"
        "src/component/cpu/x86/x86_p2.cpp"
        "src/component/cpu/x86/x86_p3.cpp"
        "src/component/cpu/x86/x86_native.cpp"
        "src/component/cpu/x86/x86_native_p5.cpp"
        "src/component/cpu/x86/x86_native_p2.cpp"
        "src/component/cpu/x86/x86_native_p3.cpp"
        "src/component/cpu/x86/native/para/x86_para.cpp"
        "src/component/cpu/x86/x86.h"
        "src/component/cpu/x86/x86_internal.h"
        "src/component/cpu/x86/x87.h"
        "src/component/cpu/x86/x86_disassembler.cpp"
        "src/component/cpu/x86/x86_disassembler.h"
        "src/component/cpu/sm83/sm83.cpp"
        "src/component/cpu/sm83/sm83.h"
        "src/component/cpu/sm83/sm83_disassembler.cpp"
        "src/component/cpu/sm83/sm83_disassembler.h"
        "src/component/cpu/sm83/sm83_misc.h"
        "src/component/cpu/sm83/sm83_opcodes.h"
        "src/component/cpu/sm83/sm83_opcodes.cpp"
        "src/component/cpu/m6502/m6502.h"
        "src/component/cpu/m6502/m6502.cpp"
        "src/component/cpu/m6502/m6502_disassembler.h"
        "src/component/cpu/m6502/m6502_disassembler.cpp"
        "src/component/cpu/m6502/nesm6502_opcodes.h"
        "src/component/cpu/m6502/nesm6502_opcodes.cpp"
        "src/component/cpu/m6502/m6502_opcodes.cpp"
        "src/component/cpu/m6502/m6502_opcodes.h"
        "src/component/cpu/spc700/spc700.cpp"
        "src/component/cpu/spc700/spc700.h"
        "src/component/cpu/spc700/spc700_boot_rom.h"
        "src/component/cpu/spc700/spc700_disassembler.cpp"
        "src/component/cpu/spc700/spc700_disassembler.h"
        "src/component/cpu/spc700/spc700_generated_opcodes.cpp"
        "src/component/cpu/z80/z80.cpp"
        "src/component/cpu/z80/z80.h"
        "src/component/cpu/z80/z80_disassembler.cpp"
        "src/component/cpu/z80/z80_disassembler.h"
        "src/component/cpu/z80/z80_opcodes.cpp"
        "src/component/cpu/z80/z80_opcodes.h"
        "src/component/cpu/wdc65816/wdc65816.cpp"
        "src/component/cpu/wdc65816/wdc65816.h"
        "src/component/cpu/wdc65816/wdc65816_disassembler.cpp"
        "src/component/cpu/wdc65816/wdc65816_disassembler.h"
        "src/component/cpu/wdc65816/wdc65816_generated_opcodes.cpp"
        "src/system/zxspectrum/tape_deck.cpp"
        "src/system/zxspectrum/tape_deck.h"
        "src/system/zxspectrum/ula.cpp"
        "src/system/zxspectrum/ula.h"
        "src/system/zxspectrum/zxspectrum.cpp"
        "src/system/zxspectrum/zxspectrum.h"
        "src/system/zxspectrum/zxspectrum_catalog.cpp"
        "src/system/zxspectrum/zxspectrum_catalog.h"
        "src/system/zxspectrum/zxspectrum_bus.cpp"
        "src/system/zxspectrum/zxspectrum_bus.h"
        "src/component/cpu/ppc/ppc.h"
        "src/component/cpu/ppc/ppc_op_ids.h"
        "src/component/cpu/ppc/ppc.cpp"
        "src/component/cpu/ppc/ppc_ops.cpp"
        "src/component/cpu/ppc/ppc_fpu.cpp"
        "src/component/cpu/ppc/ppc_vmx.cpp"
        "src/component/cpu/ppc/ppc_tlb.cpp"
        "src/component/cpu/ppc/ppc_disassembler.cpp"
        "src/component/cpu/ppc/host_mmu/ppc_host_mmu.h"
        "src/component/cpu/ppc/host_mmu/ppc_host_mmu.cpp"
        "src/component/cpu/ppc/ci/ppc_ci.h"
        "src/component/cpu/ppc/ci/ppc_ci.cpp"
        "src/component/cpu/ppc/ci/ppc_ci_fault.h"
        "src/component/cpu/ppc/ci/ppc_ci_fault.cpp"
        "src/component/cpu/ppc/jit/a64.h"
        "src/component/cpu/ppc/jit/ppc_jit.h"
        "src/component/cpu/ppc/jit/ppc_jit.cpp"
        "src/component/cpu/ppc/jit/ppc_mir.cpp"
        "src/component/cpu/ppc/jit/ppc_x64.cpp"
        "src/component/cpu/ppc/jit/x64.h"
        "src/system/xbox360/xbox360.h"
        "src/system/xbox360/xbox360.cpp"
        "src/system/xbox360/xbox360_run.cpp"
        "src/system/xbox360/xbox360_timing.cpp"
        "src/system/xbox360/xbox360_interrupts.cpp"
        "src/system/xbox360/xbox360_waits.cpp"
        "src/system/xbox360/xbox360_host_calls.cpp"
        "src/system/xbox360/xbox360_diagnostics.cpp"
        "src/system/xbox360/xbox360_bus.h"
        "src/system/xbox360/xbox360_internal.h"
        "src/system/xbox360/xbox360_memory.cpp"
        "src/system/xbox360/xbox360_translate.cpp"
        "src/system/xbox360/xbox360_io.cpp"
        "src/system/xbox360/xbox360_drive_timing.cpp"
        "src/system/xbox360/xbox360_dvd.cpp"
        "src/system/xbox360/xbox360_profiles.cpp"
        "src/system/xbox360/xbox360_start_title.cpp"
        "src/system/xbox360/xbox360_titles.cpp"
        "src/system/xbox360/xbox360_hdd.cpp"
        "src/system/xbox360/xbox360_settings.h"
        "src/system/xbox360/xbox360_settings.cpp"
        "src/system/xbox360/xbox360_setup.h"
        "src/system/xbox360/xbox360_setup.cpp"
        "src/system/xbox360/usb/xbox360_controller.h"
        "src/system/xbox360/usb/xbox360_controller.cpp"
        "src/system/xbox360/xbox360_firmware.cpp"
        "src/system/xbox360/xbox360_iic.h"
        "src/system/xbox360/xbox360_iic.cpp"
        "src/system/xbox360/xbox360_sata.h"
        "src/system/xbox360/xbox360_sata.cpp"
        "src/system/xbox360/xbox360_audio.h"
        "src/system/xbox360/xbox360_audio.cpp"
        "src/system/xbox360/xbox360_xma.h"
        "src/system/xbox360/xbox360_xma.cpp"
        "src/component/audio/xma/xma_frame.h"
        "src/component/audio/xma/xma_frame.cpp"
        "src/component/audio/xma/xma_tables.h"
        "src/component/audio/xma/xma_tables.cpp"
        "src/component/audio/xma/xma_cache.h"
        "src/component/audio/xma/xma_cache.cpp"
        "src/system/xbox360/xbox360_ethernet.h"
        "src/system/xbox360/xbox360_ethernet.cpp"
        "src/system/xbox360/xbox360_sfcx.cpp"
        "src/system/xbox360/xbox360_soc.h"
        "src/system/xbox360/xbox360_soc.cpp"
        "src/system/xbox360/xbox360_pci.h"
        "src/system/xbox360/xbox360_pci.cpp"
        "src/system/xbox360/xbox360_bar_registers.h"
        "src/system/xbox360/xbox360_bar_registers.cpp"
        "src/system/xbox360/xbox360_smc.h"
        "src/system/xbox360/xbox360_smc.cpp"
        "src/system/xbox360/gpu/xbox360_gpu.h"
        "src/system/xbox360/gpu/xbox360_gpu.cpp"
        "src/system/xbox360/gpu/xenos_display.cpp"
        "src/system/xbox360/gpu/xenos_cp.cpp"
        "src/system/xbox360/gpu/xenos_cp_mmio.cpp"
        "src/system/xbox360/gpu/xenos_cp_kept.cpp"
        "src/system/xbox360/gpu/xenos_edram.cpp"
        "src/system/xbox360/gpu/xenos_ucode.cpp"
        "src/system/xbox360/gpu/xenos_draw.cpp"
        "src/system/xbox360/gpu/xenos_draw_shaders.cpp"
        "src/system/xbox360/gpu/xenos_shader_scan.cpp"
        "src/system/xbox360/gpu/xenos_dump.cpp"
        "src/system/xbox360/gpu/xenos_export.cpp"
        "src/system/xbox360/gpu/xenos_texture.cpp"
        "src/system/xbox360/xbox360_patches.cpp"
        "src/system/xbox360/xbox360_wait_loop.cpp"
        "src/system/xbox360/xbox360_catalog.h"
        "src/system/xbox360/xbox360_catalog.cpp"
        "src/system/galaksija/galaksija.cpp"
        "src/system/galaksija/galaksija.h"
        "src/system/galaksija/galaksija_catalog.cpp"
        "src/system/galaksija/galaksija_catalog.h"
        "src/system/galaksija/galaksija_bus.cpp"
        "src/system/galaksija/galaksija_bus.h"
        "src/system/galaksija/galaksija_debugger.cpp"
        "src/system/galaksija/galaksija_debugger.h"
        "src/system/nes/nes.h"
        "src/system/nes/nes.cpp"
        "src/system/nes/nes_clock.cpp"
        "src/system/nes/nes_clock.h"
        "src/system/nes/nes_ppu.cpp"
        "src/system/nes/nes_ppu.h"
        "src/component/audio/nes_apu/nes_apu.cpp"
        "src/component/audio/nes_apu/nes_apu.h"
        "src/component/audio/sn76489/sn76489.cpp"
        "src/component/audio/sn76489/sn76489.h"
        "src/component/audio/ay_3_8910/ay_3_8910.h"
        "src/component/audio/ay_3_8910/ay_3_8910.cpp"
        "src/system/nes/nes_cart.cpp"
        "src/system/nes/nes_cart.h"
        "src/system/nes/nes_cpu.cpp"
        "src/system/nes/nes_cpu.h"
        "src/system/nes/nes_debugger.cpp"
        "src/system/nes/nes_debugger.h"
        "src/system/nes/nes_serialize.cpp"
        "src/system/nes/nes_serialize.h"
        "src/system/nes/mappers/mapper.h"
        "src/system/nes/mappers/mapper.h"
        "src/system/nes/mappers/mapper.h"
        "src/system/nes/mappers/nrom.cpp"
        "src/system/nes/mappers/nrom.h"
        "src/system/nes/mappers/mmc3b_dxrom/mmc3b_dxrom.cpp"
        "src/system/nes/mappers/mmc3b_dxrom/mmc3b_dxrom.h"
        "src/system/nes/mappers/mmc3b_dxrom/a12_watcher.cpp"
        "src/system/nes/mappers/mmc3b_dxrom/a12_watcher.h"
        "src/system/nes/mappers/axrom.cpp"
        "src/system/nes/mappers/axrom.h"
        "src/system/nes/mappers/uxrom.cpp"
        "src/system/nes/mappers/uxrom.h"
        "src/system/nes/mappers/cnrom_gnrom_jf11_jf14_color_dreams.cpp"
        "src/system/nes/mappers/cnrom_gnrom_jf11_jf14_color_dreams.h"
        "src/system/nes/mappers/mmc1_sxrom.cpp"
        "src/system/nes/mappers/mmc1_sxrom.h"
        "src/system/nes/mappers/vrc_2b_2e_4f.cpp"
        "src/system/nes/mappers/vrc_2b_2e_4f.h"
        "src/system/nes/mappers/sunsoft_5_7.cpp"
        "src/system/nes/mappers/sunsoft_5_7.h"
        "src/system/nes/mappers/mmc5.cpp"
        "src/system/nes/mappers/mmc5.h"
        "src/system/nes/mappers/nes_memmap.cpp"
        "src/system/nes/mappers/nes_memmap.h"
        "src/system/gb/cart.cpp"
        "src/system/gb/cart.h"
        "src/system/gb/gb.cpp"
        "src/system/gb/gb.h"
        "src/system/gb/gb_bus.cpp"
        "src/system/gb/gb_bus.h"
        "src/system/gb/gb_clock.cpp"
        "src/system/gb/gb_clock.h"
        "src/system/gb/gb_cpu.cpp"
        "src/system/gb/gb_cpu.h"
        "src/system/gb/gb_debugger.cpp"
        "src/system/gb/gb_debugger.h"
        "src/system/gb/gb_enums.h"
        "src/system/gb/gb_ppu.cpp"
        "src/system/gb/gb_ppu.h"
        "src/system/gb/gb_serialize.cpp"
        "src/system/gb/gb_serialize.h"
        "src/system/gb/mappers/mapper.cpp"
        "src/system/gb/mappers/mapper.h"
        "src/system/gb/mappers/mbc1.cpp"
        "src/system/gb/mappers/mbc1.h"
        "src/system/gb/mappers/mbc2.cpp"
        "src/system/gb/mappers/mbc2.h"
        "src/system/gb/mappers/mbc3.cpp"
        "src/system/gb/mappers/mbc3.h"
        "src/system/gb/mappers/mbc5.cpp"
        "src/system/gb/mappers/mbc5.h"
        "src/system/gb/mappers/no_mapper.cpp"
        "src/system/gb/mappers/no_mapper.h"
        "src/system/snes/gauss_table.h"
        "src/system/snes/r5a22.cpp"
        "src/system/snes/r5a22.h"
        "src/system/snes/snes.cpp"
        "src/system/snes/snes.h"
        "src/system/snes/snes_apu.cpp"
        "src/system/snes/snes_apu.h"
        "src/system/snes/snes_bus.cpp"
        "src/system/snes/snes_bus.h"
        "src/system/snes/snes_cart.cpp"
        "src/system/snes/snes_cart.h"
        "src/system/snes/snes_clock.cpp"
        "src/system/snes/snes_clock.h"
        "src/system/snes/snes_controller_port.cpp"
        "src/system/snes/snes_controller_port.h"
        "src/system/snes/snes_debugger.cpp"
        "src/system/snes/snes_debugger.h"
        "src/system/snes/snes_mem.cpp"
        "src/system/snes/snes_mem.h"
        "src/system/snes/snes_ppu.cpp"
        "src/system/snes/snes_ppu.h"
        "src/system/snes/snesdefs.h"
        "src/system/tg16/tg16.cpp"
        "src/system/tg16/tg16.h"
        "src/system/tg16/tg16_bus.cpp"
        "src/system/tg16/tg16_bus.h"
        "src/system/tg16/tg16_arcade_card.cpp"
        "src/system/tg16/tg16_arcade_card.h"
        "src/system/tg16/tg16_cdrom.cpp"
        "src/system/tg16/tg16_cdrom.h"
        "src/system/tg16/tg16_cart.cpp"
        "src/system/tg16/tg16_cart.h"
        "src/system/tg16/tg16_db.cpp"
        "src/system/tg16/tg16_db.h"
        "src/system/tg16/tg16_clock.cpp"
        "src/system/tg16/tg16_clock.h"
        "src/system/tg16/tg16_controllerport.cpp"
        "src/system/tg16/tg16_controllerport.h"
        "src/system/tg16/tg16_debugger.cpp"
        "src/system/tg16/tg16_debugger.h"
        "src/component/controller/tg16b2/tg16b2.cpp"
        "src/component/controller/tg16b2/tg16b2.h"
        "src/system/genesis/genesis.cpp"
        "src/system/genesis/genesis.h"
        "src/system/genesis/genesis_bus.cpp"
        "src/system/genesis/genesis_bus.h"
        "src/system/genesis/genesis_cart.cpp"
        "src/system/genesis/genesis_cart.h"
        "src/system/genesis/genesis_eeprom.cpp"
        "src/system/genesis/genesis_eeprom.h"
        "src/system/genesis/genesis_clock.cpp"
        "src/system/genesis/genesis_clock.h"
        "src/system/genesis/genesis_controllerport.cpp"
        "src/system/genesis/genesis_controllerport.h"
        "src/system/genesis/genesis_debugger.cpp"
        "src/system/genesis/genesis_debugger.h"
        "src/system/genesis/genesis_serialize.cpp"
        "src/system/genesis/genesis_serialize.h"
        "src/system/genesis/genesis_vdp.cpp"
        "src/system/genesis/genesis_vdp.h"
        "src/system/genesis/mars/mars.cpp"
        "src/system/genesis/mars/mars_serialize.cpp"
        "src/system/genesis/mars/mars_timing.cpp"
        "src/system/genesis/mars/mars_bus.cpp"
        "src/system/genesis/mars/mars_registers.cpp"
        "src/system/genesis/mars/m32x_vdp.cpp"
        "src/system/genesis/mars/mars_audio.cpp"
        "src/system/genesis/mars/m32x_pwm.cpp"
        "src/system/genesis/mars/mars.h"
        "src/system/genesis/mars/m32x_vdp.h"
        "src/system/genesis/mars/m32x_pwm.h"
        "src/component/controller/genesis3/genesis3.cpp"
        "src/component/controller/genesis3/genesis3.h"
        "src/component/controller/genesis6/genesis6.cpp"
        "src/component/controller/genesis6/genesis6.h"
        "src/component/audio/ym2612/ym2612.cpp"
        "src/component/audio/ym2612/ym2612.h"
        "src/helpers/int.h"
        "src/helpers/work_pool.cpp"
        "src/helpers/xbe_patch.cpp"
        "src/helpers/work_pool.h"
        "src/helpers/own_core.cpp"
        "src/helpers/own_core.h"
        "src/helpers/ram_write_log.cpp"
        "src/helpers/ram_write_log.h"
        "src/helpers/host_info.cpp"
        "src/helpers/host_info.h"
        "src/helpers/host_memory/process_faults.cpp"
        "src/helpers/host_memory/process_faults.h"
        "src/helpers/host_memory/process_host.cpp"
        "src/helpers/host_memory/process_host.h"
        "src/helpers/host_memory/code_memory.cpp"
        "src/helpers/host_memory/code_memory.h"
        "src/helpers/irq_multiplexer.cpp"
        "src/helpers/irq_multiplexer.h"
        "src/helpers/elf_helpers.cpp"
        "src/helpers/elf_helpers.h"
        "src/helpers/bitbuffer.cpp"
        "src/helpers/bitbuffer.h"
        "src/helpers/irq_multiplexer.cpp"
        "src/helpers/irq_multiplexer.h"
        "src/helpers/debugger/debugger.cpp"
        "src/helpers/debugger/debugger.h"
        "src/helpers/jsm_string.cpp"
        "src/helpers/host_time_zone.cpp"
        "src/helpers/host_language.h"
        "src/helpers/host_language.cpp"
        "src/helpers/host_time_zone.h"
        "src/helpers/jsm_string.h"
        "src/helpers/buf.cpp"
        "src/helpers/buf.h"
        "src/helpers/physical_io.cpp"
        "src/helpers/physical_io.h"
        "src/helpers/physical_io_types.h"
        "src/helpers/hardware_catalog.cpp"
        "src/helpers/hardware_catalog.h"
        "src/helpers/media_creation.cpp"
        "src/helpers/media_creation.h"
        "src/machines/hardware_catalog_builtin.cpp"
        "src/machines/hardware_catalog_builtin.h"
        "src/helpers/hardware_configuration.cpp"
        "src/helpers/hardware_configuration.h"
        "src/helpers/machine_instance.cpp"
        "src/helpers/machine_instance.h"
        "src/machines/construct_core.cpp"
        "src/machines/construct_core.h"
        "src/helpers/hardware_session.cpp"
        "src/helpers/hardware_session.h"
        "src/helpers/user.cpp"
        "src/helpers/user.h"
        "src/helpers/sram.cpp"
        "src/helpers/sram.h"
        "src/helpers/img.cpp"
        "src/helpers/img.h"
        "src/helpers/scheduler.cpp"
        "src/helpers/scheduler.h"
        "src/helpers/input_record.cpp"
        "src/helpers/input_record.h"
        "src/helpers/file_exists.cpp"
        "src/helpers/file_exists.h"
        "src/helpers/sha1.cpp"
        "src/helpers/sha1.h"
        "src/helpers/disk_piece.h"
        "src/helpers/machine_nvram.h"
        "src/helpers/resident_disk.h"
        "src/helpers/resident_disk.cpp"
        "src/helpers/qcow2/qcow2_cache.cpp"
        "src/helpers/qcow2/qcow2_cache.h"
        "src/helpers/qcow2/qcow2_check.cpp"
        "src/helpers/qcow2/qcow2_create.cpp"
        "src/helpers/qcow2/qcow2_format.cpp"
        "src/helpers/qcow2/qcow2_format.h"
        "src/helpers/qcow2/qcow2_image.cpp"
        "src/helpers/qcow2/qcow2_image.h"
        "src/helpers/qcow2/qcow2_io.h"
        "src/helpers/qcow2/qcow2_snapshot.cpp"
        "src/helpers/qcow2/qcow2_write.cpp"
        "src/helpers/fatx/fatx.h"
        "src/helpers/fatx/fatx_check.cpp"
        "src/helpers/fatx/fatx_format.cpp"
        "src/helpers/fatx/fatx_io.cpp"
        "src/helpers/fatx/fatx_volume.cpp"
        "src/helpers/fatx/xbox_saves.cpp"
        "src/helpers/fatx/xbox_soundtracks.cpp"
        "src/helpers/fatx/xbox_soundtracks.h"
        "src/helpers/fatx/xbox_saves.h"
        "src/helpers/fatx/xbox_save_signing.cpp"
        "src/helpers/fatx/xbox_save_signing.h"
        "src/helpers/fatx/xpr_icon.cpp"
        "src/helpers/fatx/xpr_icon.h"
        "src/helpers/fatx/xbox360_content.cpp"
        "src/helpers/fatx/xbox360_content.h"
        "src/helpers/fatx/xbox_content.cpp"
        "src/helpers/fatx/xbox_content.h"
        "src/helpers/machine_container.h"
        "src/helpers/machine_container.cpp"
        "src/helpers/simplebuf.cpp"
        "src/helpers/simplebuf.h"
        "src/helpers/debug.cpp"
        "src/helpers/debug.h"
        "src/machines/sys_interface.cpp"
        "src/helpers/sys_interface.h"
        "src/helpers/serialize/serialize.cpp"
        "src/helpers/serialize/serialize.h"
        "src/helpers/debugger/console.cpp"
        "src/helpers/debugger/gdbstub.cpp"
        "src/helpers/debugger/gdbstub.h"
        "src/helpers/debugger/dbglog.cpp"
        "src/helpers/debugger/dbglog.h"
        "src/helpers/debugger/debugger.cpp"
        "src/helpers/debugger/debugger.h"
        "src/helpers/debugger/debuggerdefs.h"
        "src/helpers/debugger/disassembly.cpp"
        "src/helpers/debugger/events.cpp"
        "src/helpers/debugger/memory.cpp"
        "src/helpers/cvec.cpp"
        "src/helpers/cvec.h"
        "src/system/ps1/ps1.cpp"
        "src/system/ps1/ps1.h"
        "src/system/ps1/ps1_serialize.cpp"
        "src/system/ps1/ps1_bus.cpp"
        "src/system/ps1/ps1_bus.h"
        "src/system/ps1/ps1_debugger.cpp"
        "src/system/ps1/ps1_debugger.h"
        "src/system/ps1/ps1_dma.cpp"
        "src/system/ps1/ps1_dma.h"
        "src/system/ps1/ps1_spu.cpp"
        "src/system/ps1/ps1_spu.h"
        "src/system/ps1/ps1_clock.cpp"
        "src/system/ps1/ps1_clock.h"
        "src/system/ps1/ps1_timers.cpp"
        "src/system/ps1/ps1_timers.h"
        "src/system/ps1/cdrom/ps1_cdrom.cpp"
        "src/system/ps1/cdrom/ps1_cdrom.h"
        "src/system/ps1/gpu/ps1_gpu.cpp"
        "src/system/ps1/gpu/ps1_gpu.h"
        "src/system/ps1/gpu/pixel_helpers.cpp"
        "src/system/ps1/gpu/pixel_helpers.h"
        "src/system/ps1/gpu/rasterize_tri.h"
        "src/system/ps1/peripheral/ps1_digital_pad.cpp"
        "src/system/ps1/peripheral/ps1_digital_pad.h"
        "src/system/ps1/peripheral/ps1_memcard.cpp"
        "src/system/ps1/peripheral/ps1_memcard.h"
        "src/system/ps1/peripheral/ps1_peripheral_devices.cpp"
        "src/system/ps1/peripheral/ps1_peripheral_devices.h"
        "src/system/ps1/peripheral/ps1_sio.cpp"
        "src/system/ps1/peripheral/ps1_sio.h"
        "src/system/nds/nds.cpp"
        "src/system/nds/nds.h"
        "src/system/nds/nds_apu.cpp"
        "src/system/nds/nds_apu.h"
        "src/system/nds/nds_bus.cpp"
        "src/system/nds/nds_bus.h"
        "src/system/nds/nds_clock.cpp"
        "src/system/nds/nds_clock.h"
        "src/system/nds/nds_controller.cpp"
        "src/system/nds/nds_controller.h"
        "src/system/nds/nds_sm64_hack.cpp"
        "src/system/nds/nds_debugger.cpp"
        "src/system/nds/nds_debugger.h"
        "src/system/nds/nds_dma.cpp"
        "src/system/nds/nds_dma.h"
        "src/system/nds/nds_ipc.cpp"
        "src/system/nds/nds_ipc.h"
        "src/system/nds/nds_irq.cpp"
        "src/system/nds/nds_irq.h"
        "src/system/nds/nds_ppu.cpp"
        "src/system/nds/nds_ppu.h"
        "src/system/nds/nds_regs.h"
        "src/system/nds/nds_rtc.cpp"
        "src/system/nds/nds_rtc.h"
        "src/system/nds/nds_spi.cpp"
        "src/system/nds/nds_spi.h"
        "src/system/nds/nds_timers.cpp"
        "src/system/nds/nds_timers.h"
        "src/system/nds/nds_vram.cpp"
        "src/system/nds/nds_vram.h"
        "src/system/nds/3d/nds_3dmath.cpp"
        "src/system/nds/3d/nds_3dmath.h"
        "src/system/nds/3d/nds_ge.cpp"
        "src/system/nds/3d/nds_ge.h"
        "src/system/nds/3d/nds_re.cpp"
        "src/system/nds/3d/nds_re.h"
        "src/system/nds/cart/nds_cart.cpp"
        "src/system/nds/cart/nds_cart.h"
        "src/system/nds/cart/nds_eeprom.cpp"
        "src/system/nds/cart/nds_eeprom.h"
        "src/system/nds/cart/nds_flash.cpp"
        "src/system/nds/cart/nds_flash.h"
        "src/system/nes/nes_bus.cpp"
        "src/system/nes/nes_bus.h"
        "src/system/snes/snes_serialize.cpp"
        "src/system/snes/snes_serialize.h"
        "src/component/cpu/huc6280/huc6280.cpp"
        "src/component/cpu/huc6280/huc6280.h"
        "src/component/cpu/huc6280/huc6280_disassembler.cpp"
        "src/component/cpu/huc6280/huc6280_disassembler.h"
        "src/component/cpu/huc6280/huc6280_misc.h"
        "src/component/cpu/huc6280/huc6280_opcodes.cpp"
        "src/component/cpu/huc6280/huc6280_opcodes.h"
        "src/component/audio/huc6280_psg/huc6280_psg.cpp"
        "src/component/audio/huc6280_psg/huc6280_psg.h"
        "src/component/gpu/huc6260/huc6260.cpp"
        "src/component/gpu/huc6260/huc6260.h"
        "src/component/gpu/huc6270/huc6270.cpp"
        "src/component/gpu/huc6270/huc6270.h"
        "src/component/gpu/huc6202/huc6202.cpp"
        "src/component/gpu/huc6202/huc6202.h"
        "src/component/cpu/cdp1802/cdp1802.cpp"
        "src/component/cpu/cdp1802/cdp1802.h"
        "src/component/cpu/cdp1802/cdp1802_instructions.cpp"
        "src/component/cpu/cdp1802/cdp1802_instructions.h"
        "src/component/cpu/cdp1802/cdp1802_disassembler.cpp"
        "src/component/cpu/cdp1802/cdp1802_disassembler.h"
        "src/system/mac/mac.cpp"
        "src/system/mac/quadra/quadra.cpp"
        "src/system/mac/quadra/quadra_bus.cpp"
        "src/system/mac/quadra/quadra_swim.cpp"
        "src/system/mac/quadra/quadra_audio.cpp"
        "src/system/mac/quadra/quadra_dafb.cpp"
        "src/system/mac/quadra/quadra_rtc.cpp"
        "src/system/mac/quadra/quadra_display.cpp"
        "src/system/mac/quadra/quadra.h"
        "src/system/mac/quadra/quadra_bus.h"
        "src/system/mac/mac.h"
        "src/system/mac/mac_debugger.cpp"
        "src/system/mac/mac_debugger.h"
        "src/system/mac/mac_display.cpp"
        "src/system/mac/mac_display.h"
        "src/system/mac/mac_bus.cpp"
        "src/system/mac/mac_bus.h"
        "src/system/mac/mac_iwm.cpp"
        "src/system/mac/mac_iwm.h"
        "src/system/gba/gba.cpp"
        "src/system/gba/gba.h"
        "src/system/gba/gba_apu.cpp"
        "src/system/gba/gba_apu.h"
        "src/system/gba/gba_bus.cpp"
        "src/system/gba/gba_bus.h"
        "src/system/gba/gba_clock.cpp"
        "src/system/gba/gba_clock.h"
        "src/system/gba/gba_controller.cpp"
        "src/system/gba/gba_controller.h"
        "src/system/gba/gba_debugger.cpp"
        "src/system/gba/gba_debugger.h"
        "src/system/gba/gba_dma.cpp"
        "src/system/gba/gba_dma.h"
        "src/system/gba/gba_ppu.cpp"
        "src/system/gba/gba_ppu.h"
        "src/system/gba/gba_timers.cpp"
        "src/system/gba/gba_timers.h"
        "src/system/gba/cart/eeprom.cpp"
        "src/system/gba/cart/eeprom.h"
        "src/system/gba/cart/flash.cpp"
        "src/system/gba/cart/flash.h"
        "src/system/gba/cart/gba_cart.cpp"
        "src/system/gba/cart/gba_cart.h"
        "src/system/gba/cart/sram.cpp"
        "src/system/gba/cart/sram.h"
        "src/system/cosmac_vip/cosmac_vip.cpp"
        "src/system/cosmac_vip/cosmac_vip.h"
        "src/system/cosmac_vip/vip_bus.cpp"
        "src/system/cosmac_vip/vip_bus.h"
        "src/component/gpu/cdp1861/cdp1861.cpp"
        "src/component/gpu/cdp1861/cdp1861.h"
        "src/system/cosmac_vip/vip_clock.cpp"
        "src/system/cosmac_vip/vip_clock.h"
        "src/system/cosmac_vip/vip_serialize.cpp"
        "src/system/cosmac_vip/vip_serialize.h"
        "src/system/cosmac_vip/vip_debugger.cpp"
        "src/system/cosmac_vip/vip_debugger.h"
        "src/system/sms_gg/sms_gg_bus.cpp"
        "src/system/sms_gg/sms_gg_bus.h"
        "src/system/commodore64/commodore64.cpp"
        "src/system/commodore64/commodore64.h"
        "src/system/commodore64/c64_catalog.cpp"
        "src/system/commodore64/c64_catalog.h"
        "src/system/commodore64/c64_bus.cpp"
        "src/system/commodore64/c64_bus.h"
        "src/system/commodore64/vic2.cpp"
        "src/system/commodore64/vic2.h"
        "src/system/commodore64/c64_clock.cpp"
        "src/system/commodore64/c64_clock.h"
        "src/system/commodore64/c64_debugger.cpp"
        "src/system/commodore64/c64_debugger.h"
        "src/system/commodore64/c64_mem.cpp"
        "src/system/commodore64/c64_mem.h"
        "src/system/commodore64/c64_vic2_color.cpp"
        "src/system/commodore64/c64_vic2_color.h"
        "src/component/audio/m6581/m6581.cpp"
        "src/component/audio/m6581/m6581.h"
        "src/system/commodore64/c64_serialize.cpp"
        "src/system/commodore64/c64_serialize.h"
        "src/component/misc/m6526/m6526.cpp"
        "src/component/misc/m6526/m6526.h"
        "src/component/misc/apple_iwm/apple_iwm.cpp"
        "src/component/misc/apple_iwm/apple_iwm.h"
        "src/component/misc/via6522/via6522.cpp"
        "src/component/misc/z8530/z8530.cpp"
        "src/component/misc/z8530/z8530.h"
        "src/component/scsi/ncr53c96.cpp"
        "src/component/scsi/scsi_audio_cd.cpp"
        "src/component/scsi/scsi_device.cpp"
        "src/component/misc/via6522/via6522.h"
        "src/system/commodore64/c64_keyboard.cpp"
        "src/system/commodore64/c64_keyboard.h"
        "src/system/commodore64/c64_joypad.cpp"
        "src/system/commodore64/c64_joypad.h"
        "src/system/gba/gba_serialize.cpp"
        "src/system/gba/gba_serialize.h"
        "src/system/mac/mac_clock.cpp"
        "src/system/mac/mac_clock.h"
        "src/system/mac/mac_via.cpp"
        "src/system/mac/mac_via.h"
        "src/component/floppy/generic_floppy.cpp"
        "src/component/floppy/generic_floppy.h"
        "src/component/floppy/pc_floppy.h"
        "src/component/floppy/mac_floppy.cpp"
        "src/component/floppy/mac_floppy.h"
        "src/component/floppy/apple2_floppy.cpp"
        "src/component/floppy/apple2_floppy.h"
        "src/system/mac/mac_fdd.cpp"
        "src/system/mac/mac_fdd.h"
        "src/system/mac/mac_rtc.cpp"
        "src/system/mac/mac_rtc.h"
        "src/system/mac/mac_regs.h"
        "src/system/mac/mac_serialize.cpp"
        "src/system/mac/mac_serialize.h"
        "src/system/tg16/tg16_serialize.cpp"
        "src/system/tg16/tg16_serialize.h"
        "src/system/mac/mac_source_list.cpp"
        "src/system/mac/mac_source_list.h"
        "src/helpers/debugger/source_list.cpp"
        "src/helpers/better_irq_multiplexer.cpp"
        "src/helpers/better_irq_multiplexer.h"
        "src/system/nds/nds_serialize.cpp"
        "src/system/zxspectrum/zxspectrum_bus.cpp"
        "src/system/zxspectrum/zxspectrum_bus.h"
        "src/system/zxspectrum/zxspectrum_debugger.cpp"
        "src/system/zxspectrum/zxspectrum_debugger.h"
        "src/system/zxspectrum/clock.cpp"
        "src/system/zxspectrum/clock.h"
        "src/helpers/cdrom_formats.cpp"
        "src/helpers/cdrom_formats.h"
        "src/system/ps1/ps1_mdec.cpp"
        "src/system/ps1/ps1_mdec.h"
        "src/helpers/debugger/waveform2.cpp"
        "src/helpers/debugger/waveform2.h"
        "src/helpers/present/sys_present.cpp"
        "src/helpers/present/sys_present.h"
        "src/system/ps1/ps1_display_values.h"
        "src/system/dreamcast/dc_bus.cpp"
        "src/system/dreamcast/dc_bus.h"
        "src/system/dreamcast/dc_flash.cpp"
        "src/system/dreamcast/dc_g1.cpp"
        "src/system/dreamcast/holly/dc_system_bus.cpp"
        "src/system/dreamcast/fastmem/posix.cpp"
        "src/system/dreamcast/fastmem/windows.cpp"
        "src/system/dreamcast/fastmem/stub.cpp"
        "src/system/dreamcast/fastmem/dc_fastmem.h"
        "src/system/dreamcast/dreamcast.cpp"
        "src/system/dreamcast/dc_rtc.cpp"
        "src/system/dreamcast/dc_boot.cpp"
        "src/system/dreamcast/dc_frame_stats.cpp"
        "src/system/dreamcast/fastmem/dc_host_memory.cpp"
        "src/system/dreamcast/dc_options.cpp"
        "src/system/dreamcast/dreamcast.h"
        "src/helpers/minmax.h"
        "src/system/ps1/gpu/drawfuncs.h"
        "src/system/pv1000/pv1000.cpp"
        "src/system/pv1000/pv1000.h"
        "src/system/pv1000/pv1000_bus.cpp"
        "src/system/pv1000/pv1000_bus.h"
        "src/system/pv1000/pv1000_serialize.cpp"
        "src/system/pv1000/pv1000_serialize.h"
        "src/component/gpu/nec_d65010g031/nec_d65010g031.cpp"
        "src/component/gpu/nec_d65010g031/nec_d65010g031.h"
        "src/component/controller/pv1000/pv1000_controller.cpp"
        "src/component/controller/pv1000/pv1000_controller.h"
        "src/system/pv1000/pv1000_debugger.cpp"
        "src/system/pv1000/pv1000_debugger.h"
        "src/system/dreamcast/dc_bus.cpp"
        "src/system/dreamcast/dc_bus.h"
        "src/system/dreamcast/fastmem/posix.cpp"
        "src/system/dreamcast/fastmem/windows.cpp"
        "src/system/dreamcast/fastmem/stub.cpp"
        "src/system/dreamcast/fastmem/dc_fastmem.h"
        "src/system/dreamcast/maple/dc_maple.cpp"
        "src/system/dreamcast/maple/dc_maple.h"
        "src/system/dreamcast/holly/dc_holly.cpp"
        "src/system/dreamcast/holly/texture.cpp"
        "src/system/dreamcast/holly/dc_holly.h"
        "src/system/dreamcast/dc_gdrom.cpp"
        "src/system/dreamcast/dc_gdrom.h"
        "src/component/cpu/sh4/dmac.cpp"
        "src/component/cpu/sh4/dmac.h"
        "src/component/cpu/sh4/debug_log.h"
        "src/system/dreamcast/dc_debugger.cpp"
        "src/system/dreamcast/dc_debugger.h"
        "src/system/dreamcast/aica/dc_aica.cpp"
        "src/system/dreamcast/aica/registers.cpp"
        "src/system/dreamcast/aica/arm.cpp"
        "src/system/dreamcast/aica/arm_lockstep.cpp"
        "src/system/dreamcast/aica/dsp.cpp"
        "src/system/dreamcast/aica/dc_aica.h"
        "src/system/dreamcast/dc_mem.cpp"
        "src/system/dreamcast/dc_mem.h"
        "src/component/cpu/arm32/arm32.cpp"
        "src/component/cpu/arm32/arm32.h"
        "src/component/cpu/arm32/arm32_mir.h"
        "src/component/cpu/arm32/arm32_mir_emit.h"
        "src/component/cpu/arm32/arm32_mir_instructions.h"
        "src/component/cpu/arm32/arm32_mir_compile.h"
        "src/component/cpu/arm32/thumb_instructions.h"
        "src/component/cpu/arm32/arm_instructions.h"
        "src/component/cpu/arm32/nds_cp15.cpp"
        "src/component/cpu/arm32/nds_cp15.h"
        "src/component/cpu/arm32/disassemblers/thumbv4_disassembler.cpp"
        "src/component/cpu/arm32/disassemblers/thumbv5_disassembler.cpp"
        "src/component/cpu/arm32/disassemblers/armv4_disassembler.cpp"
        "src/component/cpu/arm32/disassemblers/armv5_disassembler.cpp"
        "src/system/dreamcast/dc_g2.cpp"
        "src/system/dreamcast/dc_g2.h"
        "src/helpers/setbits.h"
        "src/system/dreamcast/maple/dc_controller.cpp"
        "src/system/dreamcast/maple/dc_controller.h"
        "src/system/dreamcast/maple/dc_keyboard.cpp"
        "src/system/dreamcast/maple/dc_keyboard.h"
        "src/system/dreamcast/maple/dc_mouse.cpp"
        "src/system/dreamcast/maple/dc_mouse.h"
        "src/system/dreamcast/maple/dc_gun.cpp"
        "src/system/dreamcast/maple/dc_gun.h"
        "src/system/dreamcast/maple/dc_purupuru.cpp"
        "src/system/dreamcast/maple/dc_purupuru.h"
        "src/system/dreamcast/maple/dc_vmu.cpp"
        "src/system/dreamcast/maple/dc_vmu.h"
        "src/component/cpu/sh4/tmu.cpp"
        "src/component/cpu/sh4/tmu.h"
        "src/component/cpu/sh4/interpreter/opcodes.h"
        "src/component/cpu/sh4/interpreter/opcodes.cpp"
        "src/system/ps1/ps1_mem.cpp"
        "src/system/ps1/ps1_mem.h"
        src/system/dcgba/dcgba.cpp
        src/system/dcgba/dcgba.h
        src/component/cpu/z80/z80_exec.h
        src/component/cpu/z80/for_clion.cpp
        src/helpers/mem_template_macros.h
        src/component/cpu/arm32/arm_cached_instructions.h
        src/component/cpu/arm32/cached.h
        src/component/cpu/arm32/arm_cached_decode.h
        src/component/cpu/arm32/arm_cached_instructions.h
        src/component/cpu/tlcs900h/tlcs900h.cpp
        src/component/cpu/tlcs900h/tlcs900h.h
        src/component/cpu/tlcs900h/tlcs900h_decode.cpp
        src/component/cpu/tlcs900h/tlcs900h_instructions.cpp
        src/component/cpu/tlcs900h/tlcs900h_disassembler.cpp
        src/component/cpu/tlcs900h/tlcs900h_disassembler.h
        src/system/ngp/ngp.cpp
        src/system/ngp/ngp.h
        src/system/ngp/ngp_bus.cpp
        src/system/ngp/ngp_bus.h
        src/system/ngp/ngp_serialize.cpp
        src/system/ngp/ngp_debugger.cpp
        src/system/ngp/apu.cpp
        src/system/ngp/apu.h
        src/system/ngp/ngp_cart.cpp
        src/system/ngp/ngp_cart.h
        src/system/ngp/tmp95c061.cpp
        src/system/ngp/tmp95c061.h
        src/system/ngp/tmp95c061/interrupts.cpp
        src/system/ngp/tmp95c061/interrupts.h
        src/system/ngp/tmp95c061/timer.cpp
        src/system/ngp/tmp95c061/timer.h
        src/system/ngp/tmp95c061/rtc.cpp
        src/system/ngp/tmp95c061/rtc.h
        src/system/ngp/tmp95c061/adc.cpp
        src/system/ngp/tmp95c061/adc.h
        src/system/ngp/tmp95c061/sio.cpp
        src/system/ngp/tmp95c061/sio.h
        src/system/ngp/tmp95c061/chip_select.cpp
        src/system/ngp/tmp95c061/chip_select.h
        src/system/ngp/tmp95c061/watchdog.cpp
        src/system/ngp/tmp95c061/watchdog.h
        src/system/neogeo/neogeo.cpp
        src/system/neogeo/neogeo.h
        src/system/neogeo/ng_bus.cpp
        src/system/neogeo/ng_bus.h
        src/system/neogeo/ng_lpsc2_a2.cpp
        src/system/neogeo/ng_lpsc2_a2.h
        src/component/audio/ym2610/ym2610.cpp
        src/component/audio/ym2610/ym2610.h
        src/system/neogeo/neo_b1.cpp
        src/system/neogeo/neo_b1.h
        src/system/neogeo/ng_cart.cpp
        src/system/neogeo/ng_cart.h
        src/system/neogeo/ng_controllerport.cpp
        src/system/neogeo/ng_controllerport.h
        src/component/controller/neogeo4/neogeo4.cpp
        src/component/controller/neogeo4/neogeo4.h
        src/system/neogeo/ng_serialize.cpp
        src/system/neogeo/ng_serialize.h
        src/system/neogeo/ng_debugger.cpp
        src/system/neogeo/ng_debugger.h
        src/system/apple2/apple2.h
        src/system/apple2/apple2.cpp
        src/system/apple2/apple2_bus.h
        src/system/apple2/apple2_bus.cpp
        src/system/apple2/iou.h
        src/system/apple2/iou.cpp
        src/system/apple2/mmu.h
        src/system/apple2/mmu.cpp
        src/system/apple2/slot.h
        src/system/apple2/slot_disk2.h
        src/system/apple2/slot_disk2.cpp
        src/system/apple2/apple2_debugger.cpp
        src/system/apple2/apple2_debugger.h
        src/system/atari2600/atari2600.h
        src/system/atari2600/atari2600.cpp
        src/system/atari2600/atari2600_bus.h
        src/system/atari2600/atari2600_bus.cpp
        src/system/atari2600/atari2600_serialize.h
        src/system/atari2600/atari2600_serialize.cpp
        src/system/atari2600/cart.h
        src/system/atari2600/cart.cpp
        src/system/atari2600/tia.h
        src/system/atari2600/tia.cpp
        src/component/misc/m6532/m6532.h
        src/component/misc/m6532/m6532.cpp
        src/component/controller/atari2600/atari2600_controller.cpp
        src/component/controller/atari2600/atari2600_controller.h
        src/system/atari2600/atari2600_debugger.cpp
        src/system/atari2600/atari2600_debugger.h
        src/system/ngp/kxge.cpp
        src/system/ngp/kxge.h
        src/component/cpu/m680x0-fast/m680x0_build.cpp
        src/component/cpu/m680x0-fast/m680x0.h
        src/component/cpu/m680x0-fast/m680x0_defs.h
        src/component/cpu/m680x0-fast/m680x0_core.cpp
        src/component/cpu/m680x0-fast/m680x0_decode.cpp
        src/component/cpu/m680x0-fast/m680x0_disassembler.cpp
        src/component/cpu/m680x0-fast/m680x0_disassembler.h
        src/component/cpu/m680x0-fast/m680x0_generated_disasm.h
        src/component/cpu/m680x0-fast/m680x0_fpu.cpp
        src/component/cpu/m680x0-fast/m680x0_mmu.cpp
        src/vendor/softfloat/softfloat.c
        src/vendor/softfloat/softfloat.h
        src/vendor/softfloat/softfloat-macros.h
        src/vendor/softfloat/softfloat-specialize.h
        src/vendor/softfloat/milieu.h
        src/vendor/softfloat/mamesf.h
        src/vendor/softfloat/jocasta_softfloat_platform.h
        src/component/mcu/sh7604/sh2.cpp
        src/component/mcu/sh7604/sh2.h
        src/component/mcu/sh7604/sh2_opcodes.cpp
        src/component/mcu/sh7604/sh2_opcodes.h
        src/component/mcu/sh7604/sh2_opcodes_impl.h
        src/component/mcu/sh7604/sh7604.cpp
        src/component/mcu/sh7604/sh7604.h
        src/component/mcu/sh7604/cache.cpp
        src/component/mcu/sh7604/cache.h
        src/component/mcu/sh7604/divu.h
        src/component/mcu/sh7604/divu.cpp
        src/component/mcu/sh7604/frt.h
        src/component/mcu/sh7604/frt.cpp
        src/component/mcu/sh7604/dmac.h
        src/component/mcu/sh7604/dmac.cpp
        src/component/mcu/sh7604/sci.h
        src/component/mcu/sh7604/sci.cpp
        src/component/mcu/sh7604/wdt.h
        src/component/mcu/sh7604/wdt.cpp
        src/component/mcu/sh7604/bsc.h
        src/component/mcu/sh7604/bsc.cpp
)

# Only the selected cores' sources (cmake/EmusyneCores.cmake), and what the product and engine are.
emusyne_filter_core_sources(SOURCE_LIST "src/")
list(APPEND SOURCE_LIST "src/helpers/build_info.cpp")
add_custom_target(emusyne-commit
        COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
                -DOUTPUT=${EMUSYNE_GENERATED_DIR}/emusyne_commit.cpp
                -P ${CMAKE_SOURCE_DIR}/cmake/EmusyneCommit.cmake
        BYPRODUCTS ${EMUSYNE_GENERATED_DIR}/emusyne_commit.cpp
        COMMENT "Stamping the engine commit"
        VERBATIM)

add_library(emusyne-lib ${SOURCE_LIST})
target_sources(emusyne-lib PRIVATE ${EMUSYNE_GENERATED_DIR}/emusyne_commit.cpp)
# EMUSYNE_LINUX_DIST (top-level CMakeLists): the glibc symbols it binds to their first versions, the
# wrappers and the --wrap list together, for every executable linking the library.
if(EMUSYNE_LINUX_DIST_ACTIVE)
    target_sources(emusyne-lib PRIVATE src/helpers/glibc_compat.cpp)
    target_link_options(emusyne-lib INTERFACE
        "LINKER:--wrap=cosh,--wrap=sinh,--wrap=acosf,--wrap=atan2f,--wrap=sqrtf,--wrap=log10f")
endif()
add_dependencies(emusyne-lib emusyne-commit)

emusyne_core_selected(EMUSYNE_XBOX_SELECTED xbox)
if(EMUSYNE_XBOX_SELECTED)
    # The dashboard a new Xbox machine's C: holds (src/system/xbox/dashboard: main.c, built with nxdk).
    set(EMUSYNE_XBOX_DASHBOARD ${CMAKE_CURRENT_SOURCE_DIR}/src/system/xbox/dashboard/xboxdash.xbe)
    add_custom_command(OUTPUT ${EMUSYNE_GENERATED_DIR}/xbox_stub_dashboard.cpp
            COMMAND ${CMAKE_COMMAND} -DINPUT=${EMUSYNE_XBOX_DASHBOARD}
                    -DOUTPUT=${EMUSYNE_GENERATED_DIR}/xbox_stub_dashboard.cpp -DNAMESPACE=XBOX -DNAME=stub_dashboard
                    -P ${CMAKE_SOURCE_DIR}/cmake/EmusyneEmbed.cmake
            DEPENDS ${EMUSYNE_XBOX_DASHBOARD} ${CMAKE_SOURCE_DIR}/cmake/EmusyneEmbed.cmake
            COMMENT "Embedding the Xbox stand-in dashboard"
            VERBATIM)
    target_sources(emusyne-lib PRIVATE ${EMUSYNE_GENERATED_DIR}/xbox_stub_dashboard.cpp)
endif()

target_include_directories(emusyne-lib
        PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${EMUSYNE_GENERATED_DIR}
        PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor/nanosha256
)

if(EMUSYNE_PC_MEMORY_TIMING)
    target_compile_definitions(emusyne-lib PUBLIC PC_MEMORY_TIMING=1)
endif()

if(EMUSYNE_PC_LOCKSTEP_DIAG)
    # PUBLIC because the diagnostic fields in PC::core are visible to the headless runner. Keeping
    # this out of ordinary builds leaves no conditional branch in the PC memory hot path.
    target_compile_definitions(emusyne-lib PUBLIC PC_LOCKSTEP_DIAG=1)
endif()

if(EMUSYNE_PC_SCHEDULER_DIAG)
    # PUBLIC because scheduler_t's optional diagnostic storage is visible to callers.
    # Independent of lockstep instrumentation; production dispatch has no extra branch.
    target_compile_definitions(emusyne-lib PUBLIC PC_SCHEDULER_DIAG=1)
endif()

if(EMUSYNE_PC_NATIVE_LINKED_CI_DIAG)
    # Source-local diagnostic: preserve the native artifact graph, generated driver, hard links,
    # return stack, deadline checks, and block boundaries, but execute every guest cell through
    # the established cached-interpreter leaf. Ordinary builds contain no branch or extra field.
    set_property(SOURCE src/component/cpu/x86/x86.cpp APPEND PROPERTY
                 COMPILE_DEFINITIONS PC_CI_NATIVE_LINKED_CI_DIAG=1)
endif()

if(EMUSYNE_PC_EVENT_PROFILE)
    # PUBLIC because the diagnostic counters alter PC::core's class definition. Ordinary builds
    # contain no fields, environment lookup, event-boundary branch, or out-of-line profiler call.
    target_compile_definitions(emusyne-lib PUBLIC PC_EVENT_PROFILE=1)
endif()

if(EMUSYNE_PC_AUDIO_STATE_PROFILE)
    # PUBLIC because the diagnostic adds counters to PC::core and is called by pc_sb16.cpp.
    target_compile_definitions(emusyne-lib PUBLIC PC_AUDIO_STATE_PROFILE=1)
endif()

if(EMUSYNE_PC_NONRAM_CENSUS)
    # PUBLIC because the diagnostic counters alter PC::core's class definition. The six CPU bus
    # callbacks are completely unchanged in ordinary builds: there is no per-access runtime gate.
    target_compile_definitions(emusyne-lib PUBLIC PC_NONRAM_CENSUS=1)
endif()

if(EMUSYNE_PC_FETCH_A_PROFILE)
    # Diagnostic-only fetch-A cache counters: production cache hits contain no counter stores.
    target_compile_definitions(emusyne-lib PUBLIC PC_FETCH_A_PROFILE=1)
endif()

# The x86 core dispatches through host-MMU-mapped apertures (one hot target aperture and one shared
# slow resolver aperture) and reads guest memory through host-MMU windows. Both need a host backend:
# AArch64, or x86-64 Windows or Linux with the para recompiler.
emusyne_core_selected(EMUSYNE_X86_CORES pc xbox)
if(EMUSYNE_X86_CORES AND
   NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$" AND
   NOT (WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND MINGW AND CMAKE_CXX_COMPILER_ID MATCHES "Clang") AND
   NOT (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND
        CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
    message(FATAL_ERROR "The PC and Xbox cores need an AArch64 host, or an x86-64 Windows or Linux host built "
                        "with Clang; leave pc and xbox out of EMUSYNE_CORES on this host")
endif()

if(EMUSYNE_YMF262_ACTIVE_SKIP)
    # The experiment changes only the YMF262 implementation, not its public ABI.
    set_property(SOURCE src/component/audio/ymf262/ymf262.cpp APPEND PROPERTY
            COMPILE_DEFINITIONS YMF262_ACTIVE_SKIP=1)
endif()

if(EMUSYNE_PC_AUDIO_PER_SAMPLE)
    # Consistent across the PC bus, SB16 and diagnostic configuration readers.
    target_compile_definitions(emusyne-lib PUBLIC PC_AUDIO_PER_SAMPLE=1)
endif()

if(EMUSYNE_PC_CI_RUNTIME_PROFILES)
    # PUBLIC because the interpreter templates, PC construction, and native backend all share
    # these diagnostic objects. Normal builds exclude the state, methods and call sites.
    target_compile_definitions(emusyne-lib PUBLIC PC_CI_RUNTIME_PROFILES=1)
endif()

if(EMUSYNE_PC_NATIVE_RAW_BLOCK_BASE)
    # Source-local address-path A/B. MIR DCE removes an entry load when the block never consumes
    # that direction; the disabled build retains one core-state aperture-base load per access.
    set_property(SOURCE src/component/cpu/x86/x86.cpp APPEND PROPERTY
                 COMPILE_DEFINITIONS PC_CI_NATIVE_RAW_BLOCK_BASE=1)
endif()

if(EMUSYNE_PC_NATIVE_X87_D9_SIMPLE_CONST_INLINE)
    # True residency rung: exact 1.0/0.0 constants become typed MIR pushes and avoid both the
    # generic C bridge and its x87 spill/rebuild seam. Other RC-sensitive constants stay C.
    set_property(SOURCE src/component/cpu/x86/x86.cpp APPEND PROPERTY
                 COMPILE_DEFINITIONS PC_CI_NATIVE_X87_D9_SIMPLE_CONST_INLINE=1)
endif()

if(EMUSYNE_PC_CODE_WRITE_PROFILE)
    # Diagnostic-only and deliberately compile-time: this adds counters to every decoded-code-page
    # write. PUBLIC keeps the templated CPU layout and the host-MMU fault profiler consistent in
    # every translation unit.
    target_compile_definitions(emusyne-lib PUBLIC PC_CODE_WRITE_PROFILE=1)
endif()

if(EMUSYNE_PC_CODE_WRITE_CENSUS)
    # PUBLIC because the census state is part of the x86 core's layout, which the PC and Xbox
    # boards print at teardown. Ordinary builds have no census state, counter or flag test.
    target_compile_definitions(emusyne-lib PUBLIC PC_CODE_WRITE_CENSUS=1)
endif()

if(EMUSYNE_PC_CHURN_CENSUS)
    # PUBLIC because the counters are part of the x86 core's layout. Ordinary builds count nothing
    # and emit no seam increments into para code.
    target_compile_definitions(emusyne-lib PUBLIC PC_CHURN_CENSUS=1)
endif()

if(EMUSYNE_PC_IRQ_CENSUS)
    # PUBLIC because the counters are part of the PIC's, the ATA device's and the PC board's layout,
    # which the Xbox board shares. Ordinary builds count nothing.
    target_compile_definitions(emusyne-lib PUBLIC PC_IRQ_CENSUS=1)
endif()

if(EMUSYNE_XBOX_DIAG)
    # PUBLIC because the diagnostics' state is part of the Xbox board's and the APU DSPs' layout.
    # Ordinary builds have no state, counter, timer or test for them.
    target_compile_definitions(emusyne-lib PUBLIC XBOX_DIAG=1)
endif()

if(EMUSYNE_PC_GLIDE_TEXTURE_PROFILE)
    # Compile-time-only diagnostic shared by the emulation-thread frontend and GUI renderer.
    # Ordinary builds contain no counters, counter writes, branches, or process-exit report.
    set_property(SOURCE src/system/pc/pc_glide.cpp APPEND PROPERTY
                 COMPILE_DEFINITIONS PC_GLIDE_TEXTURE_PROFILE=1)
endif()

if(EMUSYNE_PC_NATIVE_CCALL_PROFILE)
    # Report declarations and motherboard teardown must see the same diagnostic contract as
    # the CPU implementation. Ordinary builds contain no census state, hooks or report calls.
    target_compile_definitions(emusyne-lib PUBLIC PC_CI_NATIVE_CCALL_PROFILE=1)
endif()

# x86.cpp's source-local definitions apply to every x86 core TU: the per-CPU interpreter TUs
# (x86_8086.cpp .. x86_p3.cpp, which instantiate x86_core.inc) and the MIR and para TUs. A few
# options (for example x87-note suppression) intentionally alter both CI and native behavior.
get_source_file_property(X86_NATIVE_LOCAL_DEFINITIONS
                         src/component/cpu/x86/x86.cpp COMPILE_DEFINITIONS)
if(X86_NATIVE_LOCAL_DEFINITIONS)
    set_property(SOURCE src/component/cpu/x86/x86_8086.cpp src/component/cpu/x86/x86_286.cpp
                 src/component/cpu/x86/x86_386.cpp src/component/cpu/x86/x86_486.cpp
                 src/component/cpu/x86/x86_p5.cpp src/component/cpu/x86/x86_p2.cpp
                 src/component/cpu/x86/x86_p3.cpp
                 src/component/cpu/x86/x86_native.cpp src/component/cpu/x86/x86_native_p5.cpp
                 src/component/cpu/x86/x86_native_p2.cpp src/component/cpu/x86/x86_native_p3.cpp
                 src/component/cpu/x86/native/para/x86_para.cpp APPEND PROPERTY
                 COMPILE_DEFINITIONS ${X86_NATIVE_LOCAL_DEFINITIONS})
endif()

# Each x86 core TU takes 1 to 2.3 GB to compile; Ninja's default parallelism runs a dozen at once,
# which runs an 8 GB machine or Docker VM out of memory. Ninja (CMake 4.2 and newer) starts at most
# one of them per 3 GB of the host's memory; every other TU keeps the full parallelism.
cmake_host_system_information(RESULT EMUSYNE_HOST_MEMORY_MB QUERY TOTAL_PHYSICAL_MEMORY)
math(EXPR EMUSYNE_X86_CORE_COMPILE_JOBS "${EMUSYNE_HOST_MEMORY_MB} / 3072")
if(EMUSYNE_X86_CORE_COMPILE_JOBS LESS 1)
    set(EMUSYNE_X86_CORE_COMPILE_JOBS 1)
endif()
set_property(GLOBAL APPEND PROPERTY JOB_POOLS x86_core_compile=${EMUSYNE_X86_CORE_COMPILE_JOBS})
set_property(SOURCE src/component/cpu/x86/x86_8086.cpp src/component/cpu/x86/x86_286.cpp
             src/component/cpu/x86/x86_386.cpp src/component/cpu/x86/x86_486.cpp
             src/component/cpu/x86/x86_p5.cpp src/component/cpu/x86/x86_p2.cpp
             src/component/cpu/x86/x86_p3.cpp
             src/component/cpu/x86/x86_native.cpp src/component/cpu/x86/x86_native_p5.cpp
             src/component/cpu/x86/x86_native_p2.cpp src/component/cpu/x86/x86_native_p3.cpp
             PROPERTY JOB_POOL_COMPILE x86_core_compile)

# --- MIR JIT (vendored submodule: emusyne-lib/src/vendor/mir) -----------------------------------
# The SH4/SH2 host dynarec backend. Built as its OWN static lib: MIR is third-party C with warnings
# (emusyne-lib uses -Werror, which must NOT apply here) and mir-gen.c is perf-critical AND extremely
# slow at -O0, so force -O2 + -w regardless of the outer build type. Only mir.c + mir-gen.c are real
# TUs; the arch/interp files are #included and target-guarded (x86_64 / aarch64 hosts). Not built for
# the on-hardware Dreamcast cross-build (no host JIT there; MIR has no SH4 target).
if(NOT (EMUSYNE_DREAMCAST OR CMAKE_SYSTEM_NAME STREQUAL "Dreamcast"))
    add_library(emusyne-mir STATIC
            ${CMAKE_CURRENT_SOURCE_DIR}/src/vendor/mir/mir.c
            ${CMAKE_CURRENT_SOURCE_DIR}/src/vendor/mir/mir-gen.c)
    if(MINGW)
        target_sources(emusyne-mir PRIVATE src/helpers/roundevenf.c)
    endif()
    target_include_directories(emusyne-mir PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/vendor/mir)
    target_compile_definitions(emusyne-mir PRIVATE NDEBUG)
    target_compile_options(emusyne-mir PRIVATE -O2 -w)
    set_target_properties(emusyne-mir PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON)
    # PRIVATE: only emusyne-lib's SH4/SH2 dynarec uses MIR; the include propagates to emusyne-lib's own
    # compile, and the static-lib objects are pulled into the final exe link.
    target_link_libraries(emusyne-lib PRIVATE emusyne-mir)
endif()

if(EMUSYNE_DREAMCAST OR CMAKE_SYSTEM_NAME STREQUAL "Dreamcast")
    target_compile_definitions(emusyne-lib
            PUBLIC
            FOR_DREAMCAST
    )

    target_include_directories(emusyne-lib
            PUBLIC
            ${KOS_BASE}/include
            ${KOS_BASE}/kernel/arch/dreamcast/include
            ${KOS_PORTS}/include
    )

    target_link_directories(emusyne-lib
            PUBLIC
            ${KOS_BASE}/lib/dreamcast
            ${KOS_PORTS}/lib
    )
endif()

set_property(TARGET emusyne-lib PROPERTY COMPILE_WARNING_AS_ERROR ON)

if(MSVC)
    target_compile_options(emusyne-lib
            PRIVATE
            /wd4244
            /wd4098
            /wd4101
            /wd4018
            /wd4267
    )
    target_compile_definitions(emusyne-lib PUBLIC _CRT_SECURE_NO_WARNINGS)
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
    target_compile_options(emusyne-lib PRIVATE -Werror)
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    target_compile_options(emusyne-lib PRIVATE -Werror -Wno-format)
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(emusyne-lib PRIVATE -Werror -Wno-format -Wno-unused-result -Wno-unused-variable -Wno-unused-function -Wno-unused-but-set-variable)
else()
    message(FATAL_ERROR "Unknown compiler: ${CMAKE_CXX_COMPILER_ID}")
endif()

# The maths library, for every program that links this one. A C++ compiler mostly brings it along by itself, but not always (Clang
# on Arch Linux: the app failed to link at exp).
if(NOT MSVC)
    target_link_libraries(emusyne-lib PUBLIC m)
endif()

# The host's preferred language (helpers/host_language.cpp).
if(APPLE)
    target_link_libraries(emusyne-lib PUBLIC "-framework CoreFoundation")
endif()

install(TARGETS emusyne-lib
        LIBRARY DESTINATION lib
        ARCHIVE DESTINATION lib)

source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SOURCE_LIST})

# The process host's Windows mapping (helpers/host_memory/win32.cpp): the x86 host MMU's, the
# Dreamcast's placeholders, and the PowerPC host MMU's.
emusyne_core_selected(EMUSYNE_HOST_MEMORY_WIN32 pc xbox dreamcast xbox360)
if(WIN32 AND EMUSYNE_HOST_MEMORY_WIN32)
    target_sources(emusyne-lib PRIVATE src/helpers/host_memory/win32.cpp)
endif()

# Faster functional bring-up without changing the normal build's optimization.
# Benchmarks must leave this empty and use the configured build-type flags.
set(EMUSYNE_X86_COMPILE_OPT_LEVEL "" CACHE STRING "Diagnostic x86 CPU compilation optimization override (0-3; empty uses build default)")
if(NOT EMUSYNE_X86_COMPILE_OPT_LEVEL STREQUAL "")
    if(NOT EMUSYNE_X86_COMPILE_OPT_LEVEL MATCHES "^[0-3]$" OR
       NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        message(FATAL_ERROR "EMUSYNE_X86_COMPILE_OPT_LEVEL needs GCC/Clang and a level from 0 to 3")
    endif()
    set_property(SOURCE src/component/cpu/x86/x86.cpp src/component/cpu/x86/x86_native.cpp
        src/component/cpu/x86/x86_native_p5.cpp src/component/cpu/x86/x86_native_p2.cpp src/component/cpu/x86/x86_native_p3.cpp
        src/component/cpu/x86/native/para/x86_para.cpp APPEND PROPERTY COMPILE_OPTIONS "-O${EMUSYNE_X86_COMPILE_OPT_LEVEL}")
endif()

# Direct x86 guest-bank boundary; independent of the temporary MIR driver ABI.
# One source per thunk: x64_thunk_abi.h supplies the Win64 (COFF) or SysV (ELF) edge.
if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND
   CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND
   ((WIN32 AND MINGW) OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    add_library(emusyne-x64-entry STATIC
        src/component/cpu/x86/native/para/x64_entry.S
        src/component/cpu/x86/native/para/x64_mir_bridge.S
        src/component/cpu/x86/native/para/x64_integer_entry.S)
    target_link_libraries(emusyne-lib PRIVATE emusyne-x64-entry)
endif()

# x64 para host: Win64 (WHP resident) or Linux (KVM resident). EMUSYNE_X64_PARA selects the
# pinned x86-32 -> x86-64 direct emitter, its runtime and the resident fastmem interface.
if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND
   CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND
   ((WIN32 AND MINGW) OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    target_compile_definitions(emusyne-lib PUBLIC EMUSYNE_X64_PARA=1)
    # The Xbox's view of guest memory sits at address 0: a window's base is null, and guest page 0 valid.
    target_compile_options(emusyne-lib PUBLIC -fno-delete-null-pointer-checks)
endif()

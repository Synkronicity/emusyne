#include <cstring>

#include "dc_bus.h"

namespace DREAMCAST {

// Thank you for this Deecey
void core::CPU_state_after_boot_rom()
{
    cpu.regs.SR_set(0x600000f0);
    cpu.regs.FPSCR_set(0x00040001);

    cpu.regs.R[0] = 0x8c010000; //0xAC0005D8;
    cpu.regs.R[1] = 0x00000808; // 0x00000009;
    cpu.regs.R[2] = 0x8c00e070; // 0xAC00940C;
    cpu.regs.R[3] = 0x8c010000; // 0;
    cpu.regs.R[4] = 0x8c010000; //0xAC008300;
    cpu.regs.R[5] = 0xF4000000;
    cpu.regs.R[6] = 0xF4002000;
    cpu.regs.R[7] = 0x00000044;
    cpu.regs.R[8] = 0;
    cpu.regs.R[9] = 0;
    cpu.regs.R[10] = 0;
    cpu.regs.R[11] = 0;
    cpu.regs.R[12] = 0;
    cpu.regs.R[13] = 0;
    cpu.regs.R[14] = 0;
    cpu.regs.R[15] = 0x8c00f400;

    cpu.regs.R_[0] = 0x600000F0;
    cpu.regs.R_[1] = 0x00000808; // 0x500000F1;
    cpu.regs.R_[2] = 0x8c00e070; // 0;
    cpu.regs.R_[3] = 0;
    cpu.regs.R_[4] = 0;
    cpu.regs.R_[5] = 0;
    cpu.regs.R_[6] = 0;
    cpu.regs.R_[7] = 0;

    cpu.regs.fb[0].U32[4] = 0x3F266666;
    cpu.regs.fb[0].U32[5] = 0x3FE66666;
    cpu.regs.fb[0].U32[6] = 0x41840000;
    cpu.regs.fb[0].U32[7] = 0x3F800000;
    cpu.regs.fb[0].U32[8] = 0x80000000;
    cpu.regs.fb[0].U32[9] = 0x80000000;
    cpu.regs.fb[0].U32[11] = 0x3F800000;

    cpu.regs.GBR = 0x8C000000;
    cpu.regs.SSR = 0x40000001;
    cpu.regs.SPC = 0x8C000776;
    cpu.regs.SGR = 0x8D000000;
    cpu.regs.DBR = 0x8C000010;
    cpu.regs.VBR = 0x8c000000; //0x8C000000;
    cpu.regs.PR = 0x8c00e09c; //0x0C00043C;
    cpu.regs.FPUL.u = 0;

    cpu.regs.PC = 0xAC008300;
}

void core::RAM_state_after_boot_rom()
{
    memset(static_cast<u8 *>(RAM), 0, 0x1000000);

    for (u32 i = 0; i < 16; i++) {
        mainbus_write<2, false>(0x8C0000E0 + 2 * i, mainbus_read<2, false>(0x800000FE - 2 * i));
    }
    mainbus_write<4, false>(0xA05F74E4, 0x001FFFFF);

    SH4::sh4_ram_wr(RAM, 0x100, static_cast<u8 *>(BIOS.ptr) + 0x100, 0x3F00);
    SH4::sh4_ram_wr(RAM, 0x8000, static_cast<u8 *>(BIOS.ptr) + 0x8000, 0x1F800);

    mainbus_write<4, false>(0x8C0000B0, 0x8C003C00);
    mainbus_write<4, false>(0x8C0000B4, 0x8C003D80);
    mainbus_write<4, false>(0x8C0000B8, 0x8C003D00);
    mainbus_write<4, false>(0x8C0000BC, 0x8C001000);
    mainbus_write<4, false>(0x8C0000C0, 0x8C0010F0);
    mainbus_write<4, false>(0x8C0000E0, 0x8C000800);

    mainbus_write<4, false>(0x8C0000AC, 0xA05F7000);
    mainbus_write<4, false>(0x8C0000A8, 0xA0200000);
    mainbus_write<4, false>(0x8C0000A4, 0xA0100000);
    mainbus_write<4, false>(0x8C0000A0, 0);
    mainbus_write<4, false>(0x8C00002C, 0);
    mainbus_write<4, false>(0x8CFFFFF8, 0x8C000128);

    mainbus_write<2, false>(0xAC0090D8, 0x5113);
    mainbus_write<2, false>(0xAC00940A, 0xB);
    mainbus_write<2, false>(0xAC00940C, 0x9);

    mainbus_write<4, false>(0x8C000000, 0x00090009);
    mainbus_write<4, false>(0x8C000004, 0x001B0009);
    mainbus_write<4, false>(0x8C000008, 0x0009AFFD);

    mainbus_write<2, false>(0x8C00000C, 0);
    mainbus_write<2, false>(0x8C00000E, 0);

    mainbus_write<4, false>(0x8C000010, 0x00090009);
    mainbus_write<4, false>(0x8C000014, 0x0009002B);

    mainbus_write<4, false>(0x8C000018, 0x00090009);
    mainbus_write<4, false>(0x8C00001C, 0x0009000B);

    mainbus_write<1, false>(0x8C00002C, 0x16);
    mainbus_write<4, false>(0x8C000064, 0x8C008100);
    mainbus_write<2, false>(0x8C000090, 0);
    mainbus_write<2, false>(0x8C000092, -128);

    mainbus_write<4, false>(0x005F8048, 6); // FB_W_CTRL
    mainbus_write<4, false>(0x005F8060, 0x00600000); // FB_W_SOF1
    mainbus_write<4, false>(0x005F8064, 0x00600000); // FB_W_SOF2
    mainbus_write<4, false>(0x005F8044, 0x0080000D); // FB_R_CTRL
    mainbus_write<4, false>(0x005F8050, 0x00200000); // FB_R_SOF1
    mainbus_write<4, false>(0x005F8054, 0x00200000); // FB_R_SOF2
    mainbus_write<4, false>(0x005F8054, 0x00200000); // FB_R_SIZE
    //mainbus_write<4, false>(0x005F805C, 319 | (239 << 10) | (1 << 20));
    mainbus_write<4, false>(0x005F805C, 639 | (479 << 10) | (1 << 20));
    maple.SB_MDST = 0;
    g2.channel[3].io.ST = 0; // SB_DDST
}


void core::sideload(multi_file_set &mfs) {
    sideloaded.has = true;
    strncpy(sideloaded.filename, mfs.files[0].name, sizeof(sideloaded.filename));
    strncpy(sideloaded.path, mfs.files[0].path, sizeof(sideloaded.path));
    sideloaded.exec.copy(&mfs.files[0].buf);
}

void core::do_sideload() {
    CPU_state_after_boot_rom();
    RAM_state_after_boot_rom();

    SH4::sh4_ram_wr(RAM, 0x10000, sideloaded.exec.ptr, sideloaded.exec.size);
    cpu.regs.PC = 0xAC010000;
    //cpu.regs.PC = 0xAC008300; // for IP.BIN
}

}

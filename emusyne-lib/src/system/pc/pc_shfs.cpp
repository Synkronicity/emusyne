#include <cstring>
#include <tuple>

#include "pc_bus.h"
#include "shfs_rom.h"

namespace PC {

namespace {

constexpr u16 SHFS_MAGIC = 0x5346;

constexpr u32 REC_NAME = 0, REC_ATTR = 13, REC_TIME = 14, REC_DATE = 16, REC_SIZE = 18;

} // namespace

u32 core::shfs_lin(u16 seg, u16 off) const { return (static_cast<u32>(seg) << 4) + off; }

void core::shfs_read_path(u16 seg, u16 off, char *out, u32 max)
{
    u32 lin = shfs_lin(seg, off), n = 0;
    while (n + 1 < max) {
        u8 c = mem_read8(lin + n);
        if (!c) break;
        out[n] = (c == '\\') ? '/' : static_cast<char>(c);
        n++;
    }
    out[n] = 0;
    if (out[0] == '/') memmove(out, out + 1, n);
}

void core::shfs_write_entry(u16 seg, u16 off, const host_fs_entry &e)
{
    u32 lin = shfs_lin(seg, off);
    for (u32 i = 0; i < 13; i++) mem_write8(lin + REC_NAME + i, static_cast<u8>(e.name[i]));
    u8 attr = e.st.is_dir ? 0x10 : 0x20;
    if (e.st.read_only) attr |= 0x01;
    mem_write8(lin + REC_ATTR, attr);
    mem_write8(lin + REC_TIME, static_cast<u8>(e.st.time & 0xFF));
    mem_write8(lin + REC_TIME + 1, static_cast<u8>(e.st.time >> 8));
    mem_write8(lin + REC_DATE, static_cast<u8>(e.st.date & 0xFF));
    mem_write8(lin + REC_DATE + 1, static_cast<u8>(e.st.date >> 8));
    for (u32 i = 0; i < 4; i++)
        mem_write8(lin + REC_SIZE + i, static_cast<u8>((e.st.size >> (8 * i)) & 0xFF));
}

// A redirector has to be ahead of DOS in the INT 2Fh multiplex chain, and DOS is not up at POST.
void core::shfs_try_hook()
{
    if (!shfs_stub.armed) return;

    auto rd16 = [&](u32 lin) { return static_cast<u16>(mem_read8(lin) | (mem_read8(lin + 1) << 8)); };
    auto wr16v = [&](u32 lin, u16 v) { mem_write8(lin, v & 0xFF); mem_write8(lin + 1, v >> 8); };

    if (rd16(0x21 * 4 + 2) < 0x0060) return; // INT 21h still in the BIOS: DOS has not loaded yet

    // DOS installs its own handlers part-way through its startup, after the point where INT 21h
    // first looks valid. Other TSRs legitimately hook in front; FreeDOS's XMS driver does
    // exactly that. Under MS-DOS 7 no free CDS entry exists until CONFIG.SYS has been read.
    // Once Windows is up, re-pointing the real-mode vector it no longer routes through
    // corrupts the chain and the boot hangs on the splash screen. FreeDOS's own kernel
    // installs its shared-IRQ dispatcher on top of ours some time after boot; if the mouse's
    // real ISR never runs again, the UART's RX byte is never drained, so the line stays
    // asserted forever and IRQ4 locks up solid.
    u32 stub = static_cast<u32>(shfs_stub.seg) << 4;
    for (auto [vec, off, save, gated] : {std::tuple{0x21u, shfs_stub.int21, shfs_stub.old21, true},
                                         std::tuple{0x33u, shfs_stub.mouse33, shfs_stub.old33, false},
                                         std::tuple{0x0Cu, shfs_stub.irq4, shfs_stub.old0c, false}}) {
        if (!off || (gated && shfs_stub.hooked)) continue;
        if (rd16(vec * 4 + 2) == shfs_stub.seg) continue;
        wr16v(stub + save, rd16(vec * 4));
        wr16v(stub + save + 2, rd16(vec * 4 + 2));
        wr16v(vec * 4, off);
        wr16v(vec * 4 + 2, shfs_stub.seg);
    }

    // Once Windows is up it no longer routes real-mode INT 10h through this vector, and
    // rewriting it corrupts the chain, hanging the boot on the splash screen.
    if (shfs_stub.int10 && !shfs_stub.int10_done) {
        wr16v(stub + shfs_stub.old10, rd16(0x10 * 4));
        wr16v(stub + shfs_stub.old10 + 2, rd16(0x10 * 4 + 2));
        wr16v(0x10 * 4, shfs_stub.int10);
        wr16v(0x10 * 4 + 2, shfs_stub.seg);
        shfs_stub.int10_done = true;
    }
}

void core::vbe_unsupported_depth()
{
    if (vbe_reported_depth == vga.dispi.bpp) return;
    vbe_reported_depth = vga.dispi.bpp;
    X86_UNEMULATED("VBE mode %ux%u at %u bpp: the display surface carries 8-bit DAC indices, so "
                   "only 256-colour VBE modes can be scanned out",
                   vga.dispi.xres, vga.dispi.yres, vga.dispi.bpp);
}

void core::set_shared_fs(const host_fs *fs)
{
    shared_fs = fs ? *fs : host_fs{};
}

bool core::hypercall_thunk(void *ctx, u8 fn)
{
    auto *pc = static_cast<core *>(ctx);
    auto &r = pc->cpu.regs();
    if (fn >= 0x80) return pc->glide_hypercall(fn);

    // 0F FF is architecturally reserved and real software uses its #UD.
    bool bootstrap = (fn == 0x11 || fn == 0x12 || fn == 0x14) && r.CS == 0xC800 &&
                     pc->opt_rom_size >= sizeof shfs_rom_image &&
                     !memcmp(pc->opt_rom, shfs_rom_image, sizeof shfs_rom_image);
    if (r.CS != pc->shfs_stub.seg && !bootstrap) {
        return false;
    }
    pc->hypercall(fn);
    return true;
}

void core::hypercall(u8 fn)
{
    auto &r = cpu.regs();

    switch (fn) {
    case 0x11:
        shfs_stub.seg = r.ES;
        shfs_stub.handler = r.BX;
        shfs_stub.idle = r.DX;
        shfs_stub.old2f = r.SI;
        shfs_stub.old28 = r.DI;
        shfs_stub.int21 = r.CX;
        shfs_stub.old21 = r.BP;
        shfs_stub.armed = true;
        shfs_stub.hooked = false;
        r.AX = 0;
        return;

    case 0x13:
        shfs_stub.hooked = true;
        r.AX = 0;
        return;

    case 0x14: // the ET4000 extended modes the stock video BIOS lacks
        shfs_stub.int10 = r.BX;
        shfs_stub.old10 = r.SI;
        r.AX = 0;
        return;

    case 0x12:
        shfs_stub.mouse33 = r.BX;
        shfs_stub.irq4 = r.DX;
        shfs_stub.old33 = r.SI;
        shfs_stub.old0c = r.DI;
        r.AX = 0;
        return;

    default:
        break;
    }

    if (!shared_fs.active()) { r.AX = 0; return; }

    char path[260];
    switch (fn) {
    case 0x00:
        r.AX = SHFS_MAGIC;
        r.BX = shfs_drive;
        return;

    case 0x01: {
        shfs_read_path(r.DS, r.SI, path, sizeof path);
        char *slash = strrchr(path, '/');
        const char *pattern = slash ? slash + 1 : path;
        char dir[260];
        if (slash) { memcpy(dir, path, slash - path); dir[slash - path] = 0; } else dir[0] = 0;
        void *it = shared_fs.open_find(shared_fs.ctx, dir, pattern);
        if (!it) { r.AX = 0x12; return; } // no more files
        host_fs_entry e{};
        if (!shared_fs.next_find(shared_fs.ctx, it, &e)) {
            shared_fs.close_find(shared_fs.ctx, it);
            r.AX = 0x12;
            return;
        }
        shfs_write_entry(r.ES, r.DI, e);
        shfs_finds[shfs_next_find & 15] = it;
        r.BX = static_cast<u16>(shfs_next_find & 15);
        shfs_next_find++;
        r.AX = 0;
        return;
    }

    case 0x02: {
        void *it = shfs_finds[r.BX & 15];
        host_fs_entry e{};
        if (!it || !shared_fs.next_find(shared_fs.ctx, it, &e)) { r.AX = 0x12; return; }
        shfs_write_entry(r.ES, r.DI, e);
        r.AX = 0;
        return;
    }

    case 0x03:
        if (void *it = shfs_finds[r.BX & 15]) {
            shared_fs.close_find(shared_fs.ctx, it);
            shfs_finds[r.BX & 15] = nullptr;
        }
        r.AX = 0;
        return;

    case 0x04: {
        bool writable = (r.AL != 0);
        shfs_read_path(r.DS, r.SI, path, sizeof path);
        i32 h = shared_fs.open(shared_fs.ctx, path, writable);
        if (h < 0) { r.AX = 0x02; return; } // file not found
        host_fs_stat st{};
        shared_fs.stat(shared_fs.ctx, path, &st);
        r.BX = static_cast<u16>(h);
        r.ECX = static_cast<u32>(st.size);
        r.AX = 0;
        return;
    }

    case 0x05: {
        u32 len = r.CX, done = 0;
        u8 buf[512];
        while (done < len) {
            u32 chunk = len - done > sizeof buf ? static_cast<u32>(sizeof buf) : len - done;
            u32 got = shared_fs.read(shared_fs.ctx, static_cast<i32>(r.BX), r.EDX + done, buf, chunk);
            u32 lin = shfs_lin(r.ES, static_cast<u16>(r.DI + done));
            for (u32 i = 0; i < got; i++) mem_write8(lin + i, buf[i]);
            done += got;
            if (got < chunk) break;
        }
        r.AX = static_cast<u16>(done);
        return;
    }

    case 0x06:
        shared_fs.close(shared_fs.ctx, static_cast<i32>(r.BX));
        r.AX = 0;
        return;

    case 0x07: {
        shfs_read_path(r.DS, r.SI, path, sizeof path);
        host_fs_stat st{};
        if (!shared_fs.stat(shared_fs.ctx, path, &st)) { r.AX = 0x02; return; }
        host_fs_entry e{};
        const char *leaf = strrchr(path, '/');
        leaf = leaf ? leaf + 1 : path;
        snprintf(e.name, sizeof e.name, "%s", leaf);
        e.st = st;
        shfs_write_entry(r.ES, r.DI, e);
        r.AX = 0;
        return;
    }

    case 0x08: {
        u64 fr = 0, tot = 0;
        shared_fs.space(shared_fs.ctx, &fr, &tot);
        r.EAX = static_cast<u32>(fr > 0xFFFFFFFFull ? 0xFFFFFFFFull : fr);
        r.EDX = static_cast<u32>(tot > 0xFFFFFFFFull ? 0xFFFFFFFFull : tot);
        return;
    }

    case 0x09: {
        shfs_read_path(r.DS, r.SI, path, sizeof path);
        i32 h = shared_fs.create(shared_fs.ctx, path);
        if (h < 0) { r.AX = 0x05; return; } // access denied
        r.BX = static_cast<u16>(h);
        r.AX = 0;
        return;
    }

    case 0x0A: {
        u32 len = r.CX, done = 0;
        u8 buf[512];
        while (done < len) {
            u32 chunk = len - done > sizeof buf ? static_cast<u32>(sizeof buf) : len - done;
            u32 lin = shfs_lin(r.DS, static_cast<u16>(r.SI + done));
            for (u32 i = 0; i < chunk; i++) buf[i] = mem_read8(lin + i);
            u32 put = shared_fs.write(shared_fs.ctx, static_cast<i32>(r.BX), r.EDX + done, buf, chunk);
            done += put;
            if (put < chunk) break;
        }
        r.AX = static_cast<u16>(done);
        return;
    }

    case 0x0B:
        shfs_read_path(r.DS, r.SI, path, sizeof path);
        r.AX = shared_fs.unlink(shared_fs.ctx, path) ? 0 : 0x05;
        return;

    case 0x0C: {
        char to[260];
        shfs_read_path(r.DS, r.SI, path, sizeof path);
        shfs_read_path(r.ES, r.DI, to, sizeof to);
        r.AX = shared_fs.rename(shared_fs.ctx, path, to) ? 0 : 0x05;
        return;
    }

    case 0x0D:
        shfs_read_path(r.DS, r.SI, path, sizeof path);
        r.AX = shared_fs.mkdir(shared_fs.ctx, path) ? 0 : 0x05;
        return;

    case 0x0E:
        shfs_read_path(r.DS, r.SI, path, sizeof path);
        r.AX = shared_fs.rmdir(shared_fs.ctx, path) ? 0 : 0x05;
        return;



    default:
        r.AX = 0xFFFF;
        return;
    }
}

} // namespace PC

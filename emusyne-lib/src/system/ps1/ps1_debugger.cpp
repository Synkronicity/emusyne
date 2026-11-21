#include <cstring>
#include <cstdio>

#include "helpers/multisize_memaccess.h"
#include "helpers/color.h"
#include "ps1_debugger.h"
#include "ps1_bus.h"
#include "component/cpu/r3000/r3000_disassembler.h"

namespace PS1 {

static void render_image_view_spuinfo(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    //memset(ptr, 0, out_width * 4 * 10);
    debugger_widget_textbox *tb = &dview->options[0].textbox;
    tb->clear();
    static constexpr char EPNAMES[5][50] = {"Off    ", "Attack ", "Decay  ", "Sustain", "Release"};
    for (u32 i = 0; i < 24; i++) {
        auto &v = th->spu.voices[i];

        tb->sprintf("\nV%d  env.vol:%04x   env.phase:%s", i, v.env.adsr.output, EPNAMES[v.env.phase]);
    }
}

static void render_image_view_sysinfo(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    //memset(ptr, 0, out_width * 4 * 10);
    debugger_widget_textbox *tb = &dview->options[0].textbox;
    tb->clear();
    tb->sprintf("\nI_STAT:%08x\nEnabled IRQs:", th->cpu.io.I_STAT);
    for (u32 i = 0; i < 11; i++) {
        u32 b = 1 << i;
        if (th->cpu.io.I_MASK & b) tb->sprintf("\n  %s", IRQnames[i]);
    }

    tb->sprintf("\n\nDMA channels. Master enable:%08x");
    static constexpr char DMANAMES[7][50] = {"MDEC in ", "MDEC out", "GPU     ", "CDROM   ", "SPU     ", "PIO     ", "OTC     "};
    static constexpr char SYNCS[4][50] = {"manual ", "request", "list   ", "invalid"};
    for (u32 i = 0; i < 7; i++) {
        auto &ch = th->dma.channels[i];
        tb->sprintf("\n  CH%d (%s)   m/enable:%d/%d  sync:%s  block_count:%d block_size:%x", i, DMANAMES[i], ch.master_enable, ch.enable, SYNCS[ch.sync], ch.block_count, ch.block_size);
    }
    tb->sprintf("\nDICR: %08x", th->dma.read(0x1F8010F4, 4));

    tb->sprintf("\n\nTimers:");
    for (u32 i = 0; i < 3; i++) {
        auto &t = th->timers[i];
        tb->sprintf("\n. TMR%d  sync:%d/%d  reset:%d  clock_source:%d. irq_on_target:%d  irq_on_ffff:%d  target:%04x",
            i, t.mode.sync_enable, t.mode.sync_mode, t.mode.reset_when, t.mode.clock_source, t.mode.irq_on_target, t.mode.irq_on_ffff, t.target);
    }
}

u32 shade_clut(u32 v) {
    u32 r = v & 0xFF;
    u32 g = (v >> 8) & 0xFF;
    u32 b = (v >> 16) & 0xFF;
    r = r + 0x60;
    r = CLAMP(r, 0, 255);
    return 0xFF000000 | (b << 16) | (g << 8) | r;
}

static void draw_box(u32 *outbuf, i32 left, i32 top, i32 right, i32 bottom, i32 out_width, i32 out_height, u32 color) {
    i32 pleft = left < 0 ? 0 : left;
    i32 pright = right >= out_width-2 ? out_width-2 : right;
    if (pright > 1023) pright = 1023;
    i32 ptop = top < 0 ? 0 : top;
    i32 pbottom = bottom >= out_height-2 ? out_height-2 : bottom;

    u32 *l_top = outbuf + (ptop * out_width);
    u32 *l_bot = outbuf + (pbottom * out_width);
    for (i32 x = pleft; x <= pright; x++) {
        l_top[x] = color;
        l_bot[x] = color;
    }
    for (i32 y = ptop; y <= pbottom; y++) {
        l_top[pleft] = color;
        l_top[pright] = color;
        l_top += out_width;
    }
}

#define INS_COL_WIRE 0xFF8C8C8Cu
#define INS_COL_WIRE_DIS 0xFF303060u
#define INS_COL_HOVER 0xFF00FFFFu
#define INS_COL_SELECT 0xFFFFFF00u
static void ins_wire(u32 *buf, u32 W, i32 H, const GPU::GP0_CMD_REC &r, u32 color);

static void render_image_view_vram(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    if (th->clock.master_frame == 0) return;
    th->gpu.dbg_attr_ensure();
    image_view *iv = &dview->image;
    iv->draw_which_buf ^= 1;
    u32 *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    memset(outbuf, 0, 1024*512*4);

    u8 *a = th->gpu.VRAM;
    u16 *gbao = reinterpret_cast<u16 *>(a);
    u32 *img32 = outbuf;
    i32 mouse_x = iv->mouse_x - 2;
    i32 mouse_y = iv->mouse_y + 12;

    for (u32 ry = 0; ry < 512; ry++) {
        u32 y = ry;
        u32 *line_out_ptr = img32 + (ry * out_width);
        for (u32 rx = 0; rx < 1024; rx++) {
            u32 x = rx;
            u32 di = ((y * 1024) + x);

            u32 color = ps1_to_screen(gbao[di]);
            *line_out_ptr = color;
            line_out_ptr++;
        }
    }
    debugger_widget_textbox *tb = &dview->options[0].textbox;
    tb->clear();
    tb->sprintf("COORD %d,%d", mouse_x, mouse_y);
    if ((mouse_x >= 0) && (mouse_x <= 1023) && (mouse_y >= 0) && (mouse_y <= 511) && th->gpu.dbg.buf.cmd) {
        u32 vram_sample = cR16(th->gpu.VRAM, (mouse_y * 2048) + mouse_x);
        u32 *outptr = img32 + (mouse_y * out_width) + mouse_x;
        *outptr ^= 0xFFFFFF;

        u32 dbgaddr = (mouse_y * 1024) + mouse_x;
        u32 cmd = th->gpu.dbg.buf.cmd[dbgaddr];
        u32 first_color = th->gpu.dbg.buf.first_color[dbgaddr];
        tb->sprintf("  SMP:%04x  CMD %02x  2SCREEN:%06x  ", vram_sample, cmd, ps1_to_screen(vram_sample) & 0xFFFFFF);
        switch (cmd >> 5) {
            case 0b001: {
                tb->sprintf("polygon(%d): %s %s %s %s first_color:%08x", (cmd >> 3) & 1 ? 4 : 3,
                    (cmd >> 4) & 1 ? "goraud" : "flat", (cmd >> 2) & 1 ? "textured" : "solid",
                    (cmd >> 1) & 1 ? "transp." : "opaque", cmd & 1 ? "raw" : "modulate", first_color);
                break; }
            case 0b010: tb->sprintf("line"); break;
            case 0b011: {
                u32 ss = (cmd >> 3) & 3;
                tb->sprintf("\nrectangle: %s %s %s %s",
                    ss == 0 ? "variable" : (ss == 1 ? "1x1" : (ss == 2 ? "8x8" : "16x16")),
                    (cmd >> 2) & 1 ? "textured" : "solid", (cmd >> 1) & 1 ? "transp." : "opaque", cmd & 1 ? "raw" : "modulate");
                if ((!(cmd & 1)) || (!((cmd >> 2) & 1))) tb->sprintf(" first_color:%08x", first_color);
                break; }
            case 0b100: tb->sprintf("VRAM-to-VRAM"); break;
            case 0b110: tb->sprintf("VRAM-to-CPU"); break;
            case 0b101: tb->sprintf("CPU-to-VRAM"); break;
            default: tb->sprintf(cmd == 2 ? "quickrect" : "unknown"); break;
        }

        u32 texel = th->gpu.dbg.buf.texel[dbgaddr];
        if (texel & 0x80000000) {
            u32 xy_depth = th->gpu.dbg.buf.xy_depth[dbgaddr];
            u8 depth = xy_depth >> 19;
            u16 tex_y = (xy_depth >> 10) & 0x1FF, tex_x = xy_depth & 0x3FF;
            u32 cdata = th->gpu.dbg.buf.clut[dbgaddr];
            u16 texpage = cdata >> 16, clut = cdata & 0xFFFF;
            u16 uv = th->gpu.dbg.buf.uv[dbgaddr];
            tb->sprintf("\nTexel:%04x  depth:%d  texpage:%04x  clut:%04x", texel & 0xFFFF, depth, texpage, clut);
            tb->sprintf("\n U:%d V:%d   vram_x:%d  vram_y:%d", uv & 0xFF, uv >> 8, tex_x, tex_y);
            if (depth < 15) {
                u32 clutlen = depth == 8 ? 256 : 16;
                u32 clut_x = (clut & 0x3F) << 4, clut_y = (clut >> 6) & 0x1FF;
                u32 clut_entry = texel & (depth == 4 ? 0x0F : 0xFF);
                u32 clut_sx = (clut_x + clut_entry) & 1023;
                u16 clutsample = cR16(th->gpu.VRAM, ((clut_y * 2048) + (clut_entry * 2) + (clut_sx * 2)));
                tb->sprintf("\n CLUT@%d,%d(%d long, x=%d)  smp:%04x  smp_from_render:%04x", clut_x, clut_y,
                    clutlen, clut_sx, clutsample, th->gpu.dbg.buf.clut_sample[dbgaddr]);
                draw_box(outbuf, clut_x-1, clut_y-1, clut_x+clutlen+1, clut_y+1, out_width, 511, 0xFF0000FF);
                draw_box(outbuf, clut_sx-1, clut_y-1, clut_sx+1, clut_y+1, out_width, 511, 0xFF00FFFF);
            } else {
                tb->sprintf("\n No CLUT, 15-bit!");
            }
            i32 page_x = (texpage & 0x0F) << 6, page_y = ((texpage >> 4) & 1) << 8;
            draw_box(outbuf, page_x - 1, page_y - 1, page_x + 256, page_y + 256, out_width, 512, 0xFFFFFFFF);
            draw_box(outbuf, tex_x - 1, tex_y - 1, tex_x + 1, tex_y + 1, out_width, 512, 0xFFFFFFFF);
        } else {
            tb->sprintf("\nNo texel\n\n\n");
        }
    }
    else {
        tb->sprintf("\n\n\n\n");
    }

    auto &cap = th->gpu_cap;
    bool wireframe = dview->options.size() > 1 && dview->options[1].checkbox.value;
    if (cap.draw_tag && !cap.rec.empty()) {
        i32 mx = iv->mouse_x, my = iv->mouse_y, hover = -1;
        if (mx >= 0 && mx < 1024 && my >= 0 && my < 512) {
            u32 t = cap.draw_tag[my * 1024 + mx];
            if (t != 0xFFFFFFFF && t < cap.rec.size()) hover = static_cast<i32>(t);
        }
        if (iv->mouse_clicked && hover >= 0) cap.sel_cmd = hover;
        i32 sel = cap.sel_cmd;
        if (wireframe) {
            for (u32 i = 0; i < cap.rec.size(); i++) {
                if (static_cast<i32>(i) == hover || static_cast<i32>(i) == sel) continue;
                bool dis = i < cap.disabled.size() && cap.disabled[i];
                ins_wire(outbuf, out_width, 512, cap.rec[i], dis ? INS_COL_WIRE_DIS : INS_COL_WIRE);
            }
            if (hover >= 0) ins_wire(outbuf, out_width, 512, cap.rec[hover], INS_COL_HOVER);
            if (sel >= 0) ins_wire(outbuf, out_width, 512, cap.rec[sel], INS_COL_SELECT);
        }
    }
}

void setup_console_view(core* th, debugger_interface *dbgr)
{
    th->dbg.console_view = dbgr->make_view(dview_console);
    debugger_view *dview = &th->dbg.console_view.get();

    console_view *cv = &dview->console;

    snprintf(cv->name, sizeof(cv->name), "System Console");

    th->cpu.dbg.console = cv;
}

static void kernel_call(void *ptr) {
    auto *th = static_cast<core *>(ptr);
    th->kernel_call_hook();
}

/*
 A(02h) or B(34h) read(fd,dst,length)
  A(03h) or B(35h) write(fd,src,length)
  A(04h) or B(36h) close(fd)
  A(05h) or B(37h) ioctl(fd,cmd,arg)
  A(06h) or B(38h) exit(exitcode)
  A(07h) or B(39h) isatty(fd)
  A(08h) or B(3Ah) getc(fd)
  A(09h) or B(3Bh) putc(char,fd)
  A(0Ah) todigit(char)
  A(0Bh) atof(src)     ;Does NOT work - uses (ABSENT) cop1 !!!
  A(0Ch) strtoul(src,src_end,base)
  A(0Dh) strtol(src,src_end,base)
  A(0Eh) abs(val)
  A(0Fh) labs(val)
  A(10h) atoi(src)
  A(11h) atol(src)
  A(12h) atob(src,num_dst)
  A(13h) setjmp(buf)
  A(14h) longjmp(buf,param)
  A(15h) strcat(dst,src)
  A(16h) strncat(dst,src,maxlen)
  A(17h) strcmp(str1,str2)
  A(18h) strncmp(str1,str2,maxlen)
  A(19h) strcpy(dst,src)
  A(1Ah) strncpy(dst,src,maxlen)
  A(1Bh) strlen(src)
  A(1Ch) index(src,char)
  A(1Dh) rindex(src,char)
  A(1Eh) strchr(src,char)  ;exactly the same as "index"
  A(1Fh) strrchr(src,char) ;exactly the same as "rindex"
  A(20h) strpbrk(src,list)
  A(21h) strspn(src,list)
  A(22h) strcspn(src,list)
  A(23h) strtok(src,list)  ;use strtok(0,list) in further calls
  A(24h) strstr(str,substr)       ;Bugged
  A(25h) toupper(char)
  A(26h) tolower(char)
  A(27h) bcopy(src,dst,len)
  A(28h) bzero(dst,len)
  A(29h) bcmp(ptr1,ptr2,len)      ;Bugged
  A(2Ah) memcpy(dst,src,len)
  A(2Bh) memset(dst,fillbyte,len)
  A(2Ch) memmove(dst,src,len)     ;Bugged
  A(2Dh) memcmp(src1,src2,len)    ;Bugged
  A(2Eh) memchr(src,scanbyte,len)
  A(2Fh) rand()
  A(30h) srand(seed)
  A(31h) qsort(base,nel,width,callback)
  A(32h) strtod(src,src_end) ;Does NOT work - uses (ABSENT) cop1 !!!
  A(33h) malloc(size)
  A(34h) free(buf)
  A(35h) lsearch(key,base,nel,width,callback)
  A(36h) bsearch(key,base,nel,width,callback)
  A(37h) calloc(sizx,sizy)            ;SLOW!
  A(38h) realloc(old_buf,new_siz)     ;SLOW!
  A(39h) InitHeap(addr,size)
  A(3Ah) _exit(exitcode)
  A(3Bh) or B(3Ch) getchar()
  A(3Ch) or B(3Dh) putchar(char)
  A(3Dh) or B(3Eh) gets(dst)
  A(3Eh) or B(3Fh) puts(src)
  A(3Fh) printf(txt,param1,param2,etc.)
  A(40h) SystemErrorUnresolvedException()
  A(41h) LoadTest(filename,headerbuf)
  A(42h) Load(filename,headerbuf)
  A(43h) Exec(headerbuf,param1,param2)
  A(44h) FlushCache()
  A(45h) init_a0_b0_c0_vectors
  A(46h) GPU_dw(Xdst,Ydst,Xsiz,Ysiz,src)
  A(47h) gpu_send_dma(Xdst,Ydst,Xsiz,Ysiz,src)
  A(48h) SendGP1Command(gp1cmd)
  A(49h) GPU_cw(gp0cmd)   ;send GP0 command word
  A(4Ah) GPU_cwp(src,num) ;send GP0 command word and parameter words
  A(4Bh) send_gpu_linked_list(src)
  A(4Ch) gpu_abort_dma()
  A(4Dh) GetGPUStatus()
  A(4Eh) gpu_sync()
  A(4Fh) SystemError
  A(50h) SystemError
  A(51h) LoadExec(filename,stackbase,stackoffset)
  A(52h) GetSysSp
  A(53h) SystemError           ;PS2: set_ioabort_handler(src)
  A(54h) or A(71h) _96_init()
  A(55h) or A(70h) _bu_init()
  A(56h) or A(72h) _96_remove()  ;does NOT work due to SysDeqIntRP bug
  A(57h) return 0
  A(58h) return 0
  A(59h) return 0
  A(5Ah) return 0
  A(5Bh) dev_tty_init()                                      ;PS2: SystemError
  A(5Ch) dev_tty_open(fcb,and unused:"path\name",accessmode) ;PS2: SystemError
  A(5Dh) dev_tty_in_out(fcb,cmd)                             ;PS2: SystemError
  A(5Eh) dev_tty_ioctl(fcb,cmd,arg)                          ;PS2: SystemError
  A(5Fh) dev_cd_open(fcb,"path\name",accessmode)
  A(60h) dev_cd_read(fcb,dst,len)
  A(61h) dev_cd_close(fcb)
  A(62h) dev_cd_firstfile(fcb,"path\name",direntry)
  A(63h) dev_cd_nextfile(fcb,direntry)
  A(64h) dev_cd_chdir(fcb,"path")
  A(65h) dev_card_open(fcb,"path\name",accessmode)
  A(66h) dev_card_read(fcb,dst,len)
  A(67h) dev_card_write(fcb,src,len)
  A(68h) dev_card_close(fcb)
  A(69h) dev_card_firstfile(fcb,"path\name",direntry)
  A(6Ah) dev_card_nextfile(fcb,direntry)
  A(6Bh) dev_card_erase(fcb,"path\name")
  A(6Ch) dev_card_undelete(fcb,"path\name")
  A(6Dh) dev_card_format(fcb)
  A(6Eh) dev_card_rename(fcb1,"path\name1",fcb2,"path\name2")
  A(6Fh) ?   ;card ;[r4+18h]=00000000h  ;card_clear_error(fcb) or so
  A(70h) or A(55h) _bu_init()
  A(71h) or A(54h) _96_init()
  A(72h) or A(56h) _96_remove()   ;does NOT work due to SysDeqIntRP bug
  A(73h) return 0
  A(74h) return 0
  A(75h) return 0
  A(76h) return 0
  A(77h) return 0
  A(78h) CdAsyncSeekL(src)
  A(79h) return 0               ;DTL-H: Unknown?
  A(7Ah) return 0               ;DTL-H: Unknown?
  A(7Bh) return 0               ;DTL-H: Unknown?
  A(7Ch) CdAsyncGetStatus(dst)
  A(7Dh) return 0               ;DTL-H: Unknown?
  A(7Eh) CdAsyncReadSector(count,dst,mode)
  A(7Fh) return 0               ;DTL-H: Unknown?
  A(80h) return 0               ;DTL-H: Unknown?
  A(81h) CdAsyncSetMode(mode)
  A(82h) return 0               ;DTL-H: Unknown?
  A(83h) return 0               ;DTL-H: Unknown?
  A(84h) return 0               ;DTL-H: Unknown?
  A(85h) return 0               ;DTL-H: Unknown?, or reportedly, CdStop (?)
  A(86h) return 0               ;DTL-H: Unknown?
  A(87h) return 0               ;DTL-H: Unknown?
  A(88h) return 0               ;DTL-H: Unknown?
  A(89h) return 0               ;DTL-H: Unknown?
  A(8Ah) return 0               ;DTL-H: Unknown?
  A(8Bh) return 0               ;DTL-H: Unknown?
  A(8Ch) return 0               ;DTL-H: Unknown?
  A(8Dh) return 0               ;DTL-H: Unknown?
  A(8Eh) return 0               ;DTL-H: Unknown?
  A(8Fh) return 0               ;DTL-H: Unknown?
  A(90h) CdromIoIrqFunc1()
  A(91h) CdromDmaIrqFunc1()
  A(92h) CdromIoIrqFunc2()
  A(93h) CdromDmaIrqFunc2()
  A(94h) CdromGetInt5errCode(dst1,dst2)
  A(95h) CdInitSubFunc()
  A(96h) AddCDROMDevice()
  A(97h) AddMemCardDevice()     ;DTL-H: SystemError
  A(98h) AddDuartTtyDevice()    ;DTL-H: AddAdconsTtyDevice ;PS2: SystemError
  A(99h) add_nullcon_driver()
  A(9Ah) SystemError            ;DTL-H: AddMessageWindowDevice
  A(9Bh) SystemError            ;DTL-H: AddCdromSimDevice
  A(9Ch) SetConf(num_EvCB,num_TCB,stacktop)
  A(9Dh) GetConf(num_EvCB_dst,num_TCB_dst,stacktop_dst)
  A(9Eh) SetCdromIrqAutoAbort(type,flag)
  A(9Fh) SetMem(megabytes)
  */

void core::kernel_call_hook() {
    if (!dbg.dvptr->ids_enabled[PS1D_GENERAL_KERNAL_FUNCS]) return;
    u32 PC = cpu.regs.PC & 0x1FFFFFFF;
    u32 r9 = cpu.regs.R[9];
    char bstr[500];
    char *ptr = bstr;
    *ptr = 0;
    if (r9 > 0x100) {
        ptr += snprintf(ptr, sizeof(bstr) - (ptr - bstr), "Invalid %02x call r9:%02x: ", PC, r9);
    }
    else if ((PC != 0xA0) && (PC != 0xB0) && (PC != 0xC0)) {
        ptr += snprintf(ptr, sizeof(bstr) - (ptr - bstr), "Kernal call hook unknown PC %08x", PC);
    }
    else {
#define HA(na, ...) case 0xA##na: ptr += snprintf(ptr, sizeof(bstr) - (ptr - bstr), __VA_ARGS__); break
#define HB(nb, ...)      case 0xB##nb: ptr += snprintf(ptr, sizeof(bstr) - (ptr - bstr), __VA_ARGS__); break
#define HAB(na, nb, ...) case 0xA##na: case 0xB##nb: ptr += snprintf(ptr, sizeof(bstr) - (ptr - bstr), __VA_ARGS__); break
#define HAC(nc, ...) case 0xC##nc: ptr += snprintf(ptr, sizeof(bstr) - (ptr - bstr), __VA_ARGS__); break
        PC = (PC << 4) | r9;
        switch (PC) {
            HAB(00, 32, "open(filename, accessmode)");
            HAB(01, 33, "lseek(fd, offset, seektype)");
            HAB(02, 34, "read(fd, dst, length)");
            HAB(03, 35, "write(fd, src, length)");
            HAB(04, 36, "close(fd)");
            HAB(05, 37, "ioctl(fd, cmd, arg)");
            HAB(06, 38, "exit(exitcode)");
            HAB(07, 39, "isatty(fd)");
            HAB(08, 3A, "getc(fd)");
            HAB(09, 3B, "putc(char, fd)");
            HA(0A, "todigit(char)");
            HA(0B, "atof(src)");
            HA(0C, "strtoul(src, src_end, base)");
            HA(0D, "strtol(src, src_end, base)");
            HA(0E, "abs(val)");
            HA(0F, "labs(val)");
            HA(10, "atoi(src)");
            HA(11, "atol(src)");
            HA(12, "atob(src, num_dst)");
            HA(13, "setjmp(buf)");
            HA(14, "longjmp(buf, param)");
            HA(15, "strcat(dst, src)");
            HA(16, "strncat(dst, src, maxlen)");
            HA(17, "strcmp(str1, str2)");
            HA(18, "strncmp(str1, str2, maxlen)");
            HA(19, "strcpy(dst, src)");
            HA(1A, "strncpy(dst, src, maxlen)");
            HA(1B, "strlen(src)");
            HA(1C, "index(src, char)");
            HA(1D, "rindex(src, char)");
            HA(1E, "strchr(src, char)");
            HA(1F, "strrchr(src, char)");
            HA(20, "strpbrk(src, list)");
            HA(21, "strspn(src, list)");
            HA(22, "strcspn(src, list)");
            HA(23, "strtok(src, list)");
            HA(24, "strstr(str, substr)");
            HA(25, "toupper(char)");
            HA(26, "tolower(char)");
            HA(27, "bcopy(src, dst, len)");
            HA(28, "bzero(dst, len)");
            HA(29, "bcmp(ptr1, ptr2, len)");
            HA(2A, "memcpy(dst, src, len)");
            HA(2B, "memset(dst, fillbyte, len)");
            HA(2C, "memmove(dst, src, len)");
            HA(2D, "memcmp(src1, src2, len)");
            HA(2E, "memchr(src, scanbyte, len)");
            HA(2F, "rand()");
            HA(30, "srand(seed)");
            HA(31, "qsort(base, nel, width, callback)");
            HA(32, "strtod(src, src_end)");
            HA(33, "malloc(size)");
            HA(34, "free(buf)");
            HA(35, "lsearch(key, base, nel, width, callback)");
            HA(36, "bsearch(key, base, nel, width, callback)");
            HA(37, "calloc(sizx, sizy)");
            HA(38, "realloc(old_buf, new_siz)");
            HA(39, "InitHeap(addr, size)");
            HA(3A, "_exit(exitcode)");
            HAB(3B, 3C, "getchar()");
            HAB(3C, 3D, "putchar(char)");
            HAB(3D, 3E, "gets(dst)");
            HAB(3E, 3F, "puts(src)");
            HA(3F, "printf(txt, param1, param2, ...)");
            HA(40, "SystemErrorUnresolvedException()");
            HA(41, "LoadTest(filename, headerbuf)");
            HA(42, "Load(filename, headerbuf)");
            HA(43, "Exec(headerbuf, param1, param2)");
            HA(44, "FlushCache()");
            HA(45, "init_a0_b0_c0_vectors");
            HA(46, "GPU_dw(Xdst, Ydst, Xsiz, Ysiz, src)");
            HA(47, "gpu_send_dma(Xdst, Ydst, Xsiz, Ysiz, src)");
            HA(48, "SendGP1Command(gp1cmd)");
            HA(49, "GPU_cw(gp0cmd)");
            HA(4A, "GPU_cwp(src, num)");
            HA(4B, "send_gpu_linked_list(src)");
            HA(4C, "gpu_abort_dma()");
            HA(4D, "GetGPUStatus()");
            HA(4E, "gpu_sync()");
            HA(4F, "SystemError");
            HA(50, "SystemError");
            HA(51, "LoadExec(filename, stackbase, stackoffset)");
            HA(52, "GetSysSp");
            HA(53, "SystemError");
            HA(54, "_96_init()");
            HA(55, "_bu_init()");
            HA(56, "_96_remove()");
            HA(57, "return 0");
            HA(58, "return 0");
            HA(59, "return 0");
            HA(5A, "return 0");
            HA(5B, "dev_tty_init()");
            HA(5C, "dev_tty_open(fcb, path, accessmode)");
            HA(5D, "dev_tty_in_out(fcb, cmd)");
            HA(5E, "dev_tty_ioctl(fcb, cmd, arg)");
            HA(5F, "dev_cd_open(fcb, path, accessmode)");
            HA(60, "dev_cd_read(fcb, dst, len)");
            HA(61, "dev_cd_close(fcb)");
            HA(62, "dev_cd_firstfile(fcb, path, direntry)");
            HA(63, "dev_cd_nextfile(fcb, direntry)");
            HA(64, "dev_cd_chdir(fcb, path)");
            HA(65, "dev_card_open(fcb, path, accessmode)");
            HA(66, "dev_card_read(fcb, dst, len)");
            HA(67, "dev_card_write(fcb, src, len)");
            HA(68, "dev_card_close(fcb)");
            HA(69, "dev_card_firstfile(fcb, path, direntry)");
            HA(6A, "dev_card_nextfile(fcb, direntry)");
            HA(6B, "dev_card_erase(fcb, path)");
            HA(6C, "dev_card_undelete(fcb, path)");
            HA(6D, "dev_card_format(fcb)");
            HA(6E, "dev_card_rename(fcb1, path1, fcb2, path2)");
            HA(6F, "?");
            HA(70, "_bu_init()");
            HA(71, "_96_init()");
            HA(72, "_96_remove()");
            HA(73, "return 0");
            HA(74, "return 0");
            HA(75, "return 0");
            HA(76, "return 0");
            HA(77, "return 0");
            HA(78, "CdAsyncSeekL(src)");
            HA(79, "return 0");
            HA(7A, "return 0");
            HA(7B, "return 0");
            HA(7C, "CdAsyncGetStatus(dst)");
            HA(7D, "return 0");
            HA(7E, "CdAsyncReadSector(count, dst, mode)");
            HA(7F, "return 0");
            HA(80, "return 0");
            HA(81, "CdAsyncSetMode(mode)");
            HA(82, "return 0");
            HA(83, "return 0");
            HA(84, "return 0");
            HA(85, "return 0");
            HA(86, "return 0");
            HA(87, "return 0");
            HA(88, "return 0");
            HA(89, "return 0");
            HA(8A, "return 0");
            HA(8B, "return 0");
            HA(8C, "return 0");
            HA(8D, "return 0");
            HA(8E, "return 0");
            HA(8F, "return 0");
            HA(90, "CdromIoIrqFunc1()");
            HA(91, "CdromDmaIrqFunc1()");
            HA(92, "CdromIoIrqFunc2()");
            HA(93, "CdromDmaIrqFunc2()");
            HA(94, "CdromGetInt5errCode(dst1, dst2)");
            HA(95, "CdInitSubFunc()");
            HA(96, "AddCDROMDevice()");
            HA(97, "AddMemCardDevice()");
            HA(98, "AddDuartTtyDevice()");
            HA(99, "add_nullcon_driver()");
            HA(9A, "SystemError");
            HA(9B, "SystemError");
            HA(9C, "SetConf(num_EvCB, num_TCB, stacktop)");
            HA(9D, "GetConf(num_EvCB_dst, num_TCB_dst, stacktop_dst)");
            HA(9E, "SetCdromIrqAutoAbort(type, flag)");
            HA(9F, "SetMem(megabytes)");
            HA(A0, "_boot()");
            HA(A1, "SystemError(type, errorcode)");
            HA(A2, "EnqueueCdIntr()");
            HA(A3, "DequeueCdIntr()");
            HA(A4, "CdGetLbn(filename)");
            HA(A5, "CdReadSector(count, sector, buffer)");
            HA(A6, "CdGetStatus()");
            HA(A7, "bufs_cb_0()");
            HA(A8, "bufs_cb_1()");
            HA(A9, "bufs_cb_2()");
            HA(AA, "bufs_cb_3()");
            HA(AB, "_card_info(port)");
            HA(AC, "_card_load(port)");
            HA(AD, "_card_auto(flag)");
            HA(AE, "bufs_cb_4()");
            HA(AF, "card_write_test(port)");
            HA(B0, "return 0");
            HA(B1, "return 0");
            HA(B2, "ioabort_raw(param)");
            HA(B3, "return 0");
            HA(B4, "GetSystemInfo(index)");

            HB(00, "alloc_kernel_memory(size)");
            HB(01, "free_kernel_memory(buf)");
            HB(02, "init_timer(t, reload, flags)");
            HB(03, "get_timer(t)");
            HB(04, "enable_timer_irq(t)");
            HB(05, "disable_timer_irq(t)");
            HB(06, "restart_timer(t)");
            HB(07, "DeliverEvent(class, spec)");
            HB(08, "OpenEvent(class, spec, mode, func)");
            HB(09, "CloseEvent(event)");
            HB(0A, "WaitEvent(event)");
            HB(0B, "TestEvent(event)");
            HB(0C, "EnableEvent(event)");
            HB(0D, "DisableEvent(event)");
            HB(0E, "OpenTh(reg_PC, reg_SP_FP, reg_GP)");
            HB(0F, "CloseTh(handle)");
            HB(10, "ChangeTh(handle)");
            HB(11, "jump_to_00000000h");
            HB(12, "InitPAD2(buf1, siz1, buf2, siz2)");
            HB(13, "StartPAD2()");
            HB(14, "StopPAD2()");
            HB(15, "PAD_init2(type, button_dest, unused, unused)");
            HB(16, "PAD_dr()");
            HB(17, "ReturnFromException()");
            HB(18, "ResetEntryInt()");
            HB(19, "HookEntryInt(addr)");
            HB(1A, "SystemError");
            HB(1B, "SystemError");
            HB(1C, "SystemError");
            HB(1D, "SystemError");
            HB(1E, "SystemError");
            HB(1F, "SystemError");
            HB(20, "UnDeliverEvent(class, spec)");
            HB(21, "SystemError");
            HB(22, "SystemError");
            HB(23, "SystemError");
            HB(24, "jump_to_00000000h");
            HB(25, "jump_to_00000000h");
            HB(26, "jump_to_00000000h");
            HB(27, "jump_to_00000000h");
            HB(28, "jump_to_00000000h");
            HB(29, "jump_to_00000000h");
            HB(2A, "SystemError");
            HB(2B, "SystemError");
            HB(2C, "jump_to_00000000h");
            HB(2D, "jump_to_00000000h");
            HB(2E, "jump_to_00000000h");
            HB(2F, "jump_to_00000000h");
            HB(30, "jump_to_00000000h");
            HB(31, "jump_to_00000000h");
            HB(40, "cd(name)");
            HB(41, "format(devicename)");
            HB(42, "firstfile2(filename, direntry)");
            HB(43, "nextfile(direntry)");
            HB(44, "rename(old_filename, new_filename)");
            HB(45, "erase(filename)");
            HB(46, "undelete(filename)");
            HB(47, "AddDrv(device_info)");
            HB(48, "DelDrv(device_name_lowercase)");
            HB(49, "PrintInstalledDevices()");
            HB(4A, "InitCARD2(pad_enable)");
            HB(4B, "StartCARD2()");
            HB(4C, "StopCARD2()");
            HB(4D, "_card_info_subfunc(port)");
            HB(4E, "_card_write(port, sector, src)");
            HB(4F, "_card_read(port, sector, dst)");
            HB(50, "_new_card()");
            HB(51, "Krom2RawAdd(shiftjis_code)");
            HB(52, "SystemError");
            HB(53, "Krom2Offset(shiftjis_code)");
            HB(54, "_get_errno()");
            HB(55, "_get_error(fd)");
            HB(56, "GetC0Table");
            HB(57, "GetB0Table");
            HB(58, "_card_chan()");
            HB(59, "testdevice(devicename)");
            HB(5A, "SystemError");
            HB(5B, "ChangeClearPAD(int)");
            HB(5C, "_card_status(slot)");
            HB(5D, "_card_wait(slot)");

            HAC(00, "EnqueueTimerAndVblankIrqs(priority)");
            HAC(01, "EnqueueSyscallHandler(priority)");
            HAC(02, "SysEnqIntRP(priority, struc)");
            HAC(03, "SysDeqIntRP(priority, struc)");
            HAC(04, "get_free_EvCB_slot()");
            HAC(05, "get_free_TCB_slot()");
            HAC(06, "ExceptionHandler()");
            HAC(07, "InstallExceptionHandlers()");
            HAC(08, "SysInitMemory(addr, size)");
            HAC(09, "SysInitKernelVariables()");
            HAC(0A, "ChangeClearRCnt(t, flag)");
            HAC(0B, "SystemError");
            HAC(0C, "InitDefInt(priority)");
            HAC(0D, "SetIrqAutoAck(irq, flag)");
            HAC(0E, "return 0");
            HAC(0F, "return 0");
            HAC(10, "return 0");
            HAC(11, "return 0");
            HAC(12, "InstallDevices(ttyflag)");
            HAC(13, "FlushStdInOutPut()");
            HAC(14, "return 0");
            HAC(15, "_cdevinput(circ, char)");
            HAC(16, "_cdevscan()");
            HAC(17, "_circgetc(circ)");
            HAC(18, "_circputc(char, circ)");
            HAC(19, "_ioabort(txt1, txt2)");
            HAC(1A, "set_card_find_mode(mode)");
            HAC(1B, "KernelRedirect(ttyflag)");
            HAC(1C, "AdjustA0Table()");
            HAC(1D, "get_card_find_mode()");

            default:
                ptr += snprintf(ptr, sizeof(bstr) - (ptr - bstr), "Unknown PC:%02x r9:%08x", PC, r9); break;
        }
    }
    dbgloglog(PS1D_GENERAL_KERNAL_FUNCS, DBGLS_TRACE, "KCALL: %s", bstr);
}

#undef HA
#undef HB
#undef HAB
#undef HAC

static void setup_dbglog(debugger_interface *dbgr, core *th)
{
    cvec_ptr p = dbgr->make_view(dview_dbglog);
    debugger_view *dview = &p.get();
    dbglog_view &dv = dview->dbglog;
    th->dbg.dvptr = &dv;
    snprintf(dv.name, sizeof(dv.name), "Sony PlayStation Event Log");
    dv.has_extra = true;

    dbglog_category_node &root = dv.get_category_root();
    root.children.reserve(10);
    dbglog_category_node &r3000 = root.add_node(dv, "R3000", nullptr, 0, 0x80FF80);
    r3000.children.reserve(10);
    r3000.add_node(dv, "Instructions", "R3000", PS1D_R3000_INSTRUCTION, 0x80FF80);
    th->cpu.dbg.dvptr = &dv;
    th->cpu.dbg.dv_id = PS1D_R3000_INSTRUCTION;
    th->cpu.trace.rfe_id = PS1D_R3000_RFE;
    th->cpu.trace.exception_id = PS1D_R3000_EXCEPTION;
    th->cpu.trace.I_MASK_write =
    th->cpu.trace.I_STAT_write = PS1D_BUS_IRQ_ACK;;
    //r3000.add_node(dv, "IRQs", "IRQ", PS1D_R3000_IRQ, 0xFFFFFF);
    r3000.add_node(dv, "RFEs", "RFE", PS1D_R3000_RFE, 0xFFFFFF);
    r3000.add_node(dv, "Exceptions", "Except", PS1D_R3000_EXCEPTION, 0xFFFFFF);

    u32 dma_c = 0x5020FF;
    dbglog_category_node &general = root.add_node(dv, "General", nullptr, 0, dma_c);
    general.children.reserve(10);
    general.add_node(dv, "Kernal Function Calls", "KFC", PS1D_GENERAL_KERNAL_FUNCS, dma_c);
    th->cpu.khook_ptr = th;
    th->cpu.khook = &kernel_call;
    general.add_node(dv, "Current Issue", "Issue", PS1D_GENERAL_ISSUE, dma_c);

    dbglog_category_node &dma = root.add_node(dv, "DMA", nullptr, 0, dma_c);
    dma.children.reserve(10);
    dma.add_node(dv, "DMA0 MDEC in", "DMA0", PS1D_DMA_CH0, dma_c);
    dma.add_node(dv, "DMA1 MDEC out", "DMA1", PS1D_DMA_CH1, dma_c);
    dma.add_node(dv, "DMA2 GPU", "DMA2", PS1D_DMA_CH2, dma_c);
    dma.add_node(dv, "DMA3 CDROM", "DMA3", PS1D_DMA_CH3, dma_c);
    dma.add_node(dv, "DMA4 SPU", "DMA4", PS1D_DMA_CH4, dma_c);
    dma.add_node(dv, "DMA5 PIO", "DMA5", PS1D_DMA_CH5, dma_c);
    dma.add_node(dv, "DMA6 OTC", "DMA6", PS1D_DMA_CH6, dma_c);

    // CDROM STAT IO, IF/IEs
    // DMA IF/IE
    // IF/IE
    // SPUCNT/STAT
    dma_c = 0x20A0A0;
    dbglog_category_node &cdrom = root.add_node(dv, "CDROM Drive", nullptr, 0, dma_c);
    cdrom.children.reserve(30);
    cdrom.add_node(dv, "Command", "CMD", PS1D_CDROM_CMD, dma_c);
    cdrom.add_node(dv, "Register read/write", "Reg R/W", PS1D_CDROM_REGRW, dma_c);
    cdrom.add_node(dv, "Result", "Result", PS1D_CDROM_RESULT, dma_c);
    cdrom.add_node(dv, "IRQ Queued", "IRQ_Q", PS1D_CDROM_IRQ_QUEUE, dma_c);
    cdrom.add_node(dv, "IRQ Asserted", "IRQ_ASRT", PS1D_CDROM_IRQ_ASSERT, dma_c);
    cdrom.add_node(dv, "Sector read", "R.Sector", PS1D_CDROM_SECTOR_READS, dma_c);
    cdrom.add_node(dv, "RDDATA Start", "RDDATA_start", PS1D_CDROM_RDDATA_START, dma_c);
    cdrom.add_node(dv, "RDDATA Finish", "RDDATA_finish", PS1D_CDROM_RDDATA_FINISH, dma_c);

    dma_c = 0x7042FF;
    dbglog_category_node &bus = root.add_node(dv, "Bus Events", nullptr, 0, dma_c);
    bus.children.reserve(10);
    bus.add_node(dv, "IRQs", "IRQ", PS1D_BUS_IRQS, dma_c);
    bus.add_node(dv, "IRQ ACKs", "IRQ ACK", PS1D_BUS_IRQ_ACK, dma_c);
    bus.add_node(dv, "Console Logs", "Console", PS1D_BUS_CONSOLE, dma_c);
    bus.add_node(dv, "IO area R/W", "IO RW", PS1D_BUS_REGAREA, dma_c);
    th->cpu.trace.console_log_id = PS1D_BUS_CONSOLE;

    dma_c = 0x00FFFF;
    dbglog_category_node &sio = root.add_node(dv, "SIO0", nullptr, 0, dma_c);
    sio.children.reserve(10);
    sio.add_node(dv, "SIO0 R/W", "SIO0_RW", PS1D_SIO0_RW, dma_c);
    sio.add_node(dv, "Data XCHG", "SIO0_XCHG", PS1D_SIO0_XCHG, dma_c);
    sio.add_node(dv, "SIO0 ACK", "SIO0_ACK", PS1D_SIO0_ACK, dma_c);
    sio.add_node(dv, "SIO0 IRQ", "SIO0_IRQ", PS1D_SIO0_IRQ, dma_c);

    dma_c = 0xFF2080;
    dbglog_category_node &mdec = root.add_node(dv, "MDEC", nullptr, 0, dma_c);
    mdec.children.reserve(10);
    mdec.add_node(dv, "MDEC Block Start", "MDEC B Start", PS1D_MDEC_BLOCK_START, dma_c);
    mdec.add_node(dv, "MDEC Block Finish", "MDEC B Finish", PS1D_MDEC_BLOCK_FINISH, dma_c);
}

static void setup_waveforms(core& th, debugger_interface *dbgr) {
    th.dbg.waveforms2.view = dbgr->make_view(dview_waveform2);
    auto *dview = &th.dbg.waveforms2.view.get();
    auto *wv = &dview->waveform2;
    snprintf(wv->name, sizeof(wv->name), "SPU");
    auto &root = wv->root;
    root.children.reserve(10);

    th.dbg.waveforms2.main = &root;
    th.dbg.waveforms2.main_cache = &root.data;
    snprintf(root.data.name, sizeof(root.data.name), "Stereo Out");
    root.data.kind = debug::waveform2::wk_big;
    root.data.samples_requested = 400;
    root.data.stereo = true;

    auto &main = root.add_child_category("Voices", 32);
    for (u32 i = 0; i < 24; i++) {
        auto *v = main.add_child_wf(debug::waveform2::wk_small, th.dbg.waveforms2.channels.chan[i]);
        auto *ch = &v->data;
        th.dbg.waveforms2.channels.chan_cache[i] = &v->data;
        snprintf(ch->name, sizeof(ch->name), "CH%d", i);
    }

    auto &cd = root.add_child_category("CD Audio", 2);
    auto *v = cd.add_child_wf(debug::waveform2::wk_medium, th.dbg.waveforms2.cd.chan[0]);
    th.dbg.waveforms2.cd.chan_cache[0] = &v->data;
    v->data.stereo = true;
    snprintf(v->data.name, sizeof(v->data.name), "Output");

    auto &reverb = root.add_child_category("Reverb Processing", 8);
    v = reverb.add_child_wf(debug::waveform2::wk_medium, th.dbg.waveforms2.reverb.chan[0]);
    th.dbg.waveforms2.reverb.chan_cache[0] = &v->data;
    v->data.stereo = true;
    snprintf(v->data.name, sizeof(v->data.name), "Reverb In");

    v = reverb.add_child_wf(debug::waveform2::wk_medium, th.dbg.waveforms2.reverb.chan[1]);
    th.dbg.waveforms2.reverb.chan_cache[1] = &v->data;
    v->data.stereo = true;
    snprintf(v->data.name, sizeof(v->data.name), "Reverb Out");

    v = reverb.add_child_wf(debug::waveform2::wk_medium, th.dbg.waveforms2.reverb.chan[2]);
    th.dbg.waveforms2.reverb.chan_cache[2] = &v->data;
    v->data.stereo = true;
    snprintf(v->data.name, sizeof(v->data.name), "Debug");

    v = reverb.add_child_wf(debug::waveform2::wk_medium, th.dbg.waveforms2.reverb.chan[2]);
    th.dbg.waveforms2.reverb.chan_cache[3] = &v->data;
    v->data.stereo = true;
    snprintf(v->data.name, sizeof(v->data.name), "Debug2");
}

static void ins_line(u32 *buf, u32 W, i32 H, i32 x0, i32 y0, i32 x1, i32 y1, u32 color) {
    i32 dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    i32 dy = y1 > y0 ? -(y1 - y0) : -(y0 - y1), sy = y0 < y1 ? 1 : -1;
    i32 err = dx + dy;
    for (i32 g = 0; g < 8192; g++) {
        if (static_cast<u32>(x0) < W && static_cast<u32>(y0) < static_cast<u32>(H)) buf[static_cast<u32>(y0) * W + static_cast<u32>(x0)] = color;
        if (x0 == x1 && y0 == y1) break;
        i32 e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void ins_wire(u32 *buf, u32 W, i32 H, const GPU::GP0_CMD_REC &r, u32 color) {
    if (r.nverts < 2) return;
    u32 n = r.nverts;
    for (u32 i = 0; i < n; i++) {
        if (n == 2 && i == 1) break;
        u32 j = (i + 1) % n;
        ins_line(buf, W, H, r.vx[i], r.vy[i], r.vx[j], r.vy[j], color);
    }
}

static void render_image_view_render_inspect(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    if (th->clock.master_frame == 0) return;
    if (!th->gpu_cap.enabled) th->gpu_capture_set(true);

    image_view *iv = &dview->image;
    iv->draw_which_buf ^= 1;
    u32 *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    auto &cap = th->gpu_cap;
    debugger_widget_textbox *tb = &dview->options[0].textbox;
    tb->clear();

    auto step = [&](i32 d) {
        if (cap.inspect_sel < 0) cap.inspect_sel = static_cast<i32>(cap.ring_count) - 1;
        cap.inspect_sel += d;
        if (cap.inspect_sel < 0) cap.inspect_sel = 0;
        if (cap.inspect_sel >= static_cast<i32>(cap.ring_count)) cap.inspect_sel = -1;
        cap.sel_cmd = -1; cap.disabled.clear();
    };
    if (dview->options.size() > 2 && dview->options[2].button.value) { dview->options[2].button.value = 0; step(-1); }
    if (dview->options.size() > 3 && dview->options[3].button.value) { dview->options[3].button.value = 0; step(+1); }
    if (dview->options.size() > 4 && dview->options[4].button.value) {
        dview->options[4].button.value = 0;
        if (cap.inspect_sel >= 0 && cap.sel_cmd >= 0) {
            if (static_cast<u32>(cap.sel_cmd) >= cap.disabled.size()) cap.disabled.resize(cap.sel_cmd + 1, 0);
            cap.disabled[cap.sel_cmd] ^= 1;
        }
    }

    if (!th->gpu_replay_inspect()) { memset(outbuf, 0, 1024 * 512 * 4); tb->sprintf("warming up capture..."); return; }

    u32 mode = dview->options[1].radiogroup.value;
    GPU::core *ins = cap.inspect;
    if (mode == 1) {
        memset(outbuf, 0, 1024 * 512 * 4);
    } else {
        u16 *v = reinterpret_cast<u16 *>(ins->VRAM);
        for (u32 y = 0; y < 512; y++) { u32 *o = outbuf + y * out_width; for (u32 x = 0; x < 1024; x++) o[x] = ps1_to_screen(v[y * 1024 + x]); }
    }

    i32 mx = iv->mouse_x, my = iv->mouse_y, hover = -1;
    if (mx >= 0 && mx < 1024 && my >= 0 && my < 512) {
        u32 t = cap.draw_tag[my * 1024 + mx];
        if (t != 0xFFFFFFFF && t < cap.rec.size()) hover = static_cast<i32>(t);
    }
    if (iv->mouse_clicked && hover >= 0) cap.sel_cmd = hover;
    i32 sel = cap.sel_cmd;

    if (mode != 0) {
        for (u32 i = 0; i < cap.rec.size(); i++) {
            if (static_cast<i32>(i) == hover || static_cast<i32>(i) == sel) continue;
            bool dis = i < cap.disabled.size() && cap.disabled[i];
            ins_wire(outbuf, out_width, 512, cap.rec[i], dis ? INS_COL_WIRE_DIS : INS_COL_WIRE);
        }
        if (hover >= 0) ins_wire(outbuf, out_width, 512, cap.rec[hover], INS_COL_HOVER);
        if (sel >= 0) ins_wire(outbuf, out_width, 512, cap.rec[sel], INS_COL_SELECT);
    }

    u32 shown = (cap.inspect_sel < 0) ? cap.ring_count : static_cast<u32>(cap.inspect_sel + 1);
    tb->sprintf("render %u/%u %s   cmds:%zu", shown, cap.ring_count,
                cap.inspect_sel < 0 ? "(latest)" : "(pinned)", cap.rec.size());
    if (sel >= 0 && sel < static_cast<i32>(cap.rec.size())) {
        auto &r = cap.rec[sel];
        static const char *KN[] = {"other", "poly", "line", "rect", "fill", "copy", "cpu2vram", "vram2cpu"};
        tb->sprintf("\n#%d %s cmd=%02x v=%d %s%s%s%s", sel, KN[r.kind < 8 ? r.kind : 0], r.cmd, r.nverts,
                    r.textured ? "tex " : "", r.goraud ? "goraud " : "", r.semi ? "semi " : "", r.raw ? "raw" : "");
        tb->sprintf("\n first_color:%06x texpage:%04x clut:%04x", r.first_color, r.texpage, r.clut);
        for (u32 i = 0; i < r.nverts && i < 4; i++) tb->sprintf("  v%d:%d,%d", i, r.vx[i], r.vy[i]);
    } else {
        tb->sprintf("\n(click a primitive; Prev/Next to step, Hide to toggle)");
    }
}

static void setup_image_view_render_inspect(core *th, debugger_interface *dbgr) {
    th->dbg.image_views.render_inspect = dbgr->make_view(dview_image);
    auto *dview = &th->dbg.image_views.render_inspect.get();
    image_view *iv = &dview->image;
    iv->width = 1024;
    iv->height = 512;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = ivec2(0, 0);
    iv->viewport.p[1] = ivec2(iv->width, iv->height);
    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_render_inspect;
    snprintf(iv->label, sizeof(iv->label), "Render Inspector");

    debugger_widgets_add_textbox(dview->options, "info", 0);
    dview->options.back().post = true;
    auto &rg = debugger_widgets_add_radiogroup(dview->options, "Display", 1, 2, 0).radiogroup;
    rg.add_button("Shaded", 0, 1); rg.add_button("Wireframe", 1, 1); rg.add_button("Both", 2, 1);
    debugger_widgets_add_button(dview->options, "< Prev", 1, 0);
    debugger_widgets_add_button(dview->options, "Next >", 1, 1);
    debugger_widgets_add_button(dview->options, "Hide/Show sel", 1, 1);
}

static void render_image_view_texture(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    if (th->clock.master_frame == 0) return;
    if (!th->gpu_cap.enabled) th->gpu_capture_set(true);

    image_view *iv = &dview->image;
    iv->draw_which_buf ^= 1;
    u32 *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    memset(outbuf, 0, 256 * 256 * 4);
    debugger_widget_textbox *tb = &dview->options[0].textbox;
    tb->clear();

    bool link = dview->options[1].checkbox.value != 0;
    auto &cap = th->gpu_cap;
    th->gpu_replay_inspect();
    i32 sel = cap.sel_cmd;

    if (!link) { tb->sprintf("Link off"); return; }
    if (sel < 0 || sel >= static_cast<i32>(cap.rec.size())) { tb->sprintf("select a primitive in the Render Inspector"); return; }
    auto &r = cap.rec[sel];
    if (!r.textured) { tb->sprintf("cmd #%d is not textured", sel); return; }

    static u16 tmp[256 * 256];
    th->gpu.dbg_decode_texture(r.texpage, r.clut, tmp, 256, 256);
    for (u32 y = 0; y < 256; y++) { u32 *o = outbuf + y * out_width; for (u32 x = 0; x < 256; x++) o[x] = ps1_to_screen(tmp[y * 256 + x]); }

    static const char *DN[] = {"4bit", "8bit", "15bit", "reserved"};
    tb->sprintf("cmd #%d  texpage:%04x  clut:%04x  %s", sel, r.texpage, r.clut, DN[(r.texpage >> 7) & 3]);
}

static void setup_image_view_texture(core *th, debugger_interface *dbgr) {
    th->dbg.image_views.texture = dbgr->make_view(dview_image);
    auto *dview = &th->dbg.image_views.texture.get();
    image_view *iv = &dview->image;
    iv->width = 256;
    iv->height = 256;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = ivec2(0, 0);
    iv->viewport.p[1] = ivec2(iv->width, iv->height);
    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_texture;
    snprintf(iv->label, sizeof(iv->label), "Texture Inspector");
    debugger_widgets_add_textbox(dview->options, "info", 0);
    dview->options.back().post = true;
    debugger_widgets_add_checkbox(dview->options, "Link to Render Inspector", 1, 1, 0);
}

static void setup_image_view_vram(core* th, debugger_interface *dbgr) {
    th->dbg.image_views.vram = dbgr->make_view(dview_image);
    auto *dview = &th->dbg.image_views.vram.get();
    image_view *iv = &dview->image;
    iv->width = 1024;
    iv->height = 512;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = ivec2( 0, 0 );
    iv->viewport.p[1] = ivec2( iv->width, iv->height );

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_vram;
    snprintf(iv->label, sizeof(iv->label), "VRAM view");
    debugger_widgets_add_textbox(dview->options, "blah!", 0);
    auto *w = &dview->options.back();
    w->post = true;
    debugger_widgets_add_checkbox(dview->options, "Wireframe", true, false, 0);
}

static void setup_image_view_sysinfo(core* th, debugger_interface *dbgr) {
    debugger_view *dview;
    th->dbg.image_views.sysinfo = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.sysinfo.get();
    image_view *iv = &dview->image;

    iv->width = 10;
    iv->height = 10;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){ 0, 0 };
    iv->viewport.p[1] = (ivec2){ 10, 10 };

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_sysinfo;

    snprintf(iv->label, sizeof(iv->label), "Sys Info View");

    debugger_widgets_add_textbox(dview->options, "blah!", 1);
}

static void setup_image_view_spuinfo(core* th, debugger_interface *dbgr) {
    debugger_view *dview;
    th->dbg.image_views.sysinfo = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.sysinfo.get();
    image_view *iv = &dview->image;

    iv->width = 10;
    iv->height = 10;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){ 0, 0 };
    iv->viewport.p[1] = (ivec2){ 10, 10 };

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_spuinfo;

    snprintf(iv->label, sizeof(iv->label), "SPU Info View");

    debugger_widgets_add_textbox(dview->options, "blah!", 1);
}

static void readcpumembus(void *ptr, u32 addr, void *dest)
{
    // Read 16 bytes from addr into dest
    u8 *out = static_cast<u8 *>(dest);
    auto *th = static_cast<core *>(ptr);
    u32 offset = 0;
    for (u32 i = 0; i < 4; i++) {
        cW32(dest, offset, th->mainbus_peek32(addr + offset));
        offset += 4;
    }
}

static void readvram(void *ptr, u32 addr, void *dest)
{
    // Read 16 bytes from addr into dest
    u8 *out = static_cast<u8 *>(dest);
    auto *th = static_cast<core *>(ptr);
    u32 offset = 0;
    for (u32 i = 0; i < 4; i++) {
        u32 a = cR32(th->gpu.VRAM, (addr + offset) & 0xFFFFF);
        cW32(dest, offset, a);
        offset += 4;
    }
}

static void readcdrom(void *ptr, u32 addr, void *dest)
{
    // Read 16 bytes from addr into dest
    u8 *out = static_cast<u8 *>(dest);
    auto *th = static_cast<core *>(ptr);
    u32 offset = 0;
    for (u32 i = 0; i < 4; i++) {
        u32 a = cR32(th->cdrom.data.data.ptr, (addr + offset) % th->cdrom.data.data.sz);
        cW32(dest, offset, a);
        offset += 4;
    }
}



static void create_registers_r3000(disassembly_view *dv)
{
    u32 idx = 0;
    for (u32 i = 0; i < 32; i++) {
        cpu_reg_context *rg = &dv->cpu.regs.emplace_back();
        snprintf(rg->name, sizeof(rg->name), "r%d", i);
        rg->kind = RK_int32; rg->index = idx++;
    }
    static const char *sysnames[] = {"sr", "lo", "hi", "badvaddr", "cause", "pc"};
    for (auto nm : sysnames) {
        cpu_reg_context *rg = &dv->cpu.regs.emplace_back();
        snprintf(rg->name, sizeof(rg->name), "%s", nm);
        rg->kind = RK_int32; rg->index = idx++;
    }
}

static void fill_disassembly_view_r3000(void *ptr, disassembly_view &dv)
{
    auto *th = static_cast<core *>(ptr);
    auto &r = th->cpu.regs;
    for (u32 i = 0; i < 32; i++) dv.cpu.regs[i].int32_data = r.R[i];
    dv.cpu.regs[32].int32_data = r.COP0[12];
    dv.cpu.regs[33].int32_data = th->cpu.multiplier.lo;
    dv.cpu.regs[34].int32_data = th->cpu.multiplier.hi;
    dv.cpu.regs[35].int32_data = r.COP0[8]; // BadVAddr
    dv.cpu.regs[36].int32_data = r.COP0[13]; // Cause
    dv.cpu.regs[37].int32_data = r.PC;
}

static disassembly_vars get_disassembly_vars_r3000(void *ptr, disassembly_view &dv)
{
    auto *th = static_cast<core *>(ptr);
    disassembly_vars dvar;
    dvar.address_of_executing_instruction = th->cpu.regs.PC;
    dvar.current_clock_cycle = th->clock.master_cycle_count;
    return dvar;
}

static void get_disassembly_r3000(void *ptr, disassembly_view &dv, disassembly_entry &entry)
{
    auto *th = static_cast<core *>(ptr);
    R3000::ctxt ct{};
    R3000_disassemble(th->mainbus_peek32(entry.addr), entry.dasm, entry.addr, &ct);
    entry.ins_size_bytes = 4;
}

static void setup_r3000_disassembly(core *th, debugger_interface *dbgr)
{
    cvec_ptr<debugger_view> p = dbgr->make_view(dview_disassembly);
    debugger_view *dview = &p.get();
    disassembly_view *dv = &dview->disassembly;
    dv->mem_end = 0xFFFFFFFF;
    dv->addr_column_size = 8;
    dv->has_context = 0;
    dv->processor_name.sprintf("mips:3000");
    dv->gdb_arch = "mips:3000";
    dv->gdb_feature = "org.gnu.gdb.mips.cpu";

    create_registers_r3000(dv);
    dv->breakpoints.bind(&th->cpu.breakpoints);
    dv->fill_view.ptr = static_cast<void *>(th);
    dv->fill_view.func = &fill_disassembly_view_r3000;
    dv->get_disassembly.ptr = static_cast<void *>(th);
    dv->get_disassembly.func = &get_disassembly_r3000;
    dv->get_disassembly_vars.ptr = static_cast<void *>(th);
    dv->get_disassembly_vars.func = &get_disassembly_vars_r3000;
}

static void setup_memory_view(core *th, debugger_interface *dbgr) {
    th->dbg.memory = dbgr->make_view(dview_memory);
    debugger_view *dview = &th->dbg.memory.get();
    memory_view *mv = &dview->memory;
    mv->modules.reserve(5);
    mv->add_module("CPU Bus", 0, 8, 0, 0x1FFFFFFF, th, &readcpumembus);
    mv->add_module("CDROM Image", 1, 8, 0, 0x2FFFFFFF, th, &readcdrom);
    mv->add_module("VRAM", 2, 5, 0, 0xFFFFF, th, &readvram);
    //mv->add_module("CPU View (16bit)", 1, 6, 0, 0xFFFF, th, &readcpumemnative);
    //mv->add_module("VDC0 VRAM", 2, 4, 0, 0xFFFF, &th->vdc0.VRAM, &readvram);

}


static const char *PS1_GP0_KIND[8] = {"other", "poly", "line", "rect", "fill", "copy", "cpu2vram", "vram2cpu"};

static void populate_command_list_ps1(debugger_interface *, debugger_view *dview, void *ptr, u32)
{
    auto *th = static_cast<core *>(ptr);
    auto &cap = th->gpu_cap;
    command_list_view &cl = dview->command_list;

    if (!cap.enabled) th->gpu_capture_set(true);

    if (cl.generation != cap.cl_gen) {
        cap.disabled.assign(cl.disabled.begin(), cl.disabled.end());
        cap.cl_gen = cl.generation;
    }
    th->gpu_replay_inspect();

    u32 n = static_cast<u32>(cap.rec.size());
    cl.category_names = PS1_GP0_KIND;
    cl.num_categories = 8;
    cl.entries.resize(n);
    cl.disabled.resize(n);
    cap.disabled.resize(n);
    for (u32 k = 0; k < n; k++) cl.disabled[k] = cap.disabled[k];

    if (cl.sel_index != cap.cl_sel) cap.sel_cmd = cl.sel_index;
    else if (cap.sel_cmd != cl.sel_index) cl.sel_index = cap.sel_cmd;
    cap.cl_sel = cl.sel_index;

    for (u32 k = 0; k < n; k++) {
        auto &r = cap.rec[k];
        command_list_entry &e = cl.entries[k];
        e.index = k;
        e.category = r.kind < 8 ? r.kind : 0;
        if (r.textured)
            snprintf(e.text, sizeof e.text, "cmd%02x tex page%04x clut%04x %s%sv%u",
                     r.cmd, r.texpage, r.clut, r.goraud ? "goraud " : "", r.semi ? "semi " : "", r.nverts);
        else
            snprintf(e.text, sizeof e.text, "cmd%02x color%06x %s%sv%u",
                     r.cmd, r.first_color, r.goraud ? "goraud " : "", r.semi ? "semi " : "", r.nverts);
    }
}

static void setup_command_list_ps1(core *th, debugger_interface *dbgr)
{
    th->dbg.cmd_list = dbgr->make_view(dview_command_list);
    command_list_view &cl = th->dbg.cmd_list.get().command_list;
    snprintf(cl.label, sizeof(cl.label), "GPU Command Inspector");
    cl.update_func.ptr = th;
    cl.update_func.func = &populate_command_list_ps1;
}

void core::setup_debugger_interface(debugger_interface &dbgr)
{
    dbg.interface = &dbgr;
    dbgr.views.reserve(15);

    dbgr.supported_by_core = true;
    dbgr.smallest_step = 1;
    dbgr.supports_step_render = true;
    setup_console_view(this, &dbgr);
    setup_dbglog(&dbgr, this);
    setup_waveforms(*this, &dbgr);
    setup_image_view_sysinfo(this, &dbgr);
    setup_image_view_spuinfo(this, &dbgr);
    setup_image_view_vram(this, &dbgr);
    setup_image_view_render_inspect(this, &dbgr);
    setup_image_view_texture(this, &dbgr);
    setup_command_list_ps1(this, &dbgr);
    setup_r3000_disassembly(this, &dbgr);
    setup_memory_view(this, &dbgr);
}
}

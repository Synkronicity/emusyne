#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <variant>
#include <vector>

#include "component/gpu/nvxx/nvxx.h"
#include "component/gpu/nvxx/texture/format.h"
#include "component/gpu/nvxx/kept_ring.h"
#include "component/gpu/nvxx/render_batch.h"
#include "component/gpu/nvxx/primitive_faces.h"
#include "component/gpu/nvxx/pgraph/vsh.h"
#include "component/gpu/nvxx/pgraph/target_blend.h"
#include "component/gpu/nvxx/display/pvideo.h"
#include "helpers/present/sys_present.h"
#include "helpers/test_env.h"
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

// The shared Kelvin core on a minimal board: flat local memory and no
// renderer. Every check runs against both chips unless it names one.
namespace {

// A byte attribute as the console decodes it: n / 255 rounded toward zero (255 is 1).
f32 console_byte(u32 n) { return n == 255 ? 1.0f : static_cast<f32>(n) * std::bit_cast<f32>(0x3b808080u); }

void require(bool condition, const char *chip, const char *message) {
    if (condition) return;
    std::fprintf(stderr, "nvxx core (%s) failed: %s\n", chip, message);
    std::exit(1);
}

struct board {
    std::vector<u8> memory;
    NVxx::core gpu;
    board(const NVxx::chip &model, u32 bytes) : memory(bytes), gpu(model, bytes) {
        auto &p = gpu.port;
        p.context = this;
        p.memory = [](void *c) { return static_cast<board *>(c)->memory.data(); };
        p.backing_address = [](void *, u32 address) { return address; };
        p.coherent_write = [](void *c, u32 offset, const void *data, u32 size) {
            std::memcpy(static_cast<board *>(c)->memory.data() + offset, data, size);
        };
        // Notifier stores; every DMA target is this flat memory.
        p.dma_write = [](void *c, const NVxx::dma_address &at, const void *data, u32 size) {
            auto &b = *static_cast<board *>(c);
            if (u64(at.address) + size > b.memory.size()) return false;
            std::memcpy(b.memory.data() + at.address, data, size);
            return true;
        };
        gpu.reset();
        // Every title sets a surface clip; reset leaves it empty, through which nothing is drawn.
        gpu.pgraph.surface.clip_w = 640;
        gpu.pgraph.surface.clip_h = 480;
    }

    void instance32(u32 offset, u32 value) {
        for (u32 i = 0; i < 4; ++i) memory[gpu.instance_address(offset + i)] = static_cast<u8>(value >> (8 * i));
    }

    u32 read_instance32(u32 offset) {
        u32 value = 0;
        for (u32 i = 0; i < 4; ++i) value |= u32(memory[gpu.instance_address(offset + i)]) << (8 * i);
        return value;
    }

    void ram32(u32 address, u32 value) { std::memcpy(memory.data() + address, &value, 4); }
    bool reg(u32 offset, u32 value) { return gpu.write(offset, 4, value); }
    u32 reg(u32 offset) {
        u32 value = 0;
        return gpu.read(offset, 4, value) ? value : 0xdeadbeef;
    }
};

constexpr u32 PFIFO = NVxx::regs::PFIFO;
constexpr u32 pushbuffer = 0x200000, push_object = 0x100;

// DMA pushbuffer object at instance 100h over a 4 KiB buffer, RAMHT at
// instance 2000h (4 KiB, search 16), CACHE1 pulling the given channel, and
// PGRAPH taking methods from PFIFO, as a driver leaves it.
void open_channel(board &b, u32 chid) {
    b.instance32(push_object + 0, 0x0000003d);
    b.instance32(push_object + 4, 0x00000fff);
    b.instance32(push_object + 8, pushbuffer | 3);
    require(b.reg(NVxx::regs::PGRAPH + 0x720, 1), b.gpu.model.name, "PGRAPH FIFO access");
    require(b.reg(PFIFO + 0x210, 0x20), b.gpu.model.name, "RAMHT configuration");
    require(b.reg(PFIFO + 0x500, 1) && b.reg(PFIFO + 0x504, 1u << chid) &&
            b.reg(PFIFO + 0x1200, 1) && b.reg(PFIFO + 0x1204, 0x100 | chid) &&
            b.reg(PFIFO + 0x1220, 1) && b.reg(PFIFO + 0x122c, push_object >> 4),
            b.gpu.model.name, "CACHE1 DMA channel setup");
    // NV2A's driver loads the channel's graphics context itself and leaves PGRAPH naming it.
    if (b.gpu.model.driver_switches_contexts)
        require(b.reg(NVxx::regs::PGRAPH + 0x148, chid << 24) && b.reg(NVxx::regs::PGRAPH + 0x144, 0x10010100),
                b.gpu.model.name, "the channel's graphics context current");
}

// Submit method/data pairs, one method per header, and let the pusher drain.
void submit(board &b, std::initializer_list<std::pair<u32, u32>> methods) {
    u32 put = b.gpu.pfifo.cache.dma_put;
    for (auto [method, data] : methods) {
        b.ram32(pushbuffer + put, (1u << 18) | method);
        b.ram32(pushbuffer + put + 4, data);
        put += 8;
    }
    require(b.reg(PFIFO + 0x1240, put), b.gpu.model.name, "DMA_PUT accepted");
    b.gpu.pfifo_pull();
    require(b.gpu.pfifo.cache.dma_get == put, b.gpu.model.name, "pushbuffer drained");
}

void ramht_entry(board &b, u32 slot, u32 handle, u32 chid, u32 instance) {
    b.instance32(0x2000 + slot * 8, handle);
    b.instance32(0x2000 + slot * 8 + 4, 0x80000000u | (chid << 24) | (1u << 16) | (instance >> 4));
}

void identity_and_clocks() {
    board xbox(NVxx::nv2a, 16u << 20);
    require(xbox.reg(0) == 0x02a000a3, "NV2A", "PMC_BOOT_0");
    // NVPLL m=3 n=30 p=0, selected as the programmable core clock.
    require(xbox.reg(0x680500, 0x00001e03) && xbox.reg(0x68050c, 0x400), "NV2A", "NVPLL programming");
    require(xbox.gpu.core_clock_hz() == 166'666'666, "NV2A", "16 2/3 MHz reference");

    board card(NVxx::nv20(0x00016183), 16u << 20);
    require(card.reg(0) == 0x020200a3, "NV20", "PMC_BOOT_0 carries the strapped device bits");
    require(card.reg(0x680500, 0x00001e03) && card.reg(0x68050c, 0x400), "NV20", "NVPLL programming");
    require(card.gpu.core_clock_hz() == 135'000'000, "NV20", "13.5 MHz crystal");
    board ntsc(NVxx::nv20(0x00016183 | 0x40), 16u << 20);
    require(ntsc.reg(0x680500, 0x00001e03) && ntsc.reg(0x68050c, 0x400), "NV20", "NVPLL programming");
    require(ntsc.gpu.core_clock_hz() == 143'181'818, "NV20", "14.31818 MHz crystal");
}

// Large handles fold by the chip's width: 80000001h lands in slot 201h with
// the NV2A's 11-bit chunks and in slot 11h with NV20's log2(512) = 9.
void set_object(const NVxx::chip &model, u32 slot) {
    board b(model, 16u << 20);
    open_channel(b, 0);
    ramht_entry(b, slot, 0x80000001, 0, 0x4a0);
    b.instance32(0x4a0, 0x97);
    submit(b, {{0x0000, 0x80000001}});
    require(b.gpu.pgraph.context_cache[0][4] == 0x4a0 && b.gpu.pgraph.context_cache[0][0] == 0x97,
            model.name, "SET_OBJECT binds the RAMHT instance");
    // A collision continues to the next slot within the search count.
    ramht_entry(b, slot + 1, 0x80000001, 0, 0x4c0);
    ramht_entry(b, slot, 0x12345678, 0, 0x4a0);
    b.instance32(0x4c0, 0x62);
    submit(b, {{0x2000, 0x80000001}});
    require(b.gpu.pgraph.context_cache[1][4] == 0x4c0 && b.gpu.pgraph.context_cache[1][0] == 0x62,
            model.name, "RAMHT probing past a collision");
    // Entries belong to one channel. Without a match the raw parameter is the
    // instance, and this one lies outside instance memory, so nothing binds.
    ramht_entry(b, slot + 1, 0x80000001, 5, 0x4c0);
    submit(b, {{0x4000, 0x80000001}});
    require(b.gpu.pgraph.context_cache[2][4] == 0, model.name, "other channel's entry is invisible");
}

// The channel id mixes into the top four hash bits: channel 3 on NV20 moves
// slot 11h to 71h.
void channel_hash() {
    board b(NVxx::nv20(0x00016183), 16u << 20);
    open_channel(b, 3);
    ramht_entry(b, 0x71, 0x80000001, 3, 0x4a0);
    b.instance32(0x4a0, 0x39);
    submit(b, {{0x0000, 0x80000001}});
    require(b.gpu.pgraph.context_cache[0][4] == 0x4a0, "NV20", "channel 3 hash");
}

// REF_CNT belongs to the FIFO object and reads back through USER.
void reference_counter(const NVxx::chip &model) {
    board b(model, 16u << 20);
    open_channel(b, 0);
    const u64 methods = b.gpu.pgraph.evidence.methods;
    submit(b, {{0x0050, 0x00c0ffee}});
    require(b.gpu.pgraph.evidence.methods == methods, model.name, "REF_CNT stays in PFIFO");
    require(b.reg(NVxx::regs::NV_USER + NVxx::regs::USER_REF) == 0x00c0ffee, model.name, "USER reference readback");
    // Strides 32-127 fill the rest of the aperture and answer as channel (stride & 31) (inferred; issue 14).
    const u32 get = b.reg(NVxx::regs::NV_USER + NVxx::regs::USER_DMA_GET);
    require(b.reg(NVxx::regs::NV_USER + 32 * 0x10000 + NVxx::regs::USER_REF) == 0x00c0ffee &&
            b.reg(NVxx::regs::NV_USER + 96 * 0x10000 + NVxx::regs::USER_DMA_GET) == get && get != 0xdeadbeef,
            model.name, "USER above channel 31 aliases channels 0-31");
}

// PFIFO gives CACHE1 to another channel only once it is empty. A PUT for channel 1 while channel 0's
// REF_CNT waits for the renderer goes to channel 1's RAMFC entry; the switch follows the REF_CNT.
// (The NV20 RM's own channel waits so at the NOP completing its NOTIFY.)
void cache1_switch_waits() {
    board b(NVxx::nv20(0x00016183), 16u << 20);
    open_channel(b, 0);
    require(b.reg(PFIFO + 0x504, 3) && b.reg(PFIFO + 0x214, 0x30), "NV20", "channels 0 and 1 in DMA mode, RAMFC at 3000h");
    constexpr u32 ramfc1 = 0x3020;
    b.instance32(ramfc1 + 0x00, 0x800);
    b.instance32(ramfc1 + 0x04, 0x800);
    b.instance32(ramfc1 + 0x0c, push_object >> 4);
    static std::atomic<u64> drawn;
    drawn = 0;
    b.gpu.host.renderer.finished = &drawn;
    b.gpu.host.renderer.handed = 1; // a batch still drawing
    const u32 put = b.gpu.pfifo.cache.dma_put;
    b.ram32(pushbuffer + put, (1u << 18) | 0x0050);
    b.ram32(pushbuffer + put + 4, 0x1234);
    require(b.reg(PFIFO + 0x1240, put + 8) && b.gpu.pfifo.cache.dma_get == put + 4, "NV20",
            "REF_CNT waits for the renderer");
    b.ram32(pushbuffer + 0x800, (1u << 18) | 0x0050);
    b.ram32(pushbuffer + 0x804, 0x5678);
    require(b.reg(NVxx::regs::NV_USER + 0x10000 + NVxx::regs::USER_DMA_PUT, 0x808), "NV20", "channel 1 PUT accepted");
    require(b.gpu.pfifo.cache.push1 == 0x100 && b.read_instance32(ramfc1) == 0x808, "NV20",
            "the PUT waits in RAMFC while channel 0 holds CACHE1");
    drawn = 1;
    b.gpu.pfifo_pull();
    require(b.gpu.pfifo.cache.push1 == 0x101 && b.gpu.pfifo.cache.dma_get == 0x808 && b.gpu.pfifo.cache.ref == 0x5678,
            "NV20", "channel 1 takes CACHE1 once the REF_CNT has run, and runs");
    require(b.read_instance32(0x3000 + 0x04) == put + 8 && b.read_instance32(0x3000 + 0x08) == 0x1234, "NV20",
            "channel 0 went out after its REF_CNT");
}

// PGRAPH keeps each channel's subchannel bindings while other channels run: the NV20 RM binds a
// CLIP object on its own channel once and later sends only NOTIFY and NOP there.
// NV2A: a method for a channel PGRAPH does not name raises CONTEXT_SWITCH and waits; the driver's handler loads the
// channel's context image through CHANNEL_CTX_STATUS (788h). A 3D image (word 0 bit 0) brings its vertex constants
// (192 rows at 231Ch, words w, z, y, x) into both RDI banks; one without the bit leaves them (console, probe v36). A
// save of a 3D context writes them back.
u32 rdi_constant(board &b, u32 select, u32 row, u32 component) {
    b.reg(NVxx::regs::PGRAPH + 0x750, (select << 16) | (row * 16 + (3 - component) * 4));
    return b.reg(NVxx::regs::PGRAPH + 0x754);
}
void driver_context_switch() {
    constexpr u32 PGRAPH = NVxx::regs::PGRAPH, image = 0x10000, plain = 0x14000, rows = 0x231c;
    board b(NVxx::nv2a, 16u << 20);
    open_channel(b, 3);
    require(b.reg(PGRAPH + 0x144, 0) && b.reg(PGRAPH + 0x140, 0x1000), "NV2A", "no context current, CONTEXT_SWITCH on");
    const u32 put = b.gpu.pfifo.cache.dma_put;
    b.ram32(pushbuffer + put, (1u << 18) | 0x100);
    b.ram32(pushbuffer + put + 4, 0);
    require(b.reg(PFIFO + 0x1240, put + 8), "NV2A", "DMA_PUT accepted");
    b.gpu.pfifo_pull();
    require(b.gpu.pfifo.cache.dma_get == put + 4, "NV2A", "the method (past its header) waits for its context");
    require(b.reg(PGRAPH + 0x100) == 0x1000 && b.reg(PGRAPH + 0x704) == ((3u << 20) | 0x100), "NV2A",
            "CONTEXT_SWITCH names the channel and the method");
    for (u32 r = 0; r < 192; ++r)
        for (u32 j = 0; j < 4; ++j) {
            b.instance32(image + rows + r * 16 + j * 4, 0x5a000000u | r << 8 | j);
            b.instance32(plain + rows + r * 16 + j * 4, 0xa5000000u | r << 8 | j);
        }
    b.instance32(image, 1);
    b.instance32(plain, 0);
    // The handler: name the channel, load its image, name it again, mark it current, acknowledge.
    require(b.reg(PGRAPH + 0x148, 3u << 24) && b.reg(PGRAPH + 0x784, image >> 4) && b.reg(PGRAPH + 0x788, 1),
            "NV2A", "context load");
    require(b.reg(PGRAPH + 0x148) == 1, "NV2A", "a load sets CTX_USER from word 0");
    require(b.reg(PGRAPH + 0x148, (3u << 24) | 1) && b.reg(PGRAPH + 0x144, 0x10010100) && b.reg(PGRAPH + 0x100, 0x1000),
            "NV2A", "context current, interrupt acknowledged");
    require(b.gpu.pfifo.cache.dma_get == put + 8, "NV2A", "the method runs once the context is loaded");
    require(rdi_constant(b, 0x17, 96, 0) == 0x5a006003u && rdi_constant(b, 0xcc, 96, 3) == 0x5a006000u &&
            rdi_constant(b, 0x17, 0, 1) == 0x5a000002u, "NV2A", "a 3D image's constants, both banks");
    require(b.reg(PGRAPH + 0x784, plain >> 4) && b.reg(PGRAPH + 0x788, 1) && rdi_constant(b, 0x17, 96, 0) == 0x5a006003u,
            "NV2A", "an image without the 3D bit leaves the constants");
    b.instance32(image + rows + 96 * 16 + 12, 0);
    require(b.reg(PGRAPH + 0x148, (3u << 24) | 1) && b.reg(PGRAPH + 0x784, image >> 4) && b.reg(PGRAPH + 0x788, 2),
            "NV2A", "context save");
    require(b.read_instance32(image) == ((3u << 24) | 1) && b.read_instance32(image + rows + 96 * 16 + 12) == 0x5a006003u,
            "NV2A", "a 3D context's save writes CTX_USER and its constants");
}

void channel_bindings() {
    board b(NVxx::nv20(0x00016183), 16u << 20);
    open_channel(b, 0);
    b.instance32(0x4a0, 0x19);
    b.instance32(0x4c0, 0x62);
    ramht_entry(b, 0x01, 0x01, 0, 0x4a0);
    ramht_entry(b, 0x01 ^ 0x20, 0x01, 1, 0x4c0); // channel 1 moves the slot by 1 << 5
    submit(b, {{0x0000, 0x01}});
    require(b.gpu.pgraph.context_cache[0][4] == 0x4a0, "NV20", "channel 0 binds its object");
    b.gpu.pfifo.cache.push1 = 0x101; // the same pushbuffer now serves channel 1
    submit(b, {{0x0000, 0x01}});
    require(b.gpu.pgraph.context_cache[0][4] == 0x4c0, "NV20", "channel 1 binds its own object");
    b.gpu.pfifo.cache.push1 = 0x100;
    submit(b, {{0x0100, 0}});
    require(b.gpu.pgraph.context_cache[0][4] == 0x4a0, "NV20", "channel 0's binding survives channel 1's work");
    // The contexts and the objects' own state are instance memory: a PGRAPH reset (the RM
    // toggles it during a mode set) keeps them, the live context included, and a notifier set
    // on the CLIP object before it still fires.
    b.instance32(0x500, 0x0000303d);
    b.instance32(0x504, 0x00000fff);
    b.instance32(0x508, 0x00300003);
    ramht_entry(b, 0x02, 0x02, 0, 0x500);
    submit(b, {{0x0180, 0x02}});
    const u32 enable = b.reg(0x200);
    require(b.reg(0x200, enable & ~(1u << 12)) && b.reg(0x200, enable), "NV20", "PGRAPH reset");
    require(b.reg(NVxx::regs::PGRAPH + 0x720, 1), "NV20", "the RM lets PGRAPH take methods again");
    b.ram32(0x30000c, 0xffffffff);
    submit(b, {{0x0104, 0}, {0x0100, 0}});
    require(b.gpu.pgraph.context_cache[0][4] == 0x4a0, "NV20", "bindings survive a PGRAPH reset");
    u32 status;
    std::memcpy(&status, b.memory.data() + 0x30000c, 4);
    require(status == 0, "NV20", "a notifier set before a PGRAPH reset still fires");
}

// Context DMA objects: a linear read-only AGP object as nouveau builds them
// (adjust 123h over frame 400000h, limit FFFFh), and a PCI page list.
void dma_objects(const NVxx::chip &model) {
    board b(model, 16u << 20);
    b.instance32(0x300, 0x1233703d);
    b.instance32(0x304, 0x0000ffff);
    b.instance32(0x308, 0x00400000);
    const auto linear = b.gpu.dma_decode(0x300);
    require(linear.cls == 0x3d && linear.page_table && linear.linear && linear.adjust == 0x123 &&
            linear.access == NVxx::dma_access::read_only && linear.target == NVxx::dma_target::agp &&
            linear.limit == 0xffff, model.name, "linear object fields");
    NVxx::dma_address at;
    require(b.gpu.dma_translate(linear, 0x10, 4, at) && at.address == 0x400133 &&
            at.target == NVxx::dma_target::agp, model.name, "linear translation adds the adjust");
    require(b.gpu.dma_translate(linear, 0xffff, 1, at) && at.address == 0x410122 &&
            !b.gpu.dma_translate(linear, 0xffff, 2, at) && !b.gpu.dma_translate(linear, 0x10000, 1, at),
            model.name, "the limit is inclusive");

    b.instance32(0x400, 0x0002103d);
    b.instance32(0x404, 0x00002fff);
    b.instance32(0x408, 0x00100002);
    b.instance32(0x40c, 0x00800002);
    b.instance32(0x410, 0x00801002);
    const auto paged = b.gpu.dma_decode(0x400);
    require(paged.page_table && !paged.linear && paged.target == NVxx::dma_target::pci,
            model.name, "page-list object fields");
    require(b.gpu.dma_translate(paged, 0x1004, 4, at) && at.address == 0x800004,
            model.name, "page list selects the entry for the page");
    require(b.gpu.dma_translate(paged, 0x0ffe, 2, at) && at.address == 0x100ffe &&
            !b.gpu.dma_translate(paged, 0x0ffe, 4, at), model.name, "discontiguous frames split");
    require(b.gpu.dma_translate(paged, 0x1ffe, 4, at) && at.address == 0x800ffe,
            model.name, "contiguous frames join");
}

// CACHE1 caches the pushbuffer's DMA object. The NV20 driver clears DMA_CTL's VALID after
// loading a channel and waits for the pusher to reload it from DMA_INSTANCE, channel idle or not.
void dma_cache(const NVxx::chip &model) {
    board b(model, 16u << 20);
    open_channel(b, 0);
    require(b.reg(PFIFO + 0x1230, b.reg(PFIFO + 0x1230) & 0x7fffffff), model.name, "DMA_CTL write");
    require(b.reg(PFIFO + 0x1230) == 0x80000000 && b.reg(PFIFO + 0x1234) == 0xfff, model.name,
            "the cleared cache reloads the pushbuffer object");
    // A linear PCI object with adjust 123h: DMA_CTL keeps the adjust's dword bits.
    b.instance32(0x300, 0x1232303d);
    b.instance32(0x304, 0x00004fff);
    require(b.reg(PFIFO + 0x122c, 0x30), model.name, "DMA_INSTANCE write");
    require(b.reg(PFIFO + 0x1230) == 0x80023120 && b.reg(PFIFO + 0x1234) == 0x4fff, model.name,
            "a new instance loads its object");
    // DMA_PUSH reports EMPTY once the pusher has drained, and never BUSY (the RM's idle check).
    require((b.reg(PFIFO + 0x1220) & 0x111) == 0x101, model.name, "DMA_PUSH access, empty, not busy");
}

// A BLIT from a target the renderer holds newer than memory goes to the renderer as a copy between its
// images, clipped to the destination's top-left; memory stays as it was. A source with nothing to
// store, or one the renderer does not hold, is copied through memory.
void renderer_blits(const NVxx::chip &model) {
    board b(model, 16u << 20);
    open_channel(b, 0);
    const char *chip = model.name;
    constexpr u32 back = 0x100000, front = 0x300000, other = 0x500000, pitch = 0x100;
    // Handle 30h: a DMA object over all local memory; 31h SURF2D and 32h BLIT on subchannels 0 and 1.
    b.instance32(0x600, 0x0000303d);
    b.instance32(0x604, 0x00ffffff);
    b.instance32(0x608, 0x00000003);
    ramht_entry(b, 0x30, 0x30, 0, 0x600);
    b.instance32(0x620, 0x62);
    ramht_entry(b, 0x31, 0x31, 0, 0x620);
    b.instance32(0x640, 0x5f);
    ramht_entry(b, 0x32, 0x32, 0, 0x640);
    for (u32 i = 0; i < pitch * 8; i += 4) {
        b.ram32(back + i, 0x11000000 + i);
        b.ram32(front + i, 0x55555555);
        b.ram32(other + i, 0x22000000 + i);
    }
    struct asked { u32 offset, pitch, bytes, width, height, calls; bool holds; } renderer{};
    b.gpu.host.capture_render_commands = true;
    b.gpu.host.renderer.context = &renderer;
    b.gpu.host.renderer.blit_source = [](void *c, u32 offset, u32 pitch, u32 bytes, u32 width, u32 height, u32 &format) {
        auto &r = *static_cast<asked *>(c);
        r = {offset, pitch, bytes, width, height, r.calls + 1, r.holds};
        format = 0x28;  // A8R8G8B8 with Z24S8
        return r.holds;
    };
    // The back buffer cleared by a recorded command: drawing the renderer has yet to store.
    NVxx::graphics::surface_t drawn{};
    drawn.color_offset = back;
    drawn.pitch = pitch;
    drawn.format = 0x128;
    drawn.type = 1;
    drawn.clip_w = 64;
    drawn.clip_h = 8;
    drawn.clear_flags = 0xf0;
    b.gpu.note_recorded(drawn, true, nullptr, 0);
    b.gpu.host.render_commands.emplace_back(NVxx::graphics::clear_capture_t{drawn});
    submit(b, {{0x0000, 0x31}, {0x2000, 0x32}, {0x0184, 0x30}, {0x0188, 0x30}, {0x0300, 0xa},
               {0x0304, pitch << 16 | pitch}, {0x0308, back}, {0x030c, front}, {0x219c, 0x31}, {0x22fc, 3}});
    // From (1, 2), 4x3 to (-1, 1): the column left of the surface is clipped away.
    renderer.holds = true;
    submit(b, {{0x2300, 2u << 16 | 1}, {0x2304, 1u << 16 | 0xffff}, {0x2308, 3u << 16 | 4}});
    const auto *blit = b.gpu.host.render_commands.size() == 2
                           ? std::get_if<NVxx::graphics::blit_capture_t>(&b.gpu.host.render_commands[1]) : nullptr;
    require(blit != nullptr, chip, "a blit from a held target recorded");
    if (!blit) return;
    require(renderer.calls == 1 && renderer.offset == back && renderer.pitch == pitch && renderer.bytes == 4 &&
            renderer.width == 5 && renderer.height == 5, chip, "the renderer asked for the source surface's rectangle");
    require(blit->source_offset == back && blit->source_pitch == pitch && blit->source_x == 2 && blit->source_y == 2 &&
            blit->x == 0 && blit->y == 1 && blit->width == 3 && blit->height == 3, chip, "the blit clipped to the surface");
    const auto &into = blit->surface_state;
    require(into.color_offset == front && into.pitch == pitch && into.format == 0x128 && into.type == 1 &&
            into.clip_w == 3 && into.clip_h == 4, chip, "the destination a pitch-linear target in the source's format");
    u32 word = 0;
    std::memcpy(&word, b.memory.data() + front + pitch + 4, 4);
    require(word == 0x55555555, chip, "memory left to the renderer");
    require(b.gpu.host.recorded_writes.touches(front + pitch, front + pitch + 12) &&
            b.gpu.host.recorded_reads.touches(back + 2 * pitch + 8, back + 2 * pitch + 20), chip,
            "the destination recorded as drawn, the source as read");
    // Nothing pending at the source: through memory, the renderer not asked.
    submit(b, {{0x0308, other}, {0x2300, 0u << 16 | 0}, {0x2304, 6u << 16 | 0}, {0x2308, 1u << 16 | 2}});
    std::memcpy(&word, b.memory.data() + front + 6 * pitch + 4, 4);
    require(b.gpu.host.render_commands.size() == 2 && renderer.calls == 1 && word == 0x22000004, chip,
            "a source with nothing to store copied through memory");
    // A source the renderer does not hold: through memory too.
    renderer.holds = false;
    submit(b, {{0x0308, back}, {0x2300, 0u << 16 | 0}, {0x2304, 7u << 16 | 0}, {0x2308, 1u << 16 | 1}});
    std::memcpy(&word, b.memory.data() + front + 7 * pitch, 4);
    require(b.gpu.host.render_commands.size() == 2 && renderer.calls == 2 && word == 0x11000000, chip,
            "a source the renderer does not hold copied through memory");
    // Through memory over whole rows (64 pixels, the pitch): the renderer is told their span first, to
    // drop drawing it has still to store there (host_interface discard). Over part of each row, not.
    static struct { u32 begin, end, calls; } discarded;
    discarded = {};
    b.gpu.host.renderer.discard = [](void *, u32 begin, u32 end) { discarded = {begin, end, discarded.calls + 1}; };
    submit(b, {{0x0308, other}, {0x2300, 1u << 16 | 0}, {0x2304, 2u << 16 | 0}, {0x2308, 3u << 16 | 64}});
    std::memcpy(&word, b.memory.data() + front + 4 * pitch + 8, 4);
    require(discarded.calls == 1 && discarded.begin == front + 2 * pitch && discarded.end == front + 5 * pitch &&
            word == 0x22000000 + 3 * pitch + 8, chip, "a copy over whole rows discards their span, then copies");
    submit(b, {{0x2300, 0u << 16 | 0}, {0x2304, 6u << 16 | 0}, {0x2308, 2u << 16 | 4}});
    std::memcpy(&word, b.memory.data() + front + 7 * pitch + 4, 4);
    require(discarded.calls == 1 && word == 0x22000000 + pitch + 4, chip,
            "a copy over part of each row discards nothing");
    // From memory onto a zeta buffer the renderer holds (the same pitch): drawn there as a picture, the texels one to one,
    // memory left to the renderer. With another pitch it is no such buffer, and the copy goes through memory.
    static struct { u32 offset, pitch; } zeta;
    zeta = {front, pitch};
    b.gpu.host.renderer.holds_zeta = [](void *, u32 offset, u32 pitch) { return offset == zeta.offset && pitch == zeta.pitch; };
    b.ram32(front + 2 * pitch + 8, 0x55555555);
    submit(b, {{0x2300, 1u << 16 | 3}, {0x2304, 2u << 16 | 2}, {0x2308, 4u << 16 | 8}});
    const auto *draw = b.gpu.host.render_commands.size() == 3
                           ? std::get_if<NVxx::graphics::draw_capture_t>(&b.gpu.host.render_commands[2]) : nullptr;
    require(draw != nullptr, chip, "a copy onto a zeta buffer recorded as a draw");
    if (!draw) return;
    require(draw->surface_state.color_offset == front && draw->surface_state.pitch == pitch && draw->surface_state.type == 1 &&
            draw->stages[0].offset == other && draw->stages[0].control1 >> 16 == pitch && draw->records == 4, chip,
            "the draw from the copy's source to its destination");
    const auto corner = [&](u32 record, f32 x, f32 y, f32 u, f32 v) {
        const auto &at = draw->attribute(0, record), &texel = draw->attribute(9, record);
        return at[0] == x && at[1] == y && texel[0] == u && texel[1] == v;
    };
    require(corner(0, 2, 2, 3, 1) && corner(1, 10, 2, 11, 1) && corner(2, 2, 6, 3, 5) && corner(3, 10, 6, 11, 5), chip,
            "its corners and texels those of the copy");
    std::memcpy(&word, b.memory.data() + front + 2 * pitch + 8, 4);
    require(word == 0x55555555 && b.gpu.host.recorded_writes.touches(front + 2 * pitch + 8, front + 2 * pitch + 12) &&
            b.gpu.host.recorded_reads.touches(other + pitch + 12, other + pitch + 16), chip, "the destination recorded as drawn, the source as read");
    zeta.pitch = 2 * pitch;
    submit(b, {{0x2300, 0u << 16 | 0}, {0x2304, 1u << 16 | 0}, {0x2308, 1u << 16 | 1}});
    std::memcpy(&word, b.memory.data() + front + pitch, 4);
    require(b.gpu.host.render_commands.size() == 3 && word == 0x22000000, chip, "no zeta buffer of this pitch: copied through memory");
}

// BLEND_AND takes the BETA object's bits 30:23, and the unused byte of the X8R8G8B8 formats is written as
// the format says. The pixels are a console's, from published captures: 01FD00h over 440011h. Xbox Direct3D
// binds the null object where a colour key goes (Blade II draws every frame this way).
void blended_blits(const NVxx::chip &model) {
    board b(model, 16u << 20);
    open_channel(b, 0);
    const char *chip = model.name;
    constexpr u32 from = 0x100000, to = 0x300000, pitch = 0x100;
    // 30h: a DMA object over all local memory. 31h-34h: SURF2D, BLIT, BETA and the null object.
    b.instance32(0x600, 0x0000303d);
    b.instance32(0x604, 0x00ffffff);
    b.instance32(0x608, 0x00000003);
    ramht_entry(b, 0x30, 0x30, 0, 0x600);
    const u32 classes[] = {0x62, 0x9f, 0x12, 0x30};
    for (u32 i = 0; i < 4; ++i) {
        b.instance32(0x620 + i * 0x20, classes[i]);
        ramht_entry(b, 0x31 + i, 0x31 + i, 0, 0x620 + i * 0x20);
    }
    submit(b, {{0x0000, 0x31}, {0x2000, 0x32}, {0x4000, 0x33}, {0x0184, 0x30}, {0x0188, 0x30},
               {0x0304, pitch << 16 | pitch}, {0x0308, from}, {0x030c, to}, {0x2184, 0x34}, {0x2188, 0x34}, {0x218c, 0x34},
               {0x2190, 0x34}, {0x2194, 0x33}, {0x219c, 0x31}, {0x2300, 0}, {0x2304, 0}});
    const auto result = [&](u32 format, u32 operation, u32 beta, u32 source, u32 destination) {
        b.ram32(from, source);
        b.ram32(to, destination);
        submit(b, {{0x0300, format}, {0x4300, beta}, {0x22fc, operation}, {0x2308, 1u << 16 | 1}});
        u32 word;
        std::memcpy(&word, b.memory.data() + to, 4);
        return word;
    };
    constexpr u32 s = 0xff01fd00, d = 0xf0440011, srccopy = 3, blend = 2;
    require(result(6, srccopy, 0, s, d) == 0x0001fd00 && result(7, srccopy, 0, s & 0xffffff, d) == 0xff01fd00 &&
            result(10, srccopy, 0, s, d) == s, chip, "a copy's unused byte is the format's");
    require(result(2, srccopy, 0, 0xffff, 0x1234) == 0x7fff && result(3, srccopy, 0, 0x0001, 0x1234) == 0x8001, chip,
            "a copy's unused bit is the format's");
    require(result(6, blend, 0x44400000, s, d) == 0x00208708 && result(7, blend, 0x444fffff, s, d) == 0xff208708 &&
            result(6, blend, 0x66800000, s, d) == 0x000ecb03 && result(6, blend, 0x03300000, s, d) == 0x00420611 &&
            result(6, blend, 0x00800000, s, d) == 0x00440111, chip, "a blit blended by the beta object");
    require(result(6, blend, 0x7fffffff, s, d) == 0x0001fd00 && result(6, blend, 0x007fffff, s, d) == 0x00440011 &&
            result(7, blend, 0x8fffffff, s, d) == 0xff440011, chip, "beta one, zero and below zero");
    // A colour key object, unlike the null object, is not modelled: the blit does not draw.
    b.instance32(0x6a0, 0x57);
    ramht_entry(b, 0x35, 0x35, 0, 0x6a0);
    submit(b, {{0x6000, 0x35}, {0x6304, 0}, {0x2184, 0x35}});
    require(result(6, blend, 0x7f800000, s, d) == d, chip, "a blended blit through a colour key");
    submit(b, {{0x2184, 0x34}});
    // To a renderer that holds the source: the beta and what becomes of the alpha go with the blit.
    b.gpu.host.capture_render_commands = true;
    b.gpu.host.renderer.blit_source = [](void *, u32, u32, u32, u32, u32, u32 &format) {
        format = 0x28;
        return true;
    };
    NVxx::graphics::surface_t drawn{};
    drawn.color_offset = from;
    drawn.pitch = pitch;
    drawn.format = 0x128;
    drawn.type = 1;
    drawn.clip_w = drawn.clip_h = 8;
    drawn.clear_flags = 0xf0;
    b.gpu.note_recorded(drawn, true, nullptr, 0);
    b.gpu.host.render_commands.emplace_back(NVxx::graphics::clear_capture_t{drawn});
    submit(b, {{0x0300, 6}, {0x4300, 0x5fe00000}, {0x22fc, blend}, {0x2308, 1u << 16 | 1}, {0x0300, 10}, {0x22fc, srccopy},
               {0x030c, to + 0x10000}, {0x2308, 1u << 16 | 1}});
    const auto &commands = b.gpu.host.render_commands;
    const auto *blended = commands.size() == 3 ? std::get_if<NVxx::graphics::blit_capture_t>(&commands[1]) : nullptr;
    const auto *copied = commands.size() == 3 ? std::get_if<NVxx::graphics::blit_capture_t>(&commands[2]) : nullptr;
    require(blended && blended->beta == 191 && blended->alpha == blended->zeros && copied && copied->beta == 255 &&
            copied->alpha == copied->source, chip, "the renderer's blit carries the beta and the alpha");
}

// The 2D engine as the NVIDIA desktop driver drives it on a Y8 surface: a GDI rectangle, a
// transparent bitmap clipped through the F-variant methods, an 8 bpp IFC upload, an overlapping
// blit and a pattern ROP; then colour conversion on an R5G6B5 surface.
void graphics_2d(const NVxx::chip &model) {
    board b(model, 16u << 20);
    open_channel(b, 0);
    const char *chip = model.name;
    constexpr u32 surface = 0x100000, pitch = 0x100;
    // Handle 30h: a DMA object over all local memory. 31h-36h: SURF2D, ROP, PATTERN, GDI, IFC and
    // BLIT, bound to subchannels 0-5. Handles below 200h hash to their own slot.
    b.instance32(0x600, 0x0000303d);
    b.instance32(0x604, 0x00ffffff);
    b.instance32(0x608, 0x00000003);
    ramht_entry(b, 0x30, 0x30, 0, 0x600);
    const u32 classes[] = {0x62, 0x43, 0x44, 0x4a, 0x61, 0x5f};
    for (u32 i = 0; i < 6; ++i) {
        b.instance32(0x620 + i * 0x20, classes[i]);
        ramht_entry(b, 0x31 + i, 0x31 + i, 0, 0x620 + i * 0x20);
    }
    std::memset(b.memory.data() + surface, 0x55, pitch * 16);
    auto pixel = [&](u32 x, u32 y) { return b.memory[surface + y * pitch + x]; };
    submit(b, {{0x0000, 0x31}, {0x2000, 0x32}, {0x4000, 0x33}, {0x6000, 0x34}, {0x8000, 0x35}, {0xa000, 0x36},
               {0x0184, 0x30}, {0x0188, 0x30}, {0x0300, 1}, {0x0304, pitch << 16 | pitch},
               {0x0308, surface}, {0x030c, surface}, {0x2300, 0xcc},
               {0x6198, 0x31}, {0x618c, 0x32}, {0x6188, 0x33}, {0x62fc, 1}, {0x6300, 3},
               {0x819c, 0x31}, {0x8190, 0x32}, {0x818c, 0x33}, {0x82fc, 1}, {0x8300, 5},
               {0xa19c, 0x31}, {0xa190, 0x32}, {0xa18c, 0x33}, {0xa2fc, 1}});
    // Unclipped rectangle: X and the width in the high halves. Y8 takes the colour's low byte.
    submit(b, {{0x63fc, 0x07070707}, {0x6400, 2u << 16 | 1}, {0x6404, 3u << 16 | 2}});
    require(pixel(2, 1) == 7 && pixel(4, 2) == 7 && pixel(1, 1) == 0x55 && pixel(5, 1) == 0x55 &&
            pixel(2, 3) == 0x55 && pixel(2, 0) == 0x55, chip, "GDI unclipped rectangle");
    // Transparent bitmap with the clip and colour set through the F variant: rows packed without
    // padding, first pixel in each byte's top bit; the clip's exclusive right edge drops x=15.
    submit(b, {{0x6ff4, 5u << 16 | 0}, {0x6ff8, 16u << 16 | 15}, {0x6ffc, 0x0f},
               {0x67f8, 2u << 16 | 6}, {0x67fc, 5u << 16 | 10}, {0x6800, 0x000030b1}});
    const u8 row0[6] = {0x0f, 0x55, 0x0f, 0x0f, 0x55, 0x55}, row1[6] = {0x55, 0x0f, 0x55, 0x55, 0x0f, 0x55};
    for (u32 x = 0; x < 6; ++x)
        require(pixel(10 + x, 5) == row0[x] && pixel(10 + x, 6) == row1[x], chip, "GDI transparent bitmap");
    // An X8R8G8B8 IFC to Y8 carries a byte per pixel; SIZE_OUT drops the fourth column.
    submit(b, {{0x8304, 8u << 16 | 4}, {0x8308, 2u << 16 | 3}, {0x830c, 2u << 16 | 4},
               {0x8400, 0x04030201}, {0x8404, 0x08070605}});
    require(pixel(4, 8) == 1 && pixel(6, 8) == 3 && pixel(7, 8) == 0x55 && pixel(4, 9) == 5 &&
            pixel(6, 9) == 7 && pixel(7, 9) == 0x55, chip, "IFC 8 bpp upload");
    // A blit one pixel right, over its own source, copies the original pixels.
    submit(b, {{0xa300, 8u << 16 | 4}, {0xa304, 8u << 16 | 5}, {0xa308, 2u << 16 | 3}});
    require(pixel(4, 8) == 1 && pixel(5, 8) == 1 && pixel(6, 8) == 2 && pixel(7, 8) == 3 &&
            pixel(5, 9) == 5 && pixel(7, 9) == 7, chip, "overlapping blit");
    // A colour key bound to the blit applies in the _AND operations' stage alone: SRCCOPY copies (a
    // driver leaves its key object bound).
    b.instance32(0x6e0, 0x57);
    ramht_entry(b, 0x37, 0x37, 0, 0x6e0);
    submit(b, {{0xa184, 0x37}, {0xa2fc, 3}, {0xa300, 8u << 16 | 4}, {0xa304, 10u << 16 | 4}, {0xa308, 1u << 16 | 2}});
    require(pixel(4, 10) == 1 && pixel(5, 10) == 1 && pixel(6, 10) == 0x55, chip, "SRCCOPY blit with a colour key bound");
    submit(b, {{0xa184, 0}, {0xa2fc, 1}});
    // PATINVERT (P xor D) with an 8x8 checkerboard in CGA6 order, colours 0 and FFh.
    submit(b, {{0x4300, 3}, {0x4304, 1}, {0x4308, 0}, {0x430c, 1}, {0x4310, 0}, {0x4314, 0xff},
               {0x4318, 0x55aa55aa}, {0x431c, 0x55aa55aa}, {0x2300, 0x5a},
               {0x63fc, 0}, {0x6400, 0u << 16 | 12}, {0x6404, 2u << 16 | 1}, {0x2300, 0xcc}});
    require(pixel(0, 12) == 0xaa && pixel(1, 12) == 0x55, chip, "pattern ROP");
    // SIFC halves a 4x2 image from the corner (20.5, 0.5) into a 2x1 clip: each destination
    // pixel takes the source pixel under its centre.
    b.instance32(0x6e0, 0x66);
    ramht_entry(b, 0x37, 0x37, 0, 0x6e0);
    submit(b, {{0xc000, 0x37}, {0xc198, 0x31}, {0xc18c, 0x32}, {0xc188, 0x33}, {0xc2fc, 1}, {0xc300, 5},
               {0xc304, 2u << 16 | 4}, {0xc308, 0x80000}, {0xc30c, 0x80000}, {0xc310, 0u << 16 | 20},
               {0xc314, 1u << 16 | 2}, {0xc318, 8u << 16 | (20 * 16 + 8)}, {0xc400, 0x04030201}, {0xc404, 0x08070605}});
    require(pixel(20, 0) == 1 && pixel(21, 0) == 3 && pixel(22, 0) == 0x55 && pixel(20, 1) == 0x55,
            chip, "SIFC stretch");
    // TEXUP into a swizzled 4x4 Y8 surface (subchannels 5 and 6 rebound): texel (x, y) lands at the
    // interleaved address, x's bit first (x0 -> bit 0, y0 -> 1, x1 -> 2, y1 -> 3), a byte each.
    constexpr u32 swz = 0x500000;
    b.instance32(0x740, 0x9e);
    b.instance32(0x760, 0x7b);
    ramht_entry(b, 0x39, 0x39, 0, 0x740);
    ramht_entry(b, 0x3a, 0x3a, 0, 0x760);
    submit(b, {{0xa000, 0x39}, {0xa184, 0x30}, {0xa300, 0x02020001}, {0xa304, swz},
               {0xc000, 0x3a}, {0xc184, 0x39}, {0xc300, 1}, {0xc304, 0}, {0xc308, 4u << 16 | 4},
               {0xc30c, 4u << 16 | 0}, {0xc310, 4u << 16 | 0},
               {0xc400, 0x03020100}, {0xc404, 0x13121110}, {0xc408, 0x23222120}, {0xc40c, 0x33323130}});
    require(b.memory[swz + 1] == 0x01 && b.memory[swz + 2] == 0x10 && b.memory[swz + 3] == 0x11 &&
            b.memory[swz + 4] == 0x02 && b.memory[swz + 8] == 0x20 && b.memory[swz + 15] == 0x33,
            chip, "TEXUP swizzled texels");
    // R5G6B5 converts an X8R8G8B8 colour; a 16-bit IFC format carries two pixels a word.
    constexpr u32 rgb = 0x400000; // clear of the pushbuffer at 200000h
    submit(b, {{0x0300, 4}, {0x0304, 0x200u << 16 | 0x200}, {0x0308, rgb}, {0x030c, rgb},
               {0x63fc, 0x00ff0000}, {0x6400, 1u << 16 | 0}, {0x6404, 1u << 16 | 1},
               {0x8300, 1}, {0x8304, 0u << 16 | 2}, {0x8308, 1u << 16 | 2}, {0x830c, 1u << 16 | 2},
               {0x8400, 0x07e0f800}});
    auto pixel16 = [&](u32 x) {
        u16 value;
        std::memcpy(&value, b.memory.data() + rgb + x * 2, 2);
        return value;
    };
    require(pixel16(1) == 0xf800 && pixel16(2) == 0xf800 && pixel16(3) == 0x07e0 && pixel16(0) == 0,
            chip, "R5G6B5 conversion");
    // An IFC row is drawn once its pixels inside SIZE_OUT are in, though SIZE_IN asks for more (the
    // NVIDIA driver's colour-table uploads), and a row cut short as far as it got before the next
    // method; under XOR each pixel shows it was drawn exactly once.
    const auto rgb_row4 = [&](u32 x) {
        u16 value;
        std::memcpy(&value, b.memory.data() + rgb + 4 * 0x200 + x * 2, 2);
        return value;
    };
    submit(b, {{0x8304, 4u << 16 | 0}, {0x8308, 1u << 16 | 4}, {0x830c, 1u << 16 | 6},
               {0x8400, 0x22221111}, {0x8404, 0x44443333}});
    require(rgb_row4(0) == 0x1111 && rgb_row4(3) == 0x4444 && rgb_row4(4) == 0, chip,
            "IFC row drawn at its visible end");
    submit(b, {{0x2300, 0x66}, {0x8304, 4u << 16 | 8}, {0x8308, 1u << 16 | 3}, {0x830c, 1u << 16 | 4},
               {0x8400, 0x22221111}, {0x8100, 0}, {0x8404, 0x44443333}, {0x2300, 0xcc}});
    require(rgb_row4(8) == 0x1111 && rgb_row4(9) == 0x2222 && rgb_row4(10) == 0x3333 && rgb_row4(11) == 0,
            chip, "IFC row cut short, each pixel drawn once");
    // IIFC: four-bit indices, the first pixel in each byte's high nibble, through an X8R8G8B8
    // table read via DMA_LUT (the driver's icon conversion); SIZE_OUT keeps four of eight.
    for (u32 i = 0; i < 16; ++i)
        b.ram32(0x280000 + i * 4, i == 1 ? 0x00ff0000 : i == 2 ? 0x0000ff00 : i == 3 ? 0x000000ff : 0x00ffffff);
    b.instance32(0x720, 0x64);
    ramht_entry(b, 0x38, 0x38, 0, 0x720);
    submit(b, {{0xe000, 0x38}, {0xe184, 0x30}, {0xe1a0, 0x31}, {0xe194, 0x32}, {0xe190, 0x33}, {0xe3e4, 1},
               {0xe3e8, 5}, {0xe3ec, 1}, {0xe3f0, 0x280000}, {0xe3f4, 1u << 16 | 8}, {0xe3f8, 1u << 16 | 4},
               {0xe3fc, 1u << 16 | 8}, {0xe400, 0x00003412}});
    const auto rgb_row1 = [&](u32 x) {
        u16 value;
        std::memcpy(&value, b.memory.data() + rgb + 0x200 + x * 2, 2);
        return value;
    };
    require(rgb_row1(8) == 0xf800 && rgb_row1(9) == 0x07e0 && rgb_row1(10) == 0x001f && rgb_row1(11) == 0xffff && rgb_row1(12) == 0,
            chip, "IIFC indices through the colour table");
    // SIFM (NV10, subchannel 7 rebound): a 4x2 R5G6B5 image in memory copied 1:1 from the corner,
    // then halved from pixel centres (each destination pixel takes texel 2x + 1).
    constexpr u32 image = 0x300000;
    for (u32 y = 0; y < 2; ++y)
        for (u32 x = 0; x < 4; ++x) {
            const u16 value = u16(0x1000 + y * 0x100 + x * 0x11);
            std::memcpy(b.memory.data() + image + y * 8 + x * 2, &value, 2);
        }
    const auto texel = [&](u32 x, u32 y) {
        u16 value;
        std::memcpy(&value, b.memory.data() + image + y * 8 + x * 2, 2);
        return value;
    };
    const auto rgb_at = [&](u32 x, u32 y) {
        u16 value;
        std::memcpy(&value, b.memory.data() + rgb + y * 0x200 + x * 2, 2);
        return value;
    };
    b.instance32(0x780, 0x89);
    ramht_entry(b, 0x3b, 0x3b, 0, 0x780);
    submit(b, {{0xe000, 0x3b}, {0xe184, 0x30}, {0xe198, 0x31}, {0xe18c, 0x32}, {0xe188, 0x33}, {0xe300, 7}, {0xe304, 3},
               {0xe308, 0}, {0xe30c, 0x100u << 16 | 0x100}, {0xe310, 4u << 16 | 10}, {0xe314, 2u << 16 | 2},
               {0xe318, 1u << 20}, {0xe31c, 1u << 20}, {0xe400, 2u << 16 | 4}, {0xe404, 2u << 16 | 8},
               {0xe408, image}, {0xe40c, 0}});
    require(rgb_at(10, 4) == texel(0, 0) && rgb_at(11, 4) == texel(1, 0) && rgb_at(10, 5) == texel(0, 1) &&
            rgb_at(11, 5) == texel(1, 1) && rgb_at(12, 4) == 0 && texel(1, 0) != texel(0, 0), chip, "SIFM 1:1 copy");
    submit(b, {{0xe310, 4u << 16 | 20}, {0xe314, 1u << 16 | 2}, {0xe318, 2u << 20}, {0xe404, 1u << 16 | 8},
               {0xe40c, 0}});
    require(rgb_at(20, 4) == texel(1, 0) && rgb_at(21, 4) == texel(3, 0) && rgb_at(22, 4) == 0, chip,
            "SIFM halved from pixel centres");
    // Y8 texels into the swizzled 4x4 Y8 surface at 1:1, as the Direct3D driver uploads textures.
    for (u32 y = 0; y < 4; ++y) b.ram32(image + 0x100 + y * 4, 0x03020100 + y * 0x10101010);
    std::memset(b.memory.data() + swz, 0, 16);
    submit(b, {{0xe198, 0x39}, {0xe300, 8}, {0xe310, 0}, {0xe314, 4u << 16 | 4}, {0xe318, 1u << 20},
               {0xe400, 4u << 16 | 4}, {0xe404, 2u << 16 | 4}, {0xe408, image + 0x100}, {0xe40c, 0}});
    require(b.memory[swz + 1] == 0x01 && b.memory[swz + 2] == 0x10 && b.memory[swz + 3] == 0x11 &&
            b.memory[swz + 4] == 0x02 && b.memory[swz + 8] == 0x20 && b.memory[swz + 15] == 0x33,
            chip, "SIFM into a swizzled surface");
}

// Fixed-function transform and lighting with values as a driver loads them: one infinite light
// (colours already times the material), texgen, fog. Matrices come in the transform constants.
void fixed_function() {
    const auto bits = [](float value) { u32 raw; std::memcpy(&raw, &value, 4); return raw; };
    const auto near = [](float a, float b) { return a > b - 1e-4f && a < b + 1e-4f; };
    NVxx::fixed_function_state state{};
    const auto send = [&](u32 method, std::initializer_list<float> values) {
        for (float value : values) {
            require(NVxx::apply_fixed_function(state, method, bits(value)), "ff", "method taken");
            method += 4;
        }
    };
    const auto send_word = [&](u32 method, u32 value) {
        require(NVxx::apply_fixed_function(state, method, value), "ff", "method taken");
    };
    std::array<u32, 192 * 4> constants{};
    const auto row = [&](u32 index, std::array<float, 4> values) {
        for (u32 i = 0; i < 4; ++i) constants[index * 4 + i] = bits(values[i]);
    };
    for (u32 base : {0u, 8u, 12u}) {
        row(base, {1, 0, 0, 0}); row(base + 1, {0, 1, 0, 0}); row(base + 2, {0, 0, 1, 0}); row(base + 3, {0, 0, 0, 1});
    }
    row(59, {10, 20, 30, 0});
    send_word(0x0314, 1);
    send_word(0x03bc, 4);                                   // light 1, infinite
    send(0x1080 + 0x34, {0, 0, 1});                         // direction to the light
    send(0x1080 + 0x28, {0, 0, 1});                         // half vector
    send(0x1080, {0.1f, 0.1f, 0.1f, 0.5f, 0.25f, 0.0f, 0.25f, 0.25f, 0.25f});
    send(0x0a10, {0.05f, 0.05f, 0.05f});                    // emission + scene ambient
    send(0x03b4, {0.5f});                                   // material alpha
    send(0x09e0, {-0.7314f, -2.631f, 2.8996f, -0.5364f, -2.117f, 2.5806f}); // both curves 1 at 1
    send_word(0x02a8, 0x00ff8040);                          // fog colour, red in the low byte
    std::array<std::array<float, 4>, 16> attributes{};
    for (auto &attribute : attributes) attribute = {0, 0, 0, 1};
    attributes[0] = {1, 2, 3, 1};
    attributes[2] = {0, 0, 1, 1};
    NVxx::fixed_function_vertex v = NVxx::run_fixed_function(state, constants, attributes);
    require(near(v.position[0], 11) && near(v.position[1], 22) && near(v.position[2], 33) && near(v.position[3], 1),
            "ff", "composite, then the viewport offset in x, y and z");
    require(near(v.diffuse[0], 0.9f) && near(v.diffuse[1], 0.65f) && near(v.diffuse[2], 0.4f) && near(v.diffuse[3], 0.5f),
            "ff", "facing the light: scene + ambient + diffuse + highlight, material alpha");
    require(v.specular == std::array<float, 4>{0, 0, 0, 1}, "ff", "specular off: black, alpha 1");
    // SPECULAR_ENABLE and LIGHT_CONTROL as a console answers them: enabled alone the highlight joins the
    // diffuse colour and the specular one is the vertex's; separate too, it is the highlight; its alpha is the
    // vertex's with bit 17, else 1.
    attributes[4] = {0.5f, 0.25f, 0.125f, 0.2f};
    send_word(0x03b8, 1);
    v = NVxx::run_fixed_function(state, constants, attributes);
    require(near(v.diffuse[0], 0.9f) && v.specular == std::array<float, 4>{0.5f, 0.25f, 0.125f, 1}, "ff", "specular on, not separate");
    send_word(0x0294, 0x20001);
    v = NVxx::run_fixed_function(state, constants, attributes);
    require(near(v.diffuse[0], 0.65f) && near(v.specular[0], 0.25f) && near(v.specular[2], 0.25f) && v.specular[3] == 0.2f, "ff", "specular on and separate, with its alpha");
    // The highlight's curve (x + k0) / (k1 x + k2) of the cosine, a console's; and a local light's under the same viewer
    // at infinity, whose half vector is the light's own direction: the second curve, of the cosine's square.
    attributes[2] = {0.6f, 0, 0.8f, 1};
    v = NVxx::run_fixed_function(state, constants, attributes);
    require(near(v.specular[0], 0.25f * (0.8f - 0.7314f) / (-2.631f * 0.8f + 2.8996f)), "ff", "the highlight's curve");
    {
        const NVxx::fixed_function_state infinite = state;
        send_word(0x03bc, 8);                                // light 1, local
        send(0x1080 + 0x5c, {1, 2, 13, 1, 0, 0});            // 10 above the vertex, no attenuation
        v = NVxx::run_fixed_function(state, constants, attributes);
        require(near(v.specular[0], 0.25f * (0.64f - 0.5364f) / (-2.117f * 0.64f + 2.5806f)), "ff", "a local light's highlight");
        send(0x17e0, {0, 0, -1});                            // the light straight ahead: no half vector left
        v = NVxx::run_fixed_function(state, constants, attributes);
        require(v.specular[0] == 0, "ff", "the eye direction");
        // A spot whose cone has no width lights what is in it.
        send_word(0x03bc, 12);
        send(0x1080 + 0x40, {0, 0, 1, 0, 0, std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()});
        v = NVxx::run_fixed_function(state, constants, attributes);
        require(near(v.diffuse[0], 0.15f + 0.4f), "ff", "a cone of no width");
        state = infinite;
    }
    attributes[2] = {0, 0, 1, 1};
    send_word(0x0314, 0);
    v = NVxx::run_fixed_function(state, constants, attributes);
    require(v.diffuse == attributes[3] && v.specular == attributes[4], "ff", "unlit: the vertex's colours");
    send_word(0x0294, 0);
    v = NVxx::run_fixed_function(state, constants, attributes);
    require(v.specular == std::array<float, 4>{0.5f, 0.25f, 0.125f, 1}, "ff", "unlit, the specular alpha 1 without bit 17");
    send_word(0x03b8, 0);
    v = NVxx::run_fixed_function(state, constants, attributes);
    require(v.specular == std::array<float, 4>{0, 0, 0, 1}, "ff", "unlit with specular off");
    require(NVxx::specular_register(state, {1, 1, 1, 0.5f}) == std::array<float, 4>{0, 0, 0, 1}, "ff", "a program's specular off");
    state.specular = true;
    require(NVxx::specular_register(state, {1, 1, 1, 0.5f}) == std::array<float, 4>{1, 1, 1, 1}, "ff", "a program's specular alpha without bit 17");
    state.light_model = 0x20000;
    require(NVxx::specular_register(state, {1, 1, 1, 0.5f}) == std::array<float, 4>{1, 1, 1, 0.5f}, "ff", "a program's specular alpha with bit 17");
    {
        // A fog distance that is no finite number gives a mode's own factor, whatever the coefficients: none in
        // linear, linear_abs and exp, all in exp2, exp_abs and exp2_abs. Finite distances keep the curves.
        NVxx::fixed_function_state fog{};
        fog.fog_enable = true;
        const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
        const struct { u32 mode; float k0, k1, none_or_all; } modes[] = {
            {0x2601, 2.005f, -0.005025f, 1}, {0x804, 2.005f, -0.005025f, 1}, {0x800, 1.5f, -0.002254f, 1},
            {0x801, 1.5f, -0.005309f, 0}, {0x802, 1.5f, -0.002254f, 0}, {0x803, 1.5f, -0.005309f, 0}};
        for (const auto &m : modes) {
            fog.fog_mode = m.mode;
            fog.fog_coefficients = {m.k0, m.k1, 0};
            for (float distance : {inf, -inf, nan, -nan})
                require(NVxx::fog_register(fog, distance)[3] == m.none_or_all, "ff", "a fog distance that is no number");
            require(NVxx::fog_register(fog, 0)[3] == 1, "ff", "fog distance 0 is clear");
        }
        fog.fog_mode = 0x2601;
        fog.fog_coefficients = {2.005f, -0.005025f, 0};
        require(near(NVxx::fog_register(fog, 100)[3], 0.5025f) && NVxx::fog_register(fog, 1000)[3] == 0, "ff", "linear fog at 100 and 1000");
        fog.fog_coefficients = {1, 1, 0};
        require(NVxx::fog_register(fog, -inf)[3] == 1, "ff", "a program's fog of minus infinity is clear (linear, k0 = k1 = 1)");
        // What a console shows of each curve, in 255ths, multiplier -1/60, at distances -24, -12, 0, 12 and 24.
        const struct { u32 mode; float bias; int at[5]; } shown[] = {
            {0x2601, 1.375f, {197, 146, 95, 44, 0}}, {0x2601, 1.625f, {255, 210, 159, 108, 57}},
            {0x804, 1.375f, {0, 44, 95, 44, 0}},     {0x804, 1.625f, {57, 108, 159, 108, 57}},
            {0x800, 1.375f, {255, 255, 65, 7, 0}},   {0x800, 1.625f, {255, 255, 255, 112, 12}},
            {0x801, 1.375f, {47, 225, 181, 25, 0}},  {0x801, 1.625f, {0, 24, 179, 226, 48}},
            {0x802, 1.375f, {12, 110, 65, 7, 0}},    {0x802, 1.625f, {0, 7, 64, 112, 12}},
            {0x803, 1.375f, {47, 225, 181, 25, 0}},  {0x803, 1.625f, {0, 24, 179, 226, 48}}};
        for (const auto &c : shown) {
            fog.fog_mode = c.mode;
            fog.fog_coefficients = {c.bias, -1 / 60.f, 0};
            for (int i = 0; i < 5; ++i)
                require(std::fabs(NVxx::fog_register(fog, static_cast<float>(i * 12 - 24))[3] * 255 - c.at[i]) < 2.5f, "ff", "a console's fog curve");
        }
        // A multiplier of 0 makes 0 of an infinity in the exponential modes, not of a quiet NaN, and not in the linear ones.
        fog.fog_coefficients = {1.375f, 0, 0};
        for (u32 mode : {0x800u, 0x801u, 0x802u, 0x803u}) {
            fog.fog_mode = mode;
            require(NVxx::fog_register(fog, inf) == NVxx::fog_register(fog, 0), "ff", "an infinity times 0");
            require(NVxx::fog_register(fog, nan)[3] == (mode == 0x800 ? 1 : 0), "ff", "a quiet NaN times 0");
        }
        fog.fog_mode = 0x2601;
        require(NVxx::fog_register(fog, inf)[3] == 1, "ff", "an infinity times 0, linear");
    }
    state.specular = false;
    state.light_model = 0;
    send_word(0x0314, 1);
    attributes[4] = {0, 0, 0, 1};
    require(near(v.fog[0], 64 / 255.f) && near(v.fog[1], 128 / 255.f) && near(v.fog[2], 1) && v.fog[3] == 1,
            "ff", "fog off: the fog colour with factor 1");
    attributes[2] = {0, 0, -1, 1};
    v = NVxx::run_fixed_function(state, constants, attributes);
    require(near(v.diffuse[0], 0.15f) && near(v.diffuse[1], 0.15f) && near(v.diffuse[2], 0.15f), "ff", "facing away: ambient only");
    // The back side: lit along the turned normal with the back materials, or the vertex's back colours.
    send(0x0c40, {0.1f, 0.2f, 0.3f, 0.25f, 0.5f, 0.0f, 0.0f, 0.0f, 0.0f});
    send(0x17a0, {0.05f, 0.1f, 0.0f});
    send(0x17ac, {0.75f});
    send(0x1e28, {-0.7314f, -2.631f, 2.899f, -0.5364f, -2.117f, 2.581f});
    v = NVxx::run_fixed_function(state, constants, attributes, true);
    require(near(v.diffuse[0], 0.4f) && near(v.diffuse[1], 0.8f) && near(v.diffuse[2], 0.3f) && near(v.diffuse[3], 0.75f), "ff",
            "facing away: its back side's scene + ambient + diffuse, back alpha");
    send_word(0x0314, 0);
    attributes[7] = {0.25f, 0.5f, 0.75f, 1};
    attributes[8] = {0.5f, 0.25f, 0, 1};
    v = NVxx::run_fixed_function(state, constants, attributes, true);
    require(v.diffuse == std::array<float, 4>{0, 0, 0, 1} && v.specular == v.diffuse, "ff", "unlit back faces are black");
    send_word(0x0314, 1);

    // Texgen on stage 0: S object-linear (x + 0.5), T eye-linear (y), then a matrix swapping them.
    send_word(0x03c0, 0x2401);
    send_word(0x03c4, 0x2400);
    send(0x0840, {1, 0, 0, 0.5f});
    send(0x0850, {0, 1, 0, 0});
    send_word(0x0420, 1);
    send(0x06c0, {0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1});
    v = NVxx::run_fixed_function(state, constants, attributes);
    require(near(v.tex[0][0], 2) && near(v.tex[0][1], 1.5f) && near(v.tex[0][3], 1), "ff", "texgen and the texture matrix");

    // GL linear fog from 0 to 10 at eye distance |z| = 3: (10 - 3) / 10. Planar fog measures the
    // fog plane's value at the eye-space position, (0, 0, 1, 0) as drivers load it.
    send_word(0x029c, 0x804);
    send_word(0x02a0, 3);
    send_word(0x02a4, 1);
    send(0x09c0, {2.0f, -0.1f, 0.0f});
    send(0x09d0, {0, 0, 1, 0});
    v = NVxx::run_fixed_function(state, constants, attributes);
    require(near(NVxx::fog_factor(state, v.fog[3]), 0.7f), "ff", "linear fog factor");
    send_word(0x029c, 0x2601);
    send_word(0x02a0, 2);
    send(0x09d0, {0, 0, 1, 5});
    v = NVxx::run_fixed_function(state, constants, attributes);
    require(near(v.fog[3], 0.2f), "ff", "planar fog: the distance is the fog plane's value at the eye position");
    send_word(0x02a4, 0);

    // Skinning blends modelview i (c8 + 8i) by the weights (attribute 1), and the composite takes the
    // blended eye-space position. Modelview 1 moves x by 10.
    row(16, {1, 0, 0, 10}); row(17, {0, 1, 0, 0}); row(18, {0, 0, 1, 0}); row(19, {0, 0, 0, 1});
    row(20, {1, 0, 0, 0}); row(21, {0, 1, 0, 0}); row(22, {0, 0, 1, 0}); row(23, {0, 0, 0, 1});
    attributes[1] = {0.25f, 0.5f, 0, 1};
    send_word(0x0328, 1);  // 2G: one weight, the second making it up to 1
    v = NVxx::run_fixed_function(state, constants, attributes);
    require(near(v.position[0], 18.5f) && near(v.position[1], 22) && near(v.position[2], 33), "ff",
            "skinning, two matrices from one weight: 0.25 of modelview 0 and 0.75 of modelview 1");
    send_word(0x0328, 2);  // 2: a weight each
    v = NVxx::run_fixed_function(state, constants, attributes);
    require(near(v.position[0], 5.75f / 0.75f + 10) && near(v.position[1], 22) && near(v.position[2], 33) &&
            near(v.position[3], 0.75f), "ff", "skinning, two matrices with a weight each (their sum is w)");
    send_word(0x0328, 0);
    v = NVxx::run_fixed_function(state, constants, attributes);
    require(near(v.position[0], 11), "ff", "without skinning the composite takes the position");
    require(!NVxx::apply_fixed_function(state, 0x0328, 7), "ff", "no skin mode past 6");
    require(!NVxx::apply_fixed_function(state, 0x0300, 1), "ff", "other methods are left alone");
}

// A host renderer sees recorded Kelvin commands before a card-side access touches memory they draw
// into or, for a store, sample; 2D work elsewhere leaves them recorded, and it is not called with
// nothing to draw.
void render_flush(const NVxx::chip &model) {
    board b(model, 0x800000);
    static u32 flushes;
    flushes = 0;
    b.gpu.host.renderer.context = &b.gpu;
    b.gpu.host.renderer.flush = [](void *context) {
        ++flushes;
        static_cast<NVxx::core *>(context)->host.render_commands.clear();
    };
    b.gpu.pgraph.context_cache[0][0] = 0x62; // SURF2D
    b.gpu.pgraph.context_cache[0][4] = 0x4000;
    b.gpu.pgraph_method(0, 0x300, 0);
    require(flushes == 0, model.name, "no flush without commands");
    // A recorded draw into a 64x64 A8R8G8B8 target at 100000h (rows 256 bytes apart) sampling a
    // swizzled 64x64 A8R8G8B8 texture at 200000h (16 KiB).
    NVxx::graphics::surface_t target{};
    target.color_offset = 0x100000;
    target.type = 1;
    target.pitch = 256;
    target.format = 8;
    target.clip_w = target.clip_h = 64;
    NVxx::graphics::tex_stage_t stage{};
    stage.offset = 0x200000;
    stage.format = 0x06610600;
    stage.control0 = 1u << 30;
    const auto record = [&] {
        b.gpu.note_recorded(target, true, &stage, 1);
        b.gpu.host.render_commands.emplace_back();
    };
    record();
    const u32 word = 0x12345678;
    b.gpu.pgraph_method(0, 0x300, 0);
    require(flushes == 0, model.name, "2D state alone leaves recorded 3D recorded");
    b.gpu.dma_store({NVxx::dma_target::local, 0x180000}, &word, 4);
    (void)b.gpu.dma_bytes({NVxx::dma_target::local, 0x2000f0}, 4);
    require(flushes == 0, model.name, "a store elsewhere and a read of a sampled texture leave it recorded");
    (void)b.gpu.dma_bytes({NVxx::dma_target::local, 0x100000 + 63 * 256}, 4);
    require(flushes == 1 && b.gpu.host.render_commands.empty(), model.name,
            "a read of the target it draws into hands recorded 3D over first");
    record();
    b.gpu.dma_store({NVxx::dma_target::pci, 0x203ffc}, &word, 4);
    require(flushes == 1, model.name, "a PCI target outside the card's memory hands nothing over");
    b.gpu.dma_store({NVxx::dma_target::local, 0x203ffc}, &word, 4);
    require(flushes == 2 && b.gpu.host.render_commands.empty(), model.name,
            "a store into a texture it samples hands recorded 3D over first");
    record();
    b.gpu.port.system_alias = [](void *, const NVxx::dma_address &at, u32 size, u32 &offset) {
        offset = at.address;
        return u64(at.address) + size <= 0x800000;
    };
    b.gpu.dma_store({NVxx::dma_target::agp, 0x100100}, &word, 4);
    require(flushes == 3 && b.gpu.host.render_commands.empty(), model.name,
            "an AGP target aliasing the card's memory hands recorded 3D over as a local one does");
}

// The CPU's write fault on a texture recorded draws sample keeps the texture's bytes for them, the commands still
// recorded; the draws after it sample the bytes written. A write by bus access, one over a recorded target and one
// while the Render Inspector captures hand the commands over first.
void texture_snapshots(const NVxx::chip &model) {
    board b(model, 0x800000);
    static u32 flushes;
    flushes = 0;
    static std::atomic<bool> inspecting{false};
    b.gpu.keep_texture_versions = true; // a title's quirk: off for every other title
    b.gpu.host.flush_at_flip = &inspecting;
    b.gpu.host.renderer.context = &b.gpu;
    b.gpu.host.renderer.flush = [](void *context) {
        ++flushes;
        static_cast<NVxx::core *>(context)->drop_render_commands();
    };
    // Draws into a 64x64 A8R8G8B8 target at 100000h sampling a swizzled 256x256 A8R8G8B8 texture at 200000h (256 KiB:
    // over record_snapshot_most, so its bytes are kept at the write fault, not as each draw is recorded).
    NVxx::graphics::surface_t target{};
    target.color_offset = 0x100000;
    target.type = 1;
    target.pitch = 256;
    target.format = 8;
    target.clip_w = target.clip_h = 64;
    NVxx::graphics::tex_stage_t stage{};
    stage.offset = 0x200000;
    stage.format = 0x08810600;
    stage.control0 = 1u << 30;
    const auto record = [&] {
        b.gpu.note_recorded(target, true, &stage, 1);
        NVxx::graphics::draw_capture_t draw{};
        draw.stages[0] = stage;
        b.gpu.host.render_commands.emplace_back(std::move(draw));
    };
    const auto &host = b.gpu.host;
    std::memset(b.memory.data() + 0x200000, 0x11, 0x40000);
    record();
    b.gpu.hand_over_for(0x201010, 0x201014, true, true);
    require(flushes == 0 && host.render_commands.size() == 1 && host.texture_snapshots.size() == 1 &&
            host.texture_snapshots[0].until == 1 && host.texture_snapshots[0].bytes.size() == 0x40000 &&
            host.texture_snapshots[0].bytes[0x1010] == 0x11, model.name, "a write fault over a sampled texture keeps its bytes");
    require(!host.recorded_reads.overlaps(0x201000, 0x202000) && host.recorded_reads.overlaps(0x200000, 0x201000), model.name,
            "the page written leaves the recorded reads, the texture's others stay");
    b.memory[0x201010] = 0x22;
    record();
    require(host.render_commands.size() == 2 && host.recorded_reads.overlaps(0x201000, 0x202000), model.name,
            "a draw after it reads the page again");
    b.gpu.hand_over_for(0x201010, 0x201014, true, true);
    require(flushes == 0 && host.texture_snapshots.size() == 2 && host.texture_snapshots[1].until == 2 &&
            host.texture_snapshots[1].bytes[0x1010] == 0x22, model.name, "a second write keeps the second draw's bytes");
    b.gpu.hand_over_for(0x200000, 0x200004, true, true);
    require(flushes == 0 && host.texture_snapshots.size() == 2 && !host.recorded_reads.overlaps(0x200000, 0x201000),
            model.name, "a page whose recorded reads are all kept leaves with nothing more kept");
    b.memory[0x201010] = 0x33;
    record();
    NVxx::render_source source;
    NVxx::render_batch batch = source.take(b.gpu, false);
    const auto &switches = batch.texture_switches;
    require(batch.commands.size() == 3 && batch.textures.empty() && switches.size() == 3 && switches[0].command == 0 &&
                switches[1].command == 1 && switches[2].command == 2 && switches[0].image.bytes[0x1010] == 0x11 &&
                switches[1].image.bytes[0x1010] == 0x22 && switches[2].image.bytes[0x1010] == 0x33 &&
                host.texture_snapshots.empty() && host.texture_reads.empty(),
            model.name, "the batch switches each draw to its bytes, the last draw to memory's");
    require(batch.kept_stages.size() == 2 && batch.kept_stages[0] == std::pair<u32, u8>{0, 1} &&
                batch.kept_stages[1] == std::pair<u32, u8>{1, 1},
            model.name, "the draws that read kept bytes are named, the one reading memory is not");
    require(switches[0].content == NVxx::texture_content_of(switches[0].image.bytes) &&
                switches[2].content == NVxx::texture_content_of(switches[2].image.bytes) &&
                !(switches[0].content == switches[1].content),
            model.name, "each switch names its bytes' content");
    record();
    b.gpu.hand_over_for(0x201010, 0x201014, true, false);
    require(flushes == 1 && host.render_commands.empty(), model.name, "a write by bus access hands over first");
    record();
    b.gpu.hand_over_for(0x100000, 0x100004, true, true);
    require(flushes == 2 && host.render_commands.empty(), model.name, "a write fault over the target hands over first");
    record();
    inspecting = true;
    b.gpu.hand_over_for(0x201010, 0x201014, true, true);
    inspecting = false;
    require(flushes == 3 && host.render_commands.empty(), model.name, "a write fault while the inspector captures hands over");
}

// A small texture (record_snapshot_most or less) a title's quirk keeps is kept as each draw that reads it is recorded:
// its pages stay out of the recorded reads, so the CPU writes the next sprite there with no fault and no hand-over;
// the next draw keeps the new bytes, or extends the last snapshot when they are the same; a draw does not join a command
// whose kept bytes memory no longer holds. Without the quirk the draw reads memory, as recorded_reads hands it over.
void texture_kept_at_record(const NVxx::chip &model) {
    board b(model, 0x800000);
    static u32 flushes;
    flushes = 0;
    static std::atomic<bool> inspecting{false};
    b.gpu.keep_texture_versions = true;
    b.gpu.host.flush_at_flip = &inspecting;
    b.gpu.host.renderer.context = &b.gpu;
    b.gpu.host.renderer.flush = [](void *context) {
        ++flushes;
        static_cast<NVxx::core *>(context)->drop_render_commands();
    };
    // Draws into a 64x64 A8R8G8B8 target at 100000h sampling a swizzled 64x64 A8R8G8B8 texture at 200000h (16 KiB).
    NVxx::graphics::surface_t target{};
    target.color_offset = 0x100000;
    target.type = 1;
    target.pitch = 256;
    target.format = 8;
    target.clip_w = target.clip_h = 64;
    NVxx::graphics::tex_stage_t stage{};
    stage.offset = 0x200000;
    stage.format = 0x06610600;
    stage.control0 = 1u << 30;
    const auto record = [&] {
        b.gpu.note_recorded(target, true, &stage, 1);
        NVxx::graphics::draw_capture_t draw{};
        draw.stages[0] = stage;
        b.gpu.host.render_commands.emplace_back(std::move(draw));
    };
    const auto &host = b.gpu.host;
    const NVxx::texture_key key = NVxx::texture_key_of(stage);
    std::memset(b.memory.data() + 0x200000, 0x11, 0x4000);
    record();
    require(host.texture_snapshots.size() == 1 && host.texture_snapshots[0].until == 1 &&
                host.texture_snapshots[0].bytes.size() == 0x4000 && host.texture_snapshots[0].bytes[0x1010] == 0x11 &&
                host.recorded_snapshots.count(key) == 1,
            model.name, "a recorded draw keeps its small texture's bytes");
    require(!host.recorded_reads.overlaps(0x200000, 0x204000), model.name, "its pages stay out of the recorded reads");
    require(b.gpu.kept_at_record_unchanged(), model.name, "a draw may join it while memory holds its bytes");
    b.memory[0x201010] = 0x22;
    b.gpu.hand_over_for(0x201010, 0x201014, true, true);
    require(flushes == 0 && host.render_commands.size() == 1 && host.texture_snapshots.size() == 1, model.name,
            "a CPU write over it hands nothing over and keeps nothing more");
    require(!b.gpu.kept_at_record_unchanged(), model.name, "a draw does not join it once memory holds other bytes");
    record();
    require(host.texture_snapshots.size() == 2 && host.texture_snapshots[1].until == 2 &&
                host.texture_snapshots[1].bytes[0x1010] == 0x22,
            model.name, "the next draw keeps the new bytes");
    record();
    require(host.texture_snapshots.size() == 2 && host.texture_snapshots[1].until == 3, model.name,
            "a draw that reads the same bytes extends the last snapshot");
    NVxx::render_source source;
    NVxx::render_batch batch = source.take(b.gpu, false);
    const auto &switches = batch.texture_switches;
    require(batch.commands.size() == 3 && batch.textures.empty() && switches.size() == 2 && switches[0].command == 0 &&
                switches[1].command == 1 && switches[0].image.bytes[0x1010] == 0x11 &&
                switches[1].image.bytes[0x1010] == 0x22 && host.texture_snapshots.empty() && host.recorded_snapshots.empty(),
            model.name, "the batch switches each draw to the bytes kept for it");
    require(batch.kept_stages.size() == 3, model.name, "every draw reads kept bytes");
    b.gpu.keep_texture_versions = false;
    record();
    require(host.texture_snapshots.empty() && host.recorded_reads.overlaps(0x200000, 0x204000), model.name,
            "without the quirk the draw reads memory, as the recorded reads hand it over");
    (void)flushes;
}

// The immediate attribute methods set the values draws take for attributes their arrays leave out
// (the Direct3D driver's white diffuse); a position's last word completes an immediate vertex.
void legacy_attributes(const NVxx::chip &model) {
    board b(model, 0x800000);
    b.gpu.pgraph.context_cache[0][0] = 0x97;
    const auto bits = [](float value) { u32 raw; std::memcpy(&raw, &value, 4); return raw; };
    b.gpu.pgraph_method(0, 0x156c, 0xff80ff00);
    const auto &diffuse = b.gpu.pgraph.imm_value[3];
    require(b.gpu.pgraph.imm_populated[3] && diffuse[0] == 0 && diffuse[1] == 1 && diffuse[3] == 1 &&
            diffuse[2] > 0.5f && diffuse[2] < 0.51f, model.name, "COL_4I: bytes over [0, 1]");
    b.gpu.pgraph_method(0, 0x1590, bits(0.25f));
    b.gpu.pgraph_method(0, 0x1594, bits(0.75f));
    const auto &tex0 = b.gpu.pgraph.imm_value[9];
    require(tex0[0] == 0.25f && tex0[1] == 0.75f && tex0[2] == 0 && tex0[3] == 1, model.name, "TX0_2F");
    b.gpu.pgraph_method(0, 0x1500, bits(1));
    b.gpu.pgraph_method(0, 0x1504, bits(2));
    require(b.gpu.pgraph.imm_vertices.empty(), model.name, "a partial position is not a vertex");
    b.gpu.pgraph_method(0, 0x1508, bits(3));
    require(b.gpu.pgraph.imm_vertices.size() == 1 && b.gpu.pgraph.imm_vertices[0][0][2] == 3 &&
            b.gpu.pgraph.imm_vertices[0][3][1] == 1, model.name, "POS_3F completes a vertex with the current colour");
}

// LAUNCH_TRANSFORM_PROGRAM runs the vertex-state program at the instruction its parameter names, not
// the draw program, with v0 from SET_TRANSFORM_DATA. Only the program's constant writes are kept, and
// a write above c191 changes nothing.
void vertex_state_program() {
    board b(NVxx::nv2a, 0x800000);
    b.gpu.pgraph.context_cache[0][0] = 0x97;
    const auto bits = [](float value) { u32 raw; std::memcpy(&raw, &value, 4); return raw; };
    // MOV to an output register (bank 1) or a constant (bank 0) from v0, the last instruction.
    const auto load_mov = [&](u32 slot, u32 bank, u32 address) {
        b.gpu.pgraph_method(0, 0x1e9c, slot);
        const std::array<u32, 4> words{0, (1u << 21) | 0x1b, 2u << 26, (0xfu << 12) | (bank << 11) | (address << 3) | 1};
        for (u32 i = 0; i < 4; ++i) b.gpu.pgraph_method(0, 0x0b00 + i * 4, words[i]);
    };
    load_mov(0, 1, 0);
    load_mov(5, 0, 100);
    load_mov(6, 0, 200);
    b.gpu.pgraph_method(0, 0x1ea0, 0);
    b.gpu.pgraph_method(0, 0x1ea4, 0);
    for (u32 i = 0; i < 4; ++i) b.gpu.pgraph_method(0, 0x0b80 + i * 4, bits(9));
    for (u32 i = 0; i < 4; ++i) b.gpu.pgraph_method(0, 0x1e80 + i * 4, bits(static_cast<float>(i + 1)));
    b.gpu.pgraph_method(0, 0x1e90, 5);
    const auto &constants = b.gpu.pgraph.transform_constants;
    bool loaded = true;
    for (u32 i = 0; i < 4; ++i) loaded = loaded && constants[100 * 4 + i] == bits(static_cast<float>(i + 1)) && constants[i] == bits(9);
    require(loaded, "nv2a", "the launch runs the program its parameter names and writes c100 only");
    const auto before = constants;
    b.gpu.pgraph_method(0, 0x1e90, 6);
    require(constants == before, "nv2a", "a write above c191 changes no constant");
}

// Fixed-function methods that also write XF context rows, as a console reads them back (probe v28 xf_context):
// light n's local position to c(40+n) with z in w too, its spot direction to c(48+n), the eye position to c56, the
// fog plane to c57, texture stage n's texgen planes to c(64+8n) on and its texture matrix to c(68+8n) on. Other
// fixed-function state (here a light's diffuse color) writes no row.
void fixed_function_context_rows() {
    board b(NVxx::nv2a, 0x800000);
    b.gpu.pgraph.context_cache[0][0] = 0x97;
    const auto &constants = b.gpu.pgraph.transform_constants;
    const auto row = [&](u32 r) { return std::array<u32, 4>{constants[r * 4], constants[r * 4 + 1], constants[r * 4 + 2], constants[r * 4 + 3]}; };
    const auto send = [&](u32 method, u32 count, u32 first) {
        for (u32 i = 0; i < count; ++i) b.gpu.pgraph_method(0, method + i * 4, first + i);
    };
    send(0x1000 + 2 * 0x80 + 0x5c, 3, 0x100); // light 2 local position
    send(0x1000 + 2 * 0x80 + 0x4c, 4, 0x200); // light 2 spot direction
    send(0x0a50, 4, 0x300);                   // eye position
    send(0x09d0, 4, 0x400);                   // fog plane
    send(0x0840 + 1 * 0x40, 16, 0x500);       // stage 1 texgen planes
    send(0x06c0 + 3 * 0x40, 16, 0x600);       // stage 3 texture matrix
    require(row(42) == std::array<u32, 4>{0x100, 0x101, 0x102, 0x102}, "nv2a", "a light's local position, z in w");
    require(row(50) == std::array<u32, 4>{0x200, 0x201, 0x202, 0x203}, "nv2a", "a light's spot direction");
    require(row(56) == std::array<u32, 4>{0x300, 0x301, 0x302, 0x303} &&
            row(57) == std::array<u32, 4>{0x400, 0x401, 0x402, 0x403}, "nv2a", "the eye position and fog plane");
    require(row(72) == std::array<u32, 4>{0x500, 0x501, 0x502, 0x503} &&
            row(75) == std::array<u32, 4>{0x50c, 0x50d, 0x50e, 0x50f}, "nv2a", "a stage's texgen planes");
    require(row(92) == std::array<u32, 4>{0x600, 0x601, 0x602, 0x603} &&
            row(95) == std::array<u32, 4>{0x60c, 0x60d, 0x60e, 0x60f}, "nv2a", "a stage's texture matrix");
    const auto before = constants;
    send(0x1000 + 0x0c, 3, 0x700); // light 0 diffuse
    require(constants == before, "nv2a", "a light's color writes no row");
}

// RCC, as a console measures it: the reciprocal's size held to [2^-64, 2^64], with the input's sign.
void clamped_reciprocal() {
    NVxx::VSH::program_words program{};
    program[1] = 3u << 25; // RCC of v0.x
    program[3] = (2u << 28) | (8u << 16) | 1; // C from an input; r0.x; the last instruction
    const auto rcc = [&](f32 in) {
        NVxx::VSH::core vsh;
        vsh.v[0] = {in, in, in, in};
        vsh.run(program, 0);
        return vsh.r[0][0];
    };
    const f32 inf = std::numeric_limits<f32>::infinity(), high = 0x1p64f, low = 0x1p-64f;
    require(rcc(0.0f) == high && rcc(-0.0f) == -high, "nv2a", "RCC of a zero is 2^64 with its sign");
    require(rcc(inf) == low && rcc(-inf) == -low && rcc(std::numeric_limits<f32>::max()) == low, "nv2a",
            "RCC of an infinity or the largest number is 2^-64 with its sign");
    require(rcc(1e30f) == low && rcc(-1e-30f) == -high, "nv2a", "RCC holds both ends of its range");
    require(rcc(1.0f) == 1.0f && rcc(-4.0f) == -0.25f, "nv2a", "RCC inside its range is the reciprocal");
    require(std::isnan(rcc(std::numeric_limits<f32>::quiet_NaN())), "nv2a", "RCC of a NaN is a NaN");
}

// SEMAPHORE_RELEASE stores its value through the semaphore DMA object at the stored offset.
void kelvin_semaphore(const NVxx::chip &model) {
    board b(model, 0x800000);
    b.instance32(0x600, 0x0000303d);
    b.instance32(0x604, 0x007fffff);
    b.instance32(0x608, 0x00100003); // the object starts 100000h into memory
    b.gpu.pgraph.context_cache[0][0] = 0x97;
    b.gpu.pgraph.dma_semaphore = 0x600;
    b.gpu.pgraph_method(0, 0x1d6c, 0x40);
    b.gpu.pgraph_method(0, 0x1d70, 0x5ab);
    u32 value;
    std::memcpy(&value, b.memory.data() + 0x100040, 4);
    require(value == 0x5ab, model.name, "semaphore release through its DMA object");
}

// A deferred report or semaphore release is written where its DMA object pointed as the method ran: rewriting the object
// before the renderer finishes moves neither.
void completions_keep_their_destination(const NVxx::chip &model) {
    board b(model, 0x800000);
    b.instance32(0x600, 0x0000303d);
    b.instance32(0x604, 0x007fffff);
    b.instance32(0x608, 0x00100003); // A: 100000h into memory
    b.gpu.pgraph.context_cache[0][0] = 0x97;
    b.gpu.pgraph.context_dma[10] = 0x600;
    b.gpu.pgraph.dma_semaphore = 0x600;
    const auto word = [&](u32 at) {
        u32 value;
        std::memcpy(&value, b.memory.data() + at, 4);
        return value;
    };
    for (u32 base : {0x100000u, 0x200000u}) {
        for (u32 n = 0; n < 4; ++n) b.ram32(base + 0x10 + n * 4, 0xffffffffu);
        b.ram32(base + 0x40, 0);
    }
    static std::atomic<u64> finished;
    finished = 0;
    NVxx::report_ring reports;
    b.gpu.host.renderer.context = &b.gpu;
    b.gpu.host.renderer.finished = &finished;
    b.gpu.host.renderer.reports = &reports;
    b.gpu.host.renderer.flush = [](void *context) {
        auto &gpu = *static_cast<NVxx::core *>(context);
        ++gpu.host.renderer.handed;
        gpu.host.render_commands.clear();
    };
    b.gpu.host.renderer.handed = 1; // a batch the renderer is still drawing
    b.gpu.pgraph_method(0, 0x17d0, 0x01000010);
    b.gpu.pgraph_method(0, 0x1d6c, 0x40);
    b.gpu.pgraph_method(0, 0x1d70, 0x5ab);
    require(word(0x100010 + 12) == 0xffffffffu && word(0x100040) == 0, model.name,
            "the report and the release wait for the renderer");
    b.instance32(0x608, 0x00200003); // the object now points at B, 200000h
    reports.publish(b.gpu.host.report_serial, 1234);
    finished = b.gpu.host.renderer.handed;
    b.gpu.advance_renderer();
    require(word(0x100010 + 8) == 1234 && word(0x100010 + 12) == 0 && word(0x100040) == 0x5ab, model.name,
            "written where the DMA object pointed as GET_REPORT and the release ran");
    require(word(0x200010 + 12) == 0xffffffffu && word(0x200040) == 0, model.name,
            "nothing written where the object points now");
}

// Visibility tests: GET_REPORT writes the time, the z-pass pixel count and a zero status through the
// report DMA object at the offset in its low 24 bits (Direct3D polls the status, which it set to
// FFFFFFFFh). The draws made with SET_ZPASS_PIXEL_COUNT_ENABLE on count; CLEAR_REPORT_VALUE and
// GET_REPORT go to the renderer in order with them, and with a renderer that draws on its own
// thread the report waits for it to draw everything before it and takes the count it published.
void visibility_reports(const NVxx::chip &model) {
    board b(model, 0x800000);
    b.instance32(0x600, 0x0000303d);
    b.instance32(0x604, 0x007fffff);
    b.instance32(0x608, 0x00100003); // the report object starts 100000h into memory
    b.gpu.pgraph.context_cache[0][0] = 0x97;
    b.gpu.pgraph.context_dma[10] = 0x600;
    const auto slot = [&](u32 offset, u32 word) {
        u32 value;
        std::memcpy(&value, b.memory.data() + 0x100000 + offset + word * 4, 4);
        return value;
    };
    const auto unwritten = [&](u32 offset) {
        for (u32 word = 0; word < 4; ++word) b.ram32(0x100000 + offset + word * 4, 0xffffffffu);
    };
    // Without a renderer nothing counts: the report is written as its method runs.
    unwritten(0x60);
    b.gpu.pgraph_method(0, 0x17c8, 1);
    b.gpu.pgraph_method(0, 0x17cc, 1);
    b.gpu.pgraph_method(0, 0x17d0, 0x01000060);
    u32 low = 0, high = 0;
    if (!b.gpu.ptimer.read(0x400, low)) low = 0;
    if (!b.gpu.ptimer.read(0x410, high)) high = 0;
    require(slot(0x60, 0) == low && slot(0x60, 1) == high && slot(0x60, 2) == 0 && slot(0x60, 3) == 0,
            model.name, "GET_REPORT writes the time, the count and a zero status");
    unwritten(0x70);
    b.gpu.pgraph_method(0, 0x17d0, 0x02000070);
    require(slot(0x70, 3) == 0xffffffffu, model.name, "a report of another type writes nothing");

    // Recorded in order with the draws, which carry the count's switch. A triangle from array 0
    // (three floats a vertex) through vertex DMA A, the same object, at 1000h into it.
    b.gpu.host.capture_render_commands = true;
    b.gpu.host.render_commands.clear();
    b.gpu.pgraph.context_dma[7] = 0x600;
    b.gpu.pgraph_method(0, 0x1720, 0x1000);
    b.gpu.pgraph_method(0, 0x1760, 2 | 3 << 4 | 12 << 8);
    const auto triangle = [&] {
        b.gpu.pgraph_method(0, 0x17fc, 5);
        for (u32 index : {0u, 1u, 2u}) b.gpu.pgraph_method(0, 0x1808, index);
        b.gpu.pgraph_method(0, 0x17fc, 0);
    };
    triangle();
    b.gpu.pgraph_method(0, 0x17c8, 1);
    b.gpu.pgraph_method(0, 0x17d0, 0x01000080);
    b.gpu.pgraph_method(0, 0x17cc, 0);
    triangle();
    const auto &commands = b.gpu.host.render_commands;
    const bool four = commands.size() == 4;
    const auto *counted = four ? std::get_if<NVxx::graphics::draw_capture_t>(&commands[0]) : nullptr;
    const auto *clear = four ? std::get_if<NVxx::graphics::report_capture_t>(&commands[1]) : nullptr;
    const auto *get = four ? std::get_if<NVxx::graphics::report_capture_t>(&commands[2]) : nullptr;
    const auto *uncounted = four ? std::get_if<NVxx::graphics::draw_capture_t>(&commands[3]) : nullptr;
    require(counted && counted->count_zpass && uncounted && !uncounted->count_zpass, model.name,
            "draws count while the z-pass pixel count is on, and only then");
    require(clear && get && clear->serial == 0 && get->serial == 2, model.name,
            "CLEAR_REPORT_VALUE and GET_REPORT recorded in order with the draws, the report by serial");

    // A clip of 1 by 0 pixels, as Doom 3: Resurrection of Evil sets for draws nothing is to be seen of, lets nothing through.
    const auto recorded = [&](u32 horizontal, u32 vertical) {
        const size_t before = commands.size();
        b.gpu.pgraph_method(0, 0x0200, horizontal);
        b.gpu.pgraph_method(0, 0x0204, vertical);
        triangle();
        b.gpu.pgraph_method(0, 0x1d94, 0xf3);
        return commands.size() - before;
    };
    require(!recorded(1u << 16, 186) && !recorded(5, 4u << 16) && recorded(1u << 16, 1u << 16 | 186) == 2, model.name,
            "a draw and a clear with an empty surface clip record nothing, with one pixel both");

    // A specular color of four floats and the skinning weights go to their attributes.
    for (u32 i = 0; i < 4; ++i) b.gpu.pgraph_method(0, 0x1570 + i * 4, std::bit_cast<u32>(0.25f * static_cast<f32>(i)));
    b.gpu.pgraph_method(0, 0x16a0, std::bit_cast<u32>(0.75f));
    b.gpu.pgraph_method(0, 0x16a4, std::bit_cast<u32>(0.5f));
    require(b.gpu.pgraph.imm_value[4] == std::array<f32, 4>{0, 0.25f, 0.5f, 0.75f} &&
                b.gpu.pgraph.imm_value[1] == std::array<f32, 4>{0.75f, 0.5f, 0, 1},
            model.name, "a specular color of four floats, two skinning weights");

    // The first window clip rectangle's bounds go to all eight; another's stay its own.
    for (u32 r = 0; r < 8; ++r) {
        b.gpu.pgraph_method(0, 0x02c0 + r * 4, 0x02000100 + r);
        b.gpu.pgraph_method(0, 0x02e0 + r * 4, 0x03000200 + r);
    }
    const auto &raster = b.gpu.pgraph.raster;
    const bool own = raster.window_clip_horizontal[3] == 0x02000103 && raster.window_clip_vertical[7] == 0x03000207;
    b.gpu.pgraph_method(0, 0x02c0, 0x00100000);
    b.gpu.pgraph_method(0, 0x02e0, 0x00200000);
    b.gpu.pgraph_method(0, 0x02c4, 0x00080008);
    require(own && raster.window_clip_horizontal[0] == 0x00100000 && raster.window_clip_horizontal[1] == 0x00080008 &&
                raster.window_clip_horizontal[7] == 0x00100000 && raster.window_clip_vertical[1] == 0x00200000,
            model.name, "the first window clip rectangle sets all eight");
    b.gpu.pgraph_method(0, 0x02c0, 0x0fff0000);
    b.gpu.pgraph_method(0, 0x02e0, 0x0fff0000);

    // A renderer drawing on its own thread: the report waits for the batch holding it, then takes
    // the count the renderer published for it.
    static std::atomic<u64> finished;
    finished = 0;
    NVxx::report_ring reports;
    b.gpu.host.renderer.context = &b.gpu;
    b.gpu.host.renderer.finished = &finished;
    b.gpu.host.renderer.reports = &reports;
    b.gpu.host.renderer.flush = [](void *context) {
        auto &gpu = *static_cast<NVxx::core *>(context);
        ++gpu.host.renderer.handed;
        gpu.host.render_commands.clear();
    };
    b.gpu.host.renderer.handed = 0;
    b.gpu.host.render_commands.clear();
    unwritten(0x90);
    b.gpu.pgraph_method(0, 0x17d0, 0x01000090);
    require(b.gpu.host.renderer.handed == 1 && slot(0x90, 3) == 0xffffffffu, model.name,
            "the report is handed over and waits while the renderer draws");
    reports.publish(3, 1234);
    b.gpu.advance_renderer();
    require(slot(0x90, 3) == 0xffffffffu, model.name, "nothing written before the renderer finishes the batch");
    finished = 1;
    b.gpu.advance_renderer();
    require(slot(0x90, 2) == 1234 && slot(0x90, 3) == 0, model.name,
            "written with the renderer's count once it has drawn the batch");

    // Without honest fences (a fixed clock's) a semaphore release is written at once, but a report
    // still waits for the drawing, for its count.
    b.gpu.host.renderer.finished = nullptr;
    b.gpu.host.renderer.drawn = &finished;
    b.gpu.pgraph.dma_semaphore = 0x600;
    unwritten(0xa0);
    b.ram32(0x1000b0, 0);
    b.gpu.pgraph_method(0, 0x17d0, 0x010000a0);
    b.gpu.pgraph_method(0, 0x1d6c, 0xb0);
    b.gpu.pgraph_method(0, 0x1d70, 0x77);
    u32 released;
    std::memcpy(&released, b.memory.data() + 0x1000b0, 4);
    require(released == 0x77 && slot(0xa0, 3) == 0xffffffffu && b.gpu.host.renderer.handed == 2, model.name,
            "without honest fences the semaphore is written at once and the report waits");
    reports.publish(4, 99);
    finished = 2;
    b.gpu.advance_renderer();
    require(slot(0xa0, 2) == 99 && slot(0xa0, 3) == 0, model.name, "the report written once the renderer drew it");

    // A board that fences the CPU's accesses to a pending report, on a fixed clock. A look at one just asked for finds
    // it not ready and waits for nothing; the same look again, as a poll makes, waits; so does one half a field on.
    using access = NVxx::core::report_access;
    static u64 clock_ns;
    static u32 waits;
    clock_ns = 0;
    waits = 0;
    b.gpu.port.fenced_reports = true;
    b.gpu.port.now = [](void *) { return clock_ns; };
    b.gpu.host.renderer.flush = [](void *context) {
        auto &gpu = *static_cast<NVxx::core *>(context);
        gpu.host.render_commands.clear();
        gpu.batch_handed(gpu.host.renderer.handed + 1);
    };
    b.gpu.host.renderer.wait_drawn = [](void *, u64 job) {
        ++waits;
        finished = std::max<u64>(finished, job);
    };
    u32 serial = 4;
    const auto ask = [&](u32 offset) {
        unwritten(offset);
        b.gpu.pgraph_method(0, 0x17d0, 0x01000000 | offset);
        reports.publish(++serial, 7);
    };
    const auto look = [&](u32 offset, access how = access::read) {
        const u32 before = waits;
        b.gpu.settle_reports(0x10000c + offset, 0x100010 + offset, how);
        return waits - before;
    };
    ask(0xc0);
    require(look(0xc0, access::fault) == 0 && look(0xc0) == 0 && slot(0xc0, 3) == 0xffffffffu, model.name,
            "a look at a report just asked for finds it not ready, its page fault too, and does not wait");
    require(look(0xc0) == 1 && slot(0xc0, 2) == 7 && slot(0xc0, 3) == 0, model.name, "the same look again waits for it");
    ask(0xc0);
    require(look(0xc0) == 0 && slot(0xc0, 3) == 0xffffffffu, model.name, "asked for again, it is not ready again");
    clock_ns += 16'666'667;
    require(look(0xc0, access::fault) == 1 && slot(0xc0, 3) == 0, model.name, "the next field's look finds it, at the page fault");
    ask(0xc0);
    clock_ns += 7'999'999;
    require(look(0xc0) == 0 && slot(0xc0, 3) == 0xffffffffu, model.name, "not ready within half a field");
    ask(0xd0);
    clock_ns += 8'000'000;
    require(look(0xd0) == 1 && slot(0xd0, 3) == 0 && slot(0xc0, 3) == 0, model.name,
            "half a field on it is, with the reports before it");
    ask(0xc0);
    b.gpu.port.now = nullptr;
    require(look(0xc0) == 1 && slot(0xc0, 3) == 0, model.name, "a board with no clock waits at the first look");
    b.gpu.port.now = [](void *) { return clock_ns; };
    // A program that overwrites its reports having looked at them once is given them as before.
    for (u32 n = 0; n < 12; ++n) {
        ask(0xe0);
        (void)look(0xe0);
        b.gpu.settle_reports(0x1000ec, 0x1000f0, access::write);
    }
    ask(0xe0);
    require(look(0xe0) == 1 && slot(0xe0, 3) == 0, model.name, "reports overwritten unseen are waited for at the first look");
}

// The rasterisation state beyond the faces' tests reaches each draw as the methods set it: the depth
// clip range and what leaves it, a w-buffer, the polygon offset, the blend constant, window clipping,
// points, shading, colour keys, stipple, the logic operation and multisampling; and SET_VERTEX_DATA2S
// makes immediate vertices of signed shorts.
// SET_SURFACE_COLOR_OFFSET and SET_SURFACE_ZETA_OFFSET keep 27 bits: an address with the CPU's 80000000h names the
// same memory.
void surface_offsets(const NVxx::chip &model) {
    board b(model, 0x800000);
    b.gpu.pgraph.context_cache[0][0] = 0x97;
    b.gpu.pgraph_method(0, 0x0210, 0x83ba0000);
    b.gpu.pgraph_method(0, 0x0214, 0xffe70000);
    require(b.gpu.pgraph.surface.color_offset == 0x03ba0000 && b.gpu.pgraph.surface.zeta_offset == 0x07e70000, model.name,
            "surface offsets keep 27 bits");
    b.gpu.pgraph_method(0, 0x0210, 0x07fff000);
    require(b.gpu.pgraph.surface.color_offset == 0x07fff000, model.name, "a 27-bit offset is kept whole");
}

void raster_state(const NVxx::chip &model) {
    board b(model, 0x800000);
    b.instance32(0x600, 0x0000303d);
    b.instance32(0x604, 0x007fffff);
    b.instance32(0x608, 0x00100003);
    b.gpu.pgraph.context_cache[0][0] = 0x97;
    b.gpu.pgraph.context_dma[7] = 0x600;
    b.gpu.host.capture_render_commands = true;
    const auto bits = [](float value) { u32 raw; std::memcpy(&raw, &value, 4); return raw; };
    const std::initializer_list<std::pair<u32, u32>> methods = {
        {0x0290, 0x00010001}, {0x1d78, 0x10}, {0x0394, bits(16.0f)}, {0x0398, bits(65535.0f)},
        {0x0338, 1}, {0x0384, bits(4.0f)}, {0x0388, bits(10.0f)}, {0x034c, 0x80402010},
        {0x02b4, 1}, {0x02c4, 0x027f0010}, {0x02e4, 0x01df0020}, {0x043c, 0x1ff}, {0x031c, 1},
        {0x037c, 0x1d00}, {0x09fc, 0}, {0x0ae4, 0x00ff00ff}, {0x147c, 1}, {0x1484, 0x55aa55aa},
        {0x17bc, 1}, {0x17c0, 0x1506}, {0x1d7c, 0xffff0001}, {0x16bc, 0}, {0x0380, 16}};
    for (auto [method, parameter] : methods) {
        b.gpu.pgraph_method(0, method, parameter);
        require(b.gpu.pgraph.evidence.last_method != method, model.name, "the method is taken");
    }
    b.gpu.pgraph_method(0, 0x1d78, 0x20);
    require(b.gpu.pgraph.render_state.depth_clamp == 1, model.name, "no clip range control past clamping");
    b.gpu.pgraph_method(0, 0x037c, 0x1d02);
    require(b.gpu.pgraph.raster.shade_mode == 0x1d00, model.name, "only flat and smooth shading");
    // A B8 target clamps the depth into the clip range whatever ZCLAMP_EN says, set before or after the format; G8B8
    // culls.
    const u32 format = b.gpu.pgraph.surface.format;
    b.gpu.pgraph_method(0, 0x1d78, 0x01);
    require(b.gpu.pgraph.render_state.depth_clamp == 0, model.name, "ZCLAMP_EN off culls");
    b.gpu.pgraph_method(0, 0x0208, 0x119);
    require(b.gpu.pgraph.render_state.depth_clamp == 1, model.name, "a B8 target clamps");
    b.gpu.pgraph_method(0, 0x0208, 0x11a);
    require(b.gpu.pgraph.render_state.depth_clamp == 0, model.name, "a G8B8 target culls");
    b.gpu.pgraph_method(0, 0x0208, 0x119);
    b.gpu.pgraph_method(0, 0x1d78, 0x01);
    require(b.gpu.pgraph.render_state.depth_clamp == 1, model.name, "a B8 target clamps after ZMIN_MAX_CONTROL");
    b.gpu.pgraph_method(0, 0x0208, format);
    b.gpu.pgraph_method(0, 0x1d78, 0x10);
    // A stage program running DOT_ZW (0Ah) in stage 2 replaces the fragment's depth.
    b.gpu.pgraph_method(0, 0x1e70, 0x11 << 5 | 0x0a << 10);
    require(b.gpu.pgraph.render_state.depth_replace == 1, model.name, "DOT_ZW replaces the depth");
    b.gpu.pgraph_method(0, 0x1e70, 0x11 << 5);
    require(b.gpu.pgraph.render_state.depth_replace == 0, model.name, "without DOT_ZW the depth stays");
    b.gpu.pgraph_method(0, 0x0324, 1);
    require(b.gpu.pgraph.raster.poly_smooth == 1, model.name, "SET_POLY_SMOOTH_ENABLE is kept");
    b.gpu.pgraph_method(0, 0x0324, 0);
    b.gpu.pgraph_method(0, 0x1720, 0x1000);
    b.gpu.pgraph_method(0, 0x1760, 2 | 3 << 4 | 12 << 8);
    b.gpu.host.render_commands.clear();
    b.gpu.pgraph_method(0, 0x17fc, 5);
    for (u32 index : {0u, 1u, 2u}) b.gpu.pgraph_method(0, 0x1808, index);
    b.gpu.pgraph_method(0, 0x17fc, 0);
    const auto *d = b.gpu.host.render_commands.size() == 1
                        ? std::get_if<NVxx::graphics::draw_capture_t>(&b.gpu.host.render_commands[0]) : nullptr;
    require(d != nullptr, model.name, "a draw recorded");
    if (!d) return;
    require(d->rs.w_buffer && d->rs.stencil_write_enable && d->rs.depth_clamp == 1 && d->rs.offset_fill &&
            !d->rs.offset_line && !d->rs.offset_point, model.name, "w-buffer, clip range clamping, polygon offset enables");
    require(d->clip_min == bits(16.0f) && d->clip_max == bits(65535.0f) && d->offset_factor == bits(4.0f) &&
            d->offset_bias == bits(10.0f) && d->blend_color == 0x80402010, model.name,
            "the clip range, the polygon offset and the blend constant as written");
    const auto &r = d->raster;
    require(r.window_clip_type == 1 && r.window_clip_horizontal[1] == 0x027f0010 && r.window_clip_vertical[1] == 0x01df0020 &&
            r.window_clip_horizontal[0] == 0x0fff0000, model.name, "window clipping, the first rectangle keeping all until set");
    require(r.point_size == 0x1ff && r.point_sprite && r.line_width == 16 && r.shade_mode == 0x1d00 &&
            r.provoking_vertex == 0 && r.color_key[1] == 0x00ff00ff, model.name, "points, lines, shading, colour keys");
    require(r.stipple_enable && r.stipple_pattern[1] == 0x55aa55aa && r.logic_op_enable && r.logic_op == 0x1506 &&
            r.antialiasing_control == 0xffff0001 && r.edge_flag == 0, model.name, "stipple, logic op, multisampling, edge flag");

    // SET_VERTEX_DATA2S: two signed shorts; the position's completes an immediate vertex.
    b.gpu.pgraph_method(0, 0x17fc, 5);
    b.gpu.pgraph_method(0, 0x1900 + 9 * 4, 0xfffe0003);
    b.gpu.pgraph_method(0, 0x1900, 0x00050007);
    require(b.gpu.pgraph.imm_vertices.size() == 1 && b.gpu.pgraph.imm_vertices[0][0][0] == 7 &&
            b.gpu.pgraph.imm_vertices[0][0][1] == 5 && b.gpu.pgraph.imm_vertices[0][0][3] == 1 &&
            b.gpu.pgraph.imm_vertices[0][9][0] == 3 && b.gpu.pgraph.imm_vertices[0][9][1] == -2,
            model.name, "SET_VERTEX_DATA2S: unnormalised shorts, the position completing a vertex");
}

// An indexed draw keeps each vertex it names once, in the order the indices first name them, and
// maps its vertices to those records; indices spread too far for a table go in index order.
void indexed_records(const NVxx::chip &model) {
    board b(model, 0x800000);
    b.instance32(0x600, 0x0000303d);
    b.instance32(0x604, 0x007fffff);
    b.instance32(0x608, 0x00100003); // vertex DMA A starts 100000h into memory
    b.gpu.pgraph.context_cache[0][0] = 0x97;
    b.gpu.pgraph.context_dma[7] = 0x600;
    b.gpu.host.capture_render_commands = true;
    // Array 0: three floats a vertex, 12 bytes apart; vertex n at (n, 10n, 100n).
    for (u32 n = 0; n < 3; ++n)
        for (u32 c = 0; c < 3; ++c) {
            const float value = float(n) * (c == 0 ? 1.0f : c == 1 ? 10.0f : 100.0f);
            std::memcpy(b.memory.data() + 0x100000 + n * 12 + c * 4, &value, 4);
        }
    b.gpu.pgraph_method(0, 0x1720, 0);
    b.gpu.pgraph_method(0, 0x1760, 2 | 3 << 4 | 12 << 8);
    // The draw as the renderer draws it: a capture of the arrays' bytes decoded (decode_vertices).
    const auto draw = [&](std::initializer_list<u32> indices) -> const NVxx::graphics::draw_capture_t * {
        b.gpu.host.render_commands.clear();
        b.gpu.pgraph_method(0, 0x17fc, 5);
        for (u32 index : indices) b.gpu.pgraph_method(0, 0x1808, index);
        b.gpu.pgraph_method(0, 0x17fc, 0);
        auto *captured = b.gpu.host.render_commands.size() == 1
                             ? std::get_if<NVxx::graphics::draw_capture_t>(&b.gpu.host.render_commands[0])
                             : nullptr;
        if (captured) NVxx::decode_vertices(*captured);
        return captured;
    };
    const auto *d = draw({2, 0, 2, 1, 0, 2});
    require(d && d->count == 6 && d->records == 3 && d->elements == std::vector<u32>{2, 0, 2, 1, 0, 2}, model.name,
            "an indexed draw over a tight range reads the range as its records, in index order");
    require(d && d->attribute(0, 2)[1] == 20 && d->attribute(0, 0)[0] == 0 && d->attribute(0, 1)[2] == 100 &&
            d->attribute(0, 0)[3] == 1, model.name, "each record holds its vertex's attributes");
    d = draw({0x100000, 1, 0x100000});
    require(d && d->records == 2 && d->elements == std::vector<u32>{1, 0, 1} && d->attribute(0, 0)[0] == 1,
            model.name, "far-spread indices keep each vertex once, in index order");
    // DRAW_ARRAYS ranges within one BEGIN/END are one primitive: a strip sent as 256 vertices and then
    // 44 more is one draw of 300 (the triangles joining them are drawn), and a range that does not
    // continue the last makes the vertices they name elements, in order.
    const auto ranges = [&](std::initializer_list<std::pair<u32, u32>> list) -> const NVxx::graphics::draw_capture_t * {
        b.gpu.host.render_commands.clear();
        b.gpu.pgraph_method(0, 0x17fc, 6);
        for (const auto &[start, count] : list) b.gpu.pgraph_method(0, 0x1810, (count - 1) << 24 | start);
        b.gpu.pgraph_method(0, 0x17fc, 0);
        auto *captured = b.gpu.host.render_commands.size() == 1
                             ? std::get_if<NVxx::graphics::draw_capture_t>(&b.gpu.host.render_commands[0])
                             : nullptr;
        if (captured) NVxx::decode_vertices(*captured);
        return captured;
    };
    d = ranges({{0, 256}, {256, 44}});
    require(d && d->count == 300 && d->elements.empty(), model.name, "consecutive ranges draw as one strip");
    d = ranges({{0, 2}, {1, 2}});
    require(d && d->count == 4 && d->records == 3 && d->elements == std::vector<u32>{0, 1, 1, 2}, model.name,
            "a range that does not continue the last makes them elements");
    // Arrays moved inside a primitive: its vertices so far were fetched from where the arrays were (Avatar: The Last
    // Airbender's particles, one list of quads, four vertices from each particle's own arrays).
    for (u32 particle = 0; particle < 3; ++particle)
        for (u32 n = 0; n < 4; ++n) {
            const float value[3] = {float(particle * 10 + n), 0, 0};
            std::memcpy(b.memory.data() + 0x100000 + 0x400 * (particle + 1) + n * 12, value, sizeof value);
        }
    const auto particles = [&](u32 op, bool by_index) {
        b.gpu.host.render_commands.clear();
        b.gpu.pgraph_method(0, 0x17fc, op);
        for (u32 particle = 0; particle < 3; ++particle) {
            b.gpu.pgraph_method(0, 0x1720, 0x400 * (particle + 1));
            if (by_index) { b.gpu.pgraph_method(0, 0x1800, 1u << 16); b.gpu.pgraph_method(0, 0x1800, 3u << 16 | 2); }
            else b.gpu.pgraph_method(0, 0x1810, 3u << 24);
        }
        b.gpu.pgraph_method(0, 0x17fc, 0);
        std::vector<float> drawn;
        for (auto &command : b.gpu.host.render_commands)
            if (auto *quads = std::get_if<NVxx::graphics::draw_capture_t>(&command)) {
                NVxx::decode_vertices(*quads);
                for (u32 i = 0; i < quads->count; ++i) drawn.push_back(quads->attribute(0, quads->elements.empty() ? i : quads->elements[i])[0]);
            }
        return drawn;
    };
    const std::vector<float> each_its_own{0, 1, 2, 3, 10, 11, 12, 13, 20, 21, 22, 23};
    require(particles(8, false) == each_its_own, model.name, "ranges of a list of quads read the arrays where each was sent");
    require(particles(8, true) == each_its_own, model.name, "indices of a list of quads read the arrays where each was sent");
    require(b.gpu.pgraph.moved_arrays.empty() && b.gpu.pgraph.inline_elements.empty() &&
                b.gpu.pgraph.vertex_arrays[0].offset == 0xc00, model.name, "the END leaves the arrays where they were moved last");
    b.gpu.pgraph_method(0, 0x1720, 0);
    // A BEGIN inside a primitive keeps the indices gathered: Direct3D sends a long index list in parts, each after
    // another BEGIN of the same op, and the END draws it whole.
    b.gpu.host.render_commands.clear();
    b.gpu.pgraph_method(0, 0x17fc, 5);
    for (u32 index : {0u, 1u}) b.gpu.pgraph_method(0, 0x1808, index);
    b.gpu.pgraph_method(0, 0x17fc, 5);
    b.gpu.pgraph_method(0, 0x1808, 2);
    b.gpu.pgraph_method(0, 0x17fc, 0);
    d = b.gpu.host.render_commands.size() == 1 ? std::get_if<NVxx::graphics::draw_capture_t>(&b.gpu.host.render_commands[0])
                                               : nullptr;
    require(d && d->count == 3, model.name, "an index list sent across BEGINs of its op draws whole");
    // A position written outside a primitive is no vertex of the next: a quad of four vertices sent as an inline
    // array (positions as the arrays' three floats) draws four.
    b.gpu.host.render_commands.clear();
    b.gpu.pgraph_method(0, 0x1900, 0x00050007);
    b.gpu.pgraph_method(0, 0x17fc, 8);
    for (u32 n = 0; n < 4; ++n)
        for (u32 c = 0; c < 3; ++c) {
            const float value = float(n + c);
            u32 word;
            std::memcpy(&word, &value, 4);
            b.gpu.pgraph_method(0, 0x1818, word);
        }
    b.gpu.pgraph_method(0, 0x17fc, 0);
    d = b.gpu.host.render_commands.size() == 1 ? std::get_if<NVxx::graphics::draw_capture_t>(&b.gpu.host.render_commands[0])
                                               : nullptr;
    require(d && d->count == 4, model.name, "a position written before the BEGIN leaves an inline-array quad its four vertices");
    // Inline attributes fill whole dwords: an S32K x1 after a position takes a dword of its own (Murakumo's sparks,
    // whose vertex is 28 bytes, the index's dword holding a float of which the S32K reads the low half).
    b.gpu.host.render_commands.clear();
    for (u32 a = 0; a < 16; ++a) b.gpu.pgraph_method(0, 0x1760 + 4 * a, 0x02);
    b.gpu.pgraph_method(0, 0x1760, 16u << 8 | 3u << 4 | 2u); // v0: three floats
    b.gpu.pgraph_method(0, 0x1768, 16u << 8 | 1u << 4 | 5u); // v2: one S32K
    b.gpu.pgraph_method(0, 0x17fc, 5);
    for (u32 n = 0; n < 3; ++n) {
        for (u32 c = 0; c < 3; ++c) {
            const float value = float(n * (c + 1));
            u32 word;
            std::memcpy(&word, &value, 4);
            b.gpu.pgraph_method(0, 0x1818, word);
        }
        b.gpu.pgraph_method(0, 0x1818, 0x41600000u | n);
    }
    b.gpu.pgraph_method(0, 0x17fc, 0);
    d = b.gpu.host.render_commands.size() == 1 ? std::get_if<NVxx::graphics::draw_capture_t>(&b.gpu.host.render_commands[0])
                                               : nullptr;
    bool padded = d && d->count == 3 && d->slot[0] >= 0 && d->slot[2] >= 0;
    for (u32 n = 0; padded && n < 3; ++n) {
        const auto &position = d->vertices[static_cast<size_t>(n) * d->stride + static_cast<u32>(d->slot[0])];
        const auto &index = d->vertices[static_cast<size_t>(n) * d->stride + static_cast<u32>(d->slot[2])];
        padded = position[0] == float(n) && position[1] == float(2 * n) && position[2] == float(3 * n) && index[0] == float(n);
    }
    require(padded, model.name, "an inline array's S32K x1 takes a whole dword");
}

// Indexed draws of one state, one after another, are one command (merge_draw), a part each, each
// part's vertices as memory held them at its draw: the CPU rewrites a vertex between two draws. From
// separate arrays each draw's bytes are a portion of their own (raw_parts); from an interleaved array
// they follow as one run of records, the joining draw's indices moved to name its records. A draw
// under the state serial the last draw was recorded with joins it without its state captured
// (join_same_state); what moves the serial, or a DMA object the state resolves through rewritten in
// RAM, or commands handed over, makes the next draw captured in full.
void joined_draws(const NVxx::chip &model) {
    board b(model, 0x800000);
    b.instance32(0x600, 0x0000303d);
    b.instance32(0x604, 0x007fffff);
    b.instance32(0x608, 0x00100003); // vertex DMA A starts 100000h into memory
    b.gpu.pgraph.context_cache[0][0] = 0x97;
    b.gpu.pgraph.context_dma[7] = 0x600;
    b.gpu.host.capture_render_commands = true;
    const auto put_float = [&](u32 address, float value) { std::memcpy(b.memory.data() + 0x100000 + address, &value, 4); };
    // Vertex n: position (n, 10n, 100n), diffuse (3n, 2n, n, 255) as Direct3D's BGRA bytes.
    const auto put_vertex = [&](u32 position, u32 colour, u32 n) {
        for (u32 c = 0; c < 3; ++c) put_float(position + c * 4, float(n) * (c == 0 ? 1.0f : c == 1 ? 10.0f : 100.0f));
        const u8 bgra[4] = {u8(n), u8(2 * n), u8(3 * n), 255};
        std::memcpy(b.memory.data() + 0x100000 + colour, bgra, 4);
    };
    const auto draw = [&](std::initializer_list<u32> indices) {
        b.gpu.pgraph_method(0, 0x17fc, 5);
        for (u32 index : indices) b.gpu.pgraph_method(0, 0x1808, index);
        b.gpu.pgraph_method(0, 0x17fc, 0);
    };
    const auto only_draw = [&]() -> NVxx::graphics::draw_capture_t * {
        auto &commands = b.gpu.host.render_commands;
        return commands.size() == 1 ? std::get_if<NVxx::graphics::draw_capture_t>(&commands[0]) : nullptr;
    };
    // Separate arrays: positions 12 bytes apart at 0, colours 4 apart at 1000h.
    for (u32 n = 0; n < 4; ++n) put_vertex(n * 12, 0x1000 + n * 4, n);
    b.gpu.pgraph_method(0, 0x1720, 0);
    b.gpu.pgraph_method(0, 0x1760, 2 | 3 << 4 | 12 << 8);
    b.gpu.pgraph_method(0, 0x1720 + 3 * 4, 0x1000);
    b.gpu.pgraph_method(0, 0x1760 + 3 * 4, 0 | 4 << 4 | 4 << 8);
    b.gpu.host.render_commands.clear();
    draw({0, 1, 2});
    put_float(0, 7.0f); // the CPU moves vertex 0 between the draws
    draw({2, 0, 1});
    auto *d = only_draw();
    require(d && d->count == 6 && d->parts.size() == 2 && d->raw_parts.size() == 2, model.name,
            "indexed draws of one state from separate arrays: one command, a portion each");
    if (!d) return;
    NVxx::decode_vertices(*d);
    require(d->records == 6 && d->elements == std::vector<u32>{0, 1, 2, 5, 3, 4}, model.name,
            "each portion's records after the last one's, its indices naming them");
    require(d->attribute(0, 0)[0] == 0 && d->attribute(0, 3)[0] == 7 && d->attribute(0, 5)[1] == 20 &&
            d->attribute(3, 4)[0] == console_byte(3) && d->attribute(3, 5)[2] == console_byte(2), model.name,
            "each part's vertices as memory held them at its draw");
    // An interleaved array: position and colour in one 16-byte vertex at 2000h.
    for (u32 n = 0; n < 4; ++n) put_vertex(0x2000 + n * 16, 0x2000 + n * 16 + 12, n);
    b.gpu.pgraph_method(0, 0x1720, 0x2000);
    b.gpu.pgraph_method(0, 0x1760, 2 | 3 << 4 | 16 << 8);
    b.gpu.pgraph_method(0, 0x1720 + 3 * 4, 0x200c);
    b.gpu.pgraph_method(0, 0x1760 + 3 * 4, 0 | 4 << 4 | 16 << 8);
    b.gpu.host.render_commands.clear();
    draw({0, 1, 2});
    put_float(0x2000 + 16, 9.0f); // vertex 1
    draw({3, 1, 2});
    d = only_draw();
    require(d && d->count == 6 && d->parts.size() == 2 && d->raw_parts.empty() && d->raw_low == 0 && d->raw_high == 5,
            model.name, "indexed draws from an interleaved array: one run of records");
    if (!d) return;
    NVxx::decode_vertices(*d);
    require(d->records == 6 && d->elements == std::vector<u32>{0, 1, 2, 5, 3, 4}, model.name,
            "the joining draw's indices moved to its records");
    require(d->attribute(0, 1)[0] == 1 && d->attribute(0, 3)[0] == 9 && d->attribute(0, 5)[0] == 3 &&
            d->attribute(3, 5)[1] == console_byte(6), model.name, "each part's vertices as memory held them at its draw");
    require(b.gpu.host.same_state_joins == 2 && b.gpu.host.compared_joins == 0, model.name,
            "nothing but vertices between the draws: each second draw joined without its state captured");

    // What moves the state serial makes the next draw's state captured and compared: a method setting
    // the value it holds, a CPU write through the PRAMIN window. Joined all the same, as the same state.
    b.gpu.host.render_commands.clear();
    draw({0, 1, 2});
    b.gpu.pgraph_method(0, 0x1720, 0x2000);
    draw({1, 2, 3});
    b.gpu.instance_written();
    draw({0, 1, 2});
    d = only_draw();
    require(d && d->parts.size() == 3 && b.gpu.host.compared_joins == 2 && b.gpu.host.same_state_joins == 2,
            model.name, "a moved serial: the state compared, and the same");
    // The colour target's DMA object rewritten in RAM, not through PRAMIN: the serial stays, the
    // object's words do not, and the target moves; the next draw is a command of its own.
    b.instance32(0x620, 0x0000303d);
    b.instance32(0x624, 0x007fffff);
    b.instance32(0x628, 0x00200003);
    b.gpu.pgraph.context_dma[5] = 0x620;
    b.gpu.pgraph_method(0, 0x0210, 0); // SET_SURFACE_COLOR_OFFSET: the serial moves with it
    b.gpu.host.render_commands.clear();
    draw({0, 1, 2});
    draw({1, 2, 3});
    const u64 fast = b.gpu.host.same_state_joins;
    b.instance32(0x628, 0x00300003);
    draw({0, 1, 2});
    require(fast == 3 && b.gpu.host.same_state_joins == 3 && b.gpu.host.render_commands.size() == 2, model.name,
            "a DMA object rewritten behind the serial: not joined straight away, and its target moved");
    // Commands handed over: the next draw starts a command of its own.
    b.gpu.host.render_commands.clear();
    b.gpu.host.same_state_serial = 0;
    draw({0, 1, 2});
    require(b.gpu.host.same_state_joins == 3 && b.gpu.host.render_commands.size() == 1, model.name,
            "after the commands went, the next draw is recorded in full");

    // Separate arrays, draws spanning different records: the colours follow the positions' span, so
    // each draw's bytes lie otherwise; the joining draw's portion keeps its own layout (raw_layouts).
    b.gpu.pgraph_method(0, 0x1720, 0);
    b.gpu.pgraph_method(0, 0x1760, 2 | 3 << 4 | 12 << 8);
    b.gpu.pgraph_method(0, 0x1720 + 3 * 4, 0x1000);
    b.gpu.pgraph_method(0, 0x1760 + 3 * 4, 0 | 4 << 4 | 4 << 8);
    b.gpu.host.render_commands.clear();
    draw({0, 1, 2});
    draw({1, 2, 3, 0, 1, 2});
    d = only_draw();
    require(d && d->count == 9 && d->raw_parts.size() == 2 && d->raw_layouts.size() == 1 &&
            b.gpu.host.same_state_joins == 4, model.name, "a draw laid out otherwise joins, a layout of its own");
    if (!d) return;
    NVxx::decode_vertices(*d);
    require(d->records == 7 && d->elements == std::vector<u32>{0, 1, 2, 4, 5, 6, 3, 4, 5}, model.name,
            "its records after the last draw's");
    require(d->attribute(3, 2)[0] == console_byte(6) && d->attribute(0, 3)[0] == 7 && d->attribute(0, 6)[0] == 3 &&
            d->attribute(3, 6)[0] == console_byte(9), model.name, "each portion read through its own layout");
}

// Draws of the triangle primitives (TRIANGLES, TRIANGLE_STRIP, TRIANGLE_FAN) join one another, each part keeping
// its own: its triangles, and the vertex each takes its flat color from, are the ones it draws alone. QUADS join
// none of them.
void mixed_primitives(const NVxx::chip &model) {
    board b(model, 0x800000);
    b.instance32(0x600, 0x0000303d);
    b.instance32(0x604, 0x007fffff);
    b.instance32(0x608, 0x00100003);
    b.gpu.pgraph.context_cache[0][0] = 0x97;
    b.gpu.pgraph.context_dma[7] = 0x600;
    b.gpu.host.capture_render_commands = true;
    // Vertex n at 2000h + 16n: position (n, 10n, 100n), diffuse (3n, 2n, n, 255) as Direct3D's BGRA bytes.
    for (u32 n = 0; n < 8; ++n) {
        for (u32 c = 0; c < 3; ++c) {
            const float value = float(n) * (c == 0 ? 1.0f : c == 1 ? 10.0f : 100.0f);
            std::memcpy(b.memory.data() + 0x102000 + n * 16 + c * 4, &value, 4);
        }
        const u8 bgra[4] = {u8(n), u8(2 * n), u8(3 * n), 255};
        std::memcpy(b.memory.data() + 0x102000 + n * 16 + 12, bgra, 4);
    }
    const auto arrays = [&] {
        b.gpu.pgraph_method(0, 0x1720, 0x2000);
        b.gpu.pgraph_method(0, 0x1760, 2 | 3 << 4 | 16 << 8);
        b.gpu.pgraph_method(0, 0x1720 + 3 * 4, 0x200c);
        b.gpu.pgraph_method(0, 0x1760 + 3 * 4, 0 | 4 << 4 | 16 << 8);
    };
    arrays();
    const auto draw = [&](u32 prim, const std::vector<u32> &indices) {
        b.gpu.pgraph_method(0, 0x17fc, prim);
        for (u32 index : indices) b.gpu.pgraph_method(0, 0x1808, index);
        b.gpu.pgraph_method(0, 0x17fc, 0);
    };
    // A flat quad's halves both take the quad's last vertex, the first one of a quad in order from the vertex three before it
    // (nvxx.vert), and cover it once, wound alike.
    for (const u32 prim : {8u, 9u})
        for (const auto [first, flat] : {std::pair{true, NVxx::flat_quads::cut}, {false, NVxx::flat_quads::cut},
                                         {true, NVxx::flat_quads::in_order}, {false, NVxx::flat_quads::in_order}}) {
            const auto x = [&](u32 v) { return prim == 8 ? static_cast<int>(v / 4 * 2 + (v % 4 == 1 || v % 4 == 2)) : static_cast<int>(v / 2); };
            const auto y = [&](u32 v) { return prim == 8 ? static_cast<int>(v % 4 >= 2) : static_cast<int>(v % 2); };
            std::vector<u32> provoking;
            int area = 0;
            bool alike = true;
            NVxx::primitive_faces(prim, prim == 8 ? 8 : 6, first, flat, [&](u32 a, u32 c1, u32 c2, u32 from) {
                const int twice = (x(c1) - x(a)) * (y(c2) - y(a)) - (x(c2) - x(a)) * (y(c1) - y(a));
                alike = alike && (twice > 0) == (prim == 8) && (from == a || from == c1 || from == c2);
                area += std::abs(twice);
                provoking.push_back(flat == NVxx::flat_quads::in_order && from % 2 == 0 ? from + 3 : from);
            });
            require(alike && area == 4 && provoking == (prim == 8 ? std::vector<u32>{3, 3, 7, 7} : std::vector<u32>{3, 3, 5, 5}),
                    model.name, "a flat quad's color is its last vertex's, over both halves");
        }
    // Each triangle as the renderer emits it: its provoking vertex first.
    const auto emit = [](u32 prim, const std::vector<u32> &vertices, bool first, std::vector<u32> &out) {
        NVxx::primitive_faces(prim, static_cast<u32>(vertices.size()), first, NVxx::flat_quads::none, [&](u32 a, u32 c1, u32 c2, u32 provoking) {
            if (provoking == c1) out.insert(out.end(), {vertices[c1], vertices[c2], vertices[a]});
            else if (provoking == c2) out.insert(out.end(), {vertices[c2], vertices[a], vertices[c1]});
            else out.insert(out.end(), {vertices[a], vertices[c1], vertices[c2]});
        });
    };
    struct case_t { u32 prim0; std::vector<u32> first; u32 prim1; std::vector<u32> second; bool compared; };
    const case_t cases[] = {
        {5, {0, 1, 2}, 6, {1, 2, 3, 4, 5}, false},
        {6, {0, 1, 2, 3}, 5, {4, 5, 6}, true},
        {6, {2, 3, 4, 5}, 7, {0, 6, 7, 1}, false},
    };
    for (const auto &c : cases) {
        b.gpu.host.render_commands.clear();
        b.gpu.host.same_state_serial = 0;
        draw(c.prim0, c.first);
        if (c.compared) arrays(); // the state serial moves: the next draw is compared, and joins as the same state
        draw(c.prim1, c.second);
        auto &commands = b.gpu.host.render_commands;
        auto *d = commands.size() == 1 ? std::get_if<NVxx::graphics::draw_capture_t>(&commands[0]) : nullptr;
        require(d && d->parts.size() == 2 && d->parts[0].prim == c.prim0 && d->parts[1].prim == c.prim1 &&
                    d->parts[0].count == c.first.size() && d->parts[1].count == c.second.size(),
                model.name, c.compared ? "triangle primitives of one state, compared: one draw, a part each with its own"
                                       : "triangle primitives of one state: one draw, a part each with its own");
        if (!d) continue;
        NVxx::decode_vertices(*d);
        std::vector<u32> numbered;
        for (const u32 record : d->elements) numbered.push_back(static_cast<u32>(d->attribute(0, record)[0]));
        for (const bool first : {true, false}) {
            std::vector<u32> joined, alone;
            for (u32 at = 0; const auto &part : d->parts) {
                emit(part.prim, std::vector<u32>(numbered.begin() + at, numbered.begin() + at + part.count), first, joined);
                at += part.count;
            }
            emit(c.prim0, c.first, first, alone);
            emit(c.prim1, c.second, first, alone);
            require(joined == alone, model.name,
                    first ? "the joined draw's triangles and flat-color vertices are its parts' own (provoking first)"
                          : "the joined draw's triangles and flat-color vertices are its parts' own (provoking last)");
        }
    }
    b.gpu.host.render_commands.clear();
    b.gpu.host.same_state_serial = 0;
    draw(5, {0, 1, 2});
    draw(8, {0, 1, 2, 3});
    require(b.gpu.host.render_commands.size() == 2, model.name, "QUADS after TRIANGLES: a draw of its own");
}

// The 3D object's flip counters: FLIP_READ/WRITE/MODULO set them, FLIP_INCREMENT_WRITE moves WRITE
// on, and INCREMENT (40071Ch bit 1) moves READ on; SURFACE (400710h) shows them. FLIP_STALL holds
// the pusher on its word while READ == WRITE, and INCREMENT lets it through.
void flip_counters(const NVxx::chip &model) {
    board b(model, 16u << 20);
    open_channel(b, 0);
    constexpr u32 PGRAPH = NVxx::regs::PGRAPH;
    submit(b, {{0x0120, 0}, {0x0124, 1}, {0x0128, 2}, {0x012c, 0}});
    b.gpu.pgraph.context_cache[0][0] = 0x97; // a 3D object on subchannel 0, once channel 0 is loaded
    require(b.reg(PGRAPH + 0x710) == 0x20000000u, model.name, "READ 0, WRITE wrapped to 0, MODULO 2");
    const u32 put = b.gpu.pfifo.cache.dma_put;
    b.ram32(pushbuffer + put, (1u << 18) | 0x0130);
    b.ram32(pushbuffer + put + 4, 0);
    b.ram32(pushbuffer + put + 8, (1u << 18) | 0x0124);
    b.ram32(pushbuffer + put + 12, 1);
    require(b.reg(PFIFO + 0x1240, put + 16), model.name, "DMA_PUT accepted");
    b.gpu.pfifo_pull();
    require(b.gpu.pfifo.cache.dma_get == put + 4 && b.gpu.pgraph.flip_write == 0, model.name,
            "FLIP_STALL holds its word while READ == WRITE");
    require(b.reg(PGRAPH + 0x71c, 2), model.name, "INCREMENT accepted");
    require(b.gpu.pfifo.cache.dma_get == put + 16 && b.reg(PGRAPH + 0x710) == 0x21100000u, model.name,
            "INCREMENT moves READ on and the channel runs to its end");
    require(b.reg(PGRAPH + 0x71c) == 0, model.name, "INCREMENT reads 0");
}

// A GPU that takes time over its commands: 512 words at once, the rest when the time those take is up or at the vblank,
// whichever comes first; what waits for a flip waits as before.
void commands_in_time(const NVxx::chip &model) {
    board b(model, 16u << 20);
    static u64 now, later;
    now = later = 0;
    b.gpu.port.now = [](void *) { return now; };
    b.gpu.port.pull_later = [](void *, u64 at) { later = at; };
    open_channel(b, 0);
    submit(b, {{0x0120, 0}});
    b.gpu.pgraph.context_cache[0][0] = 0x97; // a 3D object on subchannel 0, once channel 0 is loaded
    constexpr u64 word = NVxx::core::console_word_ns;
    u32 put = b.gpu.pfifo.cache.dma_put;
    const auto kick = [&](u32 methods) {
        for (u32 n = 0; n < methods; ++n, put += 8) {
            b.ram32(pushbuffer + put, (1u << 18) | 0x0304);
            b.ram32(pushbuffer + put + 4, n & 1);
        }
        require(b.reg(PFIFO + 0x1240, put), model.name, "DMA_PUT accepted");
        b.gpu.pfifo_pull();
    };
    const auto get = [&] { return b.gpu.pfifo.cache.dma_get; };
    b.gpu.take_time(word);
    kick(400);
    require(get() == 2056 && later == 512 * word, model.name, "512 words are taken at once and the rest asked for later");
    now = later - 1;
    b.gpu.pfifo_pull();
    require(get() == 2056 && later == 512 * word, model.name, "nothing is taken before its time");
    now = later;
    b.gpu.pfifo_pull();
    require(get() == put, model.name, "the rest is taken in its time");
    kick(4);
    require(get() == put - 32 && later == 800 * word, model.name, "words just taken keep the GPU at them");
    b.gpu.vblank(false);
    require(get() == put, model.name, "a vblank finds the commands taken");
    now += 1000 * word;
    b.ram32(pushbuffer + put, (1u << 18) | 0x0120);
    b.ram32(pushbuffer + put + 4, 0);
    b.ram32(pushbuffer + put + 8, (1u << 18) | 0x0124);
    b.ram32(pushbuffer + put + 12, 0);
    b.ram32(pushbuffer + put + 16, (1u << 18) | 0x0128);
    b.ram32(pushbuffer + put + 20, 2);
    b.ram32(pushbuffer + put + 24, (1u << 18) | 0x0130);
    b.ram32(pushbuffer + put + 28, 0);
    later = 0;
    require(b.reg(PFIFO + 0x1240, put + 32), model.name, "DMA_PUT accepted");
    b.gpu.vblank(false);
    require(get() == put + 28 && !later, model.name, "FLIP_STALL holds its word, with nothing asked for later");
    put = get();
    b.gpu.take_time(0);
    require(b.reg(NVxx::regs::PGRAPH + 0x71c, 2) && get() == put + 4, model.name, "INCREMENT lets it through");
    put += 4;
    kick(64);
    require(get() == put && !later, model.name, "without the time all is taken at once");
}

// A raised PGRAPH interrupt holds the pipeline, its trapped method and data intact, until the driver
// acknowledges it, and PGRAPH takes no methods while its FIFO access is off. The Xbox kernel's NOP
// traps each name the waiter to wake, so a second trap must not overwrite the first.
void interrupt_hold(const NVxx::chip &model) {
    board b(model, 16u << 20);
    open_channel(b, 0);
    constexpr u32 PGRAPH = NVxx::regs::PGRAPH;
    const u32 put = b.gpu.pfifo.cache.dma_put;
    b.ram32(pushbuffer + put, (1u << 18) | 0x0100);
    b.ram32(pushbuffer + put + 4, 0x31c);
    b.ram32(pushbuffer + put + 8, (1u << 18) | 0x0100);
    b.ram32(pushbuffer + put + 12, 0x320);
    require(b.reg(PFIFO + 0x1240, put + 16), model.name, "DMA_PUT accepted");
    require(b.gpu.pfifo.cache.dma_get == put + 8 && b.reg(PGRAPH + 0x708) == 0x31c &&
                b.reg(PGRAPH + 0x100) == NVxx::graphics::intr_error && b.reg(PGRAPH + 0x108) == 1,
            model.name, "a NOP trap holds PGRAPH with its data: ERROR, from a notification");
    // pbkit's handler: FIFO access off, acknowledge ERROR alone, FIFO access on.
    require(b.reg(PGRAPH + 0x720, 0) && b.reg(PGRAPH + 0x100, NVxx::graphics::intr_notify) &&
                b.reg(PGRAPH + 0x100) == NVxx::graphics::intr_error,
            model.name, "acknowledging NOTIFY leaves the trap");
    require(b.reg(PGRAPH + 0x100, NVxx::graphics::intr_error), model.name, "trap acknowledged");
    require(b.gpu.pfifo.cache.dma_get == put + 8, model.name, "nothing runs while FIFO access is off");
    require(b.reg(PGRAPH + 0x720, 1), model.name, "FIFO access back on");
    require(b.gpu.pfifo.cache.dma_get == put + 16 && b.reg(PGRAPH + 0x708) == 0x320, model.name,
            "the next trap follows once the first is handled");
}

// The object a method runs on shows in CTX_SWITCH1-5, loaded from its subchannel's CTX_CACHE entry:
// words 0-2, the instance >> 4, word 3. SET_CONTEXT_DMA_NOTIFY binds the notifier into the object
// (NOTIFY_INST, word 1 bits 31:16, in the cache and in RAMIN), and NOTIFY_WRITE_AND_AWAKEN leaves
// NOTIFY (718h) armed with its interrupt until the driver clears it: what NVIDIA's resource manager
// checks before it wakes the client waiting on the notifier.
void object_context() {
    board b(NVxx::nv20(0x00016183), 16u << 20);
    open_channel(b, 0);
    constexpr u32 PGRAPH = NVxx::regs::PGRAPH;
    ramht_entry(b, 0x11, 0x80000001, 0, 0x4a0);  // a GDI object (class 4Ah)
    ramht_entry(b, 0x12, 0x80000002, 0, 0x600);  // the DMA object its notifier lies in
    b.instance32(0x4a0, 0x4a);
    b.instance32(0x4a4, 0x00000c01);
    b.instance32(0x4a8, 0);
    b.instance32(0x4ac, 0x55);
    b.instance32(0x600, 0x0000303d);
    b.instance32(0x604, 0xff);
    b.instance32(0x608, 0x300000 | 3);
    submit(b, {{0x4000, 0x80000001}});
    require(b.reg(PGRAPH + 0x14c) == 0x4a && b.reg(PGRAPH + 0x150) == 0xc01 && b.reg(PGRAPH + 0x154) == 0 &&
                b.reg(PGRAPH + 0x158) == 0x4a && b.reg(PGRAPH + 0x15c) == 0x55,
            "NV20", "CTX_SWITCH holds the object SET_OBJECT bound");
    require(b.reg(PGRAPH + 0x168) == 0x4a && b.reg(PGRAPH + 0x1c8) == 0x4a && b.reg(PGRAPH + 0x1e8) == 0x55 &&
                b.reg(PGRAPH + 0x160) == 0,
            "NV20", "CTX_CACHE per subchannel");
    submit(b, {{0x4180, 0x80000002}});
    require(b.reg(PGRAPH + 0x150) == 0x00600c01 && b.read_instance32(0x4a4) == 0x00600c01, "NV20",
            "SET_CONTEXT_DMA_NOTIFY binds NOTIFY_INST in the object");
    b.ram32(0x30000c, 0xffffffff);
    submit(b, {{0x4104, 1}, {0x4100, 0}});
    u32 status = 0;
    std::memcpy(&status, b.memory.data() + 0x30000c, 4);
    require(status == 0 && b.reg(PGRAPH + 0x100) == NVxx::graphics::intr_notify && b.reg(PGRAPH + 0x108) == 1 &&
                b.reg(PGRAPH + 0x704) == 0x20100,
            "NV20", "NOTIFY_WRITE_AND_AWAKEN writes the notifier and interrupts after the next method");
    require(b.reg(PGRAPH + 0x718) == 0x110000 && b.reg(PGRAPH + 0x158) == 0x4a, "NV20",
            "NOTIFY stays armed with its interrupt; CTX_SWITCH names the object");
    require(b.reg(PGRAPH + 0x718, 0x100000) && b.reg(PGRAPH + 0x718) == 0x100000 &&
                b.reg(PGRAPH + 0x100, NVxx::graphics::intr_notify) && b.reg(PGRAPH + 0x100) == 0,
            "NV20", "the driver disarms NOTIFY and acknowledges");
    submit(b, {{0x4104, 0}, {0x4100, 0}});
    require(b.reg(PGRAPH + 0x718) == 0 && b.reg(PGRAPH + 0x100) == 0, "NV20",
            "a plain NOTIFY_WRITE disarms itself without interrupting");
}

// The compressed formats decode as S3TC defines them: DXT1's four colours when colour0 > colour1 and
// otherwise its midpoint and transparent black, DXT2/3's explicit 4-bit alpha, DXT4/5's interpolated
// alpha, and levels sized in 4x4 blocks.
void s3tc_textures() {
    const auto pixel = [](const u8 *out, u32 i) {
        return u32(out[i * 4]) | u32(out[i * 4 + 1]) << 8 | u32(out[i * 4 + 2]) << 16 | u32(out[i * 4 + 3]) << 24;
    };
    u8 out[16 * 4];
    // Red and blue endpoints, texels 0-3 choosing colours 0-3.
    const u8 four[8]{0x00, 0xf8, 0x1f, 0x00, 0xe4, 0, 0, 0};
    require(NVxx::decode_texels(0x0c, false, 0, four, 4, 4, nullptr, 0, out), "S3TC", "DXT1 decodes");
    require(pixel(out, 0) == 0xff0000ffu && pixel(out, 1) == 0xffff0000u && pixel(out, 2) == 0xff5500aau &&
                pixel(out, 3) == 0xffaa0055u && pixel(out, 4) == 0xff0000ffu,
            "S3TC", "DXT1 four-colour block");
    const u8 three[8]{0x1f, 0x00, 0x00, 0xf8, 0xe4, 0, 0, 0};
    NVxx::decode_texels(0x0c, false, 0, three, 4, 4, nullptr, 0, out);
    require(pixel(out, 2) == 0xff800080u && pixel(out, 3) == 0u, "S3TC", "DXT1 midpoint and transparent black");
    // DXT3: texel 0 alpha F, texel 1 alpha 0; the colour block keeps four colours though colour0 < colour1.
    const u8 dxt3[16]{0x0f, 0, 0, 0, 0, 0, 0, 0, 0x1f, 0x00, 0x00, 0xf8, 0xe4, 0, 0, 0};
    NVxx::decode_texels(0x0e, false, 0, dxt3, 4, 4, nullptr, 0, out);
    require(pixel(out, 0) == 0xffff0000u && pixel(out, 1) == 0x000000ffu && pixel(out, 2) == 0x00aa0055u,
            "S3TC", "DXT3 explicit alpha beside a four-colour block");
    // DXT5: alpha 255 and 0, texels 0-2 choosing codes 0, 1 and 2 ((6*255 + 0)/7 = 219).
    const u8 dxt5[16]{0xff, 0x00, 0x88, 0, 0, 0, 0, 0, 0x00, 0xf8, 0x1f, 0x00, 0, 0, 0, 0};
    NVxx::decode_texels(0x0f, false, 0, dxt5, 4, 4, nullptr, 0, out);
    require((pixel(out, 0) >> 24) == 255 && (pixel(out, 1) >> 24) == 0 && (pixel(out, 2) >> 24) == 219,
            "S3TC", "DXT5 interpolated alpha");
    // A 2x2 level takes a whole block's top-left texels.
    u8 small[4 * 4];
    NVxx::decode_texels(0x0c, false, 0, four, 2, 2, nullptr, 0, small);
    require(pixel(small, 0) == 0xff0000ffu && pixel(small, 1) == 0xffff0000u && pixel(small, 2) == 0xff0000ffu,
            "S3TC", "a level smaller than a block");
    NVxx::graphics::tex_stage_t stage{};
    stage.format = 0x08820c2au; // DXT1, 256x256, two levels
    const NVxx::texture_layout layout = NVxx::layout_of(stage);
    require(layout.block == 8 && layout.level_bytes(0) == 64 * 64 * 8 && layout.level_bytes(1) == 32 * 32 * 8 &&
                layout.face_bytes == 64 * 64 * 8 + 32 * 32 * 8,
            "S3TC", "compressed levels are sized in blocks");
}

// The luminance and alpha formats: Y8 opaque, AY8 its byte as alpha too, A8 alpha over white, A8Y8 a
// word of luminance then alpha, swizzled (a 2x2 swizzle is row order) and linear at a pitch alike.
void luminance_textures() {
    const auto pixel = [](const u8 *out, u32 i) {
        return u32(out[i * 4]) | u32(out[i * 4 + 1]) << 8 | u32(out[i * 4 + 2]) << 16 | u32(out[i * 4 + 3]) << 24;
    };
    u8 out[4 * 4];
    const u8 bytes[4]{0x10, 0x20, 0x30, 0x40};
    require(NVxx::decode_texels(0x00, false, 0, bytes, 2, 2, nullptr, 0, out) && pixel(out, 0) == 0xff101010u &&
                pixel(out, 3) == 0xff404040u,
            "textures", "Y8 is opaque luminance");
    require(NVxx::decode_texels(0x01, false, 0, bytes, 2, 2, nullptr, 0, out) && pixel(out, 1) == 0x20202020u,
            "textures", "AY8 is luminance and alpha");
    require(NVxx::decode_texels(0x19, false, 0, bytes, 2, 2, nullptr, 0, out) && pixel(out, 2) == 0x30ffffffu,
            "textures", "A8 is alpha over white");
    const u8 words[8]{0x11, 0x80, 0x22, 0x00, 0x33, 0xff, 0x44, 0x7f};
    require(NVxx::decode_texels(0x1a, false, 0, words, 2, 2, nullptr, 0, out) && pixel(out, 0) == 0x80111111u &&
                pixel(out, 1) == 0x00222222u && pixel(out, 3) == 0x7f444444u,
            "textures", "A8Y8 is luminance, then alpha");
    const u8 rows[12]{0x11, 0x80, 0x22, 0x00, 0xee, 0xee, 0x33, 0xff, 0x44, 0x7f, 0xee, 0xee};
    require(NVxx::decode_texels(0x20, true, 6, rows, 2, 2, nullptr, 0, out) && pixel(out, 1) == 0x00222222u &&
                pixel(out, 2) == 0xff333333u,
            "textures", "linear A8Y8 rows at their pitch");
    NVxx::graphics::tex_stage_t stage{};
    stage.format = 0x06611a29u; // SZ_A8Y8, 64x64, one level
    require(NVxx::layout_of(stage).level_bytes(0) == 64 * 64 * 2, "textures", "A8Y8 takes two bytes a texel");
    const u8 wide[12]{0x00, 0x00, 0xff, 0xff, 0xee, 0xee, 0x80, 0x80, 0x7f, 0x00, 0xee, 0xee};
    require(NVxx::decode_texels(0x35, true, 6, wide, 2, 2, nullptr, 0, out) && pixel(out, 0) == 0xff000000u &&
                pixel(out, 1) == 0xffffffffu && pixel(out, 2) == 0xff808080u && pixel(out, 3) == 0xff000000u,
            "textures", "linear Y16 is opaque luminance, its word scaled to a byte");
    const u8 swizzled[8]{0x00, 0x10, 0x00, 0x20, 0x00, 0x30, 0x00, 0x40};
    require(NVxx::decode_texels(0x32, false, 0, swizzled, 2, 2, nullptr, 0, out) && pixel(out, 0) == 0xff101010u &&
                pixel(out, 3) == 0xff404040u,
            "textures", "swizzled Y16 decodes as well");
    // Where the device samples 16-bit images, Y16 keeps its words: linear rows at their pitch, swizzled in rows.
    u8 kept[32];
    require(NVxx::decode_words(1, true, 6, wide, 2, 2, kept) &&
                std::memcmp(kept, "\x00\x00\xff\xff\x80\x80\x7f\x00", 8) == 0,
            "textures", "linear Y16 keeps its words, rows at their pitch");
    u8 order[32];
    for (u32 m = 0; m < 16; ++m) order[m * 2] = static_cast<u8>(m), order[m * 2 + 1] = 0xa0;
    require(NVxx::decode_words(1, false, 0, order, 4, 4, kept) && kept[1 * 2] == 1 && kept[4 * 2] == 2 && kept[2 * 2] == 4 &&
                kept[15 * 2] == 15 && kept[15 * 2 + 1] == 0xa0,
            "textures", "swizzled Y16 keeps its words, in rows");
    require(NVxx::texture_words(0x36) == 2 && NVxx::texture_words(0x33) == 2 && NVxx::texture_words(0x06) == 0 &&
                NVxx::linear_format(0x36) && !NVxx::linear_format(0x33) && NVxx::texel_bytes(0x33) == 4 &&
                NVxx::decode_words(2, false, 0, order, 2, 2, kept) && kept[0] == 0 && kept[2] == 1 && kept[4] == 2 && kept[14] == 7,
            "textures", "YB16_YA16 keeps two words a texel");
    stage.format = 0x06613229u; // SZ_Y16, 64x64, one level
    require(NVxx::layout_of(stage).level_bytes(0) == 64 * 64 * 2, "textures", "Y16 takes two bytes a texel");
}

// The two-channel and bump formats: G8B8 (28h; Direct3D's V8U8) repeats blue in red and green in alpha,
// R8B8 (29h) red in alpha and blue in green; R6G5B5 (27h; L6V5U5) widens its unsigned luminance and
// its signed V and U to bytes, the signed ones two's complement. Each takes two bytes a texel.
void two_channel_textures() {
    const auto pixel = [](const u8 *out, u32 i) {
        return u32(out[i * 4]) | u32(out[i * 4 + 1]) << 8 | u32(out[i * 4 + 2]) << 16 | u32(out[i * 4 + 3]) << 24;
    };
    u8 out[4 * 4];
    const u8 words[8]{0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0};
    require(NVxx::decode_texels(0x28, false, 0, words, 2, 2, nullptr, 0, out) && pixel(out, 0) == 0x34123412u &&
                pixel(out, 3) == 0xf0def0deu,
            "textures", "G8B8 is blue in red and blue, green in green and alpha");
    require(NVxx::decode_texels(0x29, false, 0, words, 2, 2, nullptr, 0, out) && pixel(out, 1) == 0x78565678u,
            "textures", "R8B8 is red in red and alpha, blue in green and blue");
    // R6G5B5: luminance 63 (FFh), V -16 (80h), U +15 (7Fh); then luminance 0, V 0 (00h), U -1 (F7h).
    const u8 bump[8]{0x0f, 0xfe, 0x1f, 0x00, 0x00, 0x00, 0x00, 0x00};
    require(NVxx::decode_texels(0x27, false, 0, bump, 2, 2, nullptr, 0, out) && pixel(out, 0) == 0xff7f80ffu &&
                pixel(out, 1) == 0xfff80000u,
            "textures", "R6G5B5 is unsigned luminance, signed V and U");
    const u8 rows[12]{0x12, 0x34, 0x56, 0x78, 0xee, 0xee, 0x9a, 0xbc, 0xde, 0xf0, 0xee, 0xee};
    require(NVxx::decode_texels(0x17, true, 6, rows, 2, 2, nullptr, 0, out) && pixel(out, 2) == 0xbc9abc9au,
            "textures", "linear G8B8 rows at their pitch");
    NVxx::graphics::tex_stage_t stage{};
    stage.format = 0x06612829u; // SZ_G8B8, 64x64, one level
    require(NVxx::layout_of(stage).level_bytes(0) == 64 * 64 * 2, "textures", "G8B8 takes two bytes a texel");
}

// A cube map with a border of its own (BORDER_SOURCE, FORMAT bit 3, clear), as Oddworld: Stranger's Wrath lays out its
// 8x8 cubes of light: 1800h bytes, each face 16x16 with the texture's 8x8 four texels in.
void bordered_cube_maps() {
    NVxx::graphics::tex_stage_t stage{};
    stage.format = 0x03310725u; // SZ_X8R8G8B8 (07h), cube map, 8x8, one level
    NVxx::texture_layout layout = NVxx::layout_of(stage);
    require(layout.border && layout.width == 16 && layout.height == 16 && layout.inner_width == 8 &&
                layout.inner_height == 8 && layout.face_bytes * layout.faces == 0x1800,
            "textures", "a bordered cube map's faces are stored at twice their size");
    stage.format = 0x01110725u; // 2x2
    layout = NVxx::layout_of(stage);
    require(layout.width == 16 && layout.inner_width == 2, "textures", "a bordered face is stored in 16 texels a side at least");
    stage.format = 0x05530725u; // 32x32, three levels: 64x64, 32x32 and 16x16 are stored, the first read
    layout = NVxx::layout_of(stage);
    require(layout.levels == 1 && layout.face_bytes == (64 * 64 + 32 * 32 + 16 * 16) * 4, "textures",
            "a bordered cube map's faces lie past all its levels");
    stage.format = 0x0331072du; // the border's color from BORDER_COLOR
    layout = NVxx::layout_of(stage);
    require(!layout.border && layout.width == 8 && layout.face_bytes * layout.faces == 0x600, "textures",
            "a cube map without a border is stored at its size");
}

// A linear target inside a larger one's rows (rows_within): Need for Speed: Most Wanted's second half of the screen.
void targets_in_rows() {
    constexpr u32 argb = 0x128, pitch = 2560;
    const NVxx::target_rows screen{0x38a0000, pitch, argb, 640, 480}, half{0x3936000, pitch, argb, 640, 240};
    u32 x = 0, y = 0;
    require(NVxx::rows_within(half, screen, x, y) && x == 0 && y == 240, "targets", "the lower half of a screen lies at its 240th row");
    require(!NVxx::rows_within(screen, half, x, y) && !NVxx::rows_within(screen, screen, x, y), "targets",
            "a target lies in no smaller one's rows, nor its own");
    NVxx::target_rows part = half;
    part.offset += 320 * 4;
    require(!NVxx::rows_within(part, screen, x, y), "targets", "one reaching past the rows' end does not lie in them");
    part.width = 320;
    require(NVxx::rows_within(part, screen, x, y) && x == 320 && y == 240, "targets", "a narrower one does, at its column");
    part.offset += 2;
    require(!NVxx::rows_within(part, screen, x, y), "targets", "one between two pixels does not");
    part = half;
    part.height = 241;
    require(!NVxx::rows_within(part, screen, x, y), "targets", "one reaching below the last row does not");
    part = half;
    part.pitch = 1280;
    require(!NVxx::rows_within(part, screen, x, y), "targets", "one of another pitch does not");
    part = half;
    part.format = 0x103; // R5G6B5
    require(!NVxx::rows_within(part, screen, x, y), "targets", "one of another format does not");
}

// Volume textures (dimensionality 3): 2^BASE_SIZE_P slices, each level halving them too; texels
// swizzled across x, y and z, a z bit after each pair of x and y bits; compressed volumes keep each
// block position's four slices' blocks together.
void volume_textures() {
    NVxx::graphics::tex_stage_t stage{};
    stage.format = 0x22230631u; // SZ_A8R8G8B8 (06h), 4x4x4, three levels, dimensionality 3
    const NVxx::texture_layout layout = NVxx::layout_of(stage);
    require(layout.volume && layout.depth == 4 && layout.levels == 3 &&
                layout.face_bytes == (64 + 8 + 1) * 4,
            "textures", "a volume's levels hold their slices, halving each level");
    // A 2x2x2 Y8 volume: address bits x, y, z, so texel (x, y, z) is at x | y << 1 | z << 2.
    const u8 y8[8]{0, 1, 2, 3, 4, 5, 6, 7};
    u8 out[8 * 4];
    require(NVxx::decode_volume_texels(0x00, y8, 2, 2, 2, nullptr, 0, out) && out[0] == 0 && out[4] == 1 &&
                out[8] == 2 && out[16] == 4 && out[28] == 7,
            "textures", "a volume unswizzles x, y and z");
    // A 4x4x2 DXT1 volume: one block position, its two slices' blocks in turn. Slice 0's block is
    // all colour 0 (white), slice 1's all colour 0 (black).
    const u8 dxt[16]{0xff, 0xff, 0x00, 0x00, 0, 0, 0, 0, 0x00, 0x00, 0xff, 0xff, 0, 0, 0, 0};
    u8 blocks[4 * 4 * 2 * 4];
    require(NVxx::decode_volume_texels(0x0c, dxt, 4, 4, 2, nullptr, 0, blocks) && blocks[0] == 255 &&
                blocks[16 * 4] == 0,
            "textures", "a compressed volume keeps a block position's slices together");
}

// Floating-point depths: CONTROL0's Z_FORMAT, which the surface format keeps whichever is written last, and the
// clears Direct3D makes. Antz Extreme Racing clears its F24S8 buffer to e293e5h, 1e30 without its last seven bits.
void floating_depths(const NVxx::chip &model) {
    board b(model, 0x800000);
    b.gpu.pgraph.context_cache[0][0] = 0x97;
    constexpr u32 fixed = 0x128, floating = fixed | NVxx::graphics::float_zeta;
    b.gpu.pgraph_method(0, 0x0208, fixed);
    b.gpu.pgraph_method(0, 0x0290, 0x00011001);
    require(b.gpu.pgraph.surface.format == floating && b.gpu.pgraph.render_state.w_buffer &&
                b.gpu.pgraph.render_state.stencil_write_enable, model.name, "CONTROL0 makes the zeta buffer's depths floats");
    b.gpu.pgraph_method(0, 0x0208, fixed);
    require(b.gpu.pgraph.surface.format == floating && b.gpu.pgraph.surface.type == 1, model.name,
            "a surface format written after keeps them");
    b.gpu.pgraph_method(0, 0x0290, 0x00010001);
    require(b.gpu.pgraph.surface.format == fixed, model.name, "CONTROL0 makes them fixed point again");
    const auto near = [](f32 a, f32 expected) { return std::abs(a - expected) <= expected * 1e-6f; };
    require(NVxx::clear_depth(0x128, 0xffffff00) == 1.f && near(NVxx::clear_depth(0x128, 0x80000012), 8388608.f / 16777215.f) &&
                NVxx::clear_depth(0x113, 0xffff) == 1.f && NVxx::clear_depth(0x128, 0xff) == 0.f,
            model.name, "fixed-point clears");
    require(NVxx::clear_depth(0x168, 0xe293e500) == 1.f && NVxx::clear_depth(0x168, 0xffffff00) == 1.f &&
                NVxx::clear_depth(0x168, 0xe293e400) < 1.f && NVxx::clear_depth(0x168, 0xff) == 0.f &&
                near(NVxx::clear_depth(0x168, 0x7f000000), 1e-30f),
            model.name, "F24S8 clears: 1e30 and above, the float below it, 0 and 1");
    require(NVxx::clear_depth(0x153, 0xffff) == 1.f && NVxx::clear_depth(0x153, 0) == 0.f &&
                near(NVxx::clear_depth(0x153, 0x7000), 1.f / 511.9375f),
            model.name, "F16 clears: 511.9375, 0 and 1");
}

// Shadow maps: the depth formats (swizzled X8_Y24 2Ah and Y16 2Ch, linear X8_Y24 2Eh and Y16 30h, and
// each one's float format after it), which a stage compares against its R/Q in the format's units, 24 or
// 16 bits or float depths. Splinter Cell's shadow buffer is a linear X8_Y24 texture, four bytes a texel at
// its pitch; Backyard Wrestling's a linear float Y16 one.
void depth_textures() {
    require(NVxx::depth_texture_bits(0x2a) == 24 && NVxx::depth_texture_bits(0x2b) == 24 &&
                NVxx::depth_texture_bits(0x2c) == 16 && NVxx::depth_texture_bits(0x2d) == 16 &&
                NVxx::depth_texture_bits(0x2e) == 24 && NVxx::depth_texture_bits(0x2f) == 24 &&
                NVxx::depth_texture_bits(0x30) == 16 && NVxx::depth_texture_bits(0x31) == 16 &&
                !NVxx::depth_texture_bits(0x06),
            "textures", "the depth formats are shadow maps of 24 or 16 bits");
    require(NVxx::depth_texture_floating(0x2b) && NVxx::depth_texture_floating(0x2d) &&
                NVxx::depth_texture_floating(0x2f) && NVxx::depth_texture_floating(0x31) &&
                !NVxx::depth_texture_floating(0x2a) && !NVxx::depth_texture_floating(0x2e) &&
                !NVxx::depth_texture_floating(0x30),
            "textures", "the float depth formats are told from the fixed-point ones");
    NVxx::graphics::tex_stage_t stage{};
    stage.format = 0x00012e29u;     // LU_IMAGE_DEPTH_X8_Y24_FIXED
    stage.image_rect = 0x04000200u; // 1024x512
    stage.control1 = 0x10000000u;   // pitch 4096
    const NVxx::texture_layout layout = NVxx::layout_of(stage);
    require(layout.linear && layout.texel == 4 && layout.width == 1024 && layout.height == 512 &&
                layout.level_bytes(0) == 4096u * 512u,
            "textures", "a linear X8_Y24 depth texture is four bytes a texel at its pitch");
    stage.format = 0x00013129u;     // LU_IMAGE_DEPTH_Y16_FLOAT
    require(NVxx::layout_of(stage).texel == 2, "textures", "Y16 depth is two bytes a texel");
}

// COLOR_CLEAR_VALUE in each colour surface format: the 16-bit ones from its low half alone (an R5G6B5
// FFFFh is white, not the cyan its low bytes make as A8R8G8B8), the 8:8:8 ones with the alpha their
// format holds, opaque without one.
void clear_colours() {
    const auto clear = [](u32 format, u32 value, float r, float g, float b, float a) {
        float rgba[4];
        NVxx::clear_color_rgba(format, value, rgba);
        return rgba[0] == r && rgba[1] == g && rgba[2] == b && rgba[3] == a;
    };
    require(clear(3, 0xffff, 1, 1, 1, 1) && clear(3, 0xffff0000u, 0, 0, 0, 1), "clear", "R5G6B5 white, from 16 bits");
    require(clear(3, 0xf800, 1, 0, 0, 1) && clear(3, 0x07e0, 0, 1, 0, 1) && clear(3, 0x001f, 0, 0, 1, 1) &&
                clear(3, 0x0400, 0, 32.f / 63.f, 0, 1),
            "clear", "R5G6B5 has six bits of green");
    require(clear(1, 0x7c00, 1, 0, 0, 1) && clear(2, 0x83e0, 0, 1, 0, 1) && clear(1, 0x001f, 0, 0, 1, 1),
            "clear", "X1R5G5B5, its top bit no alpha");
    require(clear(8, 0x80ff0000u, 1, 0, 0, 128.f / 255.f) && clear(8, 0x0000ff00u, 0, 1, 0, 0),
            "clear", "A8R8G8B8 keeps its alpha");
    require(clear(6, 0xff0000ffu, 0, 0, 1, 1) && clear(7, 0x80000000u, 0, 0, 0, 0), "clear", "X1A7R8G8B8: seven bits");
    require(clear(4, 0x00123456u, float(0x12) / 255.f, float(0x34) / 255.f, float(0x56) / 255.f, 1) &&
                clear(5, 0, 0, 0, 0, 1),
            "clear", "X8R8G8B8 is opaque");
}

// B8 (9) and G8B8 (0Ah) targets: one byte a pixel, blue, and two, blue then green. The texture formats that read
// those bytes as channels of their own read the target's image through a view taking what memory gives them; any
// other format reads memory. A color mask or clear that writes none of the stored channels leaves the target alone.
void narrow_targets(const NVxx::chip &model) {
    require(NVxx::surface_bytes(9) == 1 && NVxx::surface_bytes(0x10a) == 2 && NVxx::surface_bytes(0x128) == 4 &&
                NVxx::surface_bytes(0x103) == 2 && !NVxx::surface_bytes(11),
            model.name, "B8 is one byte a pixel, G8B8 two");
    require(NVxx::texture_reads_target(0x00, 9) && NVxx::texture_reads_target(0x13, 9) &&
                !NVxx::texture_reads_target(0x06, 9) && !NVxx::texture_reads_target(0x0b, 9) &&
                !NVxx::texture_reads_target(0x28, 9),
            model.name, "Y8 reads a B8 target's image, other formats its memory");
    require(NVxx::texture_reads_target(0x28, 10) && NVxx::texture_reads_target(0x17, 10) &&
                !NVxx::texture_reads_target(0x05, 10) && !NVxx::texture_reads_target(0x02, 10) &&
                !NVxx::texture_reads_target(0x32, 10),
            model.name, "G8B8 reads a G8B8 target's image, the 16-bit color formats and Y16 its memory");
    require(NVxx::texture_reads_target(0x05, 3) && NVxx::texture_reads_target(0x1c, 1) &&
                !NVxx::texture_reads_target(0x28, 3) && NVxx::texture_reads_target(0x06, 8) &&
                !NVxx::texture_reads_target(0x2e, 8) && !NVxx::texture_reads_target(0x00, 8),
            model.name, "16- and 32-bit targets read as before");
    // Each view takes from the image (red and alpha past what the target stores, then green, blue) what memory decodes.
    for (const u32 surface : {9u, 10u})
        for (u32 color = 0; color < 0x42; ++color) {
            u8 channel_of[4];
            if (!NVxx::narrow_target_view(color, surface, channel_of)) continue;
            const u8 image[4]{0x11, static_cast<u8>(surface == 9 ? 0x99 : 0xc3), 0x5a, 0x77};
            const u8 memory[2]{0x5a, 0xc3};
            u8 out[4];
            const bool linear = NVxx::linear_format(color);
            require(NVxx::texel_bytes(color) == NVxx::surface_bytes(surface) &&
                        NVxx::decode_texels(color, linear, linear ? 2 : 0, memory, 1, 1, nullptr, 0, out),
                    model.name, "a format reading a B8 or G8B8 target's image takes its bytes");
            for (u32 c = 0; c < 4; ++c)
                require(out[c] == (channel_of[c] < 4 ? image[channel_of[c]] : 255), model.name,
                        "the view of a B8 or G8B8 target reads what memory does");
        }
    float rgba[4];
    NVxx::clear_color_rgba(9, 0x123456a5u, rgba);
    require(rgba[2] == 165.f / 255.f, model.name, "B8 clears blue to COLOR_CLEAR_VALUE bits 7:0");
    NVxx::clear_color_rgba(10, 0x1234c35au, rgba);
    require(rgba[1] == 195.f / 255.f && rgba[2] == 90.f / 255.f, model.name, "G8B8 clears green to bits 15:8");

    board b(model, 0x800000);
    b.instance32(0x600, 0x0000303d);
    b.instance32(0x604, 0x007fffff);
    b.instance32(0x608, 0x00100003);
    b.gpu.pgraph.context_cache[0][0] = 0x97;
    b.gpu.pgraph.context_dma[7] = 0x600;
    b.gpu.host.capture_render_commands = true;
    // A 64x64 pitch-linear target at 100000h, rows 256 bytes apart.
    const u64 begin = 0x100000, end = begin + 63 * 256 + 64;
    for (auto [method, parameter] : std::initializer_list<std::pair<u32, u32>>{
             {0x0210, 0x100000}, {0x020c, 256}, {0x0200, 64u << 16}, {0x0204, 64u << 16}, {0x0208, 0x109},
             {0x1720, 0x1000}, {0x1760, 2 | 3 << 4 | 12 << 8}})
        b.gpu.pgraph_method(0, method, parameter);
    const auto draws = [&](u32 mask) {
        b.gpu.host.render_commands.clear();
        b.gpu.pgraph_method(0, 0x0358, mask);
        b.gpu.pgraph_method(0, 0x17fc, 5);
        for (u32 index : {0u, 1u, 2u}) b.gpu.pgraph_method(0, 0x1808, index);
        b.gpu.pgraph_method(0, 0x17fc, 0);
        const auto *d = b.gpu.host.render_commands.size() == 1
                            ? std::get_if<NVxx::graphics::draw_capture_t>(&b.gpu.host.render_commands[0]) : nullptr;
        require(d != nullptr, model.name, "a draw into a B8 target recorded");
        return d && b.gpu.host.recorded_writes.touches(begin, end) && NVxx::writes_colour(b.gpu.host.render_commands[0]);
    };
    require(!draws(0x00010000) && b.gpu.pgraph.render_state.color_mask == 0, model.name,
            "a red-only draw leaves a B8 target's bytes alone");
    require(draws(0x01010101) && b.gpu.pgraph.render_state.color_mask == 0x01, model.name,
            "a draw writing blue writes a B8 target's bytes, under the blue mask alone");
    b.gpu.pgraph_method(0, 0x0208, 0x128);
    require(b.gpu.pgraph.render_state.color_mask == 0x01010101 && b.gpu.pgraph.color_mask_written == 0x01010101,
            model.name, "an A8R8G8B8 target takes the mask as written");
    b.gpu.pgraph_method(0, 0x0208, 0x10a);
    require(b.gpu.pgraph.render_state.color_mask == 0x0101, model.name, "G8B8 keeps blue and green");
    const auto clears = [&](u32 format, u32 flags) {
        b.gpu.host.render_commands.clear();
        b.gpu.pgraph_method(0, 0x0208, format);
        b.gpu.pgraph_method(0, 0x1d94, flags);
        const auto *c = b.gpu.host.render_commands.size() == 1
                            ? std::get_if<NVxx::graphics::clear_capture_t>(&b.gpu.host.render_commands[0]) : nullptr;
        require(c != nullptr, model.name, "a clear recorded");
        const u32 recorded = c ? c->surface_state.clear_flags : 0;
        return b.gpu.host.recorded_writes.touches(begin, end) ? recorded : recorded | 0x100;
    };
    require(clears(0x109, 0x13) == 0x103 && clears(0x109, 0x41) == 0xf1, model.name,
            "a B8 target's byte is cleared by blue alone, which clears it whole");
    require(clears(0x10a, 0x20) == 0x20 && clears(0x10a, 0x70) == 0xf0 && clears(0x10a, 0x80) == 0x100, model.name,
            "a G8B8 target's bytes are cleared by blue and green");
    require(clears(0x108, 0x10) == 0x10, model.name, "an A8R8G8B8 target's clear is as written");
}

// The Xbox's display buffer holds X8R8G8B8 words; what jsm_present hands a frontend, and the GUI's
// screenshot through scanout_rgba, is RGBA with red in the low byte, opaque, from the buffer the
// machine finished last, and black past the scan's width. The frame is the scanout's size, its rows
// the buffer's width apart (the largest picture's).
void xbox_present_rgba() {
    require(NVxx::scanout_rgba(0x00112233u) == 0xff332211u && NVxx::scanout_rgba(0x80ff0000u) == 0xff0000ffu,
            "present", "X8R8G8B8 to RGBA");
    physical_io_device device;
    device.init(HID_DISPLAY, true, true, false, true);
    const u32 shown[6]{0x00112233u, 0xffff0000u, 0xdeadbeefu, 0x0000ff00u, 0x800000ffu, 0xdeadbeefu};
    for (u32 n = 0; n < 2; ++n) {
        device.display.output[n] = std::calloc(6, 4);
        device.display.output_size[n] = 24;
    }
    std::memcpy(device.display.output[1], shown, sizeof shown); // drawing into 0, so 1 is the finished frame
    device.display.active_draw_buffer = 0;
    device.display.pixelometry.cols.max_visible = 3;
    device.display.pixelometry.rows.max_visible = 2;
    device.display.cur_output_width = device.display.cur_output_height = 2;
    u32 out[3 * 2], cols = 0, rows = 0;
    std::memset(out, 0xee, sizeof out);
    bool uv = false;
    jsm_present(nullptr, jsm::systems::XBOX, device, out, 0, 0, 3, 2, nullptr, cols, rows, uv);
    require(cols == 2 && rows == 2 && out[0] == 0xff332211u && out[1] == 0xff0000ffu && out[2] == 0 &&
                out[3] == 0xff00ff00u && out[4] == 0xffff0000u && out[5] == 0,
            "present", "the Xbox's frame reaches frontends as RGBA");
}

// The DAC's palette is the gamma ramp of a direct-colour scan: none until software loads it, none
// while it is the identity, 8-bit entries with BPC_8BITS, else 6-bit ones widened.
void display_ramp() {
    board b(NVxx::nv2a, 16u << 20);
    std::array<u8, 768> ramp{};
    const auto load = [&](u32 first, std::initializer_list<u8> bytes) {
        b.gpu.write(NVxx::regs::PRMDIO + 0x3c8, 1, first);
        for (u8 v : bytes) b.gpu.write(NVxx::regs::PRMDIO + 0x3c9, 1, v);
    };
    require(!b.gpu.display_ramp(ramp), "ramp", "nothing before software loads the palette");
    b.reg(NVxx::regs::PRAMDAC_GENERAL_CONTROL, 0x00100030);
    for (u32 n = 0; n < 256; ++n) load(n, {u8(n), u8(n), u8(n)});
    require(!b.gpu.display_ramp(ramp), "ramp", "an 8-bit identity palette is no ramp");
    load(64, {73, 74, 75});
    require(b.gpu.display_ramp(ramp) && ramp[64 * 3] == 73 && ramp[64 * 3 + 1] == 74 && ramp[64 * 3 + 2] == 75 &&
                ramp[65 * 3] == 65,
            "ramp", "each component through its own column");
    b.reg(NVxx::regs::PRAMDAC_GENERAL_CONTROL, 0x00000030);
    for (u32 n = 0; n < 256; ++n) load(n, {u8(n >> 2), u8(n >> 2), u8(n >> 2)});
    require(!b.gpu.display_ramp(ramp), "ramp", "a 6-bit identity palette is no ramp");
    load(0, {0x3f, 0x20, 0x01});
    require(b.gpu.display_ramp(ramp) && ramp[0] == 0xff && ramp[1] == 0x82 && ramp[2] == 0x04,
            "ramp", "6-bit entries widen to 8 bits");
}

// A draw reading the target it draws into is a blend where its output is the blender's function of the
// pixel it reads: Riddick's lights (colour = light x dst.a + dst.rgb, alpha = falloff x dst.a), and not
// where dst meets itself, flips sign, is tested or blends already.
void target_blends() {
    using NVxx::target_blend;
    NVxx::graphics::draw_capture_t light{};
    light.stages[3].format = 0x12u << 8;
    light.stages[3].control0 = 0x4003ffc0;
    light.stages[3].filter = 0x02062000;
    light.stage_program = 0x8c21;  // 2D, 2D, cube, 2D
    light.surface_state.format = 0x128;
    light.combiner_control = 3;
    light.color_icw = {0x8a490000, 0x04080000, 0x0c0d0000};
    light.color_ocw = {0x000120c0, 0x000100d0, 0x000000c0};
    light.alpha_icw = {0x1b181010};
    light.alpha_ocw = {0x000000c0};
    light.final0 = 0x0c1b000b;  // r0 x t3.a + t3
    light.final1 = 0x00001c00;  // alpha r0.a = t3.a x t0.a
    require(NVxx::target_blend_of(light, 3) == target_blend::dst_alpha, "blend", "Riddick's lights");
    require(NVxx::target_blend_of(light, 2) == target_blend::none, "blend", "only a 2D stage reads the pixel");
    auto changed = [&](auto change) { auto d = light; change(d); return NVxx::target_blend_of(d, 3); };
    require(changed([](auto &d) { d.rs.blend_enable = 1; }) == target_blend::none, "blend", "a draw that blends already");
    require(changed([](auto &d) { d.rs.alpha_test_enable = 1; }) == target_blend::none, "blend",
            "an alpha test of an alpha made of dst");
    require(changed([](auto &d) { d.final0 = 0x0b0b0000; }) == target_blend::none, "blend", "dst x dst");
    require(changed([](auto &d) { d.final0 = 0x0c1b002b; }) == target_blend::none, "blend", "1 - dst (a negative factor)");
    require(changed([](auto &d) { d.final1 = 0x00000b00; }) == target_blend::none, "blend", "dst's blue as alpha");
    require(changed([](auto &d) { d.stages[3].format = 0x1eu << 8; }) == target_blend::none, "blend",
            "X8R8G8B8 reads no alpha");
    require(changed([](auto &d) { d.color_ocw[2] = 0x00004c00; }) == target_blend::none, "blend",
            "a mux chosen by an r0 alpha made of dst");
    // v0 + dst: a constant term and no dst.a one.
    require(changed([](auto &d) { d.final0 = 0x0000040b; d.final1 = 0x00001400; }) == target_blend::one, "blend",
            "a constant plus dst");
    // r0 x dst.a + v0 + dst: both a constant and a dst.a term.
    require(changed([](auto &d) { d.final0 = 0x0c1b040b; }) == target_blend::none, "blend", "constant, dst.a and dst");
    // A shader reading the pixel itself takes any draw whose stage reads the target's words as they are.
    auto reads = [&](auto change) { auto d = light; change(d); return NVxx::reads_target_pixel(d, 3); };
    require(reads([](auto &) {}) && reads([](auto &d) { d.rs.blend_enable = 1; d.final0 = 0x0b0b0000; }), "pixel",
            "the pixel whatever the combiners and the blender do with it");
    require(!NVxx::reads_target_pixel(light, 2), "pixel", "only a 2D stage reads the pixel");
    require(!reads([](auto &d) { d.stages[3].format = 0x1eu << 8; }), "pixel", "X8R8G8B8 reads no alpha");
    require(!reads([](auto &d) { d.surface_state.format = 0x123; }), "pixel", "an R5G6B5 target");
    require(!reads([](auto &d) { d.stages[3].filter |= 0x10000000; }), "pixel", "a signed channel");
}

// A tile region with Z compression (ZCOMP bit 31), where a clear of a zeta buffer only marks its
// tiles: Chaos Theory's, whose memory its loading screens read as a texture after clearing it.
void zeta_compression() {
    board b(NVxx::nv2a, 64u << 20);
    const u32 tile1 = NVxx::regs::PFB + 0x250, zcomp1 = NVxx::regs::PFB + 0x304;
    b.reg(tile1, 0x03514003);
    b.reg(tile1 + 4, 0x0363ffff);
    b.reg(tile1 + 8, 0x00000a00);
    require(!b.gpu.pfb.tiles.compressed(0x03514000), "tiles", "a region without compression");
    b.reg(zcomp1, 0x84000000);
    require(b.gpu.pfb.tiles.compressed(0x03514000) && b.gpu.pfb.tiles.compressed(0x0363ffff), "tiles",
            "a compressed region, base to limit");
    require(!b.gpu.pfb.tiles.compressed(0x03640000) && !b.gpu.pfb.tiles.compressed(0x03513ffc), "tiles",
            "outside the region");
    b.reg(tile1, 0x03514002);
    require(!b.gpu.pfb.tiles.compressed(0x03514000), "tiles", "a region not valid");
}

// The video overlay: a bank submitted through BUFFER is taken at the next vertical blank (its bit
// clears, its interrupt raises); under STOP the display ends and a bank submitted is dropped, its bit
// clearing without an interrupt (Prince of Persia: The Two Thrones waits for it after its intro).
void overlay_stop() {
    NVxx::video_overlay overlay;
    const u32 bank0[12] = {0, 0x07ffffff, 0x1000, 0x1000, 0x0372b000, 0x01e00280, 0, 0x00100000, 0x00100000, 0,
                           0x01e00280, 0x00010500};
    for (u32 n = 0; n < 12; ++n) require(overlay.write(0x900 + n * 8, 4, bank0[n]), "pvideo", "bank 0's fields");
    require(overlay.write(0x140, 4, 0x11) && overlay.write(0x700, 4, 1), "pvideo", "submitting bank 0");
    overlay.vblank();
    require(overlay.shown == 0 && overlay.submitted == 0 && overlay.pending == 1, "pvideo", "bank 0 taken at the blank");
    require(overlay.write(0x100, 4, 1) && overlay.pending == 0, "pvideo", "its interrupt acknowledged");
    require(overlay.write(0x704, 4, 1) && overlay.write(0x700, 4, 1), "pvideo", "STOP, then bank 0 again");
    overlay.vblank();
    require(overlay.shown == -1 && overlay.submitted == 0 && overlay.pending == 0, "pvideo",
            "STOP ends the display and drops the bank without an interrupt");
}

void kept_ring_paths() {
    constexpr u32 none = NVxx::kept_ring::none;
    {
        NVxx::kept_ring ring(1024);
        bool placed = true;
        for (u64 id = 1; id <= 8; ++id) placed &= ring.place(id, 128, 1, 1) == (id - 1) * 128;
        require(placed && ring.head_offset() == 1024, "kept ring", "eight 128-byte blocks fill a 1024-byte ring in order");
        const u32 ninth = ring.place(9, 128, 2, 1), tenth = ring.place(10, 128, 2, 1);
        require(ninth == 0 && tenth == 128 && !ring.holds(1) && !ring.holds(2) && !ring.holds(3) && ring.holds(4),
                "kept ring", "a wrap evicts past the room it needs: the head never lands on the oldest kept block");
        require(ring.hit(4, 2) == 384, "kept ring", "a block the wrap did not reach stays where it was");
    }
    {
        NVxx::kept_ring ring(1024);
        for (u64 id = 1; id <= 8; ++id) (void)ring.place(id, 128, 5, 6);
        require(ring.place(9, 128, 5, 6) == none && ring.hit(1, 5) == 0, "kept ring",
                "with every kept block still in use, a new block is refused and the kept ones stay");
        require(ring.place(9, 128, 11, 6) == 0, "kept ring", "once the batches that used them are done, they make room");
    }
    {
        NVxx::kept_ring ring(1024);
        for (u64 id = 1; id <= 7; ++id) (void)ring.place(id, 128, 1, 1);
        require(ring.hit(1, 2) == 0 && ring.overrun_soon(0) && !ring.overrun_soon(768), "kept ring",
                "a hit still serves a block the head is about to overrun, and says so");
        require(ring.place(1, 128, 2, 1) == 896 && ring.hit(1, 2) == 896, "kept ring", "placed again, it is found at the head");
        require(ring.place(8, 128, 10, 1) == 0 && ring.hit(1, 10) == 896, "kept ring",
                "evicting the block's old copy keeps its new place");
    }
    {
        NVxx::kept_ring ring(1024);
        (void)ring.place(1, 128, 1, 1);
        (void)ring.place(2, 128, 1, 1);
        bool stays = true;
        for (u64 batch = 2; batch < 40; ++batch)
            stays &= ring.hit(1, batch) == 0 && ring.hit(2, batch) == 128 && !ring.overrun_soon(0);
        require(stays, "kept ring", "blocks far from the head are reused in place batch after batch");
    }
}

#if EMUSYNE_TEST_ENV
// Unmodelled-method reports (once per method) while a test sends every method on purpose.
struct quiet_stderr {
    int saved;
    quiet_stderr() {
        std::fflush(stderr);
#if defined(_WIN32)
        saved = _dup(2);
        const int none = _open("NUL", _O_WRONLY);
        _dup2(none, 2);
        _close(none);
#else
        saved = dup(2);
        const int none = open("/dev/null", O_WRONLY);
        dup2(none, 2);
        close(none);
#endif
    }
    ~quiet_stderr() {
        std::fflush(stderr);
#if defined(_WIN32)
        _dup2(saved, 2);
        _close(saved);
#else
        dup2(saved, 2);
        close(saved);
#endif
    }
};

// Runs of state words: a passage's words after its first go to their handlers in a burst (puller_burst_state). The
// burst verify mode, on in main, takes each run again word by word from the state it started on and aborts on a
// difference; a second board, observing its methods, takes every word on the one-word path, and the two must end
// alike. Every method a burst may take goes inside runs, with 0, all ones and 1.0f. The stops a burst's words can
// reach land mid-run with words after them: a method the burst leaves, one with no owner yet, and CLEAR_SURFACE's
// recorded write. No burst word raises the others: an interrupt (only the channel's methods, 2D objects and a
// channel not loaded do), a context request (a USER write), NOTIFY (method 104h), a 2D upload (2D objects), the
// renderer's hold (on the 3D object only with a NOTIFY pending), a handler declining (each takes or leaves a method
// by the method alone).
void burst_state_runs(const NVxx::chip &model) {
    const char *chip = model.name;
    const auto open_pair = [&](board &a, board &r, bool record) {
        r.gpu.observe_methods([](void *, u32, u32, u32, bool) {});
        for (board *b : {&a, &r}) {
            open_channel(*b, 0);
            b->instance32(push_object + 4, 0x000fffff); // 1 MiB of pushbuffer
            submit(*b, {{0x0120, 0}});
            b->gpu.pgraph.context_cache[0][0] = 0x97; // a 3D object on subchannel 0
            b->gpu.host.capture_render_commands = record;
        }
    };
    const auto push = [&](board &a, board &r, const std::vector<u32> &words) {
        for (board *b : {&a, &r}) {
            u32 put = b->gpu.pfifo.cache.dma_put;
            for (u32 word : words) {
                b->ram32(pushbuffer + put, word);
                put += 4;
            }
            require(b->reg(PFIFO + 0x1240, put), chip, "DMA_PUT accepted");
            b->gpu.pfifo_pull();
            require(b->gpu.pfifo.cache.dma_get == put, chip, "pushbuffer drained");
        }
    };
    // An incrementing passage on subchannel 0.
    const auto passage = [](std::vector<u32> &out, u32 method, u32 count, auto &&value) {
        out.push_back((count << 18) | method);
        for (u32 i = 0; i < count; ++i) out.push_back(value(method + 4 * i));
    };
    const auto same = [&](board &a, board &r, const char *what) {
        u64 detail = 0;
        const char *where = NVxx::core::state_difference(a.gpu, r.gpu, detail);
        if (where) std::fprintf(stderr, "nvxx core (%s): %s: %s (%llxh)\n", chip, what, where,
                                static_cast<unsigned long long>(detail));
        require(!where, chip, what);
    };
    const auto may_take = [](u32 method) { return NVxx::core::burst_may_take(method); };
    {
        board a(model, 16u << 20), r(model, 16u << 20);
        open_pair(a, r, false);
        // On the pull job a burst asks pull_job_takes for its first word only: every method a burst may take, the job
        // must take, on the loaded channel's 3D object with nothing pending.
        for (u32 method = 0; method < 0x2000; method += 4)
            for (u32 value : {0u, ~0u})
                if (may_take(method) && !a.gpu.pull_job_takes(0, method, value, false)) {
                    std::fprintf(stderr, "nvxx core (%s): the pull job refuses %04xh (%08xh), which a burst takes\n", chip,
                                 method, value);
                    require(false, chip, "the pull job takes every method a burst may take");
                }
        // A method with no owner yet in mid-run: the burst takes 304h, stops before 308h, which the one-word path
        // takes (and learns its owner), and a new burst takes 30Ch and 310h.
        for (u32 method : {0x0304u, 0x030cu, 0x0310u}) {
            std::vector<u32> words;
            passage(words, method, 1, [](u32) { return 0u; });
            push(a, r, words);
        }
        auto before = a.gpu.burst_verify_counts_now();
        std::vector<u32> words;
        passage(words, 0x0300, 5, [](u32) { return 1u; });
        push(a, r, words);
        auto after = a.gpu.burst_verify_counts_now();
        require(after.stops[6] == before.stops[6] + 1 && after.words == before.words + 3 && after.runs == before.runs + 2,
                chip, "a burst stops before a method with no owner yet, and the next takes the words after it");
        same(a, r, "a method with no owner yet in mid-run");
        // Every method a burst may take, owners learned one word at a time, then in runs of state words.
        {
            quiet_stderr quiet;
            for (u32 method = 0x0200; method < 0x2000; method += 4) {
                if (!may_take(method)) continue;
                words.clear();
                passage(words, method, 1, [](u32) { return 0u; });
                push(a, r, words);
            }
        }
        // A burst starts on a passage's second word with two or more left. 0200h follows 01FCh, 17D4h follows GET_REPORT
        // (17D0h), 1820h follows 1818h and 181Ch, and 1D74h follows the semaphore's release (1D70h), all of which the
        // burst leaves. The report (type 1) and the release go to no DMA object, so neither writes. 17CCh only begins a
        // passage here; CLEAR_SURFACE (1D94h) is below.
        const std::array<std::pair<u32, u32>, 5> spans{{{0x01fc, 0x17c4}, {0x17d0, 0x17f8}, {0x1818, 0x1d68},
                                                        {0x1d70, 0x1d90}, {0x1d94, 0x1ffc}}};
        before = a.gpu.burst_verify_counts_now();
        for (u32 value : {0u, ~0u, 0x3f800000u}) {
            words.clear();
            for (auto [first, last] : spans)
                passage(words, first, (last - first) / 4 + 1,
                        [&](u32 method) { return method == 0x17d0 ? 0x01000000u : method == 0x1d70 ? 0u : value; });
            push(a, r, words);
            same(a, r, "every method a burst may take, in runs");
        }
        after = a.gpu.burst_verify_counts_now();
        u32 missing = 0;
        for (u32 method = 0x0200; method < 0x2000; method += 4) {
            if (!may_take(method) || method == 0x17cc || method == 0x1d94) continue;
            if (after.method_words[method >> 2] - before.method_words[method >> 2] < 3) {
                std::fprintf(stderr, "nvxx core (%s): method %04xh was not verified in a run with each value\n", chip, method);
                ++missing;
            }
        }
        require(!missing, chip, "every method a burst may take is verified in runs");
        // A method the burst leaves in mid-run: it takes 17F4h and 17F8h, stops before BEGIN_END, the one-word path
        // takes BEGIN_END and the index, array and inline words to 181Ch, and a new burst takes 1820h to 1828h.
        before = a.gpu.burst_verify_counts_now();
        words.clear();
        passage(words, 0x17f0, 15, [](u32) { return 0u; });
        push(a, r, words);
        after = a.gpu.burst_verify_counts_now();
        require(after.stops[5] == before.stops[5] + 1 && after.words == before.words + 5 && after.runs == before.runs + 2,
                chip, "a burst stops before a method it leaves, and the next takes the words after them");
        same(a, r, "a method the burst leaves in mid-run");
    }
    {
        // CLEAR_SURFACE in mid-run, recorded: the first clear of the surface adds its bytes to the recorded writes and
        // ends the burst; the second, over the same bytes, does not. The recording is the result: both boards record
        // the same clears.
        board a(model, 16u << 20), r(model, 16u << 20);
        open_pair(a, r, false);
        std::vector<u32> words;
        // Owners first, one word at a time and unrecorded; then an A8R8G8B8 surface 64 pixels square, colour and zeta
        // through a DMA object over 1-9 MiB.
        for (u32 method = 0x0200; method <= 0x0214; method += 4) {
            words.clear();
            passage(words, method, 1, [](u32) { return 0u; });
            push(a, r, words);
        }
        for (u32 method = 0x1d8c; method <= 0x1d9c; method += 4) {
            words.clear();
            passage(words, method, 1, [](u32) { return 0u; });
            push(a, r, words);
        }
        for (board *b : {&a, &r}) {
            b->instance32(0x600, 0x0000303d);
            b->instance32(0x604, 0x007fffff);
            b->instance32(0x608, 0x00100003);
            b->gpu.pgraph.context_dma[4] = b->gpu.pgraph.context_dma[5] = 0x600;
            b->gpu.host.capture_render_commands = true;
        }
        const std::array<u32, 6> surface{64u << 16, 64u << 16, 0x128, (256u << 16) | 256, 0x400000, 0x500000};
        words.clear();
        passage(words, 0x0200, 6, [&](u32 method) { return surface[(method - 0x0200) / 4]; });
        push(a, r, words);
        const auto before = a.gpu.burst_verify_counts_now();
        const u64 generation = a.gpu.host.pending_generation;
        for (u32 colour : {0xff00ff00u, 0xff0000ffu}) {
            const std::array<u32, 5> clear{0, colour, 0xf0, 0x003f0000, 0x003f0000};
            words.clear();
            passage(words, 0x1d8c, 5, [&](u32 method) { return clear[(method - 0x1d8c) / 4]; });
            push(a, r, words);
        }
        const auto after = a.gpu.burst_verify_counts_now();
        require(a.gpu.host.pending_generation > generation && a.gpu.host.pending_generation == r.gpu.host.pending_generation,
                chip, "the first clear records the surface's bytes");
        require(after.unreplayed == before.unreplayed + 2 && after.runs == before.runs + 1 && after.words == before.words + 2,
                chip, "a burst ends after the clear that records, and the next takes the words after it");
        same(a, r, "CLEAR_SURFACE in mid-run");
        const auto &ac = a.gpu.host.render_commands, &rc = r.gpu.host.render_commands;
        bool alike = ac.size() == rc.size() && ac.size() == 2;
        for (size_t i = 0; alike && i < ac.size(); ++i) {
            const auto *x = std::get_if<NVxx::graphics::clear_capture_t>(&ac[i]);
            const auto *y = std::get_if<NVxx::graphics::clear_capture_t>(&rc[i]);
            alike = x && y && !std::memcmp(&x->surface_state, &y->surface_state, sizeof x->surface_state);
        }
        require(alike, chip, "both boards record the same two clears");
    }
}
#endif

} // namespace

int main() {
#if EMUSYNE_TEST_ENV
    // The burst verify mode judges every run of state words these checks send (burst_state_runs).
#if defined(_WIN32)
    _putenv("XBOX_TEST_BURST_VERIFY=1");
#else
    setenv("XBOX_TEST_BURST_VERIFY", "1", 1);
#endif
#endif
    kept_ring_paths();
    display_ramp();
    target_blends();
    zeta_compression();
    overlay_stop();
    s3tc_textures();
    luminance_textures();
    two_channel_textures();
    targets_in_rows();
    bordered_cube_maps();
    volume_textures();
    depth_textures();
    floating_depths(NVxx::nv2a);
    floating_depths(NVxx::nv20(0x00016183));
    clear_colours();
    narrow_targets(NVxx::nv2a);
    narrow_targets(NVxx::nv20(0x00016183));
    xbox_present_rgba();
    object_context();
    fixed_function();
    kelvin_semaphore(NVxx::nv20(0x00016183));
    visibility_reports(NVxx::nv2a);
    completions_keep_their_destination(NVxx::nv2a);
    visibility_reports(NVxx::nv20(0x00016183));
    raster_state(NVxx::nv2a);
    raster_state(NVxx::nv20(0x00016183));
    surface_offsets(NVxx::nv2a);
    surface_offsets(NVxx::nv20(0x00016183));
    indexed_records(NVxx::nv2a);
    indexed_records(NVxx::nv20(0x00016183));
    joined_draws(NVxx::nv2a);
    joined_draws(NVxx::nv20(0x00016183));
    mixed_primitives(NVxx::nv2a);
    mixed_primitives(NVxx::nv20(0x00016183));
    flip_counters(NVxx::nv20(0x00016183));
    flip_counters(NVxx::nv2a);
    commands_in_time(NVxx::nv20(0x00016183));
    commands_in_time(NVxx::nv2a);
    interrupt_hold(NVxx::nv20(0x00016183));
    interrupt_hold(NVxx::nv2a);
    legacy_attributes(NVxx::nv2a);
    legacy_attributes(NVxx::nv20(0x00016183));
    vertex_state_program();
    fixed_function_context_rows();
    clamped_reciprocal();
    render_flush(NVxx::nv2a);
    render_flush(NVxx::nv20(0x00016183));
    texture_snapshots(NVxx::nv2a);
    texture_kept_at_record(NVxx::nv2a);
    identity_and_clocks();
    set_object(NVxx::nv2a, 0x201);
    set_object(NVxx::nv20(0x00016183), 0x011);
    channel_hash();
    channel_bindings();
    driver_context_switch();
    cache1_switch_waits();
    reference_counter(NVxx::nv2a);
    reference_counter(NVxx::nv20(0x00016183));
    dma_objects(NVxx::nv2a);
    dma_objects(NVxx::nv20(0x00016183));
    dma_cache(NVxx::nv2a);
    dma_cache(NVxx::nv20(0x00016183));
    blended_blits(NVxx::nv2a);
    graphics_2d(NVxx::nv2a);
    graphics_2d(NVxx::nv20(0x00016183));
    renderer_blits(NVxx::nv2a);
    renderer_blits(NVxx::nv20(0x00016183));
#if EMUSYNE_TEST_ENV
    burst_state_runs(NVxx::nv2a);
    burst_state_runs(NVxx::nv20(0x00016183));
#endif
    std::puts("nvxx core: all checks passed");
    return 0;
}

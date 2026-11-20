#pragma once
#include "helpers/int.h"

#include <array>
#include <unordered_map>
#include <vector>

namespace NVxx {
// The NV4-era 2D engine. Context objects: surfaces, clip, pattern, ROP, beta. Drawing objects
// patched to them: blit, GDI, IFC. Plus M2MF. Drawing reads the context objects its methods
// 184h-1FCh point at, as PFIFO resolved them through RAMHT.
struct object_2d {
    u32 cls{};
    std::array<u32, 0x800> method{};
    // NOTIFY: a notifier write for the end of the next method on the object.
    bool notify_pending{};
    u32 notify_type{};
    // A pixel upload, IFC colour data, GDI bitmaps: the hardware draws each pixel as it arrives.
    u32 upload_kind{}, taken{}, pixel_bytes{}, row_done{};
    std::vector<u32> row;
    std::vector<u8> row_drawn;
    // IIFC: the colour table its indices select.
    std::vector<u32> palette;
};
struct graphics_2d {
    std::unordered_map<u32, object_2d> objects;
    u32 pending{};
};
// The NV4-NV20 2D and memory classes; everything else, Kelvin, Celsius, is 3D.
inline constexpr std::array<u64, 4> classes_2d = [] {
    std::array<u64, 4> bits{};
    for (const u32 cls : {0x012u, 0x017u, 0x018u, 0x019u, 0x039u, 0x042u, 0x043u, 0x044u, 0x04au, 0x052u,
                          0x057u, 0x05cu, 0x05du, 0x05eu, 0x05fu, 0x060u, 0x061u, 0x062u, 0x063u, 0x064u,
                          0x065u, 0x066u, 0x072u, 0x076u, 0x077u, 0x07bu, 0x089u, 0x08au, 0x09eu, 0x09fu})
        bits[cls >> 6] |= static_cast<u64>(1) << (cls & 63);
    return bits;
}();
constexpr bool is_2d_class(u32 cls) {
    return cls < 0x100 && ((classes_2d[cls >> 6] >> (cls & 63)) & 1);
}
}

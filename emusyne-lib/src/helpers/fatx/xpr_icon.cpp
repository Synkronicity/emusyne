#include <algorithm>

#include "emusyne_build_config.h"
#if EMUSYNE_HAS_CORE(xbox) || EMUSYNE_HAS_CORE(pc)
#include "component/gpu/nvxx/texture/texture_format.h"
#define XPR_ICON_DECODER 1
#endif

#include "xpr_icon.h"

namespace xbox_saves {

#if defined(XPR_ICON_DECODER)
namespace {

constexpr u32 resource_offset = 12;
constexpr u32 resource_bytes = 20;
constexpr u32 type_texture = 4;
constexpr u32 max_side = 1024;

u32 le32(const u8 *p) { return static_cast<u32>(p[0]) | static_cast<u32>(p[1]) << 8 | static_cast<u32>(p[2]) << 16 | static_cast<u32>(p[3]) << 24; }

} // namespace

bool decode_xpr_icon(std::span<const u8> file, icon &out) {
    out = {};
    if (file.size() < resource_offset + resource_bytes || file[0] != 'X' || file[1] != 'P' || file[2] != 'R' ||
        file[3] != '0')
        return false;
    const u64 total = std::min<u64>(le32(&file[4]), file.size());
    const u64 header = le32(&file[8]);
    if (header < resource_offset + resource_bytes || header > total) return false;
    const u8 *resource = &file[resource_offset];
    const u32 common = le32(resource), data = le32(resource + 4), format = le32(resource + 12),
              size = le32(resource + 16);
    if (((common >> 16) & 7) != type_texture) return false;
    const u32 color = (format >> 8) & 0xFF;
    const bool linear = NVxx::linear_format(color);
    const u32 block = NVxx::block_bytes(color), texel = NVxx::texel_bytes(color);
    u32 width = 1u << ((format >> 20) & 15), height = 1u << ((format >> 24) & 15);
    u64 pitch = static_cast<u64>(width) * texel;
    if (size) {
        width = (size & 0xFFF) + 1;
        height = ((size >> 12) & 0xFFF) + 1;
        pitch = static_cast<u64>((size >> 24) + 1) * 64;
    }
    if (width > max_side || height > max_side || (size != 0) != linear) return false;
    u64 need;
    if (block) {
        if (width % 4 || height % 4) return false;
        need = static_cast<u64>(width / 4) * (height / 4) * block;
    } else if (linear) {
        if (pitch < static_cast<u64>(width) * texel) return false;
        need = pitch * height;
    } else
        need = static_cast<u64>(width) * height * texel;
    const u64 start = header + data;
    if (start > total || need > total - start) return false;
    out.rgba.resize(static_cast<size_t>(width) * height * 4);
    if (!NVxx::decode_texels(color, linear, static_cast<u32>(pitch), &file[start], width, height, nullptr, 0,
                             out.rgba.data())) {
        out = {};
        return false;
    }
    out.width = width;
    out.height = height;
    return true;
}
#else
bool decode_xpr_icon(std::span<const u8>, icon &out) {
    out = {};
    return false;
}
#endif

} // namespace xbox_saves

#undef XPR_ICON_DECODER

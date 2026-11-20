#pragma once
#include <span>
#include <vector>

#include "helpers/int.h"

// A game's and a save's icon: TitleImage.xbx and SaveImage.xbx are XPR0 packed resources. The file starts
// "XPR0", its total size and its header size (where the resources' data begins); the header holds the
// texture's resource: Common (the resource type in bits 18:16, 4 a texture), Data (its texels' offset from
// the header's end), Lock, Format and Size. Format is laid out as NV097 SET_TEXTURE_FORMAT: color format
// in bits 15:8, mip levels in 19:16, log2 width in 23:20, log2 height in 27:24. A Size of zero means a
// swizzled or compressed texture of the format's sizes; otherwise a linear one, width - 1 in bits 11:0,
// height - 1 in 23:12 and its pitch in 64-byte units, less one, in 31:24. Icons are 64x64 or 128x128 DXT1.
namespace xbox_saves {

struct icon {
    u32 width{};
    u32 height{};
    std::vector<u8> rgba;
    [[nodiscard]] bool valid() const { return width && height && rgba.size() == static_cast<size_t>(width) * height * 4; }
};

[[nodiscard]] bool decode_xpr_icon(std::span<const u8> file, icon &out);

} // namespace xbox_saves

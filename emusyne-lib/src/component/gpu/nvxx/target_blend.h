#pragma once
#include "helpers/int.h"
#include "pgraph.h"

namespace NVxx {

// A draw whose texture stage reads the render target it draws into: the card's texture unit
// reads the pixel from memory as the draw before left it.
enum class target_blend : u8 { none, dst_alpha, one, pixel };
target_blend target_blend_of(const graphics::draw_capture_t &draw, u32 stage);
bool reads_target_pixel(const graphics::draw_capture_t &draw, u32 stage);

} // namespace NVxx

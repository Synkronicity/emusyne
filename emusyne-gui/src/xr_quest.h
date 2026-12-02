#pragma once

#include "helpers/int.h"
#include "build.h"

#if defined(EMUSYNE_XR)
#include <string>
#include <vector>
#include <vulkan/vulkan.h>

struct vk_context;

namespace xr {

// One eye's image: in VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL as it comes and as it goes back.
struct eye_target {
    VkImage image{};
    VkImageView view{};
};

struct pointer_state {
    bool valid{};
    f32 x{}, y{};
    bool trigger{};
};

bool start(vk_context &vk, f32 refresh_hz);
bool begin(vk_context &vk, u32 width, u32 height, VkFormat &format, u32 &images);
bool poll();
bool running();
bool frame_begin(pointer_state &pointer, bool &draw);
void update_pad(bool pointer_over_ui);
bool acquire(eye_target eyes[2]);
void frame_end(bool drawn);
void set_screen(f32 distance, f32 width);
void stop();

bool on_headset();
bool open_headset_activity(const std::vector<std::string> &args);

} // namespace xr
#endif

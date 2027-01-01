constexpr VkFormat TARGET_FORMAT = VK_FORMAT_R8G8B8A8_UNORM;
// 2:10:10:10 unsigned normalised targets (format 2): the host's own 10:10:10:2, whose word is the
// Xenos's (red bits 0-9, green 10-19, blue 20-29, alpha 30-31). Every Vulkan device renders and
// blends into it, at 32 bits a pixel, rounding as the chip does.
constexpr VkFormat PACKED10_FORMAT = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
// xenos_ops.glsl's constants block: alu[512] vec4, fetch[192], vertex_base[96], texture_binding[32],
// the alpha test and its reference, the guards met (the vertex shader's, the pixel shader's), the
// window offset the positions were moved by, the primitive's kind (xenos.frag's generated parameters),
// each colour target's scale (std430: a float array straight after the primitive's word).
constexpr u32 ALU_BYTES = 512 * 16, FETCH_AT = ALU_BYTES, VERTEX_BASE_AT = FETCH_AT + 192 * 4,
              TEXTURE_BINDING_AT = VERTEX_BASE_AT + 96 * 4, ALPHA_AT = TEXTURE_BINDING_AT + 32 * 4, GUARDS_AT = ALPHA_AT + 8,
              WINDOW_AT = ALPHA_AT + 16, PRIMITIVE_AT = ALPHA_AT + 24, COLOR_SCALE_AT = ALPHA_AT + 28, LOOPS_AT = ALPHA_AT + 44, CLAMP_AT = LOOPS_AT + 32 * 4, GUARDS_HI_AT = CLAMP_AT + 4, FETCH_FAST_AT = (GUARDS_HI_AT + 8 + 15) & ~15u,
              OPEN_LAYOUT_AT = FETCH_FAST_AT + 32 * 16, OPEN_OUTS_AT = OPEN_LAYOUT_AT + X::UCODE::open_layout::FETCHES * 32,
              CONSTANT_BYTES = OPEN_OUTS_AT + X::UCODE::open_layout::OUTS;
// As many textures as the console has fetch constants (32): Rise of the Tomb Raider draws a Syrian rock with 18, and with 16
// here its light buffer, the last, was read from whichever texture had the first binding (black, or bright, by the frame).
// (texture_bindings: how many of them the device takes.)
constexpr u32 TEXTURE_BINDINGS = 32, MAX_COMMANDS = 1024;
// Draws' constants blocks this far apart in a buffer of many: a multiple of any device's minStorageBufferOffsetAlignment
// (at most 256 by Vulkan's limits), for their dynamic offsets.
constexpr u32 BLOCK_STRIDE = (CONSTANT_BYTES + 255) & ~255u;
// The compute passes' descriptor sets a batch may take besides its draws': a resolve's encode into
// its destination's GPU copy, a pending texture's decode (xenos_resolve.comp, xenos_untile.comp).
constexpr u32 COMPUTE_SETS = 4096;
// EDRAM copies by drawing: a set each source of each copy (two images and the regions).
constexpr u32 COPY_SETS = 2048;

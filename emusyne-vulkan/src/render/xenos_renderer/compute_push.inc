// xenos_resolve.comp's and xenos_untile.comp's push constants.
// xenos_colour_sample.comp's push constants.
struct colour_sample_push {
    u32 rect_x, rect_y, rect_w, rect_h, sample_index, format;
};
// xenos_depth_sample.comp's push constants.
struct depth_sample_push {
    u32 rect_x, rect_y, rect_w, rect_h;
    u32 sample_index, host_float;
};
// xenos_lay.comp's push constants.
struct lay_push {
    u32 first, count, endian;
};
// xenos_zpd.comp's Running: the count (two words), the results left out, those of them whose block was all zero, then the first
// ZPD_CASES of them: the block, its words as they were at the event, as they were found.
constexpr u32 ZPD_CASES = 20, ZPD_CASE_WORDS = 17;
constexpr VkDeviceSize ZPD_RUNNING_BYTES = 4 * (4 + ZPD_CASES * ZPD_CASE_WORDS);
// Direct3D's "not yet written" in a query's block, as its bytes lie in RAM: whoever marks one waits for a result.
constexpr u32 ZPD_MARK = 0xedfeffffu;
// xenos_zpd.comp's push constants.
struct zpd_push {
    u32 steps, window, words, counts_at;
};
// xenos_export.comp's push constants.
// Where a texture is read: a draw's shaders, or a memory export's compute shader.
constexpr VkPipelineStageFlags SAMPLING_STAGES = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
struct export_push {
    u32 count, dest_begin, dest_bytes, unused;
};
struct resolve_push {
    u32 rect_x, rect_y, rect_w, rect_h;
    u32 pitch, kind, mode, flags;
    u32 memory_bytes; // the destination's extent, from dest_offset
    float scale;
    u32 dest_offset, source;
    u32 picture_at; // where the destination's origin lies in the picture read or written: x, y << 16
};
struct untile_push {
    u32 offset, width, height, pitch;
    u32 faces, stride, tiled, endian;
    u32 kind, texel_log2, signs, memory_bytes;
    float scale;
    u32 image_format, origin_x, origin_y;
};
// xenos_resolve.comp's with SOURCE 10 to 13: the texture's decode after them.
struct resolve_texture_push {
    resolve_push to;
    u32 kind, signs, image_format;
    float scale;
    u32 at; // where the destination's origin lies in the texture: x, y << 16
};
static_assert(sizeof(resolve_push) == 52 && sizeof(untile_push) == 64 && sizeof(resolve_texture_push) == 72);

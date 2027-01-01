// RB_SURFACE_INFO's MSAA mode: 1, 2 or 4 samples.
VkSampleCountFlagBits samples_of(u32 msaa) {
    return msaa == 2 ? VK_SAMPLE_COUNT_4_BIT : msaa == 1 ? VK_SAMPLE_COUNT_2_BIT : VK_SAMPLE_COUNT_1_BIT;
}

// Xenos's 2x sample positions, where the host can place them (vk_context sample_locations_2x): sample
// 0 left and below the pixel's centre, 1 right and above (0.25, 0.75) and (0.75, 0.25); the host's
// standard 2x pattern is the other diagonal, (0.75, 0.75) and (0.25, 0.25). Found from Mirror's Edge
// (2026-12-13): its depth pre-pass, 2x, is drawn shifted (-0.25, +0.25) (viewport offset 639.75,
// 360.25) so that sample 0 sits on the pixel's centre, and its resolve of sample 0, written back into
// a 1x target less 1e-6, is what its 1x passes test GEQUAL against. With the host's sample 0 there the
// depth came half a pixel off: its first-person arm, near and steep, failed the test at 83% of its
// pixels and was drawn see-through mid-motion. Sample 1's place inferred (the other corner).
//
// Of static life, all of it: Intel's driver for Windows reads them after the pipeline is made. Given from the stack, as Vulkan
// allows, both samples came to lie on the pixel's corner (0, 0), or in some runs one pipeline had other places than its fellows:
// Red Dead's passes that test their depth EQUAL against the pass before lost whole objects (in 10 of 15 runs; so, in none of 8).
const VkPipelineSampleLocationsStateCreateInfoEXT &xenos_2x_places() {
    static constexpr VkSampleLocationEXT locations[2]{{0.25f, 0.75f}, {0.75f, 0.25f}};
    static const VkPipelineSampleLocationsStateCreateInfoEXT state = [] {
        VkPipelineSampleLocationsStateCreateInfoEXT s{VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT};
        s.sampleLocationsEnable = VK_TRUE;
        s.sampleLocationsInfo = {VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT};
        s.sampleLocationsInfo.sampleLocationsPerPixel = VK_SAMPLE_COUNT_2_BIT;
        s.sampleLocationsInfo.sampleLocationGridSize = {1, 1};
        s.sampleLocationsInfo.sampleLocationsCount = 2;
        s.sampleLocationsInfo.pSampleLocations = locations;
        return s;
    }();
    return state;
}

// A pipeline's multisample state for RB_SURFACE_INFO's mode: a 2x one's samples where Xenos has them, on a host that can.
VkPipelineMultisampleStateCreateInfo multisample_of(const vk_context *vk, u32 msaa) {
    VkPipelineMultisampleStateCreateInfo m{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    m.rasterizationSamples = samples_of(msaa);
    if (vk->sample_locations_2x && m.rasterizationSamples == VK_SAMPLE_COUNT_2_BIT) m.pNext = &xenos_2x_places();
    return m;
}

// `placed`: a 2x depth image drawn with Xenos's sample positions (make_image's flag). A layout change
// must be told them, for a driver that unpacks compressed depth in it.
void depth_barrier(VkCommandBuffer cb, VkImage image, bool placed, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
                   VkAccessFlags dst_access, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage,
                   u32 src_family = VK_QUEUE_FAMILY_IGNORED, u32 dst_family = VK_QUEUE_FAMILY_IGNORED) {
    widen(src_stage, dst_stage, src_access, dst_access);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    if (placed) {
        // (Of static life too: a recorded command keeps the pointer, not what it points to.)
        b.pNext = &xenos_2x_places().sampleLocationsInfo;
    }
    b.oldLayout = from;
    b.newLayout = to;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.srcQueueFamilyIndex = src_family;
    b.dstQueueFamilyIndex = dst_family;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

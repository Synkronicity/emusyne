#include "render/nvxx_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <array>
#include <cstring>

#include "component/gpu/nvxx/texture/swizzle.h"
#include "render/vk_context.h"
#include "vma/vk_mem_alloc.h"

bool NVxx_renderer::take_readback(readback &buffer, VkDeviceSize bytes) {
    for (size_t i = 0; i < spare_readbacks.size(); ++i)
        if (spare_readbacks[i].capacity >= bytes) {
            buffer.buffer = spare_readbacks[i].buffer;
            buffer.allocation = spare_readbacks[i].allocation;
            buffer.mapped = spare_readbacks[i].mapped;
            buffer.capacity = spare_readbacks[i].capacity;
            spare_readbacks.erase(spare_readbacks.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
    VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    create.size = bytes;
    create.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo host{};
    host.usage = VMA_MEMORY_USAGE_AUTO;
    host.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &create, &host, &buffer.buffer, &allocation, &info) != VK_SUCCESS) {
        buffer.buffer = VK_NULL_HANDLE;
        return false;
    }
    buffer.allocation = allocation;
    buffer.mapped = info.pMappedData;
    buffer.capacity = bytes;
    return true;
}

void NVxx_renderer::record_readbacks(NVxx::render_batch &batch, VkCommandBuffer command_buffer) {
    readback_set &set = *recording_readbacks;
    for (const auto &target : batch.targets) {
        if (!target.store) continue;
        gpu_surface *surface = get_surface(target.state);
        const u32 bytes = surface ? surface_pixel_bytes(surface->format) : 0;
        if (!bytes) continue;
        surface = latest_alias(surface);
        readback copy{target.state, surface->width, surface->height, bytes, target.dithered};
        if (surface->sixths != scale_one && !resolve_surface(command_buffer, *surface)) continue;
        if (!take_readback(copy, static_cast<VkDeviceSize>(surface->width) * surface->height * 4)) continue;
        const VkImage image = surface->sixths != scale_one ? surface->resolve : surface->color;
        VkImageLayout &layout = surface->sixths != scale_one ? surface->resolve_layout : surface->color_layout;
        image_barrier(command_buffer, image, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {surface->width, surface->height, 1};
        vkCmdCopyImageToBuffer(command_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy.buffer, 1, &region);
        image_barrier(command_buffer, image, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.buffer = copy.buffer;
        host.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0,
                             nullptr, 1, &host, 0, nullptr);
        set.targets.push_back(copy);
    }
    render_ready = [this, done = recording_readbacks] { convert_readbacks(*done); };
}

// Pitch-linear colour surfaces by SET_SURFACE_FORMAT bits 3:0: X1R5G5B5 (1, 2), R5G6B5 (3), the
// 8:8:8 formats with an X or X1A7 byte (4-7), A8R8G8B8 (8), B8 (9: blue) and G8B8 (0Ah: blue in the
// low byte, green in the high). Odd-numbered X formats keep the spare bits at one, even ones at zero.
// Targets hold R in the low byte.
u32 NVxx_renderer::surface_pixel_bytes(u32 format) { return NVxx::surface_bytes(format); }
namespace {
u32 expand5(u32 v) { return (v << 3) | (v >> 2); }
u32 expand6(u32 v) { return (v << 2) | (v >> 4); }
}

u32 NVxx_renderer::rgba_from_surface(u32 format, u32 value) {
    switch (format & 0xf) {
        case 1: case 2:
            return expand5((value >> 10) & 31) | expand5((value >> 5) & 31) << 8 | expand5(value & 31) << 16 | 0xff000000u;
        case 3:
            return expand5((value >> 11) & 31) | expand6((value >> 5) & 63) << 8 | expand5(value & 31) << 16 | 0xff000000u;
        default: {
            const u32 alpha = (format & 0xf) == 8 ? value >> 24 : 0xffu;
            return ((value >> 16) & 0xff) | (value & 0xff00) | (value & 0xff) << 16 | alpha << 24;
        }
    }
}

void NVxx_renderer::rgba_row_from_surface(u32 format, u32 bytes, const u8 *row, u32 width, u32 *out) {
    const u32 kind = format & 0xf;
    const auto each = [&](auto convert) {
        for (u32 x = 0; x < width; ++x) out[x] = convert(x);
    };
    const auto word16 = [&](u32 x) {
        u16 value;
        std::memcpy(&value, row + static_cast<size_t>(x) * 2, 2);
        return static_cast<u32>(value);
    };
    const auto word32 = [&](u32 x) {
        u32 value;
        std::memcpy(&value, row + static_cast<size_t>(x) * 4, 4);
        return value;
    };
    if (bytes == 2 && (kind == 1 || kind == 2))
        each([&](u32 x) {
            const u32 v = word16(x);
            return expand5((v >> 10) & 31) | expand5((v >> 5) & 31) << 8 | expand5(v & 31) << 16 | 0xff000000u;
        });
    else if (bytes == 2 && kind == 3)
        each([&](u32 x) {
            const u32 v = word16(x);
            return expand5((v >> 11) & 31) | expand6((v >> 5) & 63) << 8 | expand5(v & 31) << 16 | 0xff000000u;
        });
    else if (bytes == 4 && kind == 8)
        each([&](u32 x) {
            const u32 v = word32(x);
            return ((v >> 16) & 0xff) | (v & 0xff00) | (v & 0xff) << 16 | (v & 0xff000000u);
        });
    else if (bytes == 4 && kind != 1 && kind != 2 && kind != 3)
        each([&](u32 x) {
            const u32 v = word32(x);
            return ((v >> 16) & 0xff) | (v & 0xff00) | (v & 0xff) << 16 | 0xff000000u;
        });
    else
        each([&](u32 x) {
            u32 value = 0;
            std::memcpy(&value, row + static_cast<size_t>(x) * bytes, bytes);
            return rgba_from_surface(format, value);
        });
}

void NVxx_renderer::draw_to_memory(NVxx::render_batch &batch, std::shared_ptr<std::vector<NVxx::stored_target>> stores,
                                   bool full_precision) {
    if (!initialized || batch.commands.empty()) return;
    apply_overlays(batch);
    fit_commands(batch.commands);
    render_scale_now();
    measure_surfaces(batch.commands);
    std::vector<u32> pixels;
    VkCommandBuffer composed_loads{};
    for (size_t i = 0; i < batch.targets.size(); ++i) {
        const auto &target = batch.targets[i];
        gpu_surface *surface = get_surface(target.state);
        if (!surface || target.memory.empty()) continue;
        if (const auto made = std::find_if(composing.targets.begin(), composing.targets.end(),
                                           [&](const composed_target &composed) { return composed.target == i; });
            made != composing.targets.end()) {
            if (load_composed_target(i, target, *surface, *made, composed_loads) && target.memory_newest)
                mark_brought(batch, *surface);
            continue;
        }
        const u32 bytes = surface_pixel_bytes(surface->format);
        const u32 pitch = target.memory_pitch;
        if (!bytes || pitch < surface->width * bytes) continue;
        pixels.assign(static_cast<size_t>(surface->width) * surface->height, 0xff000000u);
        for (u32 y = 0; y < surface->height; ++y) {
            const size_t row = static_cast<size_t>(y) * pitch;
            if (row + static_cast<size_t>(surface->width) * bytes > target.memory.size()) break;
            rgba_row_from_surface(surface->format, bytes, target.memory.data() + row, surface->width,
                                  pixels.data() + static_cast<size_t>(y) * surface->width);
        }
        load_surface_rgba(*surface, pixels.data());
        if (target.memory_newest) mark_brought(batch, *surface);
    }
    if (composed_loads) {
        submit_transfer(composed_loads);
        if (overlay_check) check_composed_loads(batch);
    }
    release_compose();
    if (!stores) {
        draw(batch, nullptr);
        drop_composed_textures();
        return;
    }
    recording_readbacks = std::make_shared<readback_set>();
    recording_readbacks->stores = std::move(stores);
    recording_readbacks->full_precision = full_precision;
    draw(batch, &NVxx_renderer::record_readbacks);
    drop_composed_textures();
    recording_readbacks.reset();
}

void NVxx_renderer::apply_overlays(NVxx::render_batch &batch) {
    const auto same = [](const NVxx::graphics::surface_t &a, const NVxx::graphics::surface_t &b) {
        return a.color_offset == b.color_offset && a.zeta_offset == b.zeta_offset && a.pitch == b.pitch &&
               a.zeta_pitch == b.zeta_pitch && NVxx::target_format(a.format) == NVxx::target_format(b.format);
    };
    const auto surface_of = [&](const NVxx::graphics::surface_t &state) -> const gpu_surface * {
        const surface_key key{state.color_offset, state.zeta_offset, 0, 0, state.pitch, state.zeta_pitch,
                              NVxx::target_format(state.format), 0};
        const auto found = surfaces.find(key);
        return found == surfaces.end() ? nullptr : &found->second;
    };
    const auto whole = [&](const NVxx::render_batch::overlay_source &source, u64 &end) {
        const gpu_surface *found = surface_of(source.state);
        if (!found || !found->color) return false;
        const gpu_surface &surface = *found;
        const auto &state = source.state;
        const u32 bytes = surface_pixel_bytes(surface.format);
        const u64 length = NVxx::surface_span(state, surface.width, surface.height);
        if (!length || source.base + length > source.memory_size) return false;
        if (state.type == 2) {
            const u32 log_u = (state.format >> 16) & 0xff, log_v = state.format >> 24;
            if (surface.width != (1u << log_u) || surface.height != (1u << log_v)) return false;
        } else if (state.pitch != surface.width * bytes) {
            return false;
        }
        end = source.base + length;
        return true;
    };
    const auto span_of = [&](const NVxx::render_batch::overlay_source &source) {
        const gpu_surface *found = surface_of(source.state);
        return found ? NVxx::surface_span(source.state, found->width, found->height) : static_cast<u64>(0);
    };
    const auto uncovered = [&](std::vector<NVxx::render_batch::overlay_source> &overlays, u64 at, u64 bytes) {
        std::vector<std::pair<u64, u64>> later;
        for (size_t i = overlays.size(); i-- > 0;) {
            const auto &source = overlays[i];
            const u64 span = span_of(source);
            const u64 from = std::max(source.base, at), to = std::min(source.base + span, at + bytes);
            const bool hidden = span && (from >= to || std::any_of(later.begin(), later.end(), [&](const auto &range) {
                return range.first <= from && to <= range.second;
            }));
            u64 end = 0;
            if (!hidden && whole(source, end)) later.push_back({source.base, end});
            if (hidden) overlays.erase(overlays.begin() + static_cast<std::ptrdiff_t>(i));
        }
    };
    for (auto &target : batch.targets) {
        // A target with no memory read has nothing to compose into.
        if (target.memory.empty()) target.overlays.clear();
        if (!target.overlays.empty()) uncovered(target.overlays, target.memory_base, target.memory.size());
    }
    for (auto &image : batch.textures)
        if (!image.overlays.empty()) uncovered(image.overlays, image.base, image.bytes.size());
    for (auto &read : batch.vertex_overlays) uncovered(read.overlays, read.base, read.bytes);
    // The textures no draw reads from memory keep memory as it is (with overlay_check, composed only to be compared).
    std::vector<u8> unread(batch.textures.size()), signed_reads(batch.textures.size());
    find_unread_textures(batch, unread, signed_reads);
    for (size_t i = 0; i < batch.textures.size(); ++i) {
        if (!unread[i]) continue;
        composing.unread.push_back(batch.textures[i].key);
        if (!overlay_check) batch.textures[i].overlays.clear();
    }
    std::vector<u8> target_on_gpu(batch.targets.size()), texture_on_gpu(batch.textures.size());
    if (overlay_gpu && overlay_pipeline) compose_overlays(batch, target_on_gpu, texture_on_gpu, signed_reads);
    std::vector<std::vector<u8>> cpu_targets(overlay_check ? batch.targets.size() : 0),
        cpu_textures(overlay_check ? batch.textures.size() : 0);
    struct cpu_memory {
        std::vector<u8> *bytes;
        u64 at;
        const std::vector<NVxx::render_batch::overlay_source> *overlays;
    };
    std::vector<cpu_memory> on_cpu;
    for (size_t i = 0; i < batch.targets.size(); ++i) {
        auto &target = batch.targets[i];
        if (target.overlays.empty()) continue;
        if (!target_on_gpu[i]) on_cpu.push_back({&target.memory, target.memory_base, &target.overlays});
        else if (overlay_check) on_cpu.push_back({&(cpu_targets[i] = target.memory), target.memory_base, &target.overlays});
    }
    for (size_t i = 0; i < batch.textures.size(); ++i) {
        auto &image = batch.textures[i];
        if (image.overlays.empty()) continue;
        if (!texture_on_gpu[i]) {
            // A texture whose image does not depend on its memory, or one no draw reads, takes no targets' pixels.
            NVxx::graphics::tex_stage_t stage{};
            stage.offset = image.key.offset;
            stage.format = image.key.format;
            stage.control1 = image.key.control1;
            stage.image_rect = image.key.image_rect;
            if (unread[i] || composed_image_of(NVxx::layout_of(stage), image.bytes.size(), signed_reads[i]) ==
                                 composed_image::none)
                continue;
            on_cpu.push_back({&image.bytes, image.base, &image.overlays});
        } else if (overlay_check) {
            on_cpu.push_back({&(cpu_textures[i] = image.bytes), image.base, &image.overlays});
        }
    }
    // Vertex bytes take the targets' pixels as a texture composed on the CPU does, before the draws are decoded.
    std::vector<std::vector<u8>> vertex_memory(batch.vertex_overlays.size());
    const auto raw_of = [&](const NVxx::render_batch::vertex_overlay &read) -> NVxx::graphics::draw_capture_t * {
        auto *draw = read.command < batch.commands.size() ? std::get_if<NVxx::graphics::draw_capture_t>(&batch.commands[read.command])
                                                          : nullptr;
        return draw && static_cast<u64>(read.raw_at) + read.bytes <= draw->raw.size() ? draw : nullptr;
    };
    for (size_t i = 0; i < batch.vertex_overlays.size(); ++i) {
        const auto &read = batch.vertex_overlays[i];
        const auto *draw = raw_of(read);
        if (!draw || read.overlays.empty()) continue;
        vertex_memory[i].assign(draw->raw.begin() + read.raw_at, draw->raw.begin() + read.raw_at + read.bytes);
        on_cpu.push_back({&vertex_memory[i], read.base, &read.overlays});
    }
    NVxx::render_batch read{};
    for (const auto &memory : on_cpu)
        for (const auto &source : *memory.overlays)
            if (std::none_of(read.targets.begin(), read.targets.end(), [&](const NVxx::render_batch::target &t) {
                    return same(t.state, source.state) && t.dithered == source.dithered;
                })) {
                NVxx::render_batch::target target{source.state};
                target.dithered = source.dithered;
                read.targets.push_back(target);
            }
    auto stores = std::make_shared<std::vector<NVxx::stored_target>>();
    if (!read.targets.empty()) read_targets(read, stores);
    std::vector<const NVxx::stored_target *> stored(read.targets.size());
    for (size_t i = 0, n = 0; i < read.targets.size() && n < stores->size(); ++i)
        if (same((*stores)[n].state, read.targets[i].state)) stored[i] = &(*stores)[n++];
    const auto readback_of = [&](const NVxx::graphics::surface_t &state, bool dithered) -> const NVxx::stored_target * {
        for (size_t i = 0; i < read.targets.size(); ++i)
            if (same(read.targets[i].state, state) && read.targets[i].dithered == dithered) return stored[i];
        return nullptr;
    };
    const auto store_over = [&](std::vector<u8> &bytes, u64 at, const std::vector<NVxx::render_batch::overlay_source> &overlays) {
        for (const auto &source : overlays) {
            const NVxx::stored_target *stored = readback_of(source.state, source.dithered);
            if (!stored) continue;
            const auto &state = stored->state;
            const size_t row = static_cast<size_t>(stored->width) * stored->bytes;
            const u64 length = NVxx::surface_span(state, stored->width, stored->height);
            if (!length || source.base + length > source.memory_size || stored->rows.size() < row * stored->height)
                continue;
            const u64 from = std::max(source.base, at), to = std::min(source.base + length, at + bytes.size());
            if (from >= to) continue;
            if (state.type == 2) {
                std::vector<u8> image(length);
                std::memcpy(image.data() + (from - source.base), bytes.data() + (from - at), to - from);
                const u32 log_u = (state.format >> 16) & 0xff, log_v = state.format >> 24;
                NVxx::swizzle_rect(stored->rows.data(), row, stored->width, stored->height, stored->bytes,
                                   NVxx::swizzle_for(1u << log_u, 1u << log_v), image.data());
                std::memcpy(bytes.data() + (from - at), image.data() + (from - source.base), to - from);
            } else {
                for (u32 y = 0; y < stored->height; ++y) {
                    const u64 begin = source.base + static_cast<u64>(y) * state.pitch;
                    const u64 low = std::max(begin, from), high = std::min(begin + row, to);
                    if (low < high)
                        std::memcpy(bytes.data() + (low - at), stored->rows.data() + y * row + (low - begin), high - low);
                }
            }
        }
    };
    for (const auto &memory : on_cpu) store_over(*memory.bytes, memory.at, *memory.overlays);
    for (size_t i = 0; i < batch.vertex_overlays.size(); ++i)
        if (auto *draw = raw_of(batch.vertex_overlays[i]); draw && !vertex_memory[i].empty())
            std::memcpy(draw->raw.data() + batch.vertex_overlays[i].raw_at, vertex_memory[i].data(), vertex_memory[i].size());
    batch.vertex_overlays.clear();
    if (overlay_check && composing.made.buffer) check_composed(batch, cpu_targets, cpu_textures);
    // Checked, an unread texture's image goes: the batch takes its memory as it is.
    for (size_t i = 0; i < batch.textures.size() && overlay_check; ++i) {
        if (!unread[i] || !texture_on_gpu[i]) continue;
        const auto made = std::find_if(composing.textures.begin(), composing.textures.end(),
                                       [&](const auto &composed) { return composed.first == batch.textures[i].key; });
        if (made == composing.textures.end()) continue;
        if (made->second.image || made->second.view) defer_destroy([this, old = made->second]() mutable { destroy_texture(old); });
        composing.textures.erase(made);
    }
    for (size_t i = 0; i < batch.targets.size(); ++i) {
        auto &target = batch.targets[i];
        target.overlays.clear();
        if (target.memory_type != 2 || target_on_gpu[i]) continue;
        target.memory_type = 0;
        const std::vector<u8> swizzled = std::move(target.memory);
        const u32 log_u = (target.state.format >> 16) & 0xff, log_v = target.state.format >> 24;
        target.memory.resize(static_cast<size_t>(target.memory_pitch) * target.height);
        NVxx::unswizzle_rect(swizzled.data(), NVxx::swizzle_for(1u << log_u, 1u << log_v), target.width, target.height,
                             NVxx::surface_bytes(target.state.format), target.memory.data(), target.memory_pitch);
    }
    for (auto &image : batch.textures) image.overlays.clear();
}

NVxx_renderer::gpu_surface *NVxx_renderer::find_surface(const NVxx::graphics::surface_t &state) {
    const surface_key key{state.color_offset, state.zeta_offset, 0, 0, state.pitch, state.zeta_pitch,
                          NVxx::target_format(state.format), 0};
    const auto found = surfaces.find(key);
    return found == surfaces.end() ? nullptr : &found->second;
}

void NVxx_renderer::dispatch_overlay(VkCommandBuffer command, const overlay_push &push, u32 width, u32 height) {
    vkCmdPushConstants(command, overlay_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    vkCmdDispatch(command, (width + 63) / 64, height, 1);
}

// push.count words, 65536 to a row of the dispatch (nvxx_overlay.comp invocation()).
void NVxx_renderer::dispatch_overlay_words(VkCommandBuffer command, const overlay_push &push) {
    vkCmdPushConstants(command, overlay_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    vkCmdDispatch(command, (std::min(push.count, 65536u) + 63) / 64, (push.count + 65535) / 65536, 1);
}

static void overlay_barrier(VkCommandBuffer command, VkPipelineStageFlags from, VkAccessFlags written,
                            VkPipelineStageFlags to, VkAccessFlags used) {
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = written;
    barrier.dstAccessMask = used;
    vkCmdPipelineBarrier(command, from, to, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

// A draw stage reads its texture from memory (get_texture) unless it is switched off, of no size or larger than 4096
// texels a side, of a depth format, or samples the image of the target drawn last at its offset (sampled_surface).
// Ahead of the draws that target is known only when a target is drawn there already, none of its layout is made anew
// larger for the batch (its image then undrawn), and it and every target the batch may load, draw or clear there
// before the stage are targets the texture's format reads (Group S Challenge reads its B8 shadow masks as 13h and 1Fh
// textures). signed_reads gives the textures some stage reads from memory with signed channels (FILTER bits 31:28).
void NVxx_renderer::find_unread_textures(const NVxx::render_batch &batch, std::vector<u8> &unread,
                                         std::vector<u8> &signed_reads) {
    std::unordered_map<NVxx::texture_key, size_t, NVxx::texture_key_hash> overlaid;
    for (size_t i = 0; i < batch.textures.size(); ++i)
        if (!batch.textures[i].overlays.empty()) {
            unread[i] = 1;
            overlaid.emplace(batch.textures[i].key, i);
        }
    if (overlaid.empty()) return;
    // The targets' formats (SET_SURFACE_FORMAT bits 3:0) at each offset: all the batch may hold there, and those that
    // may be the newest there when a stage reads.
    struct targets_at {
        bool sure{};
        u16 every{}, newest{};
    };
    const auto bit = [](u32 format) { return static_cast<u16>(1u << (format & 0xf)); };
    std::unordered_map<u32, targets_at> at;
    for (const auto &[key, index] : overlaid) at.try_emplace(key.offset);
    for (const auto &[key, surface] : surfaces)
        if (const auto found = at.find(surface.color_offset); found != at.end()) found->second.every |= bit(surface.format);
    std::vector<const NVxx::graphics::surface_t *> states;
    for (const auto &target : batch.targets) {
        if (const auto found = at.find(target.state.color_offset); found != at.end()) {
            found->second.every |= bit(target.state.format);
            found->second.newest |= bit(target.state.format);
        }
        states.push_back(&target.state);
    }
    for (const auto &command : batch.commands) {
        if (std::holds_alternative<NVxx::graphics::report_capture_t>(command)) continue;
        const auto &state = NVxx::command_surface(command);
        if (const auto found = at.find(state.color_offset); found != at.end()) found->second.every |= bit(state.format);
        states.push_back(&state);
    }
    for (auto &[offset, there] : at) {
        const gpu_surface *latest = latest_drawn(offset);
        if (!latest) continue;
        there.newest |= bit(latest->format);
        there.sure = std::none_of(states.begin(), states.end(), [&](const NVxx::graphics::surface_t *state) {
            return state->color_offset == offset && state->pitch == latest->pitch &&
                   NVxx::target_format(state->format) == NVxx::target_format(latest->format) &&
                   (NVxx::surface_width(*state) > latest->width || NVxx::surface_height(*state) > latest->height);
        });
    }
    for (size_t i = 0; i < batch.commands.size(); ++i) {
        const auto &command = batch.commands[i];
        if (std::holds_alternative<NVxx::graphics::report_capture_t>(command)) continue;
        if (const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&command)) {
            const u8 sampled = batch.sampled_targets.empty() ? 0xff : batch.sampled_targets[i];
            for (u32 n = 0; n < 4; ++n) {
                const auto &stage = draw->stages[n];
                const auto found = overlaid.find(NVxx::texture_key_of(stage));
                if (found == overlaid.end()) continue;
                const NVxx::texture_layout layout = NVxx::layout_of(stage);
                if (samples_white(stage, layout) || NVxx::depth_texture_bits(layout.color)) continue;
                const targets_at &there = at[stage.offset];
                // A cube map's memory is made ready: its faces may not all be targets when the draw comes (current_cube).
                bool target = ((sampled >> n) & 1) && there.sure && !layout.cube;
                for (u32 format = 0; format < 16 && target; ++format)
                    if (((there.newest >> format) & 1) && !NVxx::texture_reads_target(layout.color, format)) target = false;
                if (target) continue;
                unread[found->second] = 0;
                if (stage.filter >> 28) signed_reads[found->second] = 1;
            }
        }
        // The command's own target, and with a clear the targets of other formats over its bytes.
        const auto &state = NVxx::command_surface(command);
        if (const auto found = at.find(state.color_offset); found != at.end()) {
            found->second.newest |= bit(state.format);
            if (std::holds_alternative<NVxx::graphics::clear_capture_t>(command)) found->second.newest |= found->second.every;
        }
    }
}

NVxx_renderer::composed_image NVxx_renderer::composed_image_of(const NVxx::texture_layout &layout, size_t bytes,
                                                               bool signed_read) const {
    const u32 color = layout.color;
    if (NVxx::depth_texture_bits(color) || !layout.width || !layout.height || layout.width > 4096 || layout.height > 4096)
        return composed_image::none;
    if (layout.volume ? !layout.depth || layout.depth > 512 || bytes < layout.face_bytes
                      : bytes < layout.face_bytes * layout.faces)
        return composed_image::none;
    switch (color) {
        case 0x0b:
            return composed_image::cpu;
        case 0x0c: case 0x0e: case 0x0f:
            // Read with signed channels, S3TC is decoded (get_texture).
            return !layout.volume && ctx->texture_compression_bc && !signed_read && !decode_blocks ? composed_image::blocks
                                                                                                   : composed_image::texels;
        case 0x00: case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x10: case 0x11:
        case 0x12: case 0x13: case 0x17: case 0x19: case 0x1a: case 0x1b: case 0x1c: case 0x1d: case 0x1e: case 0x1f:
        case 0x20: case 0x24: case 0x25: case 0x27: case 0x28: case 0x29: case 0x32: case 0x35: case 0x3a: case 0x3b:
        case 0x3c: case 0x3f: case 0x40: case 0x41:
            break;
        default:
            return composed_image::none;
    }
    // A linear texture's rows hold its texels, 4:2:2 its pairs.
    const u32 width = color == 0x24 || color == 0x25 ? (layout.width + 1) & ~1u : layout.width;
    if (layout.linear && layout.pitch < width * NVxx::texel_bytes(color)) return composed_image::none;
    return !layout.volume && texel_words(color) == 1 ? composed_image::words : composed_image::texels;
}

bool NVxx_renderer::compose_overlays(NVxx::render_batch &batch, std::vector<u8> &target_on_gpu,
                                     std::vector<u8> &texture_on_gpu, const std::vector<u8> &signed_reads) {
    using source_t = NVxx::render_batch::overlay_source;
    struct consumer {
        bool texture{};
        size_t index{};
        u64 at{};
        const std::vector<u8> *bytes{};
        const std::vector<source_t> *overlays{};
        u32 memory_word{}, output_word{}, order{};
        NVxx::texture_layout layout{};
        composed_image image{};
        gpu_texture made{};
    };
    std::vector<consumer> consumers;
    for (size_t i = 0; i < batch.targets.size(); ++i) {
        const auto &target = batch.targets[i];
        if (target.overlays.empty() || target.memory.empty()) continue;
        consumers.push_back({false, i, target.memory_base, &target.memory, &target.overlays});
    }
    for (size_t i = 0; i < batch.textures.size(); ++i) {
        const auto &image = batch.textures[i];
        if (image.overlays.empty()) continue;
        NVxx::graphics::tex_stage_t stage{};
        stage.offset = image.key.offset;
        stage.format = image.key.format;
        stage.control1 = image.key.control1;
        stage.image_rect = image.key.image_rect;
        const NVxx::texture_layout layout = NVxx::layout_of(stage);
        const composed_image kind = composed_image_of(layout, image.bytes.size(), signed_reads[i]);
        if (kind == composed_image::none || kind == composed_image::cpu) continue;
        u8 byte_of[4]{};
        NVxx::texel_byte_order(layout.color, byte_of);
        consumer made{true, i, image.base, &image.bytes, &image.overlays};
        made.layout = layout;
        made.image = kind;
        made.order = static_cast<u32>(byte_of[0]) | static_cast<u32>(byte_of[1]) << 8 | static_cast<u32>(byte_of[2]) << 16 |
                     static_cast<u32>(byte_of[3]) << 24;
        const VkFormat format = kind == composed_image::words ? VK_FORMAT_R16_UNORM
                                : kind != composed_image::blocks ? VK_FORMAT_R8G8B8A8_UNORM
                                : layout.color == 0x0c ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK
                                : layout.color == 0x0e ? VK_FORMAT_BC2_UNORM_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
        made.made = layout.volume ? make_texture_image(layout.width, layout.height, 1, layout.levels, layout.depth)
                                  : make_texture_image(layout.width, layout.height, layout.faces, layout.levels, 0, format);
        if (!made.made.image) continue;
        made.made.blocks = kind == composed_image::blocks;
        consumers.push_back(std::move(made));
    }
    if (consumers.empty()) return false;
    // The targets read as read_targets reads them: one the renderer does not hold is made, its image blank.
    for (size_t c = 0; c < consumers.size(); ++c)
        for (const auto &source : *consumers[c].overlays)
            if (!find_surface(source.state)) get_surface(source.state);
    const auto read_surface = [&](const NVxx::graphics::surface_t &state) -> gpu_surface * {
        gpu_surface *surface = find_surface(state);
        return surface && surface->color ? latest_alias(surface) : nullptr;
    };
    // Each memory starts at 16 bytes, S3TC's blocks copied from it to their image.
    u64 words = 0;
    for (auto &c : consumers) {
        c.memory_word = static_cast<u32>(words);
        words += ((c.bytes->size() + 15) & ~static_cast<size_t>(15)) / 4;
    }
    std::vector<std::pair<gpu_surface *, u32>> images;
    for (const auto &c : consumers)
        for (const auto &source : *c.overlays) {
            gpu_surface *read = read_surface(source.state);
            if (read && std::none_of(images.begin(), images.end(), [&](const auto &image) { return image.first == read; })) {
                images.push_back({read, static_cast<u32>(words)});
                words += static_cast<u64>(read->width) * read->height;
            }
        }
    const auto texels_of = [](const NVxx::texture_layout &layout) {
        u64 texels = 0;
        for (u32 level = 0; level < layout.levels; ++level)
            texels += static_cast<u64>(std::max(layout.width >> level, 1u)) * std::max(layout.height >> level, 1u) *
                      std::max(layout.depth >> level, 1u);
        return texels * layout.faces;
    };
    for (auto &c : consumers) {
        if (!c.texture || c.image == composed_image::blocks) continue;
        c.output_word = static_cast<u32>(words);
        words += c.image == composed_image::words ? (texels_of(c.layout) + 1) / 2 : texels_of(c.layout);
    }
    const auto drop_textures = [&] {
        for (auto &c : consumers)
            if (c.made.image) destroy_texture(c.made);
    };
    if (words >= (static_cast<u64>(1) << 30)) {
        drop_textures();
        return false;
    }
    const VkDeviceSize size = static_cast<VkDeviceSize>(std::max<u64>(words, 1)) * 4;
    compose_buffer made_buffer;
    if (!take_compose_buffer(size, false, made_buffer)) {
        drop_textures();
        return false;
    }
    const VkBuffer buffer = made_buffer.buffer;
    size_t targets = 0;
    for (const auto &c : consumers) targets += !c.texture;
    const std::vector<VkDescriptorSetLayout> set_layouts(1 + targets, overlay_set_layout);
    std::vector<VkDescriptorSet> sets(set_layouts.size());
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = overlay_pool;
    allocate.descriptorSetCount = static_cast<u32>(sets.size());
    allocate.pSetLayouts = set_layouts.data();
    if (vkAllocateDescriptorSets(ctx->device, &allocate, sets.data()) != VK_SUCCESS) {
        static bool said = false;
        if (!std::exchange(said, true))
            std::fprintf(stderr, "\nNVxx_renderer: overlay descriptor pool used up, composing a batch's overlays on the CPU\n");
        keep_compose_buffer(made_buffer);
        drop_textures();
        return false;
    }
    const VkDescriptorSet set = sets[0];
    const VkDescriptorBufferInfo whole{buffer, 0, size};
    std::array<VkWriteDescriptorSet, 2> writes{};
    for (u32 i = 0; i < writes.size(); ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &whole;
    }
    vkUpdateDescriptorSets(ctx->device, static_cast<u32>(writes.size()), writes.data(), 0, nullptr);
    u8 *const mapped = static_cast<u8 *>(made_buffer.mapped);
    for (const auto &c : consumers) {
        const size_t length = c.bytes->size();
        std::memcpy(mapped + static_cast<size_t>(c.memory_word) * 4, c.bytes->data(), length);
        std::memset(mapped + static_cast<size_t>(c.memory_word) * 4 + length, 0, ((length + 15) & ~static_cast<size_t>(15)) - length);
    }
    vmaFlushAllocation(allocator, static_cast<VmaAllocation>(made_buffer.allocation), 0, size);

    VkCommandBuffer command = begin_command();
    std::vector<bool> copied(images.size());
    for (size_t n = 0; n < images.size(); ++n) {
        gpu_surface &surface = *images[n].first;
        if (surface.sixths != scale_one && !resolve_surface(command, surface)) continue;
        const VkImage image = surface.sixths != scale_one ? surface.resolve : surface.color;
        VkImageLayout &layout = surface.sixths != scale_one ? surface.resolve_layout : surface.color_layout;
        image_barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy region{};
        region.bufferOffset = static_cast<VkDeviceSize>(images[n].second) * 4;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {surface.width, surface.height, 1};
        vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
        image_barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        copied[n] = true;
    }
    overlay_barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, overlay_pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, overlay_layout, 0, 1, &set, 0, nullptr);
    const auto after_compute = [&] {
        overlay_barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    };
    for (const auto &c : consumers) {
        const u64 bytes = c.bytes->size();
        for (const auto &source : *c.overlays) {
            const gpu_surface *read = read_surface(source.state);
            const size_t n = static_cast<size_t>(std::find_if(images.begin(), images.end(),
                                                 [&](const auto &image) { return image.first == read; }) - images.begin());
            if (!read || !copied[n]) continue;
            const u64 length = NVxx::surface_span(source.state, read->width, read->height);
            if (!length || source.base + length > source.memory_size) continue;
            const u64 from = std::max(source.base, c.at), to = std::min(source.base + length, c.at + bytes);
            if (from >= to) continue;
            overlay_push push{};
            push.mode = 0;
            push.memory = c.memory_word;
            push.memory_bytes = static_cast<u32>(bytes);
            push.base = static_cast<i32>(static_cast<i64>(source.base) - static_cast<i64>(c.at));
            push.pixels = images[n].second;
            push.width = read->width;
            push.height = read->height;
            push.pitch = source.state.pitch;
            push.format = source.state.format & 0xf;
            push.flags = (source.dithered ? 1u : 0u) | (source.state.type == 2 ? 2u : 0u);
            if (source.state.type == 2) {
                const u32 log_u = (source.state.format >> 16) & 0xff, log_v = source.state.format >> 24;
                const NVxx::swizzle_masks masks = NVxx::swizzle_for(1u << log_u, 1u << log_v);
                push.mask_x = masks.x;
                push.mask_y = masks.y;
            }
            push.first = static_cast<u32>((from - c.at) / 4);
            push.count = static_cast<u32>((to - c.at + 3) / 4) - push.first;
            dispatch_overlay_words(command, push);
            after_compute();
        }
    }
    bool decoded = false;
    for (auto &c : consumers) {
        if (!c.texture) continue;
        decoded = true;
        if (c.image == composed_image::blocks) continue;
        overlay_push push{};
        push.mode = 2;
        push.memory = c.memory_word;
        push.memory_bytes = static_cast<u32>(c.bytes->size());
        push.pixels = c.output_word;
        push.width = c.layout.width;
        push.height = c.layout.height;
        push.depth = c.layout.volume ? c.layout.depth : 1;
        push.levels = c.layout.levels;
        push.faces = c.layout.faces;
        push.face_bytes = static_cast<u32>(c.layout.face_bytes);
        push.pitch = c.layout.pitch;
        push.format = c.layout.color;
        push.flags = (c.layout.linear ? 1u : 0u) | (c.layout.volume ? 2u : 0u) | (c.image == composed_image::words ? 4u : 0u);
        push.order = c.order;
        const u64 texels = texels_of(c.layout);
        push.count = static_cast<u32>(c.image == composed_image::words ? (texels + 1) / 2 : texels);
        dispatch_overlay_words(command, push);
    }
    if (decoded) {
        overlay_barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        for (auto &c : consumers) {
            if (!c.texture) continue;
            std::vector<VkBufferImageCopy> copies;
            if (c.image == composed_image::blocks) {
                for (u32 face = 0; face < c.layout.faces; ++face) {
                    VkDeviceSize offset = static_cast<VkDeviceSize>(c.memory_word) * 4 + c.layout.face_bytes * face;
                    for (u32 level = 0; level < c.layout.levels; ++level) {
                        VkBufferImageCopy copy{};
                        copy.bufferOffset = offset;
                        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, face, 1};
                        copy.imageExtent = {std::max(c.layout.width >> level, 1u), std::max(c.layout.height >> level, 1u), 1};
                        copies.push_back(copy);
                        offset += c.layout.level_bytes(level);
                    }
                }
            } else {
                copies = texture_copies(c.layout.width, c.layout.height, c.layout.volume ? 1 : c.layout.faces,
                                        c.layout.levels, c.layout.volume ? c.layout.depth : 0,
                                        static_cast<VkDeviceSize>(c.output_word) * 4,
                                        c.image == composed_image::words ? 2 : 4);
            }
            image_barrier(command, c.made.image, VK_IMAGE_ASPECT_COLOR_BIT, c.made.layout,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdCopyBufferToImage(command, buffer, c.made.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   static_cast<u32>(copies.size()), copies.data());
            image_barrier(command, c.made.image, VK_IMAGE_ASPECT_COLOR_BIT, c.made.layout,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }
    submit_transfer(command);
    composing.made = made_buffer;
    composing.set = set;
    size_t next_set = 1;
    for (auto &c : consumers) {
        if (c.texture) {
            texture_on_gpu[c.index] = 1;
            composing.texture_words.push_back({c.index, c.memory_word, c.output_word, c.image});
            composing.textures.push_back({batch.textures[c.index].key, std::exchange(c.made, gpu_texture{})});
        } else {
            target_on_gpu[c.index] = 1;
            composing.targets.push_back({c.index, c.memory_word, static_cast<u32>(c.bytes->size()), sets[next_set++], {}});
        }
    }
    return true;
}

bool NVxx_renderer::load_composed_target(size_t index, const NVxx::render_batch::target &target, gpu_surface &surface,
                                         composed_target &composed, VkCommandBuffer &loads) {
    const u32 bytes = surface_pixel_bytes(surface.format);
    const u32 pitch = target.memory_pitch;
    if (!bytes || pitch < surface.width * bytes) return false;
    const bool swizzled = target.memory_type == 2;
    const u64 size = swizzled ? static_cast<u64>(pitch) * target.height : composed.memory_bytes;
    const u64 row = static_cast<u64>(surface.width) * bytes;
    const u32 rows = size < row ? 0 : static_cast<u32>(std::min<u64>(surface.height, (size - row) / pitch + 1));
    if (surface.sixths != scale_one && !make_resolve_image(surface)) return false;
    const VkDeviceSize out_bytes = static_cast<VkDeviceSize>(surface.width) * surface.height * 4;
    compose_buffer made;
    if (!take_compose_buffer(out_bytes, true, made)) return false;
    const VkBuffer out = made.buffer;
    const VkDescriptorSet set = composed.set;
    const std::array<VkDescriptorBufferInfo, 2> infos{{{composing.made.buffer, 0, VK_WHOLE_SIZE}, {out, 0, out_bytes}}};
    std::array<VkWriteDescriptorSet, 2> writes{};
    for (u32 i = 0; i < writes.size(); ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(ctx->device, static_cast<u32>(writes.size()), writes.data(), 0, nullptr);
    if (!loads) {
        loads = begin_command();
        overlay_barrier(loads, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    overlay_push push{};
    push.mode = 1;
    push.memory = composed.memory_word;
    push.memory_bytes = composed.memory_bytes;
    push.width = surface.width;
    push.height = surface.height;
    push.pitch = pitch;
    push.format = surface.format & 0xf;
    push.rows = rows;
    if (swizzled) {
        const u32 log_u = (target.state.format >> 16) & 0xff, log_v = target.state.format >> 24;
        const NVxx::swizzle_masks masks = NVxx::swizzle_for(1u << log_u, 1u << log_v);
        push.flags = 2;
        push.mask_x = masks.x;
        push.mask_y = masks.y;
    }
    vkCmdBindPipeline(loads, VK_PIPELINE_BIND_POINT_COMPUTE, overlay_pipeline);
    vkCmdBindDescriptorSets(loads, VK_PIPELINE_BIND_POINT_COMPUTE, overlay_layout, 0, 1, &set, 0, nullptr);
    dispatch_overlay(loads, push, surface.width, surface.height);
    overlay_barrier(loads, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT);
    const VkImage image = surface.sixths != scale_one ? surface.resolve : surface.color;
    VkImageLayout &layout = surface.sixths != scale_one ? surface.resolve_layout : surface.color_layout;
    image_barrier(loads, image, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const u32 layers = surface.sixths != scale_one ? 1 : eye_layers();
    std::array<VkBufferImageCopy, 2> copies{};
    for (u32 layer = 0; layer < layers; ++layer) {
        copies[layer].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
        copies[layer].imageExtent = {surface.width, surface.height, 1};
    }
    vkCmdCopyBufferToImage(loads, out, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, layers, copies.data());
    if (surface.sixths != scale_one) {
        image_barrier(loads, surface.resolve, VK_IMAGE_ASPECT_COLOR_BIT, surface.resolve_layout,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        image_barrier(loads, surface.color, VK_IMAGE_ASPECT_COLOR_BIT, surface.color_layout,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        std::array<VkImageBlit, 2> blits{};
        for (u32 eye = 0; eye < eye_layers(); ++eye) {
            VkImageBlit &blit = blits[eye];
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, eye, 1};
            blit.srcOffsets[1] = {static_cast<i32>(surface.width), static_cast<i32>(surface.height), 1};
            blit.dstOffsets[1] = {static_cast<i32>(scaled(surface.width, surface.sixths)), static_cast<i32>(scaled(surface.height, surface.sixths)), 1};
        }
        vkCmdBlitImage(loads, surface.resolve, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, surface.color,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, eye_layers(), blits.data(), VK_FILTER_NEAREST);
    } else {
        image_barrier(loads, image, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    composing.loads.push_back({index, made});
    return true;
}

bool NVxx_renderer::take_compose_buffer(VkDeviceSize bytes, bool load, compose_buffer &made) {
    auto best = spare_composes.end();
    for (auto it = spare_composes.begin(); it != spare_composes.end(); ++it)
        if (it->load == load && it->bytes >= bytes && it->bytes / 2 <= bytes &&
            (best == spare_composes.end() || it->bytes < best->bytes)) best = it;
    if (best != spare_composes.end()) {
        made = *best;
        spare_composes.erase(best);
        return true;
    }
    VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    create.size = bytes;
    create.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo where{};
    where.usage = VMA_MEMORY_USAGE_AUTO;
    if (load) {
        if (overlay_check) where.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    } else {
        create.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        where.flags = (overlay_check ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                     : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT) |
                      VMA_ALLOCATION_CREATE_MAPPED_BIT;
    }
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &create, &where, &made.buffer, &allocation, &info) != VK_SUCCESS) return false;
    made.allocation = allocation;
    made.mapped = info.pMappedData;
    made.bytes = bytes;
    made.load = load;
    return true;
}

void NVxx_renderer::keep_compose_buffer(const compose_buffer &made) {
    spare_composes.push_back(made);
    VkDeviceSize kept = 0;
    for (const auto &spare : spare_composes) kept += spare.bytes;
    while (kept > spare_compose_bytes) {
        kept -= spare_composes.front().bytes;
        vmaDestroyBuffer(allocator, spare_composes.front().buffer, static_cast<VmaAllocation>(spare_composes.front().allocation));
        spare_composes.erase(spare_composes.begin());
    }
}

void NVxx_renderer::release_compose() {
    const auto release_buffer = [&](const compose_buffer &made) {
        if (!submissions.empty()) submissions.back().composed.push_back(made);
        else keep_compose_buffer(made);
    };
    const auto release_set = [&](VkDescriptorSet set) {
        if (!submissions.empty()) submissions.back().overlay_sets.push_back(set);
        else vkFreeDescriptorSets(ctx->device, overlay_pool, 1, &set);
    };
    if (composing.made.buffer) {
        release_buffer(composing.made);
        release_set(composing.set);
    }
    for (const auto &composed : composing.targets) release_set(composed.set);
    for (const auto &load : composing.loads) release_buffer(load.made);
    auto textures = std::move(composing.textures);
    auto unread = std::move(composing.unread);
    composing = {};
    composing.textures = std::move(textures);
    composing.unread = std::move(unread);
}

void NVxx_renderer::drop_composed_textures() {
    for (auto &[key, texture] : composing.textures)
        if (texture.image || texture.view) defer_destroy([this, old = texture]() mutable { destroy_texture(old); });
    composing.textures.clear();
    if (overlay_check) check_unread_textures();
    composing.unread.clear();
}

static void overlay_compare(const char *what, u32 address, const u8 *cpu, const u8 *gpu, size_t bytes, u64 &checked,
                            u64 &mismatches) {
    ++checked;
    size_t first = bytes, count = 0;
    for (size_t i = 0; i < bytes; ++i)
        if (cpu[i] != gpu[i]) {
            if (first == bytes) first = i;
            ++count;
        }
    if (!count) return;
    if (++mismatches <= 32)
        std::fprintf(stderr, "\n[overlay-check] %s %08x: %zu of %zu bytes differ, first at +%zx (cpu %02x, gpu %02x)\n", what,
                     address, count, bytes, first, cpu[first], gpu[first]);
}

void NVxx_renderer::check_composed(NVxx::render_batch &batch, std::vector<std::vector<u8>> &cpu_targets,
                                   const std::vector<std::vector<u8>> &cpu_textures) {
    finish_render();
    vmaInvalidateAllocation(allocator, static_cast<VmaAllocation>(composing.made.allocation), 0, VK_WHOLE_SIZE);
    const u8 *const gpu = static_cast<const u8 *>(composing.made.mapped);
    for (auto &composed : composing.targets) {
        overlay_compare("target memory", batch.targets[composed.target].state.color_offset, cpu_targets[composed.target].data(),
                        gpu + static_cast<size_t>(composed.memory_word) * 4, composed.memory_bytes, overlay_checked, overlay_mismatches);
        composed.checked = std::move(cpu_targets[composed.target]);
    }
    for (const auto &composed : composing.texture_words) {
        const auto &image = batch.textures[composed.texture];
        const std::vector<u8> &bytes = cpu_textures[composed.texture];
        overlay_compare("texture memory", image.key.offset, bytes.data(), gpu + static_cast<size_t>(composed.memory_word) * 4,
                        bytes.size(), overlay_checked, overlay_mismatches);
        NVxx::graphics::tex_stage_t stage{};
        stage.offset = image.key.offset;
        stage.format = image.key.format;
        stage.control1 = image.key.control1;
        stage.image_rect = image.key.image_rect;
        const NVxx::texture_layout layout = NVxx::layout_of(stage);
        // S3TC's blocks go to their image as memory holds them.
        if (composed.image == composed_image::blocks) continue;
        const u32 texel = composed.image == composed_image::words ? 2 : 4;
        size_t out = static_cast<size_t>(composed.output_word) * 4;
        for (u32 face = 0; face < layout.faces; ++face) {
            size_t read = layout.face_bytes * face;
            for (u32 level = 0; level < layout.levels; ++level) {
                const u32 w = std::max(layout.width >> level, 1u), h = std::max(layout.height >> level, 1u);
                const u32 d = layout.volume ? std::max(layout.depth >> level, 1u) : 1;
                std::vector<u8> pixels(static_cast<size_t>(w) * h * d * texel);
                const u8 *const from = bytes.data() + read;
                const bool decoded =
                    layout.volume ? NVxx::decode_volume_texels(layout.color, from, w, h, d, nullptr, 0, pixels.data())
                    : texel == 2  ? NVxx::decode_words(1, layout.linear, layout.pitch, from, w, h, pixels.data())
                                  : NVxx::decode_texels(layout.color, layout.linear, layout.pitch, from, w, h, nullptr, 0,
                                                        pixels.data());
                if (decoded)
                    overlay_compare("texture texels", image.key.offset, pixels.data(), gpu + out, pixels.size(), overlay_checked,
                                    overlay_mismatches);
                read += layout.level_bytes(level);
                out += pixels.size();
            }
        }
    }
}

// The textures the batch was not to read from memory: a draw that did made an image of the memory (get_texture).
void NVxx_renderer::check_unread_textures() {
    for (const NVxx::texture_key &key : composing.unread) {
        ++overlay_checked;
        const auto found = textures.find(key);
        if (found == textures.end() || (!found->second.view && !found->second.undecodable)) continue;
        if (++overlay_mismatches <= 32)
            std::fprintf(stderr, "\n[overlay-check] texture %08x (format %02x) read from memory, its targets not composed in\n",
                         key.offset, (key.format >> 8) & 0xff);
    }
}

void NVxx_renderer::check_composed_loads(NVxx::render_batch &batch) {
    finish_render();
    for (const auto &load : composing.loads) {
        const auto composed = std::find_if(composing.targets.begin(), composing.targets.end(),
                                           [&](const composed_target &t) { return t.target == load.target; });
        const auto &target = batch.targets[load.target];
        gpu_surface *surface = get_surface(target.state);
        if (composed == composing.targets.end() || composed->checked.empty() || !surface || !load.made.mapped) continue;
        std::vector<u8> rows = composed->checked;
        const u32 bytes = surface_pixel_bytes(surface->format);
        if (target.memory_type == 2) {
            const u32 log_u = (target.state.format >> 16) & 0xff, log_v = target.state.format >> 24;
            rows.assign(static_cast<size_t>(target.memory_pitch) * target.height, 0);
            NVxx::unswizzle_rect(composed->checked.data(), NVxx::swizzle_for(1u << log_u, 1u << log_v), target.width,
                                 target.height, NVxx::surface_bytes(target.state.format), rows.data(), target.memory_pitch);
        }
        std::vector<u32> pixels(static_cast<size_t>(surface->width) * surface->height, 0xff000000u);
        for (u32 y = 0; y < surface->height; ++y) {
            const size_t row = static_cast<size_t>(y) * target.memory_pitch;
            if (row + static_cast<size_t>(surface->width) * bytes > rows.size()) break;
            rgba_row_from_surface(surface->format, bytes, rows.data() + row, surface->width, pixels.data() + static_cast<size_t>(y) * surface->width);
        }
        vmaInvalidateAllocation(allocator, static_cast<VmaAllocation>(load.made.allocation), 0, VK_WHOLE_SIZE);
        overlay_compare("target pixels", target.state.color_offset, reinterpret_cast<const u8 *>(pixels.data()),
                        static_cast<const u8 *>(load.made.mapped), pixels.size() * 4, overlay_checked, overlay_mismatches);
    }
}

void NVxx_renderer::read_targets(NVxx::render_batch &batch, std::shared_ptr<std::vector<NVxx::stored_target>> stores) {
    if (!initialized || batch.targets.empty()) return;
    finish_render();
    recording_readbacks = std::make_shared<readback_set>();
    recording_readbacks->stores = std::move(stores);
    const auto set = recording_readbacks;
    VkCommandBuffer command = begin_command();
    record_readbacks(batch, command);
    render_ready = nullptr;
    recording_readbacks.reset();
    submit_and_wait(command);
    convert_readbacks(*set);
}

void NVxx_renderer::convert_readbacks(readback_set &set) {
    static constexpr i32 bayer[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    auto &stores = *set.stores;
    for (auto &copy : set.targets) {
        const bool dither = copy.dithered && copy.bytes == 2;
        const size_t count = static_cast<size_t>(copy.width) * copy.height;
        vmaInvalidateAllocation(allocator, static_cast<VmaAllocation>(copy.allocation), 0, count * 4);
        const u32 *const image = static_cast<const u32 *>(copy.mapped);
        NVxx::stored_target stored{copy.state, copy.width, copy.height, copy.bytes, {}, {}};
        stored.rows.resize(count * copy.bytes);
        const bool narrow = NVxx::narrow_target(copy.state.format);
        if (narrow) {
            // B8 stores the image's blue; G8B8 blue in byte 0 and green in byte 1.
            u8 *const out = stored.rows.data();
            if (copy.bytes == 1)
                for (size_t i = 0; i < count; ++i) out[i] = static_cast<u8>(image[i] >> 16);
            else
                for (size_t i = 0; i < count; ++i) {
                    out[i * 2] = static_cast<u8>(image[i] >> 16);
                    out[i * 2 + 1] = static_cast<u8>(image[i] >> 8);
                }
        } else if (copy.bytes == 2) {
            static const auto levels = [] {
                std::array<std::array<std::array<u8, 256>, 17>, 2> table{};
                for (u32 cell = 0; cell < 17; ++cell)
                    for (u32 v = 0; v < 256; ++v) {
                        const auto scale = [&](u32 maximum) {
                            return cell == 16 ? (v * maximum + 127) / 255
                                              : std::min(maximum, (v * maximum * 32 + (2 * cell + 1) * 255) / (255 * 32));
                        };
                        table[0][cell][v] = static_cast<u8>(scale(31));
                        table[1][cell][v] = static_cast<u8>(scale(63));
                    }
                return table;
            }();
            const u32 color = copy.state.format & 0xf;
            const bool r5g6b5 = color == 3;
            const u16 spare = color == 2 ? 0x8000 : 0;
            for (u32 y = 0; y < copy.height; ++y) {
                const u32 *source = image + static_cast<size_t>(y) * copy.width;
                u8 *row = stored.rows.data() + static_cast<size_t>(y) * copy.width * 2;
                for (u32 x = 0; x < copy.width; ++x) {
                    const u32 cell = dither ? static_cast<u32>(bayer[y & 3][x & 3]) : 16;
                    const auto &five = levels[0][cell];
                    const u32 rgba = source[x];
                    const u32 r = five[rgba & 0xff], b = five[rgba >> 16 & 0xff];
                    const u16 value = r5g6b5 ? static_cast<u16>(r << 11 | levels[1][cell][rgba >> 8 & 0xff] << 5 | b)
                                             : static_cast<u16>(spare | r << 10 | five[rgba >> 8 & 0xff] << 5 | b);
                    std::memcpy(row + static_cast<size_t>(x) * 2, &value, 2);
                }
            }
        } else {
            // The 32-bit formats: the top byte is alpha, its half with the X1A7 formats, or the spare bits.
            u32 *const out = reinterpret_cast<u32 *>(stored.rows.data());
            const auto convert = [&](auto top) {
                for (size_t i = 0; i < count; ++i) {
                    const u32 rgba = image[i];
                    out[i] = top(rgba) | (rgba & 0xff00u) | (rgba & 0xffu) << 16 | (rgba >> 16 & 0xffu);
                }
            };
            switch (copy.state.format & 0xf) {
                case 4: convert([](u32) { return 0u; }); break;
                case 5: convert([](u32) { return 0xff000000u; }); break;
                case 6: convert([](u32 rgba) { return (rgba >> 25) << 24; }); break;
                case 7: convert([](u32 rgba) { return 0x80000000u | (rgba >> 25) << 24; }); break;
                default: convert([](u32 rgba) { return rgba & 0xff000000u; }); break;
            }
        }
        // The CRTC scans out no B8 or G8B8 picture.
        if (set.full_precision && !narrow) stored.rgba.assign(image, image + count);
        stores.push_back(std::move(stored));
        spare_readbacks.push_back(copy);
    }
    set.targets.clear();
}
#endif

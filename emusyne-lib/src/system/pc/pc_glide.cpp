#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <utility>

#include "pc_bus.h"

namespace PC {

#ifdef PC_GLIDE_TEXTURE_PROFILE
struct glide_texture_frontend_profile {
    u64 guest_copy_calls{}, guest_copy_bytes{};
    u64 decode_texture_calls{}, decode_pixel_calls{}, decode_pixels{};
    u64 hash_pixels{}, palette_refreshes{}, palette_updates{};
    u64 texture_clones{}, cloned_payload_bytes{};

    ~glide_texture_frontend_profile() {
        fprintf(stderr,
                "[glide-tex-profile/frontend] guest-copy=%llu/%lluB "
                "decode=%llu pixel-calls=%llu pixels=%llu hash-pixels=%llu "
                "palette-refresh=%llu palette-updates=%llu clones=%llu/%lluB\n",
                static_cast<unsigned long long>(guest_copy_calls),
                static_cast<unsigned long long>(guest_copy_bytes),
                static_cast<unsigned long long>(decode_texture_calls),
                static_cast<unsigned long long>(decode_pixel_calls),
                static_cast<unsigned long long>(decode_pixels),
                static_cast<unsigned long long>(hash_pixels),
                static_cast<unsigned long long>(palette_refreshes),
                static_cast<unsigned long long>(palette_updates),
                static_cast<unsigned long long>(texture_clones),
                static_cast<unsigned long long>(cloned_payload_bytes));
    }
};

static glide_texture_frontend_profile glide_tex_profile{};

static u64 texture_payload_bytes(const glide_texture &texture) {
    u64 bytes = texture.raw.size() + texture.rgba.size() * sizeof(u32);
    for (const auto &level : texture.levels)
        bytes += level.raw.size() + level.rgba.size() * sizeof(u32);
    return bytes;
}

static void note_texture_clone(const glide_texture &texture) {
    glide_tex_profile.texture_clones++;
    glide_tex_profile.cloned_payload_bytes += texture_payload_bytes(texture);
}
#endif

static constexpr u8 GLIDE_REGISTER = 0x80;
static constexpr u32 GLIDE_REGISTER_MAGIC = 0x44494C47; // "GLID"
static constexpr u32 GLIDE_REGISTER_ACK = 0x314B4F47; // "GOK1"
static constexpr u32 GLIDE_PROTOCOL = 2;

enum glide_call : u8 {
#define GLIDE_CALL(id, name, bytes) GLIDE_##name = id,
#define GLIDE_CALL_WINOPEN(id, name, bytes) GLIDE_CALL(id, name, bytes)
#define GLIDE_CALL_FLOAT(id, name, bytes) GLIDE_CALL(id, name, bytes)
#define GLIDE_CALL_PREPARE(id, name, bytes) GLIDE_CALL(id, name, bytes)
#define GLIDE_CALL_REMEMBER_MIPMAP(id, name, bytes) GLIDE_CALL(id, name, bytes)
#define GLIDE_CALL_LFB_LOCK(id, name, bytes) GLIDE_CALL(id, name, bytes)
#include "pc_glide_calls.inc"
#undef GLIDE_CALL_LFB_LOCK
#undef GLIDE_CALL_REMEMBER_MIPMAP
#undef GLIDE_CALL_PREPARE
#undef GLIDE_CALL_FLOAT
#undef GLIDE_CALL_WINOPEN
#undef GLIDE_CALL
};

static const char *glide_call_name(u8 fn) {
    switch (fn) {
#define GLIDE_CALL(id, name, bytes) case id: return #name;
#define GLIDE_CALL_WINOPEN(id, name, bytes) GLIDE_CALL(id, name, bytes)
#define GLIDE_CALL_FLOAT(id, name, bytes) GLIDE_CALL(id, name, bytes)
#define GLIDE_CALL_PREPARE(id, name, bytes) GLIDE_CALL(id, name, bytes)
#define GLIDE_CALL_REMEMBER_MIPMAP(id, name, bytes) GLIDE_CALL(id, name, bytes)
#define GLIDE_CALL_LFB_LOCK(id, name, bytes) GLIDE_CALL(id, name, bytes)
#include "pc_glide_calls.inc"
#undef GLIDE_CALL_LFB_LOCK
#undef GLIDE_CALL_REMEMBER_MIPMAP
#undef GLIDE_CALL_PREPARE
#undef GLIDE_CALL_FLOAT
#undef GLIDE_CALL_WINOPEN
#undef GLIDE_CALL
        default: return "unknown";
    }
}

static i32 glide_call_stack_bytes(u8 fn) {
    switch (fn) {
#define GLIDE_CALL(id, name, bytes) case id: return bytes;
#define GLIDE_CALL_WINOPEN(id, name, bytes) GLIDE_CALL(id, name, bytes)
#define GLIDE_CALL_FLOAT(id, name, bytes) GLIDE_CALL(id, name, bytes)
#define GLIDE_CALL_PREPARE(id, name, bytes) GLIDE_CALL(id, name, bytes)
#define GLIDE_CALL_REMEMBER_MIPMAP(id, name, bytes) GLIDE_CALL(id, name, bytes)
#define GLIDE_CALL_LFB_LOCK(id, name, bytes) GLIDE_CALL(id, name, bytes)
#include "pc_glide_calls.inc"
#undef GLIDE_CALL_LFB_LOCK
#undef GLIDE_CALL_REMEMBER_MIPMAP
#undef GLIDE_CALL_PREPARE
#undef GLIDE_CALL_FLOAT
#undef GLIDE_CALL_WINOPEN
#undef GLIDE_CALL
        default: return -1;
    }
}

using glide_combine_row = std::array<u32, 5>;

static constexpr std::array<glide_combine_row, 17> simple_color_combine_rows{{
    {0, 0, 1, 2, 0}, {1, 0, 1, 2, 0}, {1, 0, 0, 2, 0}, {1, 0, 0, 2, 0},
    {3, 8, 1, 1, 0}, {3, 1, 1, 1, 0}, {3, 1, 0, 1, 0}, {3, 1, 0, 1, 0},
    {5, 1, 0, 1, 0}, {3, 3, 1, 1, 0}, {4, 3, 0, 1, 0}, {4, 8, 0, 1, 0},
    {6, 8, 0, 1, 0}, {7, 4, 1, 0, 0}, {4, 3, 0, 1, 0}, {5, 1, 0, 1, 0},
    {0, 0, 1, 2, 1},
}};
static constexpr std::array<glide_combine_row, 5> simple_alpha_source_rows{{
    {1, 0, 1, 2, 0}, {1, 0, 0, 2, 0}, {3, 8, 1, 1, 0}, {3, 1, 0, 1, 0},
    {0, 0, 1, 2, 0},
}};

bool core::glide_native_hypercall_plan(u8 fn, X86::native_hypercall_plan &plan) {
    plan = {};
    const auto add = [&](u32 argument, size_t field_offset,
                         X86::native_hypercall_store_kind kind =
                             X86::native_hypercall_store_kind::u32_value) {
        if (plan.stores >= X86::native_hypercall_plan::max_stores ||
            field_offset > UINT16_MAX)
            return false;
        plan.store[plan.stores++] = {
            .area_offset = static_cast<u16>(field_offset),
            .argument = static_cast<u8>(argument),
            .kind = kind,
        };
        return true;
    };
    constexpr size_t state_base = offsetof(glide_hypercall_acceleration, state);
#define GLIDE_STATE_OFFSET(field) (state_base + offsetof(glide_scalar_state, field))
    const auto add_array = [&](u32 count, size_t first) {
        for (u32 n = 0; n < count; n++)
            if (!add(n, first + n * sizeof(u32))) return false;
        return true;
    };
    const auto add_lookup = [&](const u32 *values, u32 rows, u32 valid_rows,
                                u32 default_row, size_t first) {
        if (!values || rows > UINT8_MAX || valid_rows > rows ||
            default_row >= rows || first > UINT16_MAX)
            return false;
        plan.lookup = {
            .values = values,
            .area_offset = static_cast<u16>(first),
            .argument = 0,
            .fields = 5,
            .rows = static_cast<u8>(rows),
            .valid_rows = static_cast<u8>(valid_rows),
            .default_row = static_cast<u8>(default_row),
        };
        return true;
    };

    switch (fn) {
        case GLIDE_grBufferNumPending:
            plan.eax_area_offset = offsetof(glide_hypercall_acceleration, header) +
                                   offsetof(X86::native_hypercall_header, driver_word);
            plan.terminal = true;
            plan.cycles = 500;
            return true;
        case GLIDE_grDitherMode:
        case GLIDE_grErrorSetCallback:
            return true;
        case GLIDE_grSstControl:
            plan.eax_value = 1;
            return true;
        case GLIDE_grConstantColorValue:
            return add(0, GLIDE_STATE_OFFSET(constant_color));
        case GLIDE_grColorMask:
            return add(0, GLIDE_STATE_OFFSET(color_rgb),
                       X86::native_hypercall_store_kind::bool_value) &&
                   add(1, GLIDE_STATE_OFFSET(color_alpha),
                       X86::native_hypercall_store_kind::bool_value);
        case GLIDE_grAlphaBlendFunction:
            return add_array(4, GLIDE_STATE_OFFSET(alpha_blend));
        case GLIDE_grFogMode:
            return add(0, GLIDE_STATE_OFFSET(fog_mode));
        case GLIDE_grFogColorValue:
            return add(0, GLIDE_STATE_OFFSET(fog_color));
        case GLIDE_grCullMode:
            return add(0, GLIDE_STATE_OFFSET(cull_mode));
        case GLIDE_grClipWindow:
            return add_array(4, GLIDE_STATE_OFFSET(clip_x0));
        case GLIDE_grDepthMask:
            return add(0, GLIDE_STATE_OFFSET(depth_write),
                       X86::native_hypercall_store_kind::bool_value);
        case GLIDE_grDepthBufferFunction:
            return add(0, GLIDE_STATE_OFFSET(depth_function));
        case GLIDE_grDepthBufferMode:
            return add(0, GLIDE_STATE_OFFSET(depth_mode));
        case GLIDE_grColorCombine:
            return add_array(5, GLIDE_STATE_OFFSET(color_combine));
        case GLIDE_grAlphaCombine:
            return add_array(5, GLIDE_STATE_OFFSET(alpha_combine));
        case GLIDE_grAlphaTestFunction:
            return add(0, GLIDE_STATE_OFFSET(alpha_function));
        case GLIDE_grAlphaTestReferenceValue:
            return add(0, GLIDE_STATE_OFFSET(alpha_reference),
                       X86::native_hypercall_store_kind::u8_value);
        case GLIDE_guColorCombineFunction:
            return add_lookup(simple_color_combine_rows.front().data(),
                              simple_color_combine_rows.size(),
                              simple_color_combine_rows.size(), 0,
                              GLIDE_STATE_OFFSET(color_combine));
        case GLIDE_guAlphaSource:
            return add_lookup(simple_alpha_source_rows.front().data(),
                              simple_alpha_source_rows.size(),
                              simple_alpha_source_rows.size() - 1,
                              simple_alpha_source_rows.size() - 1,
                              GLIDE_STATE_OFFSET(alpha_combine));
        case GLIDE_grTexFilterMode:
            return add(1, GLIDE_STATE_OFFSET(texture_min_filter)) &&
                   add(2, GLIDE_STATE_OFFSET(texture_mag_filter));
        case GLIDE_grTexClampMode:
            return add(1, GLIDE_STATE_OFFSET(texture_clamp_s)) &&
                   add(2, GLIDE_STATE_OFFSET(texture_clamp_t));
        case GLIDE_grTexMipMapMode:
            return add(1, GLIDE_STATE_OFFSET(texture_mipmap_mode)) &&
                   add(2, GLIDE_STATE_OFFSET(texture_lod_blend));
        case GLIDE_grTexLodBiasValue:
            return add(1, GLIDE_STATE_OFFSET(texture_lod_bias));
        case GLIDE_grChromakeyValue:
            return add(0, GLIDE_STATE_OFFSET(chromakey_value));
        case GLIDE_grChromakeyMode:
            return add(0, GLIDE_STATE_OFFSET(chromakey_mode));
        case GLIDE_grDepthBiasLevel:
            return add(0, GLIDE_STATE_OFFSET(depth_bias));
        default:
            plan.host_service = glide_call_stack_bytes(fn) >= 0;
            return plan.host_service;
    }
#undef GLIDE_STATE_OFFSET
}

static bool add_overflows(u32 base, u32 size) {
    return size == 0 || base > 0xFFFFFFFFu - size;
}

static bool in_image(u32 address, u32 base, u32 size) {
    return !add_overflows(base, size) && address >= base && address - base < size;
}

#include "pc_glide/textures.inc"

static void simple_color_combine(glide_scalar_state &state, u32 function) {
    const auto &row = simple_color_combine_rows[
        function < simple_color_combine_rows.size() ? function : 0];
    std::copy(row.begin(), row.end(), state.color_combine);
}

static void simple_alpha_source(glide_scalar_state &state, u32 source) {
    const auto &row = simple_alpha_source_rows[
        source < simple_alpha_source_rows.size() - 1 ? source
                                                     : simple_alpha_source_rows.size() - 1];
    std::copy(row.begin(), row.end(), state.alpha_combine);
}

static void simple_texture_combine(glide_scalar_state &state, u32 function) {
    auto &combine = state.texture_combine;
    const auto set = [&](u32 rgb_function, u32 rgb_factor,
                         u32 alpha_function, u32 alpha_factor,
                         bool rgb_invert = false, bool alpha_invert = false) {
        combine.rgb_function = rgb_function;
        combine.rgb_factor = rgb_factor;
        combine.alpha_function = alpha_function;
        combine.alpha_factor = alpha_factor;
        combine.rgb_invert = rgb_invert;
        combine.alpha_invert = alpha_invert;
    };
    switch (function) {
        case 0: set(0, 0, 0, 0); break; // ZERO
        case 1: set(1, 0, 1, 0); break; // DECAL
        case 2: set(3, 8, 3, 8); break; // OTHER
        case 3: set(4, 8, 4, 8); break; // ADD
        case 4: set(3, 1, 3, 1); break; // MULTIPLY
        case 5: set(6, 8, 6, 8); break; // SUBTRACT
        case 10: set(0, 0, 0, 0, true, true); break; // ONE
        case 6: // DETAIL requires the neighboring TMU.
        case 7: // DETAIL_OTHER requires the neighboring TMU.
        case 8: // TRILINEAR_ODD requires split mip chains.
        case 9: // TRILINEAR_EVEN requires split mip chains.
        default:
            // Glide leaves the prior combine state in place when these
            // single-TMU-incompatible convenience modes cannot be applied.
            break;
    }
}

#include "pc_glide/publication.inc"

void core::glide_reset() {
    glide_acceleration() = {};
    glide.bind_pending_count(glide_acceleration().header.driver_word);
    glide.reset();
}

glide_hypercall_acceleration &core::glide_acceleration() {
    auto &area = cpu.hypercall_acceleration();
    return *std::launder(reinterpret_cast<glide_hypercall_acceleration *>(area.bytes.data()));
}

bool core::glide_hypercall(u8 fn) {
    auto &acceleration = glide_acceleration();
    auto &header = acceleration.header;
    auto &state = acceleration.state;
    auto &r = cpu.regs();
    const u32 next_ip = cpu.cs_base() + r.EIP;
    const u32 callsite = next_ip - 3;

    if (fn == GLIDE_REGISTER) {
        if (r.EAX != GLIDE_REGISTER_MAGIC || r.EDX != GLIDE_PROTOCOL)
        {
            return false;
        }

        const u32 image_base = r.EBX;
        const u32 image_size = r.ECX;
        if ((image_base & 0xFFF) || (image_size & 0xFFF) ||
            image_size < 0x1000 || image_size > 0x1000000 ||
            !in_image(callsite, image_base, image_size))
        {
            return false;
        }
        u8 trap[3]{};
        if (!guest_read(callsite, trap, sizeof trap) ||
            trap[0] != 0x0F || trap[1] != 0xFF || trap[2] != GLIDE_REGISTER)
        {
            return false;
        }

        header.image_base = image_base;
        header.image_size = image_size;
        header.registered = true;
        r.EAX = GLIDE_REGISTER_ACK;
        return true;
    }

    if (!header.registered || !in_image(callsite, header.image_base, header.image_size)) {
        return false;
    }

    const i32 argument_bytes = glide_call_stack_bytes(fn);
    if (argument_bytes < 0) {
        fprintf(stderr,
                "[glide] reject unknown call %02x at %08x in registered image %08x+%08x\n",
                fn, callsite, header.image_base, header.image_size);
        return false;
    }

    header.calls++;
    header.last_call = fn;
    if (fn == GLIDE_grBufferNumPending) {
        r.EAX = glide.num_pending_swaps();
        return true;
    }
    const u32 stack = cpu.ss_base() + r.ESP;
    u32 return_address = 0;
    if (!guest_read(stack, &return_address, sizeof return_address)) {
        fprintf(stderr,
                "[glide-call-fault] %s (%02x) call=%08x unreadable stack=%08x "
                "SS:ESP=%04x:%08x expected-pop=%d\n",
                glide_call_name(fn), fn, callsite, stack, r.SS, r.ESP,
                argument_bytes);
        r.EAX = 0;
        return true;
    }

    const char *failure_reason = "handler rejected call";
    u32 failure_address = 0;
    u32 failure_size = 0;
    const auto note_failure = [&](const char *reason, u32 address, u32 size) {
        failure_reason = reason;
        failure_address = address;
        failure_size = size;
        return false;
    };
    const auto read_guest = [&](u32 address, void *destination, u32 size) {
        return guest_read(address, destination, size) ||
               note_failure("unreadable guest input", address, size);
    };
    const auto write_guest = [&](u32 address, const void *source, u32 size) {
        return guest_write(address, source, size) ||
               note_failure("unwritable guest output", address, size);
    };
    const auto argument = [&](u32 index, u32 &value) {
        const u32 address = stack + 4 + index * 4;
        return read_guest(address, &value, sizeof value);
    };
    const auto read_vertex = [&](u32 address, glide_vertex &vertex) {
        if (!read_guest(address, &vertex, sizeof vertex)) return false;
        vertex.x = screen_coordinate(vertex.x);
        vertex.y = screen_coordinate(vertex.y);
        // With no ST/W hint, Glide broadcasts the FBI's W coordinate to
        // TMU0. Applications are therefore allowed to leave tmuvtx[0].oow
        // unset. Only GR_STWHINT_W_DIFF_TMU0 makes that field independent.
        if (!(glide.stw_hints & (1u << 1)))
            vertex.tmu[0].oow = vertex.oow;
        return true;
    };
    const auto lfb_transfer = [&](bool upload, std::vector<u32> &rgba) {
        if (!glide.lfb_access)
            return note_failure("LFB renderer unavailable", 0, 0);
        glide_lfb_request request{};
        request.pending = glide.take_pending();
        request.rgba = std::move(rgba);
        request.upload = upload;
        if (!glide.lfb_access(request))
            return note_failure("LFB renderer transfer failed", 0, 0);
        rgba = std::move(request.rgba);
        return true;
    };
    const auto apply_texture_sampling = [&]() {
        return;
    };
    const auto ensure_current_texture_palette = [&]() {
        glide.texture = refresh_texture_palette(glide, glide.texture);
    };
    const auto render_state = [&]() {
        glide_render_state result{};
        static_cast<glide_scalar_state &>(result) = state;
        result.texture = glide.texture;
        return result;
    };


    const bool call_succeeded = [&]() -> bool {
      switch (fn) {
        case GLIDE_grGlideInit:
            state = {};
            glide.texture.reset();
            glide.building = {};
            glide.clear_pending_swaps();
            glide.stw_hints = 0;
            glide.gamma = 1.0f;
            r.EAX = 0;
            return true;

        case GLIDE_grGlideShutdown:
            glide.window_open = false;
            glide.clear_pending_swaps();
            r.EAX = 0;
            return true;

        case GLIDE_grGlideGetVersion: {
            u32 destination = 0;
            if (!argument(0, destination)) return false;
            static constexpr char version[] = "Emusyne Glide 2.46";
            if (!write_guest(destination, version, sizeof version)) return false;
            r.EAX = 0;
            return true;
        }

        case GLIDE_grSstQueryHardware: {
            u32 destination = 0;
            if (!argument(0, destination)) return false;

            // Glide 2.4 GrHwConfiguration: one Voodoo Graphics board, 4 MB FBI, one TMU with 4 MB.
            u32 configuration[37]{};
            configuration[0] = 1; // num_sst
            configuration[1] = 0; // GR_SSTTYPE_VOODOO
            configuration[2] = 4; // fbRam
            configuration[3] = 1; // fbiRev
            configuration[4] = 1; // nTexelfx
            configuration[5] = 0; // sliDetect
            configuration[6] = 1; // tmuRev
            configuration[7] = 4; // tmuRam
            if (!write_guest(destination, configuration, sizeof configuration)) return false;
            r.EAX = 1;
            return true;
        }

        case GLIDE_grSstQueryBoards: {
            u32 destination = 0;
            if (!argument(0, destination)) return false;
            const u32 one_board = 1;
            if (!write_guest(destination, &one_board, sizeof one_board)) return false;
            r.EAX = 1;
            return true;
        }

        case GLIDE_grSstSelect:
            r.EAX = 0;
            return true;

        case GLIDE_grSstWinOpen: {
            u32 resolution = 7;
            if (!argument(1, resolution)) return false;
            static constexpr u16 dimensions[][2] = {
                {320, 200}, {320, 240}, {400, 256}, {512, 384},
                {640, 200}, {640, 350}, {640, 400}, {640, 480},
                {800, 600}, {960, 720}, {856, 480}, {512, 256},
                {1024, 768}, {1280, 1024}, {1600, 1200}, {400, 300},
            };
            glide.window_open = true;
            state = {};
            glide.texture.reset();
            glide.building = {};
            glide.clear_pending_swaps();
            glide.gamma = 1.0f;
            if (resolution < 16) {
                glide.building.width = dimensions[resolution][0];
                glide.building.height = dimensions[resolution][1];
            }
            state.clip_x1 = glide.building.width;
            state.clip_y1 = glide.building.height;
            r.EAX = 1;
            return true;
        }

        case GLIDE_grSstWinClose:
            glide.window_open = false;
            glide.clear_pending_swaps();
            r.EAX = 0;
            return true;

        case GLIDE_grSstScreenWidth:
            r.EAX = glide.building.width;
            return true;

        case GLIDE_grSstScreenHeight:
            r.EAX = glide.building.height;
            return true;

        case GLIDE_grBufferClear: {
            u32 color = 0, alpha = 0, depth = 0;
            if (!argument(0, color) || !argument(1, alpha) || !argument(2, depth)) return false;
            glide_clear clear{};
            clear.triangle_index =
                static_cast<u32>(glide.building.triangles.size());
            clear.color = (alpha << 24) | (color & 0x00FFFFFF);
            clear.depth = static_cast<u16>(depth);
            clear.depth_mode = state.depth_mode;
            clear.clip_x0 = state.clip_x0;
            clear.clip_y0 = state.clip_y0;
            clear.clip_x1 = state.clip_x1;
            clear.clip_y1 = state.clip_y1;
            clear.color_write = state.color_rgb;
            clear.depth_write = state.depth_write;
            if (clear.color_write || clear.depth_write)
                glide.building.clears.push_back(clear);
            r.EAX = 0;
            return true;
        }

        case GLIDE_grBufferSwap: {
            u32 swap_interval = 0;
            if (!argument(0, swap_interval)) return false;
            glide.queue_swap(swap_interval, clock.master_frame, clock.now());
            if (swap_interval && glide.num_pending_swaps() >= GLIDE_SWAP_PENDING_WAIT) {
                glide_swap_stall = true;
                request_cpu_boundary(false);
            }
            r.EAX = 0;
            return true;
        }

        case GLIDE_grSstControl:
            r.EAX = 1;
            return true;

        case GLIDE_grConstantColorValue:
            if (!argument(0, state.constant_color)) return false;
            r.EAX = 0;
            return true;

        case GLIDE_grColorMask: {
            u32 rgb = 0, alpha = 0;
            if (!argument(0, rgb) || !argument(1, alpha)) return false;
            state.color_rgb = rgb != 0;
            state.color_alpha = alpha != 0;
            r.EAX = 0;
            return true;
        }

        case GLIDE_grDepthMask: {
            u32 enabled = 0;
            if (!argument(0, enabled)) return false;
            state.depth_write = enabled != 0;
            r.EAX = 0;
            return true;
        }

        case GLIDE_grDepthBufferMode:
            if (!argument(0, state.depth_mode)) return false;
            r.EAX = 0;
            return true;

        case GLIDE_grDepthBufferFunction:
            if (!argument(0, state.depth_function)) return false;
            r.EAX = 0;
            return true;

        case GLIDE_grDepthBiasLevel: {
            u32 value = 0;
            if (!argument(0, value)) return false;
            state.depth_bias = static_cast<i32>(value);
            r.EAX = 0;
            return true;
        }

        case GLIDE_grCullMode:
            if (!argument(0, state.cull_mode)) return false;
            r.EAX = 0;
            return true;

        case GLIDE_grAlphaTestReferenceValue: {
            u32 value = 0;
            if (!argument(0, value)) return false;
            state.alpha_reference = static_cast<u8>(value);
            r.EAX = 0;
            return true;
        }

        case GLIDE_grAlphaTestFunction:
            if (!argument(0, state.alpha_function)) return false;
            r.EAX = 0;
            return true;

        case GLIDE_grFogMode:
            if (!argument(0, state.fog_mode)) return false;
            r.EAX = 0;
            return true;

        case GLIDE_grFogColorValue:
            if (!argument(0, state.fog_color)) return false;
            r.EAX = 0;
            return true;

        case GLIDE_grTexClampMode: {
            u32 tmu = 0;
            if (!argument(0, tmu) ||
                !argument(1, state.texture_clamp_s) ||
                !argument(2, state.texture_clamp_t))
                return false;
            apply_texture_sampling();
            r.EAX = 0;
            return true;
        }

        case GLIDE_grTexFilterMode: {
            u32 tmu = 0;
            if (!argument(0, tmu) ||
                !argument(1, state.texture_min_filter) ||
                !argument(2, state.texture_mag_filter))
                return false;
            apply_texture_sampling();
            r.EAX = 0;
            return true;
        }

        case GLIDE_grFogTable: {
            u32 source = 0;
            if (!argument(0, source) ||
                !read_guest(source, state.fog_table.data(),
                            static_cast<u32>(state.fog_table.size())))
                return false;
            r.EAX = 0;
            return true;
        }

        case GLIDE_guFogTableIndexToW: {
            u32 index = 0;
            if (!argument(0, index)) return false;
            index = std::min(index, 63u);
            const f32 value =
                std::ldexp(1.0f, 3 + static_cast<i32>(index >> 2)) /
                static_cast<f32>(8 - (index & 3));
            std::memcpy(&r.EAX, &value, sizeof value);
            return true;
        }

        case GLIDE_grGammaCorrectionValue: {
            u32 bits = 0;
            if (!argument(0, bits)) return false;
            std::memcpy(&glide.gamma, &bits, sizeof bits);
            if (!(glide.gamma > 0.0f) || !std::isfinite(glide.gamma))
                glide.gamma = 1.0f;
            r.EAX = 0;
            return true;
        }

        case GLIDE_grDitherMode:
            r.EAX = 0;
            return true;

        case GLIDE_grChromakeyMode:
            if (!argument(0, state.chromakey_mode)) return false;
            r.EAX = 0;
            return true;

        case GLIDE_grChromakeyValue:
            if (!argument(0, state.chromakey_value)) return false;
            r.EAX = 0;
            return true;

        case GLIDE_grHints: {
            u32 hint = 0, value = 0;
            if (!argument(0, hint) || !argument(1, value)) return false;
            if (hint == 0) glide.stw_hints = value;
            r.EAX = 0;
            return true;
        }

        case GLIDE_grErrorSetCallback:
            r.EAX = 0;
            return true;

        case GLIDE_grClipWindow:
            if (!argument(0, state.clip_x0) || !argument(1, state.clip_y0) ||
                !argument(2, state.clip_x1) || !argument(3, state.clip_y1))
                return false;
            r.EAX = 0;
            return true;

        case GLIDE_grAlphaBlendFunction:
            for (u32 i = 0; i < 4; i++)
                if (!argument(i, state.alpha_blend[i])) return false;
            r.EAX = 0;
            return true;

        case GLIDE_grAlphaCombine:
            for (u32 i = 0; i < 5; i++)
                if (!argument(i, state.alpha_combine[i])) return false;
            r.EAX = 0;
            return true;

        case GLIDE_guAlphaSource: {
            u32 source = 0;
            if (!argument(0, source)) return false;
            simple_alpha_source(state, source);
            r.EAX = 0;
            return true;
        }

        case GLIDE_grColorCombine:
            for (u32 i = 0; i < 5; i++)
                if (!argument(i, state.color_combine[i])) return false;
            r.EAX = 0;
            return true;

        case GLIDE_guColorCombineFunction: {
            u32 function = 0;
            if (!argument(0, function)) return false;
            simple_color_combine(state, function);
            r.EAX = 0;
            return true;
        }

        case GLIDE_grTexCombineFunction: {
            u32 tmu = 0, function = 0;
            if (!argument(0, tmu) || !argument(1, function)) return false;
            if (tmu == 0) simple_texture_combine(state, function);
            r.EAX = 0;
            return true;
        }

        case GLIDE_grTexCombine: {
            u32 values[7]{};
            for (u32 index = 0; index < 7; index++)
                if (!argument(index, values[index])) return false;
            if (values[0] == 0) {
                auto &combine = state.texture_combine;
                combine.rgb_function = values[1];
                combine.rgb_factor = values[2];
                combine.alpha_function = values[3];
                combine.alpha_factor = values[4];
                combine.rgb_invert = values[5] != 0;
                combine.alpha_invert = values[6] != 0;
            }
            r.EAX = 0;
            return true;
        }

        case GLIDE_guTexCombineFunction: {
            u32 tmu = 0, function = 0;
            if (!argument(0, tmu) || !argument(1, function)) return false;
            if (tmu == 0) simple_texture_combine(state, function);
            r.EAX = 0;
            return true;
        }

        case GLIDE_guTexMemReset:
            glide.textures.clear();
            glide.texture.reset();
            r.EAX = 0;
            return true;

        case GLIDE_guTexAllocateMemory: {
            u32 values[15]{};
            for (u32 i = 0; i < 15; i++)
                if (!argument(i, values[i])) return false;
            if (!values[2] || !values[3] || values[2] > 4096 || values[3] > 4096 ||
                glide.textures.size() >= 1024) {
                r.EAX = 0xFFFFFFFF;
                return true;
            }
            auto texture = std::make_shared<glide_texture>();
            texture->id = static_cast<u32>(glide.textures.size()) + 1;
            texture->width = values[2];
            texture->height = values[3];
            texture->format = values[4];
            texture->mipmap_mode = values[5];
            texture->small_lod = values[6];
            texture->large_lod = values[7];
            texture->aspect_ratio = values[8];
            texture->clamp_s = values[9];
            texture->clamp_t = values[10];
            texture->min_filter = values[11];
            texture->mag_filter = values[12];
            glide.textures.push_back(texture);
            r.EAX = texture->id;
            return true;
        }

        case GLIDE_guTexDownloadMipMap: {
            u32 id = 0, source = 0, ncc = 0;
            if (!argument(0, id) || !argument(1, source) || !argument(2, ncc)) return false;
            if (!id || id > glide.textures.size()) return false;
#ifdef PC_GLIDE_TEXTURE_PROFILE
            note_texture_clone(*glide.textures[id - 1]);
#endif
            auto texture = std::make_shared<glide_texture>(*glide.textures[id - 1]);
            const u32 bytes_per_pixel = texture->format < 8 ? 1 : 2;
            u64 offset = 0;
            for (u32 lod = texture->large_lod;
                 lod <= std::min(texture->small_lod, 8u); lod++) {
                u32 level_width = 1, level_height = 1;
                texture_dimensions(lod, texture->aspect_ratio,
                                   level_width, level_height);
                const u64 byte_count =
                    static_cast<u64>(level_width) * level_height * bytes_per_pixel;
                if (!source || offset + byte_count > 32 * 1024 * 1024)
                    return false;
                const u32 level_index = lod - texture->large_lod;
                auto &level = texture->levels[level_index];
                level.lod = lod;
                level.width = level_width;
                level.height = level_height;
                auto &raw = level_index == 0 ? texture->raw : level.raw;
                if (level_index == 0) {
                    level.raw.clear();
                    level.rgba.clear();
                }
                raw.resize(static_cast<size_t>(byte_count));
                if (!read_guest(source + static_cast<u32>(offset), raw.data(),
                                static_cast<u32>(byte_count)))
                    return false;
#ifdef PC_GLIDE_TEXTURE_PROFILE
                glide_tex_profile.guest_copy_calls++;
                glide_tex_profile.guest_copy_bytes += byte_count;
#endif
                offset += byte_count;
            }
            const auto &largest = texture->levels[0];
            texture->width = largest.width;
            texture->height = largest.height;
            decode_texture(*texture, glide.palette);
            texture->decoded_palette_revision = glide.palette_revision;
            glide.textures[id - 1] = texture;
            if (glide.texture && glide.texture->id == id)
                glide.texture = texture;
            r.EAX = 0;
            return true;
        }

        case GLIDE_guTexSource: {
            u32 id = 0;
            if (!argument(0, id)) return false;
            if (!id || id > glide.textures.size()) return false;
            std::shared_ptr<const glide_texture> texture =
                glide.textures[id - 1];
            glide.texture = std::move(texture);
            // A gu texture object owns its requested sampling policy. Publish that policy into
            // the TMU state when selected; later grTex* calls update the TMU state directly.
            state.texture_clamp_s = glide.texture->clamp_s;
            state.texture_clamp_t = glide.texture->clamp_t;
            state.texture_min_filter = glide.texture->min_filter;
            state.texture_mag_filter = glide.texture->mag_filter;
            state.texture_mipmap_mode = glide.texture->mipmap_mode;
            state.texture_lod_blend = glide.texture->lod_blend;
            state.texture_lod_bias = glide.texture->lod_bias;
            r.EAX = 0;
            return true;
        }

        case GLIDE_grTexDownloadTablePartial: {
            u32 tmu = 0, type = 0, source = 0, first = 0, last = 0;
            if (!argument(0, tmu) || !argument(1, type) || !argument(2, source) ||
                !argument(3, first) || !argument(4, last))
                return false;
            if (type != 2 || first > last || last >= glide.palette.size()) {
                r.EAX = 0;
                return true;
            }
            std::array<u32, 256> incoming{};
            const u32 count = last - first + 1;
            if (!read_guest(source, incoming.data(), count * sizeof(u32)))
                return false;
            bool changed = false;
            for (u32 offset = 0; offset < count; offset++) {
                changed |= glide.palette[first + offset] != incoming[offset];
                glide.palette[first + offset] = incoming[offset];
            }
            if (changed) {
#ifdef PC_GLIDE_TEXTURE_PROFILE
                glide_tex_profile.palette_updates++;
#endif
                glide.palette_revision++;
            }
            r.EAX = 0;
            return true;
        }

        case GLIDE_grTexDownloadTable: {
            u32 tmu = 0, type = 0, source = 0;
            if (!argument(0, tmu) || !argument(1, type) || !argument(2, source))
                return false;
            if (type == 2) {
                std::array<u32, 256> incoming{};
                if (!read_guest(source, incoming.data(),
                                static_cast<u32>(sizeof incoming)))
                    return false;
                const bool changed = incoming != glide.palette;
                glide.palette = incoming;
                if (changed) {
#ifdef PC_GLIDE_TEXTURE_PROFILE
                    glide_tex_profile.palette_updates++;
#endif
                    glide.palette_revision++;
                }
            }
            r.EAX = 0;
            return true;
        }

        case GLIDE_grTexMinAddress:
            r.EAX = 0;
            return true;

        case GLIDE_grTexMaxAddress:
            r.EAX = 4 * 1024 * 1024 - 1;
            return true;

        case GLIDE_grTexCalcMemRequired: {
            u32 small_lod = 0, large_lod = 0, aspect = 0, format = 0;
            if (!argument(0, small_lod) || !argument(1, large_lod) ||
                !argument(2, aspect) || !argument(3, format))
                return false;
            const u32 first = std::min(small_lod, large_lod);
            const u32 last = std::min(std::max(small_lod, large_lod), 8u);
            u32 bytes = 0;
            for (u32 lod = first; lod <= last; lod++)
                bytes += texture_level_bytes(lod, aspect, format);
            r.EAX = (bytes + 7) & ~7u;
            return true;
        }

        case GLIDE_grTexDownloadMipMapLevel:
        case GLIDE_grTexDownloadMipMapLevelPartial: {
            u32 values[10]{};
            const u32 count =
                fn == GLIDE_grTexDownloadMipMapLevelPartial ? 10 : 8;
            for (u32 index = 0; index < count; index++)
                if (!argument(index, values[index])) return false;
            const u32 address = values[1];
            const u32 lod = values[2];
            const u32 large_lod = values[3];
            const u32 aspect = values[4];
            const u32 format = values[5];
            const u32 source = values[7];
            if (lod < large_lod || lod > 8) {
                r.EAX = 0;
                return true;
            }
            u32 width = 1, height = 1;
            texture_dimensions(lod, aspect, width, height);
            const u32 bytes_per_pixel = format < 8 ? 1 : 2;
            auto found = std::find_if(
                glide.textures.begin(), glide.textures.end(),
                [&](const auto &texture) { return texture->address == address; });
            auto texture = found == glide.textures.end()
                               ? std::make_shared<glide_texture>()
                               : std::make_shared<glide_texture>(**found);
#ifdef PC_GLIDE_TEXTURE_PROFILE
            if (found != glide.textures.end()) note_texture_clone(**found);
#endif
            texture->address = address;
            texture->id = found == glide.textures.end()
                              ? static_cast<u32>(glide.textures.size()) + 1
                              : (*found)->id;
            texture->format = format;
            texture->large_lod = large_lod;
            texture->small_lod = std::max(texture->small_lod, lod);
            texture->aspect_ratio = aspect;
            auto &level = texture->levels[lod - large_lod];
            level.lod = lod;
            level.width = width;
            level.height = height;
            const bool top_level = lod == large_lod;
            auto &raw = top_level ? texture->raw : level.raw;
            if (top_level) {
                texture->width = width;
                texture->height = height;
                level.raw.clear();
                level.rgba.clear();
            }
            raw.resize(static_cast<size_t>(width) * height * bytes_per_pixel);
            u32 first_row = 0, last_row = height - 1;
            if (fn == GLIDE_grTexDownloadMipMapLevelPartial) {
                first_row = std::min(values[8], height - 1);
                last_row = std::min(values[9], height - 1);
                if (first_row > last_row) {
                    r.EAX = 0;
                    return true;
                }
            }
            const u32 row_bytes = width * bytes_per_pixel;
            const u32 copy_bytes = (last_row - first_row + 1) * row_bytes;
            if (!read_guest(source, raw.data() + first_row * row_bytes,
                            copy_bytes))
                return false;
#ifdef PC_GLIDE_TEXTURE_PROFILE
            glide_tex_profile.guest_copy_calls++;
            glide_tex_profile.guest_copy_bytes += copy_bytes;
#endif
            if (lod == large_lod) {
                texture->width = width;
                texture->height = height;
            }
            const bool paletted = format == 5 || format == 14;
            const bool levels_current = found != glide.textures.end() &&
                (*found)->format == format && (*found)->large_lod == large_lod &&
                (!paletted || (*found)->decoded_palette_revision == glide.palette_revision);
            decode_texture(*texture, glide.palette,
                           levels_current ? static_cast<i32>(lod - large_lod) : -1);
            texture->decoded_palette_revision = glide.palette_revision;
            if (found == glide.textures.end())
                glide.textures.push_back(texture);
            else
                *found = texture;
            if (glide.texture && glide.texture->address == address)
                glide.texture = texture;
            r.EAX = 0;
            return true;
        }

        case GLIDE_grTexSource: {
            u32 tmu = 0, address = 0, even_odd = 0, info = 0;
            if (!argument(0, tmu) || !argument(1, address) ||
                !argument(2, even_odd) || !argument(3, info))
                return false;
            auto found = std::find_if(
                glide.textures.begin(), glide.textures.end(),
                [&](const auto &texture) { return texture->address == address; });
            glide.texture = found == glide.textures.end()
                ? nullptr
                : *found;
            apply_texture_sampling();
            r.EAX = 0;
            return true;
        }

        case GLIDE_grTexMipMapMode: {
            u32 tmu = 0;
            if (!argument(0, tmu) ||
                !argument(1, state.texture_mipmap_mode) ||
                !argument(2, state.texture_lod_blend))
                return false;
            apply_texture_sampling();
            r.EAX = 0;
            return true;
        }

        case GLIDE_grTexLodBiasValue: {
            u32 tmu = 0, bits = 0;
            if (!argument(0, tmu) || !argument(1, bits)) return false;
            std::memcpy(&state.texture_lod_bias, &bits, sizeof bits);
            apply_texture_sampling();
            r.EAX = 0;
            return true;
        }

        case GLIDE_grDrawTriangle:
        case GLIDE_guDrawTriangleWithClip: {
            u32 pointers[3]{};
            for (u32 i = 0; i < 3; i++)
                if (!argument(i, pointers[i])) return false;
            if (glide.building.triangles.size() >= 1'000'000) return false;
            glide_triangle triangle{};
            for (u32 i = 0; i < 3; i++)
                if (!read_vertex(pointers[i], triangle.vertex[i])) return false;
            ensure_current_texture_palette();
            triangle.state = render_state();
            glide.building.triangles.push_back(triangle);
            r.EAX = 1;
            return true;
        }

        case GLIDE_grDrawLine: {
            u32 pointers[2]{};
            if (!argument(0, pointers[0]) || !argument(1, pointers[1]))
                return false;
            glide_vertex endpoint[2]{};
            if (!read_vertex(pointers[0], endpoint[0]) ||
                !read_vertex(pointers[1], endpoint[1]))
                return false;
            ensure_current_texture_palette();
            const f32 dx = endpoint[1].x - endpoint[0].x;
            const f32 dy = endpoint[1].y - endpoint[0].y;
            const f32 length = std::hypot(dx, dy);
            const f32 x_offset = length > 0.0f ? -0.5f * dy / length : 0.5f;
            const f32 y_offset = length > 0.0f ? 0.5f * dx / length : 0.5f;
            glide_vertex corners[4]{
                endpoint[0], endpoint[0], endpoint[1], endpoint[1]
            };
            corners[0].x += x_offset;
            corners[0].y += y_offset;
            corners[1].x -= x_offset;
            corners[1].y -= y_offset;
            corners[2].x += x_offset;
            corners[2].y += y_offset;
            corners[3].x -= x_offset;
            corners[3].y -= y_offset;
            glide_render_state line_state = render_state();
            line_state.cull_mode = 0;
            glide_triangle first{};
            first.vertex[0] = corners[0];
            first.vertex[1] = corners[1];
            first.vertex[2] = corners[2];
            first.state = line_state;
            glide.building.triangles.push_back(std::move(first));
            glide_triangle second{};
            second.vertex[0] = corners[2];
            second.vertex[1] = corners[1];
            second.vertex[2] = corners[3];
            second.state = std::move(line_state);
            glide.building.triangles.push_back(std::move(second));
            r.EAX = 0;
            return true;
        }

        case GLIDE_grDrawPolygonVertexList:
        case GLIDE_grDrawPlanarPolygonVertexList: {
            u32 count = 0, source = 0;
            if (!argument(0, count) || !argument(1, source)) return false;
            if (count < 3 || count > 65536) {
                r.EAX = 0;
                return true;
            }
            glide_vertex first{}, previous{}, current{};
            if (!read_vertex(source, first) ||
                !read_vertex(source + sizeof(glide_vertex), previous))
                return false;
            ensure_current_texture_palette();
            for (u32 index = 2; index < count; index++) {
                if (!read_vertex(source + index * sizeof(glide_vertex), current))
                    return false;
                glide_triangle triangle{};
                triangle.vertex[0] = first;
                triangle.vertex[1] = previous;
                triangle.vertex[2] = current;
                triangle.state = render_state();
                glide.building.triangles.push_back(std::move(triangle));
                previous = current;
            }
            r.EAX = 0;
            return true;
        }

        case GLIDE_grLfbLock: {
            const u32 staging = r.EAX;
            u32 type = 0, buffer = 0, requested_mode = 0, origin = 0;
            u32 pixel_pipeline = 0, info = 0, info_size = 0;
            if (!argument(0, type) || !argument(1, buffer) ||
                !argument(2, requested_mode) || !argument(3, origin) ||
                !argument(4, pixel_pipeline) || !argument(5, info) ||
                !read_guest(info, &info_size, sizeof info_size))
                return false;
            const u32 width = glide.building.width;
            const u32 height = glide.building.height;
            const bool write_lock = (type & 1u) != 0;
            if (!staging || info_size != 20 || (type & ~0x11u) ||
                buffer > 1 || (origin > 1 && origin != 0xFF) ||
                pixel_pipeline || !width || !height ||
                width > 1600 || height > 1200 || glide.lfb_lock.active) {
                r.EAX = 0;
                return true;
            }
            if (origin == 0xFF) origin = 0;

            std::vector<u32> rgba;
            if (!lfb_transfer(false, rgba) ||
                rgba.size() != static_cast<size_t>(width) * height) {
                r.EAX = 0;
                return true;
            }
            const u32 stride = width * 2;
            std::vector<u16> pixels(static_cast<size_t>(width) * height);
            for (u32 y = 0; y < height; y++) {
                const u32 source_y = origin ? height - 1 - y : y;
                for (u32 x = 0; x < width; x++) {
                    const u32 pixel = rgba[static_cast<size_t>(source_y) * width + x];
                    const u32 red = pixel & 0xFF;
                    const u32 green = (pixel >> 8) & 0xFF;
                    const u32 blue = (pixel >> 16) & 0xFF;
                    pixels[static_cast<size_t>(y) * width + x] =
                        static_cast<u16>(((red >> 3) << 11) |
                                         ((green >> 2) << 5) |
                                         (blue >> 3));
                }
            }
            if (!write_guest(staging, pixels.data(),
                             static_cast<u32>(pixels.size() * sizeof(u16))))
                return false;
            const u32 result[5]{20, staging, stride, 0, origin};
            if (!write_guest(info, result, sizeof result)) return false;
            glide.lfb_lock = {
                staging, stride, buffer, origin, true, write_lock
            };
            r.EAX = 1;
            return true;
        }

        case GLIDE_grLfbUnlock: {
            u32 type = 0, buffer = 0;
            if (!argument(0, type) || !argument(1, buffer)) return false;
            const bool write_lock = (type & 1u) != 0;
            if ((type & ~0x11u) || !glide.lfb_lock.active ||
                glide.lfb_lock.write != write_lock ||
                glide.lfb_lock.buffer != buffer) {
                r.EAX = 0;
                return true;
            }
            if (write_lock) {
                const u32 width = glide.building.width;
                const u32 height = glide.building.height;
                std::vector<u16> pixels(static_cast<size_t>(width) * height);
                if (!read_guest(glide.lfb_lock.address, pixels.data(),
                                static_cast<u32>(pixels.size() * sizeof(u16))))
                    return false;
                std::vector<u32> rgba(static_cast<size_t>(width) * height);
                for (u32 y = 0; y < height; y++) {
                    const u32 destination_y =
                        glide.lfb_lock.origin ? height - 1 - y : y;
                    for (u32 x = 0; x < width; x++) {
                        const u16 pixel =
                            pixels[static_cast<size_t>(y) * width + x];
                        const u32 red = (pixel >> 11) & 31;
                        const u32 green = (pixel >> 5) & 63;
                        const u32 blue = pixel & 31;
                        rgba[static_cast<size_t>(destination_y) * width + x] =
                            (red * 255 / 31) |
                            ((green * 255 / 63) << 8) |
                            ((blue * 255 / 31) << 16) | 0xFF000000u;
                    }
                }
                if (!lfb_transfer(true, rgba)) {
                    r.EAX = 0;
                    return true;
                }
            }
            glide.lfb_lock = {};
            r.EAX = 1;
            return true;
        }

        case GLIDE_grLfbReadRegion: {
            u32 buffer = 0, source_x = 0, source_y = 0;
            u32 width = 0, height = 0, stride = 0, destination = 0;
            if (!argument(0, buffer) || !argument(1, source_x) ||
                !argument(2, source_y) || !argument(3, width) ||
                !argument(4, height) || !argument(5, stride) ||
                !argument(6, destination))
                return false;
            const u32 frame_width = glide.building.width;
            const u32 frame_height = glide.building.height;
            if (buffer > 1 || !width || !height || stride < width * 2u ||
                source_x > frame_width || width > frame_width - source_x ||
                source_y > frame_height || height > frame_height - source_y ||
                height - 1u > (UINT32_MAX - width * 2u) / stride) {
                r.EAX = 0;
                return true;
            }
            std::vector<u32> rgba;
            if (!lfb_transfer(false, rgba) ||
                rgba.size() !=
                    static_cast<size_t>(frame_width) * frame_height) {
                r.EAX = 0;
                return true;
            }
            const u32 output_size = (height - 1u) * stride + width * 2u;
            std::vector<u8> output(output_size);
            if (!read_guest(destination, output.data(), output_size))
                return false;
            for (u32 y = 0; y < height; y++) {
                for (u32 x = 0; x < width; x++) {
                    const u32 pixel =
                        rgba[static_cast<size_t>(source_y + y) * frame_width +
                             source_x + x];
                    const u32 red = pixel & 0xFF;
                    const u32 green = (pixel >> 8) & 0xFF;
                    const u32 blue = (pixel >> 16) & 0xFF;
                    const u16 packed =
                        static_cast<u16>(((red >> 3) << 11) |
                                         ((green >> 2) << 5) |
                                         (blue >> 3));
                    const size_t offset =
                        static_cast<size_t>(y) * stride + x * 2u;
                    output[offset] = static_cast<u8>(packed);
                    output[offset + 1] = static_cast<u8>(packed >> 8);
                }
            }
            if (!write_guest(destination, output.data(), output_size))
                return false;
            r.EAX = 1;
            return true;
        }

        case GLIDE_grTriStats: {
            u32 processed = 0, drawn = 0;
            if (!argument(0, processed) || !argument(1, drawn)) return false;
            const u32 count = static_cast<u32>(glide.building.triangles.size());
            if ((processed && !write_guest(processed, &count, sizeof count)) ||
                (drawn && !write_guest(drawn, &count, sizeof count)))
                return false;
            r.EAX = 0;
            return true;
        }

        case GLIDE_grSstPerfStats: {
            u32 destination = 0;
            if (!argument(0, destination)) return false;
            const u32 zero[5]{};
            if (destination && !write_guest(destination, zero, sizeof zero)) return false;
            r.EAX = 0;
            return true;
        }

        default:
            r.EAX = 0;
            return true;
      }
    }();

    if (!call_succeeded) {
        fprintf(stderr,
                "[glide-call-fault] %s id=%02x call=%08x ret=%08x "
                "SS:ESP=%04x:%08x expected-pop=%d reason=%s "
                "address=%08x size=%u; call claimed (no synthetic #UD)\n",
                glide_call_name(fn), fn, callsite, return_address, r.SS,
                r.ESP, argument_bytes, failure_reason, failure_address,
                failure_size);
        r.EAX = 0;
    }
    return true;
}

} // namespace PC

#include <stdint.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

enum { GLIDE_REGISTER = 0x80 };

#define GLIDE_REGISTER_MAGIC 0x44494C47u
#define GLIDE_REGISTER_ACK 0x314B4F47u
#define GLIDE_PROTOCOL 2u
static uint32_t glide_image_size(HINSTANCE image) {
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)image;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const IMAGE_NT_HEADERS *nt =
        (const IMAGE_NT_HEADERS *)((const uint8_t *)image + dos->e_lfanew);
    return nt->Signature == IMAGE_NT_SIGNATURE ? nt->OptionalHeader.SizeOfImage : 0;
}

static int register_glide(HINSTANCE image) {
    register uint32_t eax __asm__("eax") = GLIDE_REGISTER_MAGIC;
    register uintptr_t ebx __asm__("ebx") = (uintptr_t)image;
    register uint32_t ecx __asm__("ecx") = glide_image_size(image);
    register uint32_t edx __asm__("edx") = GLIDE_PROTOCOL;
    __asm__ volatile(".byte 0x0f, 0xff, 0x80"
                     : "+a"(eax), "+c"(ecx)
                     : "b"(ebx), "d"(edx)
                     : "esi", "edi", "memory");
    return eax == GLIDE_REGISTER_ACK;
}

BOOL WINAPI DllMain(HINSTANCE image, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) return register_glide(image);
    return TRUE;
}

// Real Glide code necessarily accesses caller buffers in the caller process.
static __attribute__((noinline, used)) void glide_touch(const void *address, uint32_t size) {
    uint32_t cursor = (uint32_t)(uintptr_t)address;
    uint32_t last;
    volatile uint8_t value = 0;
    if (!cursor || !size || cursor > UINT32_MAX - (size - 1)) return;
    last = cursor + size - 1;
    for (;;) {
        value ^= *(volatile const uint8_t *)(uintptr_t)cursor;
        cursor = (cursor | 0xFFFu) + 1u;
        if (!cursor || cursor > last) break;
    }
    (void)value;
}

static __attribute__((noinline, used)) void glide_touch_write(
    void *address, uint32_t size) {
    uint32_t cursor = (uint32_t)(uintptr_t)address;
    uint32_t last;
    if (!cursor || !size || cursor > UINT32_MAX - (size - 1)) return;
    last = cursor + size - 1;
    for (;;) {
        volatile uint8_t *destination = (volatile uint8_t *)(uintptr_t)cursor;
        const uint8_t value = *destination;
        *destination = value;
        cursor = (cursor | 0xFFFu) + 1u;
        if (!cursor || cursor > last) break;
    }
}

static uint32_t glide_texture_level_bytes(
    uint32_t lod, uint32_t aspect, uint32_t format) {
    uint32_t size = lod <= 8 ? 256u >> lod : 1u;
    uint32_t width = size ? size : 1u;
    uint32_t height = width;
    if (aspect < 3) {
        height >>= 3 - aspect;
        if (!height) height = 1;
    } else if (aspect > 3) {
        width >>= aspect - 3;
        if (!width) width = 1;
    }
    return width * height * (format < 8 ? 1u : 2u);
}

typedef struct {
    uint32_t bytes;
    uint32_t format;
} glide_mipmap;

static volatile glide_mipmap glide_mipmaps[1024];
static uint32_t glide_width = 640;
static uint32_t glide_height = 480;
static uint8_t glide_lfb_buffer[1600u * 1200u * 2u];

static __attribute__((noinline, used)) void glide_remember_mipmap(
    uint32_t id, const uint32_t *stack) {
    uint32_t lod;
    uint32_t bytes = 0;
    const uint32_t small_lod = stack[7];
    const uint32_t large_lod = stack[8];
    if (!id || id > 1024 || large_lod > 8) return;
    for (lod = large_lod; lod <= small_lod && lod <= 8; lod++)
        bytes += glide_texture_level_bytes(lod, stack[9], stack[5]);
    glide_mipmaps[id - 1].bytes = bytes;
    glide_mipmaps[id - 1].format = stack[5];
}

// stack[0] is the DLL caller's return address and stack[1] is its first stdcall argument.
static __attribute__((noinline, used)) void glide_prepare_call(
    uint32_t id, const uint32_t *stack) {
    switch (id) {
        case 0x83: // grGlideGetVersion(version)
            glide_touch_write((void *)(uintptr_t)stack[1], 19);
            break;
        case 0x84: // grSstQueryHardware(configuration)
            glide_touch_write((void *)(uintptr_t)stack[1], 37u * 4u);
            break;
        case 0x86: { // grSstWinOpen(..., resolution, ...)
            static const uint16_t dimensions[][2] = {
                {320, 200}, {320, 240}, {400, 256}, {512, 384},
                {640, 200}, {640, 350}, {640, 400}, {640, 480},
                {800, 600}, {960, 720}, {856, 480}, {512, 256},
                {1024, 768}, {1280, 1024}, {1600, 1200}, {400, 300},
            };
            const uint32_t resolution = stack[2];
            if (resolution < 16) {
                glide_width = dimensions[resolution][0];
                glide_height = dimensions[resolution][1];
            }
            break;
        }
        case 0x91: { // guTexMemReset()
            uint32_t index;
            for (index = 0; index < 1024; index++) {
                glide_mipmaps[index].bytes = 0;
                glide_mipmaps[index].format = 0;
            }
            break;
        }
        case 0x94: // grTriStats(processed, drawn)
            glide_touch_write((void *)(uintptr_t)stack[1], 4);
            glide_touch_write((void *)(uintptr_t)stack[2], 4);
            break;
        case 0x97: // grSstPerfStats(stats)
            glide_touch_write((void *)(uintptr_t)stack[1], 5u * 4u);
            break;
        case 0x9A: // grDrawLine(a, b)
            glide_touch((const void *)(uintptr_t)stack[1], 60);
            glide_touch((const void *)(uintptr_t)stack[2], 60);
            break;
        case 0x9C: // grLfbLock(..., info)
            glide_touch_write((void *)(uintptr_t)stack[6], 5u * 4u);
            glide_touch_write(glide_lfb_buffer, glide_width * glide_height * 2u);
            break;
        case 0x9D: // grLfbUnlock(type, buffer)
            glide_touch(glide_lfb_buffer, glide_width * glide_height * 2u);
            break;
        case 0x9F: { // guTexDownloadMipMap(id, source, ncc)
            const uint32_t texture_id = stack[1];
            if (texture_id && texture_id <= 1024) {
                const volatile glide_mipmap *mipmap = &glide_mipmaps[texture_id - 1];
                glide_touch((const void *)(uintptr_t)stack[2], mipmap->bytes);
                if ((mipmap->format == 1 || mipmap->format == 9) && stack[3])
                    glide_touch((const void *)(uintptr_t)stack[3], 112);
            }
            break;
        }
        case 0xA0: { // grTexDownloadTablePartial(tmu, type, data, first, last)
            const uint32_t type = stack[2];
            const uint32_t first = stack[4];
            const uint32_t last = stack[5];
            if (first <= last)
                glide_touch((const void *)(uintptr_t)stack[3],
                            type == 2 ? (last - first + 1) * 4u : 112u);
            break;
        }
        case 0xAE: // grFogTable(table[64])
            glide_touch((const void *)(uintptr_t)stack[1], 64);
            break;
        case 0xAF: // guDrawTriangleWithClip(a, b, c)
        case 0xB0: // grDrawTriangle(a, b, c)
            glide_touch((const void *)(uintptr_t)stack[1], 60);
            glide_touch((const void *)(uintptr_t)stack[2], 60);
            glide_touch((const void *)(uintptr_t)stack[3], 60);
            break;
        case 0xB2: // grTexDownloadTable(tmu, type, data)
            glide_touch((const void *)(uintptr_t)stack[3],
                        stack[2] == 2 ? 256u * 4u : 112u);
            break;
        case 0xB4: { // grTexDownloadMipMapLevelPartial(..., data, first, last)
            const uint32_t first = stack[9];
            const uint32_t last = stack[10];
            uint32_t bytes = glide_texture_level_bytes(stack[3], stack[5], stack[6]);
            uint32_t height = stack[3] <= 8 ? 256u >> stack[3] : 1u;
            if (stack[5] < 3) height >>= 3 - stack[5];
            if (!height) height = 1;
            if (first <= last && first < height) {
                const uint32_t end = last < height ? last : height - 1;
                glide_touch((const void *)(uintptr_t)stack[8],
                            bytes / height * (end - first + 1));
            }
            break;
        }
        case 0xB5: // grTexDownloadMipMapLevel(..., data)
            glide_touch((const void *)(uintptr_t)stack[8],
                        glide_texture_level_bytes(stack[3], stack[5], stack[6]));
            break;
        case 0xBF: // grDrawPlanarPolygonVertexList(count, vertices)
        case 0xC3: // grDrawPolygonVertexList(count, vertices)
            if (stack[1] >= 3 && stack[1] <= 65536)
                glide_touch((const void *)(uintptr_t)stack[2], stack[1] * 60u);
            break;
        case 0xC1: // grSstQueryBoards(configuration->num_sst)
            glide_touch_write((void *)(uintptr_t)stack[1], 4);
            break;
        case 0xC5: // grTexSource(tmu, address, evenOdd, info)
            glide_touch((const void *)(uintptr_t)stack[4], 5u * 4u);
            break;
        case 0xC6: { // grLfbReadRegion(..., width, height, stride, destination)
            const uint32_t width = stack[4];
            const uint32_t height = stack[5];
            const uint32_t stride = stack[6];
            if (width && height && width <= 1600 && height <= 1200 &&
                stride >= width * 2u &&
                height - 1u <= (UINT32_MAX - width * 2u) / stride)
                glide_touch_write(
                    (void *)(uintptr_t)stack[7],
                    (height - 1u) * stride + width * 2u);
            break;
        }
        default:
            break;
    }
}

#define GLIDE_TRAP(name, id, pop)                                                \
    __asm__ volatile(".byte 0x0f, 0xff, " #id "\n\t.byte 0xc2, " #pop ", 0")

#define GLIDE_TRAP_PREPARE(name, id, pop)                                        \
    __asm__ volatile("pushfl\n\tpushal\n\tleal 36(%esp), %eax"                 \
                     "\n\tpushl %eax\n\tpushl $" #id                           \
                     "\n\tcall _glide_prepare_call\n\taddl $8, %esp"           \
                     "\n\tpopal\n\tpopfl"                                      \
                     "\n\t.byte 0x0f, 0xff, " #id                              \
                     "\n\t.byte 0xc2, " #pop ", 0")

#define GLIDE_TRAP_REMEMBER_MIPMAP(name, id, pop)                                \
    __asm__ volatile(".byte 0x0f, 0xff, " #id                                  \
                     "\n\tpushfl\n\tpushal\n\tleal 36(%esp), %eax"             \
                     "\n\tpushl %eax\n\tpushl 32(%esp)"                        \
                     "\n\tcall _glide_remember_mipmap\n\taddl $8, %esp"        \
                     "\n\tpopal\n\tpopfl"                                      \
                     "\n\t.byte 0xc2, " #pop ", 0")

#define GLIDE_TRAP_LFB_LOCK(name, id, pop)                                       \
    __asm__ volatile("pushfl\n\tpushal\n\tleal 36(%esp), %eax"                 \
                     "\n\tpushl %eax\n\tpushl $" #id                           \
                     "\n\tcall _glide_prepare_call\n\taddl $8, %esp"           \
                     "\n\tpopal\n\tpopfl"                                      \
                     "\n\tmovl $_glide_lfb_buffer, %eax"                       \
                     "\n\t.byte 0x0f, 0xff, " #id                              \
                     "\n\t.byte 0xc2, " #pop ", 0")

#define ARG(n) uint32_t n __attribute__((unused))

#define TRAP_0(name, id)                                                          \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(void) {  \
        __asm__ volatile(".byte 0x0f, 0xff, " #id "\n\tret");                   \
    }

#define TRAP_4(name, id)                                                        \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0)) { GLIDE_TRAP(name, id, 4); }
#define TRAP_8(name, id)                                                        \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1)) { GLIDE_TRAP(name, id, 8); }
#define TRAP_12(name, id)                                                       \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2)) { GLIDE_TRAP(name, id, 12); }
#define TRAP_16(name, id)                                                       \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3)) { GLIDE_TRAP(name, id, 16); }
#define TRAP_20(name, id)                                                       \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4)) { GLIDE_TRAP(name, id, 20); }
#define TRAP_24(name, id)                                                       \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4), ARG(a5)) {                \
        GLIDE_TRAP(name, id, 24);                                               \
    }
#define TRAP_28(name, id)                                                       \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4), ARG(a5), ARG(a6)) {       \
        GLIDE_TRAP(name, id, 28);                                               \
    }
#define TRAP_32(name, id)                                                       \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4), ARG(a5), ARG(a6),         \
        ARG(a7)) { GLIDE_TRAP(name, id, 32); }
#define TRAP_40(name, id)                                                       \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4), ARG(a5), ARG(a6),         \
        ARG(a7), ARG(a8), ARG(a9)) { GLIDE_TRAP(name, id, 40); }
#define TRAP_60(name, id)                                                       \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4), ARG(a5), ARG(a6),         \
        ARG(a7), ARG(a8), ARG(a9), ARG(a10), ARG(a11), ARG(a12), ARG(a13),     \
        ARG(a14)) { GLIDE_TRAP(name, id, 60); }

#define TRAP_FLOAT_4(name, id)                                                  \
    __declspec(dllexport) __attribute__((naked)) float __stdcall name(         \
        ARG(a0)) {                                                              \
        __asm__ volatile(".byte 0x0f, 0xff, " #id                              \
                         "\n\tmovl %eax, 4(%esp)"                              \
                         "\n\tflds 4(%esp)"                                    \
                         "\n\tret $4");                                        \
    }

#define PREPARE_4(name, id)                                                     \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0)) { GLIDE_TRAP_PREPARE(name, id, 4); }
#define PREPARE_0(name, id)                                                     \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(void) { \
        GLIDE_TRAP_PREPARE(name, id, 0);                                        \
    }
#define PREPARE_8(name, id)                                                     \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1)) { GLIDE_TRAP_PREPARE(name, id, 8); }
#define PREPARE_12(name, id)                                                    \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2)) { GLIDE_TRAP_PREPARE(name, id, 12); }
#define PREPARE_16(name, id)                                                    \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3)) { GLIDE_TRAP_PREPARE(name, id, 16); }
#define PREPARE_24(name, id)                                                    \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4), ARG(a5)) {                \
        GLIDE_TRAP_PREPARE(name, id, 24);                                      \
    }
#define PREPARE_28(name, id)                                                    \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4), ARG(a5), ARG(a6)) {       \
        GLIDE_TRAP_PREPARE(name, id, 28);                                      \
    }
#define PREPARE_20(name, id)                                                    \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4)) {                         \
        GLIDE_TRAP_PREPARE(name, id, 20);                                      \
    }
#define PREPARE_32(name, id)                                                    \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4), ARG(a5), ARG(a6),         \
        ARG(a7)) { GLIDE_TRAP_PREPARE(name, id, 32); }
#define PREPARE_40(name, id)                                                    \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4), ARG(a5), ARG(a6),         \
        ARG(a7), ARG(a8), ARG(a9)) { GLIDE_TRAP_PREPARE(name, id, 40); }

#define REMEMBER_MIPMAP_60(name, id)                                            \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4), ARG(a5), ARG(a6),         \
        ARG(a7), ARG(a8), ARG(a9), ARG(a10), ARG(a11), ARG(a12), ARG(a13),     \
        ARG(a14)) { GLIDE_TRAP_REMEMBER_MIPMAP(name, id, 60); }

#define LFB_LOCK_24(name, id)                                                    \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4), ARG(a5)) {                \
        GLIDE_TRAP_LFB_LOCK(name, id, 24);                                      \
    }

#ifdef GLIDE_ACTIVATE_WINDOW
#define GLIDE_CALL_WINOPEN(id, name, bytes)                                     \
    __declspec(dllexport) __attribute__((naked)) uint32_t __stdcall name(      \
        ARG(hwnd), ARG(resolution), ARG(refresh), ARG(color_format),            \
        ARG(origin), ARG(color_buffers), ARG(aux_buffers)) {                    \
        __asm__ volatile("pushfl\n\tpushal\n\tleal 36(%esp), %eax"             \
                         "\n\tpushl %eax\n\tpushl $" #id                       \
                         "\n\tcall _glide_prepare_call\n\taddl $8, %esp"       \
                         "\n\tpopal\n\tpopfl"                                  \
                         "\n\t.byte 0x0f, 0xff, " #id                          \
                         "\n\tpushl %eax"                                      \
                         "\n\tpushl 8(%esp)"                                   \
                         "\n\tcalll _SetForegroundWindow@4"                    \
                         "\n\tpushl 8(%esp)"                                   \
                         "\n\tcalll _SetActiveWindow@4"                        \
                         "\n\tpushl 8(%esp)"                                   \
                         "\n\tcalll _SetFocus@4"                               \
                         "\n\tpopl %eax"                                       \
                         "\n\tret $28");                                       \
    }
#else
#define GLIDE_CALL_WINOPEN(id, name, bytes) PREPARE_28(name, id)
#endif

#define GLIDE_CALL_I(id, name, bytes) TRAP_##bytes(name, id)
#define GLIDE_CALL(id, name, bytes) GLIDE_CALL_I(id, name, bytes)
#define GLIDE_CALL_FLOAT_I(id, name, bytes) TRAP_FLOAT_##bytes(name, id)
#define GLIDE_CALL_FLOAT(id, name, bytes) GLIDE_CALL_FLOAT_I(id, name, bytes)
#define GLIDE_CALL_PREPARE_I(id, name, bytes) PREPARE_##bytes(name, id)
#define GLIDE_CALL_PREPARE(id, name, bytes) GLIDE_CALL_PREPARE_I(id, name, bytes)
#define GLIDE_CALL_REMEMBER_MIPMAP_I(id, name, bytes) REMEMBER_MIPMAP_##bytes(name, id)
#define GLIDE_CALL_REMEMBER_MIPMAP(id, name, bytes)                             \
    GLIDE_CALL_REMEMBER_MIPMAP_I(id, name, bytes)
#define GLIDE_CALL_LFB_LOCK_I(id, name, bytes) LFB_LOCK_##bytes(name, id)
#define GLIDE_CALL_LFB_LOCK(id, name, bytes) GLIDE_CALL_LFB_LOCK_I(id, name, bytes)
#include "pc_glide_calls.inc"

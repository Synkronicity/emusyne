#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "../resident/host_service_ids.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "whp_runtime.h"
#include "whp_code_memory.h"
#include "component/cpu/x86/native/common/recovery_unwind.h"
#include "helpers/test_env.h"
namespace {
constexpr unsigned unwind_service = host_memory::service_id::unwind;
struct request { std::array<uint64_t, 17> regs{}; uint64_t result{}; };
extern "C" void whp_capture_unwind_context(uint64_t *);
int invoke(void *, void *opaque) noexcept {
    auto &r = *static_cast<request *>(opaque);
    CONTEXT context{};
    context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    uint64_t *const fields[] = {&context.Rax, &context.Rcx, &context.Rdx, &context.Rbx,
        &context.Rsp, &context.Rbp, &context.Rsi, &context.Rdi, &context.R8, &context.R9,
        &context.R10, &context.R11, &context.R12, &context.R13, &context.R14, &context.R15, &context.Rip};
    for (size_t n = 0; n < r.regs.size(); ++n) *fields[n] = r.regs[n];
    const uint64_t stack_begin = context.Rsp;
    for (unsigned depth = 0; depth < 64 && context.Rip; ++depth) {
        if (whp::code_memory::contains(context.Rip, 1)) { r.result = context.Rip; return 0; }
        if ((context.Rsp & 7) || context.Rsp < stack_begin || context.Rsp - stack_begin > (1u << 20)) return -1;
        const uint64_t previous_sp = context.Rsp;
        DWORD64 image_base{};
        if (auto *entry = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr)) {
            void *handler_data{};
            DWORD64 frame{};
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, entry,
                            &context, &handler_data, &frame, nullptr);
        } else {
            // A Windows leaf has no unwind record and its return PC is at RSP.
            MEMORY_BASIC_INFORMATION info{};
            if (!VirtualQuery(reinterpret_cast<void *>(context.Rsp), &info, sizeof(info)) ||
                info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
                context.Rsp + 8 > reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize) return -1;
            std::memcpy(&context.Rip, reinterpret_cast<void *>(context.Rsp), 8);
            context.Rsp += 8;
        }
        if (context.Rsp <= previous_sp) return -1;
    }
    return -1;
}

struct image_tables {
    uintptr_t base{}, end{};
    const RUNTIME_FUNCTION *functions{};
    size_t count{};
    bool verify{};
} image;

bool load_image_tables() {
    const auto *base = reinterpret_cast<const uint8_t *>(GetModuleHandleW(nullptr));
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    const auto &tables = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (!tables.VirtualAddress || tables.Size < sizeof(RUNTIME_FUNCTION)) return false;
    image.base = reinterpret_cast<uintptr_t>(base);
    image.end = image.base + nt->OptionalHeader.SizeOfImage;
    image.functions = reinterpret_cast<const RUNTIME_FUNCTION *>(base + tables.VirtualAddress);
    image.count = tables.Size / sizeof(RUNTIME_FUNCTION);
    const char *verify = test_env("WHP_UNWIND_VERIFY");
    image.verify = verify && !std::strcmp(verify, "1");
    return true;
}

const RUNTIME_FUNCTION *find_function(uint32_t rva) {
    size_t low = 0, high = image.count;
    while (low < high) {
        const size_t mid = low + (high - low) / 2;
        const RUNTIME_FUNCTION &f = image.functions[mid];
        if (rva < f.BeginAddress) high = mid;
        else if (rva >= f.EndAddress) low = mid + 1;
        else return &f;
    }
    return nullptr;
}

// A call-site RIP: never inside an epilog's executed instructions; a return address precedes
// any epilog instruction.
bool unwind_frame(std::array<uint64_t, 17> &regs) {
    uint64_t &rsp = regs[4], &rip = regs[16];
    const auto load = [](uint64_t address) {
        uint64_t value;
        std::memcpy(&value, reinterpret_cast<const void *>(address), sizeof(value));
        return value;
    };
    const uint32_t rva = static_cast<uint32_t>(rip - image.base);
    const RUNTIME_FUNCTION *function = find_function(rva);
    if (!function) {
        // A leaf has no unwind record and its return PC is at RSP.
        rip = load(rsp);
        rsp += 8;
        return true;
    }
    const uint32_t prolog_offset = rva - function->BeginAddress;
    for (unsigned chain = 0; chain < 32; ++chain) {
        const auto *info = reinterpret_cast<const uint8_t *>(image.base + function->UnwindData);
        const uint8_t version = info[0] & 7, flags = info[0] >> 3;
        if (version != 1 && version != 2) return false;
        const uint8_t count = info[2], frame_register = info[3] & 15, frame_offset = info[3] >> 4;
        const auto *codes = reinterpret_cast<const uint16_t *>(info + 4);
        for (unsigned n = 0; n < count;) {
            const uint16_t code = codes[n];
            const uint8_t op = (code >> 8) & 15, op_info = code >> 12;
            // Chained records describe completed outer prolog work.
            const bool applies = chain != 0 || (code & 0xff) <= prolog_offset;
            switch (op) {
                case 0: // PUSH_NONVOL
                    if (applies) { regs[op_info] = load(rsp); rsp += 8; }
                    n += 1;
                    break;
                case 1: // ALLOC_LARGE
                    if (op_info == 0) {
                        if (applies) rsp += uint64_t(codes[n + 1]) * 8;
                        n += 2;
                    } else {
                        if (applies) rsp += codes[n + 1] | (uint64_t(codes[n + 2]) << 16);
                        n += 3;
                    }
                    break;
                case 2: // ALLOC_SMALL
                    if (applies) rsp += uint64_t(op_info) * 8 + 8;
                    n += 1;
                    break;
                case 3: // SET_FPREG
                    if (applies) rsp = regs[frame_register] - uint64_t(frame_offset) * 16;
                    n += 1;
                    break;
                case 4: // SAVE_NONVOL
                    if (applies) regs[op_info] = load(rsp + uint64_t(codes[n + 1]) * 8);
                    n += 2;
                    break;
                case 5: // SAVE_NONVOL_FAR
                    if (applies) regs[op_info] = load(rsp + (codes[n + 1] | (uint64_t(codes[n + 2]) << 16)));
                    n += 3;
                    break;
                case 6: // v2 EPILOG descriptor (not an unwind operation)
                    if (version != 2) return false;
                    n += 1;
                    break;
                case 8: n += 2; break; // SAVE_XMM128
                case 9: n += 3; break; // SAVE_XMM128_FAR
                default: return false; // PUSH_MACHFRAME or reserved
            }
        }
        if (!(flags & UNW_FLAG_CHAININFO)) break;
        function = reinterpret_cast<const RUNTIME_FUNCTION *>(codes + ((count + 1) & ~1u));
        if (chain == 31) return false;
    }
    rip = load(rsp);
    rsp += 8;
    return true;
}

bool local_lookup(std::array<uint64_t, 17> regs, uint64_t &result) {
    if (!image.count) return false;
    const uint64_t stack_begin = regs[4];
    for (unsigned depth = 0; depth < 64 && regs[16]; ++depth) {
        if (whp::code_memory::contains(regs[16], 1)) { result = regs[16]; return true; }
        if (regs[16] < image.base || regs[16] >= image.end) return false;
        if ((regs[4] & 7) || regs[4] < stack_begin || regs[4] - stack_begin > (1u << 20)) return false;
        const uint64_t previous_sp = regs[4];
        if (!unwind_frame(regs) || regs[4] <= previous_sp) return false;
    }
    return false;
}

uint64_t lookup(uint64_t pc, const uint64_t *gprs) noexcept {
    request r;
    if (gprs) { std::memcpy(r.regs.data(), gprs, 16 * sizeof(uint64_t)); r.regs[16] = pc; }
    else whp_capture_unwind_context(r.regs.data());
    if (whp::resident()) {
        uint64_t local{};
        const bool resolved = local_lookup(r.regs, local);
        if (resolved && !image.verify) return local;
        if (whp::call_host_service(unwind_service, &r)) return 0;
        if (resolved && local != r.result) {
            std::fprintf(stderr, "[whp-unwind] local/host mismatch rip=%llx local=%llx host=%llx\n",
                         static_cast<unsigned long long>(r.regs[16]),
                         static_cast<unsigned long long>(local),
                         static_cast<unsigned long long>(r.result));
            std::abort();
        }
    } else if (invoke(nullptr, &r)) return 0;
    return r.result;
}
}

namespace whp {
bool install_unwind_service() {
    if (!set_host_service(unwind_service, {nullptr, sizeof(request), &invoke})) return false;
    (void)load_image_tables();
    X86::native_recovery::unwind_return_pc = &lookup;
    return true;
}
}

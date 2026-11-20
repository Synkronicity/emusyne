#include <Hypervisor/Hypervisor.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <libkern/OSCacheControl.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <map>
#include <sys/mman.h>
#include <unistd.h>
#include <dlfcn.h>
#include <fcntl.h>

#define CHECK(call)                                                                     \
    do {                                                                                \
        hv_return_t rc_ = (call);                                                       \
        if (rc_ != HV_SUCCESS) {                                                        \
            fprintf(stderr, "FATAL %s:%d: %s = 0x%x\n", __FILE__, __LINE__, #call,      \
                    (unsigned)rc_);                                                     \
            exit(1);                                                                    \
        }                                                                               \
    } while (0)

struct slice_results {
    uint64_t a_ok;
    uint64_t b_iters;
    double a_math;
    char a_buf[128];
};
static slice_results g_res;
extern "C" {
void (*g_payload)();
uint64_t g_guest_stack_top;
uint64_t g_ttbr0, g_tcr, g_mair;
}

extern "C" void guest_entry();
extern "C" void guest_vectors();

asm(".globl _guest_entry\n"
    ".p2align 2\n"
    "_guest_entry:\n"
    "  adrp x9, _g_mair@PAGE\n"
    "  ldr  x9, [x9, _g_mair@PAGEOFF]\n"
    "  msr  MAIR_EL1, x9\n"
    "  adrp x9, _g_tcr@PAGE\n"
    "  ldr  x9, [x9, _g_tcr@PAGEOFF]\n"
    "  msr  TCR_EL1, x9\n"
    "  adrp x9, _g_ttbr0@PAGE\n"
    "  ldr  x9, [x9, _g_ttbr0@PAGEOFF]\n"
    "  msr  TTBR0_EL1, x9\n"
    "  adrp x9, _guest_vectors@PAGE\n"
    "  add  x9, x9, _guest_vectors@PAGEOFF\n"
    "  msr  VBAR_EL1, x9\n"
    "  mov  x9, #(3 << 20)\n" // CPACR_EL1.FPEN: no FP/SIMD traps at EL1
    "  msr  CPACR_EL1, x9\n"
    "  isb\n"
    "  mrs  x9, SCTLR_EL1\n"
    "  orr  x9, x9, #1\n" // M
    "  orr  x9, x9, #(1 << 2)\n" // C
    "  orr  x9, x9, #(1 << 12)\n" // I
    "  msr  SCTLR_EL1, x9\n"
    "  isb\n"
    "  adrp x9, _g_guest_stack_top@PAGE\n"
    "  ldr  x9, [x9, _g_guest_stack_top@PAGEOFF]\n"
    "  mov  sp, x9\n"
    "  adrp x9, _g_payload@PAGE\n"
    "  ldr  x9, [x9, _g_payload@PAGEOFF]\n"
    "  blr  x9\n"
    "  hvc  #1\n"
    "  b    .\n"
    // Vector table 2 KB aligned; EL1h sync +0x200.
    ".p2align 11\n"
    "_guest_vectors:\n"
    ".rept 4\n" // EL1t group
    "  mrs  x20, ESR_EL1\n"
    "  mrs  x21, ELR_EL1\n"
    "  mrs  x22, FAR_EL1\n"
    "  hvc  #0xF\n"
    "  b    .\n"
    ".balign 0x80\n"
    ".endr\n"
    // EL1h sync: SVC, EC 0x15
    "  mrs  x17, ESR_EL1\n"
    "  lsr  x9, x17, #26\n"
    "  cmp  x9, #0x15\n"
    "  b.ne 30f\n"
    "  hvc  #4\n"
    "  eret\n"
    "30:\n"
    "  mrs  x20, ESR_EL1\n"
    "  mrs  x21, ELR_EL1\n"
    "  mrs  x22, FAR_EL1\n"
    "  hvc  #0xF\n"
    "  b    .\n"
    ".balign 0x80\n"
    ".rept 11\n"
    "  mrs  x20, ESR_EL1\n"
    "  mrs  x21, ELR_EL1\n"
    "  mrs  x22, FAR_EL1\n"
    "  hvc  #0xF\n"
    "  b    .\n"
    ".balign 0x80\n"
    ".endr\n");

static void payload_a() {
    uint64_t ok = 0;
    char src[64], dst[64];
    for (int i = 0; i < 64; i++) src[i] = (char)(i * 7 + 1);
    memcpy(dst, src, sizeof src);
    if (!memcmp(dst, src, sizeof src) && strlen("identity-mapped") == 15) ok |= 1;
    // TLS through TPIDRRO_EL0
    errno = 42;
    if (errno == 42) ok |= 2;
    std::atomic<uint64_t> a{5};
    a.fetch_add(37, std::memory_order_acq_rel);
    if (a.load() == 42) ok |= 4;
    g_res.a_math = std::sqrt(2.0) * 100.0;
    if (g_res.a_math > 141.0 && g_res.a_math < 142.0) ok |= 8;
    snprintf(g_res.a_buf, sizeof g_res.a_buf, "el1 slice: %s %d %.3f", "ok", 42, 1.618);
    if (g_res.a_buf[0] == 'e') ok |= 16;
    g_res.a_ok = ok;
}

extern "C" { uint64_t g_host_pid; int g_fd_hosts; }
static void payload_b() {
    // libmalloc's xzone allocator keeps its metadata at tagged VAs near 0x5xxx_xxxxxxxx, beyond
    // the 40-bit IPA space. Darwin: getpid SVC 20, write SVC 4, pread SVC 153.
    uint64_t ok = 0;
    if ((uint64_t)getpid() == g_host_pid) ok |= 1;
    const char msg[] = "el1 slice payload B: write(2) proxied from EL1\n";
    if (write(2, msg, sizeof msg - 1) == (long)(sizeof msg - 1)) ok |= 2;
    char buf[32] = {};
    if (pread(g_fd_hosts, buf, 16, 0) == 16 && buf[0] != 0) ok |= 4;
    errno = 0;
    if (write(-1, buf, 1) == -1 && errno == EBADF) ok |= 8;
    g_res.b_iters = ok;
}

static void payload_c() {
    uint64_t n = 0;
    void *keep[128] = {};
    for (int i = 0; i < 65536; i++) {
        void *p = malloc((size_t)(32 + (i & 2047) * 16));
        if (!p) break;
        ((char *)p)[0] = (char)i;
        free(keep[i & 127]);
        keep[i & 127] = p;
        n++;
    }
    for (auto *p : keep) free(p);
    g_res.b_iters = (g_res.b_iters << 32) | n;
}

int main() {
    // Max IPA (40-bit = 1 TB): allocator arenas land in the hundreds-of-GB range and the
    // default 36-bit space (64 GB) cannot hold an identity map of a real process.
    hv_vm_config_t vmcfg = hv_vm_config_create();
    CHECK(hv_vm_config_set_ipa_size(vmcfg, 40));
    CHECK(hv_vm_create(vmcfg));
    os_release(vmcfg);
    hv_vcpu_t vcpu;
    hv_vcpu_exit_t *exit_info;
    CHECK(hv_vcpu_create(&vcpu, &exit_info, nullptr));

    uint64_t mapped = 0, regions = 0, max_va = 0, fails = 0, copied = 0;
    {
        mach_vm_address_t addr = 0;
        mach_vm_size_t size = 0;
        uint32_t depth = 0;
        for (;;) {
            vm_region_submap_info_data_64_t info;
            mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
            mach_vm_address_t query = addr;
            kern_return_t kr =
                mach_vm_region_recurse(mach_task_self(), &query, &size, &depth,
                                       (vm_region_recurse_info_t)&info, &count);
            if (kr != KERN_SUCCESS) break;
            if (info.is_submap) { depth++; continue; }
            addr = query;
            if (info.protection & VM_PROT_READ) {
                hv_memory_flags_t fl = HV_MEMORY_READ;
                if (info.protection & VM_PROT_WRITE) fl |= HV_MEMORY_WRITE;
                if (info.protection & VM_PROT_EXECUTE) fl |= HV_MEMORY_EXEC;
                hv_return_t mrc = hv_vm_map((void *)addr, addr, size, fl);
                if (mrc != HV_SUCCESS && !(info.protection & VM_PROT_WRITE)) {
                    // HVF maps only anonymous memory.
                    void *copy = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                                      MAP_ANON | MAP_PRIVATE, -1, 0);
                    if (copy != MAP_FAILED) {
                        memcpy(copy, (const void *)addr, size);
                        mrc = hv_vm_map(copy, addr, size, fl);
                        if (mrc == HV_SUCCESS) copied += size;
                        else munmap(copy, size);
                    }
                }
                if (mrc == HV_SUCCESS) {
                    mapped += size;
                    regions++;
                    if (addr + size > max_va) max_va = addr + size;
                } else if (fails < 12) {
                    fprintf(stderr, "  map FAIL %#llx+%#llx prot=%c%c%c rc=0x%x\n",
                            (unsigned long long)addr, (unsigned long long)size,
                            info.protection & VM_PROT_READ ? 'r' : '-',
                            info.protection & VM_PROT_WRITE ? 'w' : '-',
                            info.protection & VM_PROT_EXECUTE ? 'x' : '-', (unsigned)mrc);
                    fails++;
                }
            }
            addr += size;
        }
    }
    printf("step 8: identity-mapped %llu regions, %.2f GB (%.2f GB via anon copies), max VA %#llx\n",
           (unsigned long long)regions, mapped / 1073741824.0, copied / 1073741824.0,
           (unsigned long long)max_va);

    // 39-bit VA, T0SZ=25, starts at level 1: 512 x 1 GB.
    uint64_t *l1 = (uint64_t *)mmap(nullptr, 16384, PROT_READ | PROT_WRITE,
                                    MAP_ANON | MAP_PRIVATE, -1, 0);
    if (l1 == MAP_FAILED) { perror("mmap l1"); return 1; }
    for (uint64_t g = 0; g < 512; g++)
        l1[g] = (g << 30) | 0x701; // block, AttrIdx0, AF, SH=inner, EL1 RW
    CHECK(hv_vm_map(l1, (uint64_t)l1, 16384, HV_MEMORY_READ | HV_MEMORY_WRITE));
    g_ttbr0 = (uint64_t)l1;
    g_tcr = 0x19 | (1 << 8) | (1 << 10) | (3 << 12) | (25 << 16) | (1 << 23) |
            (2ull << 32); // T0SZ=25 4K WBWA inner, EPD1, IPS=40-bit
    g_mair = 0xFF;

    // commpage: kernel-injected, not enumerable, host-readable at its fixed VA. Its fields,
    // timebase factors, cpu counts, page sizes, are boot-static; time itself is read from
    // CNTVCT directly on arm64.
    {
        const uint64_t cp = 0x0000000FFFFFC000ull;
        void *cpc = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (cpc != MAP_FAILED) {
            memcpy(cpc, (const void *)cp, 16384);
            CHECK(hv_vm_map(cpc, cp, 16384, HV_MEMORY_READ));
        }
    }

    void *gstack = mmap(nullptr, 1 << 20, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (gstack == MAP_FAILED) { perror("mmap stack"); return 1; }
    CHECK(hv_vm_map(gstack, (uint64_t)gstack, 1 << 20, HV_MEMORY_READ | HV_MEMORY_WRITE));
    g_guest_stack_top = ((uint64_t)gstack + (1 << 20)) & ~15ull;
    uint64_t tpidrro;
    asm volatile("mrs %0, TPIDRRO_EL0" : "=r"(tpidrro));
    CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDRRO_EL0, tpidrro));
    CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, tpidrro));

    std::map<int64_t, uint64_t> svc_census;
    uint64_t demand_maps = 0, sysreg_traps = 0;
    auto run_payload = [&](void (*fn)(), const char *name) -> bool {
        g_payload = fn;
        CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5));
        CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, (uint64_t)&guest_entry));
        for (;;) {
            CHECK(hv_vcpu_run(vcpu));
            const uint64_t syn = exit_info->exception.syndrome;
            const unsigned ec = (unsigned)(syn >> 26) & 0x3F;
            const unsigned imm = (unsigned)(syn & 0xFFFF);
            if (exit_info->reason == HV_EXIT_REASON_EXCEPTION && (ec == 0x24 || ec == 0x20)) {
                const uint64_t fva = exit_info->exception.virtual_address;
                mach_vm_address_t q = fva;
                mach_vm_size_t sz = 0;
                uint32_t dep = 0;
                vm_region_submap_info_data_64_t info;
                mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
                if (mach_vm_region_recurse(mach_task_self(), &q, &sz, &dep,
                                           (vm_region_recurse_info_t)&info,
                                           &cnt) == KERN_SUCCESS &&
                    q <= fva && fva < q + sz && (info.protection & VM_PROT_READ)) {
                    hv_memory_flags_t fl = HV_MEMORY_READ;
                    if (info.protection & VM_PROT_WRITE) fl |= HV_MEMORY_WRITE;
                    if (info.protection & VM_PROT_EXECUTE) fl |= HV_MEMORY_EXEC;
                    hv_return_t mrc = hv_vm_map((void *)q, q, sz, fl);
                    if (mrc != HV_SUCCESS && !(info.protection & VM_PROT_WRITE)) {
                        void *copy = mmap(nullptr, sz, PROT_READ | PROT_WRITE,
                                          MAP_ANON | MAP_PRIVATE, -1, 0);
                        if (copy != MAP_FAILED) {
                            memcpy(copy, (const void *)q, sz);
                            mrc = hv_vm_map(copy, q, sz, fl);
                            if (mrc != HV_SUCCESS) munmap(copy, sz);
                        }
                    }
                    if (mrc == HV_SUCCESS) { demand_maps++; continue; }
                    fprintf(stderr, "  %s: demand-map %#llx+%#llx REFUSED rc=0x%x\n", name,
                            (unsigned long long)q, (unsigned long long)sz, (unsigned)mrc);
                }
            }
            if (exit_info->reason == HV_EXIT_REASON_EXCEPTION && ec == 0x18) {
                // Trapped MSR/MRS on an implementation-defined register: Apple S3_x_C15_x
                // space, reached by libplatform once code really runs at EL1.
                const uint32_t iss = (uint32_t)(syn & 0x1FFFFFF);
                if (iss & 1) { // read
                    const uint32_t rt = (iss >> 5) & 0x1F;
                    const uint32_t op0 = (iss >> 20) & 3, op2 = (iss >> 17) & 7,
                                   op1 = (iss >> 14) & 7, crn = (iss >> 10) & 0xF,
                                   crm = (iss >> 1) & 0xF;
                    uint64_t val = 0;
                    // Apple's self-synchronized virtual counter alias, mach_absolute_time: hand
                    // back the real counter or guest time runs backwards and libc falls into a
                    // gettimeofday-per-call fallback.
                    if (op0 == 3 && op1 == 4 && crn == 15 && crm == 10 && op2 == 6)
                        asm volatile("mrs %0, cntvct_el0" : "=r"(val));
                    if (rt != 31)
                        CHECK(hv_vcpu_set_reg(vcpu, (hv_reg_t)(HV_REG_X0 + rt), val));
                }
                uint64_t pc;
                CHECK(hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc));
                CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, pc + 4));
                sysreg_traps++;
                continue;
            }
            if (exit_info->reason != HV_EXIT_REASON_EXCEPTION || ec != 0x16) {
                uint64_t pc = 0, lr = 0;
                hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
                hv_vcpu_get_reg(vcpu, HV_REG_LR, &lr);
                Dl_info di{}, dl{};
                dladdr((void *)pc, &di);
                dladdr((void *)lr, &dl);
                fprintf(stderr, "  %s: syndrome=%016llx\n", name,
                        (unsigned long long)exit_info->exception.syndrome);
                fprintf(stderr,
                        "  %s: exit reason=%d EC=0x%02x va=%#llx pa=%#llx\n"
                        "    pc=%#llx (%s+%#llx in %s)\n    lr=%#llx (%s+%#llx)\n",
                        name, (int)exit_info->reason, ec,
                        (unsigned long long)exit_info->exception.virtual_address,
                        (unsigned long long)exit_info->exception.physical_address,
                        (unsigned long long)pc, di.dli_sname ? di.dli_sname : "?",
                        (unsigned long long)(pc - (uint64_t)di.dli_saddr),
                        di.dli_fname ? strrchr(di.dli_fname, '/') + 1 : "?",
                        (unsigned long long)lr, dl.dli_sname ? dl.dli_sname : "?",
                        (unsigned long long)(lr - (uint64_t)dl.dli_saddr));
                return false;
            }
            if (imm == 1) return true;
            if (imm == 4) {
                uint64_t x16, x0, x1, x2;
                CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X16, &x16));
                CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X0, &x0));
                CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X1, &x1));
                CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X2, &x2));
                svc_census[(int64_t)x16]++;
                uint64_t x3;
                CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X3, &x3));
                int64_t r = -1;
                bool handled = true;
                errno = 0;
                switch ((int64_t)x16) {
                    case 4: r = write((int)x0, (const void *)x1, (size_t)x2); break;
                    case 20: r = getpid(); break;
                    case 153: r = pread((int)x0, (void *)x1, (size_t)x2, (off_t)x3); break;
                    default: handled = false; break;
                }
                // Darwin libc stubs branch on the carry flag: clear C in the SVC frame's
                // SPSR_EL1 on success, set it and hand back errno on failure.
                uint64_t spsr;
                CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, &spsr));
                if (handled && r >= 0) {
                    spsr &= ~(1ull << 29);
                    CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0, (uint64_t)r));
                } else {
                    spsr |= 1ull << 29;
                    CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0,
                                          (uint64_t)(handled ? errno : 78 /*ENOSYS*/)));
                }
                CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, spsr));
                continue;
            }
            uint64_t esr = 0, elr = 0, far = 0;
            hv_vcpu_get_reg(vcpu, HV_REG_X20, &esr);
            hv_vcpu_get_reg(vcpu, HV_REG_X21, &elr);
            hv_vcpu_get_reg(vcpu, HV_REG_X22, &far);
            fprintf(stderr,
                    "  %s: in-guest exception ESR_EL1=%016llx (EC=0x%02llx) ELR=%#llx "
                    "FAR=%#llx\n",
                    name, (unsigned long long)esr, (unsigned long long)(esr >> 26) & 0x3F,
                    (unsigned long long)elr, (unsigned long long)far);
            return false;
        }
    };

    const bool a = run_payload(&payload_a, "payload A");
    printf("payload A (%s): checks=0x%llx sqrt2*100=%.3f buf=\"%s\"\n", a ? "ran" : "FAILED",
           (unsigned long long)g_res.a_ok, g_res.a_math, g_res.a_buf);
    g_host_pid = (uint64_t)getpid();
    g_fd_hosts = open("/etc/hosts", O_RDONLY);
    const bool b = run_payload(&payload_b, "payload B");
    printf("payload B (%s): proxy-checks=0x%llx (1=getpid 2=write 4=pread 8=EBADF path)\n",
           b ? "ran" : "FAILED", (unsigned long long)g_res.b_iters);
    const bool c = run_payload(&payload_c, "payload C");
    printf("payload C (%s): malloc-iters=%llu (mimalloc zone)\n", c ? "ran" : "FAILED",
           (unsigned long long)(g_res.b_iters & 0xFFFFFFFF));
    printf("demand-maps serviced: %llu; RAZ/WI sysreg traps: %llu\n",
           (unsigned long long)demand_maps, (unsigned long long)sysreg_traps);
    printf("SVC census (x16 -> count):\n");
    for (auto &[nr, cnt] : svc_census)
        printf("  %lld: %llu\n", (long long)nr, (unsigned long long)cnt);

    CHECK(hv_vcpu_destroy(vcpu));
    CHECK(hv_vm_destroy());
    const bool green = a && g_res.a_ok == 0x1F;
    printf(green ? "step 8: IDENTITY-MAPPED DARWIN SLICE GREEN (payload A full pass)\n"
                 : "step 8: NOT green\n");
    return green ? 0 : 1;
}

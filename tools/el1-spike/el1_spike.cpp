// hypervisor entitlement is mandatory; ad-hoc signature suffices locally

#include <Hypervisor/Hypervisor.h>
#include <mach/mach_time.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <libkern/OSCacheControl.h>
#include <thread>
#include <atomic>
#include <unistd.h>
#include <fcntl.h>

extern "C" const uint32_t g2_begin[], g2_end[];
asm(".globl _g2_begin, _g2_end\n"
    ".p2align 2\n"
    "_g2_begin:\n"
    // MAIR_EL1: attr0 = 0xFF normal WBWA
    "  mov  x1, #0xFF\n"
    "  msr  MAIR_EL1, x1\n"
    // TCR_EL1: T0SZ=25 (39-bit VA, 4K start level 1), IRGN0/ORGN0=WBWA, SH0=inner,
    // TG0=4K, EPD1=1 (no TTBR1 walks), IPS=40-bit
    "  mov  x2, #0x3519\n"
    "  movk x2, #0x99, lsl #16\n"
    "  movk x2, #0x2, lsl #32\n"
    "  msr  TCR_EL1, x2\n"
    "  mov  x3, #0x40000\n"
    "  msr  TTBR0_EL1, x3\n"
    "  mov  x4, #0x800\n"
    "  msr  VBAR_EL1, x4\n"
    "  isb\n"
    "  mrs  x5, SCTLR_EL1\n"
    "  orr  x5, x5, #1\n" // M
    "  orr  x5, x5, #(1 << 2)\n" // C
    "  orr  x5, x5, #(1 << 12)\n" // I
    "  msr  SCTLR_EL1, x5\n"
    "  isb\n"
    "  mov  x6, #0x80000\n"
    "  movz x7, #0xBEEF\n"
    "  movk x7, #0xDEAD, lsl #16\n"
    "  str  x7, [x6]\n"
    "  ldr  x8, [x6]\n"
    "  cmp  x7, x8\n"
    "  b.ne 1f\n"
    "  hvc  #1\n"
    "  b    .\n"
    "1: hvc  #2\n"
    "  b    .\n"
    // 16 entries, 0x80 apart; EL1h sync = +0x200
    ".balign 0x800\n"
    ".rept 16\n"
    ".balign 0x80\n"
    "  mrs  x20, ESR_EL1\n"
    "  mrs  x21, ELR_EL1\n"
    "  mrs  x22, FAR_EL1\n"
    "  hvc  #0xF\n"
    "  b    .\n"
    ".endr\n"
    ".balign 4\n"
    "_g2_end:\n");

extern "C" const uint32_t g3_begin[], g3_end[];
asm(".globl _g3_begin, _g3_end\n"
    ".p2align 2\n"
    "_g3_begin:\n"
    "  mov  x1, #0xFF\n"
    "  msr  MAIR_EL1, x1\n"
    "  mov  x2, #0x3519\n"
    "  movk x2, #0x99, lsl #16\n"
    "  movk x2, #0x2, lsl #32\n"
    "  msr  TCR_EL1, x2\n"
    "  mov  x3, #0x40000\n"
    "  msr  TTBR0_EL1, x3\n"
    "  mov  x4, #0x800\n"
    "  msr  VBAR_EL1, x4\n"
    "  isb\n"
    "  mrs  x5, SCTLR_EL1\n"
    "  orr  x5, x5, #1\n"
    "  orr  x5, x5, #(1 << 2)\n"
    "  orr  x5, x5, #(1 << 12)\n"
    "  msr  SCTLR_EL1, x5\n"
    "  isb\n"
    "  mov  x26, #0x180000\n"
    "  movz x27, #0x2C00\n"
    "  movk x27, #0x4, lsl #16\n"
    "  lsr  x28, x26, #12\n" // tlbi page operand
    "  mov  x15, #0x90000\n"
    "  mrs  x9, CNTFRQ_EL0\n"
    "  str  x9, [x15]\n"
    "  mov  x12, #4096\n"
    "  isb\n"
    "  mrs  x9, CNTVCT_EL0\n"
    "10:\n"
    "  dsb  ishst\n"
    "  tlbi vae1, x28\n"
    "  dsb  ish\n"
    "  isb\n"
    "  subs x12, x12, #1\n"
    "  b.ne 10b\n"
    "  isb\n"
    "  mrs  x10, CNTVCT_EL0\n"
    "  sub  x10, x10, x9\n"
    "  str  x10, [x15, #8]\n"
    "  movz x7, #0xBEEF\n"
    "  mov  x12, #2048\n"
    "  isb\n"
    "  mrs  x9, CNTVCT_EL0\n"
    "11:\n"
    "  str  x7, [x26]\n"
    "  str  xzr, [x27]\n"
    "  dsb  ishst\n"
    "  tlbi vae1, x28\n"
    "  dsb  ish\n"
    "  isb\n"
    "  subs x12, x12, #1\n"
    "  b.ne 11b\n"
    "  isb\n"
    "  mrs  x10, CNTVCT_EL0\n"
    "  sub  x10, x10, x9\n"
    "  str  x10, [x15, #16]\n"
    "  mov  x8, #0x180000\n"
    "  movk x8, #0x0783\n" // RO PTE: AF | SH | AP[2] | AttrIdx0 | page
    "  mov  x12, #2048\n"
    "  isb\n"
    "  mrs  x9, CNTVCT_EL0\n"
    "12:\n"
    "  str  x8, [x27]\n"
    "  dsb  ishst\n"
    "  tlbi vae1, x28\n"
    "  dsb  ish\n"
    "  isb\n"
    "  str  x7, [x26]\n"
    "  subs x12, x12, #1\n"
    "  b.ne 12b\n"
    "  isb\n"
    "  mrs  x10, CNTVCT_EL0\n"
    "  sub  x10, x10, x9\n"
    "  str  x10, [x15, #24]\n"
    "  dsb  ish\n"
    "  hvc  #1\n"
    "  b    .\n"
    "g3_abort:\n"
    "  mrs  x20, ESR_EL1\n"
    "  and  x21, x20, #0x3F\n" // FSC
    "  mrs  x22, FAR_EL1\n"
    "  lsr  x22, x22, #12\n"
    "  movz x20, #0x2000\n"
    "  movk x20, #0x4, lsl #16\n"
    "  add  x20, x20, x22, lsl #3\n"
    "  lsl  x22, x22, #12\n"
    "  orr  x22, x22, #0x400\n" // AF
    "  orr  x22, x22, #0x300\n" // SH inner
    "  orr  x22, x22, #3\n" // valid page, AttrIdx0, EL1 RW
    "  str  x22, [x20]\n"
    "  dsb  ish\n"
    "  and  x21, x21, #0x3C\n" // 0x0C..0x0F = permission fault
    "  cmp  x21, #0x0C\n"
    "  b.ne 13f\n"
    "  mrs  x20, FAR_EL1\n"
    "  lsr  x20, x20, #12\n"
    "  tlbi vae1, x20\n"
    "  dsb  ish\n"
    "13:\n"
    "  isb\n"
    "  eret\n"
    // entry 4: EL1h sync
    ".balign 0x800\n"
    ".rept 4\n"
    ".balign 0x80\n"
    "  mrs  x20, ESR_EL1\n"
    "  mrs  x21, ELR_EL1\n"
    "  mrs  x22, FAR_EL1\n"
    "  hvc  #0xF\n"
    "  b    .\n"
    ".endr\n"
    ".balign 0x80\n"
    "  b    g3_abort\n"
    ".rept 11\n"
    ".balign 0x80\n"
    "  mrs  x20, ESR_EL1\n"
    "  mrs  x21, ELR_EL1\n"
    "  mrs  x22, FAR_EL1\n"
    "  hvc  #0xF\n"
    "  b    .\n"
    ".endr\n"
    ".balign 4\n"
    "_g3_end:\n");

// ACTLR_EL1 EnTSO, bit 1: the Apple TSO enable
extern "C" const uint32_t g4_begin[], g4_end[];
asm(".globl _g4_begin, _g4_end\n"
    ".p2align 2\n"
    "_g4_begin:\n"
    "  mov  x4, #0x800\n"
    "  msr  VBAR_EL1, x4\n"
    "  isb\n"
    "  mrs  x0, ACTLR_EL1\n"
    "  orr  x1, x0, #2\n"
    "  msr  ACTLR_EL1, x1\n"
    "  isb\n"
    "  mrs  x2, ACTLR_EL1\n"
    "  hvc  #1\n"
    "  b    .\n"
    ".balign 0x800\n"
    ".rept 16\n"
    ".balign 0x80\n"
    "  mrs  x20, ESR_EL1\n"
    "  mrs  x21, ELR_EL1\n"
    "  hvc  #0xF\n"
    "  b    .\n"
    ".endr\n"
    ".balign 4\n"
    "_g4_end:\n");

extern "C" const uint32_t g7_begin[], g7_end[];
asm(".globl _g7_begin, _g7_end\n"
    ".p2align 2\n"
    "_g7_begin:\n"
    "  mov  x1, #0xFF\n"
    "  msr  MAIR_EL1, x1\n"
    "  mov  x2, #0x3519\n"
    "  movk x2, #0x99, lsl #16\n"
    "  movk x2, #0x2, lsl #32\n"
    "  msr  TCR_EL1, x2\n"
    "  mov  x3, #0x40000\n"
    "  msr  TTBR0_EL1, x3\n"
    "  mov  x4, #0x800\n"
    "  msr  VBAR_EL1, x4\n"
    "  isb\n"
    "  mrs  x5, SCTLR_EL1\n"
    "  orr  x5, x5, #1\n"
    "  orr  x5, x5, #(1 << 2)\n"
    "  orr  x5, x5, #(1 << 12)\n"
    "  msr  SCTLR_EL1, x5\n"
    "  isb\n"
    "  mov  x15, #0x90000\n"
    "  mrs  x9, CNTFRQ_EL0\n"
    "  str  x9, [x15]\n"
    "  mov  x6, #0x80000\n"
    "  movz x7, #0x8000\n"
    "  movk x7, #0x8, lsl #16\n"
    "  bl   20f\n"
    "  str  x10, [x15, #8]\n"
    "  mrs  x9, ACTLR_EL1\n"
    "  orr  x9, x9, #2\n"
    "  msr  ACTLR_EL1, x9\n"
    "  isb\n"
    "  bl   20f\n"
    "  str  x10, [x15, #16]\n"
    "  movz x12, #0xC350\n"
    "  isb\n"
    "  mrs  x9, CNTVCT_EL0\n"
    "21:\n"
    "  hvc  #3\n"
    "  subs x12, x12, #1\n"
    "  b.ne 21b\n"
    "  isb\n"
    "  mrs  x10, CNTVCT_EL0\n"
    "  sub  x10, x10, x9\n"
    "  str  x10, [x15, #24]\n"
    "  dsb  ish\n"
    "  hvc  #1\n"
    "  b    .\n"
    "20:\n"
    "  movz x12, #0x4240\n"
    "  movk x12, #0xF, lsl #16\n"
    "  mov  x1, #0x5A5A\n"
    "  isb\n"
    "  mrs  x9, CNTVCT_EL0\n"
    "22:\n"
    "  str  x1, [x6]\n"
    "  ldr  x2, [x7]\n"
    "  str  x1, [x6, #64]\n"
    "  ldr  x2, [x7, #64]\n"
    "  str  x1, [x6, #128]\n"
    "  ldr  x2, [x7, #128]\n"
    "  str  x1, [x6, #192]\n"
    "  ldr  x2, [x7, #192]\n"
    "  subs x12, x12, #1\n"
    "  b.ne 22b\n"
    "  isb\n"
    "  mrs  x10, CNTVCT_EL0\n"
    "  sub  x10, x10, x9\n"
    "  ret\n"
    ".balign 0x800\n"
    ".rept 16\n"
    ".balign 0x80\n"
    "  mrs  x20, ESR_EL1\n"
    "  mrs  x21, ELR_EL1\n"
    "  mrs  x22, FAR_EL1\n"
    "  hvc  #0xF\n"
    "  b    .\n"
    ".endr\n"
    ".balign 4\n"
    "_g7_end:\n");

extern "C" const uint32_t g6_begin[], g6_end[];
asm(".globl _g6_begin, _g6_end\n"
    ".p2align 2\n"
    "_g6_begin:\n"
    "  mov  x1, #0xFF\n"
    "  msr  MAIR_EL1, x1\n"
    "  mov  x2, #0x3519\n"
    "  movk x2, #0x99, lsl #16\n"
    "  movk x2, #0x2, lsl #32\n"
    "  msr  TCR_EL1, x2\n"
    "  mov  x3, #0x40000\n"
    "  msr  TTBR0_EL1, x3\n"
    "  mov  x4, #0x800\n"
    "  msr  VBAR_EL1, x4\n"
    "  isb\n"
    "  mrs  x5, SCTLR_EL1\n"
    "  orr  x5, x5, #1\n"
    "  orr  x5, x5, #(1 << 2)\n"
    "  orr  x5, x5, #(1 << 12)\n"
    "  msr  SCTLR_EL1, x5\n"
    "  isb\n"
    "  mov  x13, #0xA0000\n"
    "  mov  x15, #0x90000\n"
    "  mov  x20, #0\n"
    "  mov  x21, #0\n"
    "  movz x22, #0x8480\n"
    "  movk x22, #0x1E, lsl #16\n"
    "16:\n"
    "  ldar x9, [x13]\n"
    "  tbnz x9, #0, 16b\n"
    "  ldp  x10, x11, [x13, #8]\n"
    "  dmb  ishld\n"
    "  ldar x12, [x13]\n"
    "  cmp  x9, x12\n"
    "  b.ne 16b\n"
    "  isb\n" // consumer-side barrier before entering fresh code
    "  blr  x10\n"
    "  cmp  x0, x11\n"
    "  b.eq 17f\n"
    "  add  x21, x21, #1\n"
    "17:\n"
    "  add  x14, x13, #24\n"
    "  stlr x9, [x14]\n"
    "  add  x20, x20, #1\n"
    "  cmp  x20, x22\n"
    "  b.ne 16b\n"
    "  stp  x20, x21, [x15]\n"
    "  dsb  ish\n"
    "  hvc  #1\n"
    "  b    .\n"
    ".balign 0x800\n"
    ".rept 16\n"
    ".balign 0x80\n"
    "  mrs  x20, ESR_EL1\n"
    "  mrs  x21, ELR_EL1\n"
    "  mrs  x22, FAR_EL1\n"
    "  hvc  #0xF\n"
    "  b    .\n"
    ".endr\n"
    ".balign 4\n"
    "_g6_end:\n");

#define CHECK(call)                                                                     \
    do {                                                                                \
        hv_return_t rc_ = (call);                                                       \
        if (rc_ != HV_SUCCESS) {                                                        \
            fprintf(stderr, "FATAL %s:%d: %s = 0x%x\n", __FILE__, __LINE__, #call,      \
                    (unsigned)rc_);                                                     \
            exit(1);                                                                    \
        }                                                                               \
    } while (0)

static const char *gran_name(unsigned f, bool gran16) {
    // ID_AA64MMFR0_EL1 TGranN: 0b0000 supported (16K uses 0b0001), 0b1111 unsupported.
    if (gran16) return f == 1 ? "supported" : (f == 0 ? "NOT supported" : "other");
    return f == 0 ? "supported" : (f == 15 ? "NOT supported" : "other");
}

int main() {
    CHECK(hv_vm_create(nullptr));

    hv_vcpu_t vcpu;
    hv_vcpu_exit_t *exit_info;
    CHECK(hv_vcpu_create(&vcpu, &exit_info, nullptr));

    uint64_t mmfr0 = 0, mmfr1 = 0, mmfr2 = 0;
    CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ID_AA64MMFR0_EL1, &mmfr0));
    CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ID_AA64MMFR1_EL1, &mmfr1));
    CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ID_AA64MMFR2_EL1, &mmfr2));
    const unsigned tgran4 = (mmfr0 >> 28) & 0xF;
    const unsigned tgran16 = (mmfr0 >> 20) & 0xF;
    const unsigned tgran64 = (mmfr0 >> 24) & 0xF;
    const unsigned asid_bits = (mmfr0 >> 4) & 0xF;
    const unsigned parange = mmfr0 & 0xF;
    static const unsigned pa_bits[] = {32, 36, 40, 42, 44, 48, 52};
    printf("ID_AA64MMFR0_EL1 = %016llx\n", (unsigned long long)mmfr0);
    printf("  TGran4  = %x (%s)  <- stage-1 4K, the whole point\n", tgran4,
           gran_name(tgran4, false));
    printf("  TGran16 = %x (%s)\n", tgran16, gran_name(tgran16, true));
    printf("  TGran64 = %x (%s)\n", tgran64, tgran64 == 0 ? "supported" : "NOT supported");
    printf("  ASIDBits= %x (%s)\n", asid_bits,
           asid_bits == 2 ? "16-bit" : (asid_bits == 0 ? "8-bit" : "?"));
    printf("  PARange = %x (%u-bit PA)\n", parange,
           parange < 7 ? pa_bits[parange] : 0);
    printf("ID_AA64MMFR1_EL1 = %016llx  (VH=%llx HAFDBS=%llx)\n", (unsigned long long)mmfr1,
           (unsigned long long)(mmfr1 >> 8) & 0xF, (unsigned long long)mmfr1 & 0xF);
    printf("ID_AA64MMFR2_EL1 = %016llx\n", (unsigned long long)mmfr2);

    const size_t GUEST_SZ = 2 << 20;
    void *guest = mmap(nullptr, GUEST_SZ, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (guest == MAP_FAILED) { perror("mmap"); return 1; }
    // mov x0,#42 ; loop: hvc #0 ; b loop
    uint32_t code[] = {0xD2800540, 0xD4000002, 0x17FFFFFF};
    memcpy(guest, code, sizeof code);
    sys_icache_invalidate(guest, sizeof code); // vCPU shares the cache hierarchy: JIT rules apply
    CHECK(hv_vm_map(guest, 0, GUEST_SZ, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));

    CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5)); // EL1h | D A I F
    CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, 0));
    CHECK(hv_vcpu_run(vcpu));

    if (exit_info->reason != HV_EXIT_REASON_EXCEPTION) {
        fprintf(stderr, "FATAL: first exit reason %d, not EXCEPTION\n", (int)exit_info->reason);
        return 1;
    }
    const unsigned ec = (unsigned)(exit_info->exception.syndrome >> 26) & 0x3F;
    uint64_t x0 = 0, pc = 0;
    CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X0, &x0));
    CHECK(hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc));
    printf("first exit: EC=0x%02x (%s) x0=%llu pc=%#llx\n", ec,
           ec == 0x16 ? "HVC64" : "UNEXPECTED", (unsigned long long)x0,
           (unsigned long long)pc);
    if (ec != 0x16 || x0 != 42) { fprintf(stderr, "FATAL: EL1 entry sanity failed\n"); return 1; }

    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    const int N = 200000;
    for (int i = 0; i < 1000; i++) CHECK(hv_vcpu_run(vcpu));
    const uint64_t t0 = mach_absolute_time();
    for (int i = 0; i < N; i++) CHECK(hv_vcpu_run(vcpu));
    const uint64_t t1 = mach_absolute_time();
    const double ns = (double)(t1 - t0) * tb.numer / tb.denom / N;
    printf("hv_vcpu_run HVC round trip: %.0f ns mean over %d\n", ns, N);

    printf("step 1 OK\n");

    const size_t g2_bytes = (size_t)((const char *)g2_end - (const char *)g2_begin);
    if (g2_bytes < 0x800 + 15 * 0x80 + 4) {
        fprintf(stderr, "FATAL: guest2 blob %zu bytes, vector table missing\n", g2_bytes);
        return 1;
    }
    memset(guest, 0, GUEST_SZ);
    memcpy(guest, g2_begin, g2_bytes);
    sys_icache_invalidate(guest, g2_bytes);
    uint64_t *l1 = (uint64_t *)((char *)guest + 0x40000);
    uint64_t *l2 = (uint64_t *)((char *)guest + 0x41000);
    uint64_t *l3 = (uint64_t *)((char *)guest + 0x42000);
    l1[0] = 0x41000 | 3;
    l2[0] = 0x42000 | 3;
    for (uint64_t i = 0; i < 256; i++)
        l3[i] = (i << 12) | 0x703; // AF | SH=inner | AttrIdx0 | AP EL1-RW | page
    CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5));
    CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, 0));
    CHECK(hv_vcpu_run(vcpu));
    if (exit_info->reason != HV_EXIT_REASON_EXCEPTION) {
        fprintf(stderr, "FATAL: step 2 exit reason %d\n", (int)exit_info->reason);
        return 1;
    }
    const uint64_t syn2 = exit_info->exception.syndrome;
    const unsigned ec2 = (unsigned)(syn2 >> 26) & 0x3F;
    const unsigned imm2 = (unsigned)(syn2 & 0xFFFF);
    if (ec2 == 0x16 && imm2 == 1) {
        printf("step 2 OK: MMU on (4K stage-1), vectors installed, mapped load/store verified\n");
    } else {
        uint64_t esr = 0, elr = 0, far = 0;
        CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X20, &esr));
        CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X21, &elr));
        CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X22, &far));
        fprintf(stderr,
                "FATAL step 2: EC=0x%02x imm=%u (0xF = EL1 vector hit) "
                "ESR_EL1=%016llx ELR_EL1=%016llx FAR_EL1=%016llx\n",
                ec2, imm2, (unsigned long long)esr, (unsigned long long)elr,
                (unsigned long long)far);
        return 1;
    }

    const size_t g3_bytes = (size_t)((const char *)g3_end - (const char *)g3_begin);
    memset(guest, 0, GUEST_SZ);
    memcpy(guest, g3_begin, g3_bytes);
    sys_icache_invalidate(guest, g3_bytes);
    l1[0] = 0x41000 | 3;
    l2[0] = 0x42000 | 3;
    for (uint64_t i = 0; i < 256; i++) l3[i] = (i << 12) | 0x703;
    CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5));
    CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, 0));
    CHECK(hv_vcpu_run(vcpu));
    const uint64_t syn3 = exit_info->exception.syndrome;
    const unsigned ec3 = (unsigned)(syn3 >> 26) & 0x3F;
    const unsigned imm3 = (unsigned)(syn3 & 0xFFFF);
    if (exit_info->reason != HV_EXIT_REASON_EXCEPTION || ec3 != 0x16 || imm3 != 1) {
        uint64_t esr = 0, elr = 0, far = 0;
        hv_vcpu_get_reg(vcpu, HV_REG_X20, &esr);
        hv_vcpu_get_reg(vcpu, HV_REG_X21, &elr);
        hv_vcpu_get_reg(vcpu, HV_REG_X22, &far);
        fprintf(stderr,
                "FATAL step 3: reason=%d EC=0x%02x imm=%u ESR_EL1=%016llx ELR_EL1=%016llx "
                "FAR_EL1=%016llx\n",
                (int)exit_info->reason, ec3, imm3, (unsigned long long)esr,
                (unsigned long long)elr, (unsigned long long)far);
        return 1;
    }
    const uint64_t *res = (const uint64_t *)((const char *)guest + 0x90000);
    const double freq = (double)res[0];
    const double tlbi_ns = res[1] * 1e9 / freq / 4096;
    const double fill_gross_ns = res[2] * 1e9 / freq / 2048;
    const double perm_gross_ns = res[3] * 1e9 / freq / 2048;
    printf("step 3 OK (CNTFRQ %.1f MHz):\n", freq / 1e6);
    printf("  ordered TLBI sequence (dsb;tlbi vae1;dsb;isb): %.0f ns\n", tlbi_ns);
    printf("  stage-1 fill fault round trip: %.0f ns gross, ~%.0f ns net of the loop's TLBI\n",
           fill_gross_ns, fill_gross_ns - tlbi_ns);
    printf("  permission upgrade round trip: %.0f ns gross, ~%.0f ns net of the loop's TLBI\n",
           perm_gross_ns, perm_gross_ns - tlbi_ns);

    const size_t g4_bytes = (size_t)((const char *)g4_end - (const char *)g4_begin);
    memset(guest, 0, GUEST_SZ);
    memcpy(guest, g4_begin, g4_bytes);
    sys_icache_invalidate(guest, g4_bytes);
    CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5));
    CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, 0));
    CHECK(hv_vcpu_run(vcpu));
    const uint64_t syn4 = exit_info->exception.syndrome;
    const unsigned ec4 = (unsigned)(syn4 >> 26) & 0x3F;
    const unsigned imm4 = (unsigned)(syn4 & 0xFFFF);
    if (exit_info->reason == HV_EXIT_REASON_EXCEPTION && ec4 == 0x16 && imm4 == 1) {
        uint64_t before = 0, after = 0;
        CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X0, &before));
        CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X2, &after));
        printf("step 4: ACTLR_EL1 accessible at EL1: before=%016llx after-set-bit1=%016llx — "
               "EnTSO %s\n",
               (unsigned long long)before, (unsigned long long)after,
               (after & 2) ? "STUCK (TSO enable accepted)" : "refused (RAZ/WI)");
    } else if (exit_info->reason == HV_EXIT_REASON_EXCEPTION && ec4 == 0x16 && imm4 == 0xF) {
        uint64_t esr = 0, elr = 0;
        CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X20, &esr));
        CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X21, &elr));
        printf("step 4: ACTLR_EL1 NOT exposed at EL1 (trapped: ESR_EL1=%016llx ELR=%#llx) — "
               "TSO needs the host-side sys-reg route or is unavailable\n",
               (unsigned long long)esr, (unsigned long long)elr);
    } else {
        fprintf(stderr, "FATAL step 4: reason=%d EC=0x%02x imm=%u\n", (int)exit_info->reason,
                ec4, imm4);
        return 1;
    }


    {
        const size_t g7_bytes = (size_t)((const char *)g7_end - (const char *)g7_begin);
        memset(guest, 0, GUEST_SZ);
        memcpy(guest, g7_begin, g7_bytes);
        sys_icache_invalidate(guest, g7_bytes);
        l1[0] = 0x41000 | 3;
        l2[0] = 0x42000 | 3;
        for (uint64_t i = 0; i < 256; i++) l3[i] = (i << 12) | 0x703;
        const int devnull = open("/dev/null", O_WRONLY);
        char pbuf[64] = {0};
        CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5));
        CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, 0));
        uint64_t proxied = 0;
        for (;;) {
            CHECK(hv_vcpu_run(vcpu));
            const uint64_t syn = exit_info->exception.syndrome;
            const unsigned ec = (unsigned)(syn >> 26) & 0x3F;
            const unsigned imm = (unsigned)(syn & 0xFFFF);
            if (exit_info->reason != HV_EXIT_REASON_EXCEPTION || ec != 0x16) {
                fprintf(stderr, "FATAL step 7: reason=%d EC=0x%02x\n",
                        (int)exit_info->reason, ec);
                return 1;
            }
            if (imm == 3) {
                proxied += (uint64_t)write(devnull, pbuf, sizeof pbuf);
                continue;
            }
            if (imm == 1) break;
            uint64_t esr = 0, elr = 0;
            hv_vcpu_get_reg(vcpu, HV_REG_X20, &esr);
            hv_vcpu_get_reg(vcpu, HV_REG_X21, &elr);
            fprintf(stderr, "FATAL step 7: imm=%u ESR_EL1=%016llx ELR=%#llx\n", imm,
                    (unsigned long long)esr, (unsigned long long)elr);
            return 1;
        }
        close(devnull);
        const uint64_t *r7 = (const uint64_t *)((const char *)guest + 0x90000);
        const double f7 = (double)r7[0];
        const double per_pair = 4.0;
        const double tso_off = r7[1] * 1e9 / f7 / 1e6 / per_pair;
        const double tso_on = r7[2] * 1e9 / f7 / 1e6 / per_pair;
        const double proxy_ns = r7[3] * 1e9 / f7 / 50000;
        printf("step 7 OK: EnTSO store+load pair %.2f ns off vs %.2f ns on (%+.1f%%); "
               "HVC->write(2)->resume proxy %.0f ns (%llu bytes proxied)\n",
               tso_off, tso_on, tso_off ? 100.0 * (tso_on - tso_off) / tso_off : 0.0,
               proxy_ns, (unsigned long long)proxied);
    }

    // every guest page is host mmap(RW) with no PROT_EXEC, executed by the vCPU through
    // stage-2 EXEC alone; host W^X never constrains guest execution.
    {
        const size_t g6_bytes = (size_t)((const char *)g6_end - (const char *)g6_begin);
        memset(guest, 0, GUEST_SZ);
        memcpy(guest, g6_begin, g6_bytes);
        sys_icache_invalidate(guest, g6_bytes);
        l1[0] = 0x41000 | 3;
        l2[0] = 0x42000 | 3;
        for (uint64_t i = 0; i < 256; i++) l3[i] = (i << 12) | 0x703;
        auto *mail = (uint64_t *)((char *)guest + 0xA0000);
        auto write_slot = [&](int slot, uint32_t low, uint32_t high) {
            uint32_t *p = (uint32_t *)((char *)guest + 0xB0000 + slot * 0x1000);
            p[0] = 0xD2800000 | ((low & 0xFFFF) << 5); // movz x0, #low
            p[1] = 0xF2A00000 | ((high & 0xFFFF) << 5); // movk x0, #high, lsl 16
            p[2] = 0xD65F03C0; // ret
            sys_icache_invalidate(p, 12);
        };
        write_slot(0, 0x1111, 0x2222);
        __atomic_store_n(&mail[1], 0xB0000ull, __ATOMIC_RELAXED);
        __atomic_store_n(&mail[2], 0x22221111ull, __ATOMIC_RELAXED);
        __atomic_store_n(&mail[3], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&mail[0], 2, __ATOMIC_RELEASE);
        std::atomic<bool> stop{false};
        std::thread writer([&] {
            uint64_t seq = 2, published = 2;
            int slot = 0;
            uint64_t v = 1;
            while (!atomic_load_explicit(&stop, std::memory_order_relaxed)) {
                if (__atomic_load_n(&mail[3], __ATOMIC_ACQUIRE) + 3 < published) {
                    usleep(50);
                    continue;
                }
                slot = (slot + 1) & 3;
                const uint32_t low = (uint32_t)(0x1111 * ((v & 7) + 1)) & 0xFFFF;
                const uint32_t high = (uint32_t)(0x0101 * ((v & 15) + 1)) & 0xFFFF;
                write_slot(slot, low, high);
                const uint64_t expect = ((uint64_t)high << 16) | low;
                __atomic_store_n(&mail[0], seq + 1, __ATOMIC_RELEASE);
                __atomic_store_n(&mail[1], 0xB0000ull + slot * 0x1000, __ATOMIC_RELAXED);
                __atomic_store_n(&mail[2], expect, __ATOMIC_RELAXED);
                seq += 2;
                __atomic_store_n(&mail[0], seq, __ATOMIC_RELEASE);
                published = seq;
                v++;
            }
        });
        CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5));
        CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, 0));
        CHECK(hv_vcpu_run(vcpu));
        stop.store(true);
        writer.join();
        const uint64_t syn6 = exit_info->exception.syndrome;
        const unsigned ec6 = (unsigned)(syn6 >> 26) & 0x3F;
        const unsigned imm6 = (unsigned)(syn6 & 0xFFFF);
        const uint64_t *r6 = (const uint64_t *)((const char *)guest + 0x90000);
        if (exit_info->reason == HV_EXIT_REASON_EXCEPTION && ec6 == 0x16 && imm6 == 1 &&
            r6[1] == 0) {
            printf("step 6 OK: %llu iterations under concurrent recompilation, 0 mismatches "
                   "(DC/IC + consumer ISB contract holds)\n",
                   (unsigned long long)r6[0]);
        } else {
            fprintf(stderr, "FATAL step 6: EC=0x%02x imm=%u iters=%llu MISMATCHES=%llu\n", ec6,
                    imm6, (unsigned long long)r6[0], (unsigned long long)r6[1]);
            return 1;
        }
    }

    CHECK(hv_vcpu_destroy(vcpu));
    CHECK(hv_vm_destroy());

    {
        hv_ipa_granule_t def_gran = (hv_ipa_granule_t)~0u;
        hv_vm_config_get_default_ipa_granule(&def_gran);
        uint32_t max_ipa = 0, def_ipa = 0;
        hv_vm_config_get_max_ipa_size(&max_ipa);
        hv_vm_config_get_default_ipa_size(&def_ipa);
        printf("step 5: default IPA granule = %s, IPA size default %u / max %u bits\n",
               def_gran == HV_IPA_GRANULE_4KB        ? "4KB"
               : def_gran == HV_IPA_GRANULE_16KB ? "16KB" : "?",
               def_ipa, max_ipa);
        hv_vm_config_t cfg = hv_vm_config_create();
        hv_return_t rc = hv_vm_config_set_ipa_granule(cfg, HV_IPA_GRANULE_4KB);
        if (rc != HV_SUCCESS) {
            fprintf(stderr, "FATAL step 5: set_ipa_granule(4KB) = 0x%x\n", (unsigned)rc);
            return 1;
        }
        rc = hv_vm_create(cfg);
        if (rc != HV_SUCCESS) {
            fprintf(stderr, "FATAL step 5: hv_vm_create(4KB-granule cfg) = 0x%x\n", (unsigned)rc);
            return 1;
        }
        printf("  VM recreated with HV_IPA_GRANULE_4KB: OK\n");
        void *m = mmap(nullptr, 1 << 20, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (m == MAP_FAILED) { perror("mmap"); return 1; }
        struct probe { const char *what; void *hva; uint64_t ipa; size_t len; };
        const probe probes[] = {
            {"4K page at 4K-odd IPA 0x1000", m, 0x1000, 0x1000},
            {"same host page ALIASED at IPA 0x5000", m, 0x5000, 0x1000},
            {"host VA 4K into a 16K host page -> IPA 0x9000", (char *)m + 0x1000, 0x9000, 0x1000},
        };
        bool alias_ok = true, subpage_ok = true;
        for (size_t i = 0; i < 3; i++) {
            rc = hv_vm_map(probes[i].hva, probes[i].ipa, probes[i].len,
                           HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
            printf("  hv_vm_map %-42s : %s (0x%x)\n", probes[i].what,
                   rc == HV_SUCCESS ? "OK" : "REFUSED", (unsigned)rc);
            if (rc != HV_SUCCESS && i == 1) alias_ok = false;
            if (rc != HV_SUCCESS && i == 2) subpage_ok = false;
        }
        // MMU off: VA = IPA
        hv_vcpu_t v2;
        hv_vcpu_exit_t *x2i;
        CHECK(hv_vcpu_create(&v2, &x2i, nullptr));
        if (alias_ok) {
            *(volatile uint64_t *)((char *)m + 0x100) = 0x1DEA5EED;
            uint32_t prog[] = {
                0xD280AC63, // mov x3, #0x5000+0x63? placeholder, patched below
                0xF9400060, // ldr x0, [x3]
                0xD4000022, // hvc #1
                0x14000000, // b .
            };
            // mov x3, #0x5100 : imm16=0x5100 -> 0xD28A2003
            prog[0] = 0xD2800003 | (0x5100u << 5);
            memcpy((char *)m + 0x000, prog, sizeof prog);
            sys_icache_invalidate(m, 1 << 14);
            CHECK(hv_vcpu_set_reg(v2, HV_REG_CPSR, 0x3C5));
            CHECK(hv_vcpu_set_reg(v2, HV_REG_PC, 0x1000));
            CHECK(hv_vcpu_run(v2));
            uint64_t got = 0;
            CHECK(hv_vcpu_get_reg(v2, HV_REG_X0, &got));
            const unsigned iec = (unsigned)(x2i->exception.syndrome >> 26) & 0x3F;
            printf("  alias readback via second IPA: %s (EC=0x%02x x0=%#llx)\n",
                   got == 0x1DEA5EED && iec == 0x16 ? "OK" : "MISMATCH", iec,
                   (unsigned long long)got);
        }
        if (!alias_ok || !subpage_ok)
            printf("  NOTE: refused combos above are direct design inputs for the memory story\n");
        CHECK(hv_vcpu_destroy(v2));
        CHECK(hv_vm_destroy());
        os_release(cfg);
    }

    printf("all steps OK\n");
    return 0;
}

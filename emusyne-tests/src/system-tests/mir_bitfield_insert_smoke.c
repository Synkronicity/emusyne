#include "mir.h"
#include "mir-gen.h"
#include <stdio.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; \
  if (failures < 10) fprintf(stderr, "FAIL line %u: %s\n", __LINE__, #x); } } while (0)

static void test(unsigned opt, unsigned index, unsigned alias, unsigned interp) {
  const MIR_insn_code_t codes[] = {MIR_BFI8_0, MIR_BFI8_8, MIR_BFI8_16,
      MIR_BFI8_24, MIR_BFI8_32, MIR_BFI16_0};
  const unsigned shifts[] = {0, 8, 16, 24, 32, 0};
  const unsigned width = index == 5 ? 16 : 8, shift = shifts[index];
  const uint64_t mask = ((UINT64_C(1) << width) - 1) << shift;
  MIR_context_t ctx = MIR_init();
  MIR_module_t mod = MIR_new_module(ctx, "insert");
  MIR_type_t ret = MIR_T_I64;
  MIR_item_t f = MIR_new_func(ctx, "insert", 1, &ret, 2,
                             MIR_T_I64, "base", MIR_T_I64, "source");
  MIR_reg_t base = MIR_reg(ctx, "base", f->u.func), src = MIR_reg(ctx, "source", f->u.func);
  MIR_reg_t dst = alias == 1 ? base : alias == 2 ? src
      : MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "result");
  if (alias == 3) src = base;
  if (alias >= 6) {
    MIR_reg_t pinned = MIR_new_global_func_reg(ctx, f->u.func, MIR_T_I64, "pinned", "r0");
    MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pinned),
                                      MIR_new_reg_op(ctx, base)));
    base = dst = pinned;
  }
  if (alias == 4 || alias == 5 || alias == 7) {
    MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, base),
        MIR_new_int_op(ctx, (int64_t)(int32_t)0x81234567u)));
    if (alias == 5) MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_MOV,
        MIR_new_reg_op(ctx, src), MIR_new_int_op(ctx, 0xCDEF)));
  }
  MIR_append_insn(ctx, f, MIR_new_insn(ctx, codes[index], MIR_new_reg_op(ctx, dst),
                                     MIR_new_reg_op(ctx, base), MIR_new_reg_op(ctx, src)));
  MIR_append_insn(ctx, f, MIR_new_ret_insn(ctx, 1, MIR_new_reg_op(ctx, dst)));
  MIR_finish_func(ctx); MIR_finish_module(ctx); MIR_load_module(ctx, mod);
  if (interp) MIR_link(ctx, MIR_set_interp_interface, NULL);
  else {
    MIR_gen_init(ctx); MIR_gen_set_optimize_level(ctx, opt);
    MIR_link(ctx, MIR_set_gen_interface, NULL); MIR_gen(ctx, f);
    unsigned inserts = 0;
    for (size_t off = 0; off + 4 <= f->u.func->machine_code_len; off += 4) {
      uint32_t word;
      memcpy(&word, (char *)f->u.func->machine_code + off, 4);
      inserts += (word & 0xffc00000u) == 0xb3400000u;
    }
    CHECK(inserts == 1);
  }
  uint64_t state = UINT64_C(0x8123456789abcdef);
  for (unsigned n = 0; n < 2000; ++n) {
    state ^= state << 13; state ^= state >> 7; state ^= state << 17;
    uint64_t a = state;
    state ^= state << 13; state ^= state >> 7; state ^= state << 17;
    uint64_t b = alias == 3 ? a : state;
    if (alias == 4 || alias == 5 || alias == 7) a = (uint64_t)(int64_t)(int32_t)0x81234567u;
    if (alias == 5) b = 0xCDEF;
    uint64_t expected = (a & ~mask) | ((b << shift) & mask), actual;
    if (interp) {
      MIR_val_t args[2], result;
      args[0].u = a; args[1].u = b;
      MIR_interp_arr(ctx, f, &result, 2, args); actual = result.u;
    } else actual = ((uint64_t (*)(uint64_t, uint64_t))f->addr)(a, b);
    CHECK(actual == expected);
  }
  if (!interp) MIR_gen_finish(ctx);
  MIR_finish(ctx);
}

int main(void) {
  for (unsigned interp = 0; interp <= 1; ++interp) {
#if !defined(__aarch64__)
    if (!interp) continue;
#endif
    for (unsigned opt = 0; opt <= (interp ? 0u : 2u); ++opt)
      for (unsigned index = 0; index < 6; ++index)
        for (unsigned alias = 0; alias < (interp ? 6u : 8u); ++alias)
          test(opt, index, alias, interp);
  }
  printf("bitfield insert: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}

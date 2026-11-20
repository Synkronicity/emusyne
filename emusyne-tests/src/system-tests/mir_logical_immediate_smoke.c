#include "mir.h"
#include "mir-gen.h"
#include "mir-aarch64-logical.h"
#include <stdio.h>
#include <string.h>

/* Independent architectural decoder: highest set bit of N:NOT(imms), then
   rotate and replicate the selected element. Includes reserved encodings. */
static int decode(unsigned enc, unsigned width, uint64_t *out) {
  unsigned n = enc >> 12, s = enc & 63, r = (enc >> 6) & 63;
  unsigned selector = (n << 6) | ((~s) & 63), length = 0;
  if (width == 32 && n) return 0;
  while (selector >>= 1) ++length;
  if (length < 1) return 0;
  unsigned size = 1u << length, levels = size - 1;
  s &= levels; r &= levels;
  if (s == levels) return 0;
  uint64_t value = (UINT64_C(1) << (s + 1)) - 1;
  uint64_t mask = UINT64_MAX >> (64 - size);
  if (r) value = ((value >> r) | (value << (size - r))) & mask;
  for (unsigned step = size; step < width; step *= 2) value |= value << step;
  *out = value;
  return 1;
}

static unsigned checks, failures;
#define CHECK(test) do { ++checks; if (!(test)) { ++failures; \
  if (failures < 10) fprintf(stderr, "FAIL line %u: %s\n", __LINE__, #test); } } while (0)

static void test_encoding(void) {
  for (unsigned width = 32; width <= 64; width += 32) {
    unsigned valid = 0;
    for (unsigned enc = 0; enc < 8192; ++enc) {
      uint64_t value, recovered;
      unsigned encoded;
      if (!decode(enc, width, &value)) continue;
      ++valid;
      CHECK(mir_aarch64_logical_imm(value, width, &encoded));
      CHECK(decode(encoded, width, &recovered) && recovered == value);
    }
    CHECK(valid == (width == 32 ? 3648u : 7680u));
    unsigned encoded;
    CHECK(!mir_aarch64_logical_imm(0, width, &encoded));
    CHECK(!mir_aarch64_logical_imm(UINT64_MAX, width, &encoded));
    uint64_t state = 0x1974010920080627ULL;
    for (unsigned n = 0; n < 10000; ++n) {
      state ^= state << 13; state ^= state >> 7; state ^= state << 17;
      if (mir_aarch64_logical_imm(state, width, &encoded)) {
        uint64_t recovered;
        CHECK(decode(encoded, width, &recovered));
        CHECK(recovered == (state & (UINT64_MAX >> (64-width))));
      }
    }
  }
}

#if defined(__aarch64__)
/* A constant-first AND followed by UEXT makes extension elimination swap the
   producer's operands. Its SSA use-edge indices must move with them, including
   when DCE removes that producer or another consumer keeps it alive. */
static void test_and_extension(unsigned opt, unsigned width, int short_p, int shared) {
  MIR_context_t ctx = MIR_init();
  MIR_module_t mod = MIR_new_module(ctx, "and_ext");
  MIR_type_t ret = MIR_T_I64;
  MIR_item_t f = MIR_new_func(ctx, "and_ext", 1, &ret, 1, MIR_T_I64, "input");
  MIR_reg_t input = MIR_reg(ctx, "input", f->u.func);
  MIR_reg_t mask = MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "mask");
  MIR_reg_t mid = MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "mid");
  MIR_reg_t out = MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "out");
  const uint64_t bits = UINT64_C(0x13579bdf2468ace0);
  const uint64_t ext_mask = UINT64_MAX >> (64 - width);
#define R(r) MIR_new_reg_op(ctx, r)
  MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_MOV, R(mask), MIR_new_uint_op(ctx, bits)));
  MIR_append_insn(ctx, f, MIR_new_insn(ctx, short_p ? MIR_ANDS : MIR_AND,
                                     R(mid), R(mask), R(input)));
  MIR_append_insn(ctx, f, MIR_new_insn(ctx, width == 8 ? MIR_UEXT8 :
                                     width == 16 ? MIR_UEXT16 : MIR_UEXT32, R(out), R(mid)));
  if (shared) MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_XOR, R(out), R(out), R(mid)));
  MIR_append_insn(ctx, f, MIR_new_ret_insn(ctx, 1, R(out)));
  MIR_finish_func(ctx); MIR_finish_module(ctx); MIR_load_module(ctx, mod);
  MIR_gen_init(ctx); MIR_gen_set_optimize_level(ctx, opt);
  MIR_link(ctx, MIR_set_gen_interface, NULL);
  uint64_t (*run)(uint64_t) = (uint64_t (*)(uint64_t))f->addr;
  uint64_t state = UINT64_C(0x8123456789abcdef);
  for (unsigned n = 0; n < 256; ++n) {
    state ^= state << 13; state ^= state >> 7; state ^= state << 17;
    uint64_t value = state & bits;
    if (short_p) value = (uint64_t)(int64_t)(int32_t)value;
    CHECK(run(state) == ((value & ext_mask) ^ (shared ? value : 0)));
  }
  MIR_gen_finish(ctx); MIR_finish(ctx);
#undef R
}

static void test_generated(unsigned opt, MIR_insn_code_t opcode, uint64_t mask, int short_p) {
  MIR_context_t ctx = MIR_init();
  MIR_module_t mod = MIR_new_module(ctx, "logical");
  MIR_type_t ret = MIR_T_I64;
  MIR_item_t f = MIR_new_func(ctx, "logical", 1, &ret, 1, MIR_T_I64, "input");
  MIR_reg_t input = MIR_reg(ctx, "input", f->u.func);
  MIR_reg_t output = MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "output");
  if (opcode == MIR_MOV)
    MIR_append_insn(ctx, f, MIR_new_insn(ctx, opcode, MIR_new_reg_op(ctx, output),
                                       MIR_new_uint_op(ctx, mask)));
  else
    MIR_append_insn(ctx, f, MIR_new_insn(ctx, opcode, MIR_new_reg_op(ctx, output),
                                       MIR_new_reg_op(ctx, input), MIR_new_uint_op(ctx, mask)));
  if (short_p) MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_UEXT32,
      MIR_new_reg_op(ctx, output), MIR_new_reg_op(ctx, output)));
  MIR_append_insn(ctx, f, MIR_new_ret_insn(ctx, 1, MIR_new_reg_op(ctx, output)));
  MIR_finish_func(ctx); MIR_finish_module(ctx); MIR_load_module(ctx, mod);
  MIR_gen_init(ctx); MIR_gen_set_optimize_level(ctx, opt);
  MIR_link(ctx, MIR_set_gen_interface, NULL);
  uint64_t (*run)(uint64_t) = (uint64_t (*)(uint64_t))f->addr;
  uint64_t state = 0xbada55e5c001d00dULL;
  for (unsigned n = 0; n < 50; ++n) {
    state ^= state << 13; state ^= state >> 7; state ^= state << 17;
    uint64_t expected = opcode == MIR_MOV ? mask :
        opcode == MIR_AND || opcode == MIR_ANDS ? state & mask :
        opcode == MIR_OR || opcode == MIR_ORS ? state | mask : state ^ mask;
    if (short_p) expected = (uint32_t)expected;
    CHECK(run(state) == expected);
  }
  /* Encodable masks reach actual immediate instructions, not just equivalent
     materialize-register sequences. Ignore canonical one-word MOVZ/MOVN cases. */
  unsigned encoding;
  if (mir_aarch64_logical_imm(mask, short_p ? 32 : 64, &encoding)) {
    unsigned seen = 0;
    for (size_t off = 0; off + 4 <= f->u.func->machine_code_len; off += 4) {
      uint32_t word;
      memcpy(&word, (char *)f->u.func->machine_code + off, 4);
      seen += (word & 0x1f800000u) == 0x12000000u;
    }
    /* Level 0 intentionally materializes some operands before matching. GVN can
       also widen short ANDs; their original masks need not be 64-bit encodable.
       Verify instruction selection on the unambiguous full-width optimized cases. */
    if (opt > 0 && !short_p && (opcode != MIR_MOV
        || mask == 0xaaaaaaaaaaaaaaaaULL || mask == 0xff00ff00ff00ff00ULL))
      CHECK(seen != 0);
  }
  MIR_gen_finish(ctx); MIR_finish(ctx);
}

static void test_pstate_and(unsigned opt, uint32_t mask) {
  MIR_context_t ctx = MIR_init();
  MIR_module_t mod = MIR_new_module(ctx, "flags");
  MIR_type_t ret = MIR_T_I64;
  MIR_item_t f = MIR_new_func(ctx, "flags", 1, &ret, 1, MIR_T_I64, "input");
  MIR_reg_t input = MIR_reg(ctx, "input", f->u.func);
  MIR_reg_t result = MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "result");
  MIR_reg_t token = MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "token");
  MIR_reg_t flags = MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "flags");
#define R(r) MIR_new_reg_op(ctx, r)
  MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_AND32PSTATE, R(result), R(token),
                                     R(input), MIR_new_uint_op(ctx, mask)));
  MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_PSTATE_GET, R(flags), R(token)));
  MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_LSH, R(flags), R(flags), MIR_new_int_op(ctx, 32)));
  MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_UEXT32, R(result), R(result)));
  MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_OR, R(result), R(result), R(flags)));
  MIR_append_insn(ctx, f, MIR_new_ret_insn(ctx, 1, R(result)));
  MIR_finish_func(ctx); MIR_finish_module(ctx); MIR_load_module(ctx, mod);
  MIR_gen_init(ctx); MIR_gen_set_optimize_level(ctx, opt);
  MIR_link(ctx, MIR_set_gen_interface, NULL); MIR_gen(ctx, f);
  uint64_t (*run)(uint64_t) = (uint64_t (*)(uint64_t))f->addr;
  uint64_t state = 0x89abcdef01234567ULL;
  for (unsigned n = 0; n < 1024; ++n) {
    state ^= state << 13; state ^= state >> 7; state ^= state << 17;
    uint32_t value = (uint32_t)(n == 0 ? 0 : n == 1 ? UINT32_MAX : state) & mask;
    uint32_t nzcv = (value & 0x80000000u) | (value == 0 ? 0x40000000u : 0);
    CHECK(run(n == 0 ? 0 : n == 1 ? UINT32_MAX : state) == (value | ((uint64_t)nzcv << 32)));
  }
  unsigned encoding;
  if (opt > 0 && mir_aarch64_logical_imm(mask, 32, &encoding)) {
    unsigned immediate_ands = 0;
    for (size_t off = 0; off + 4 <= f->u.func->machine_code_len; off += 4) {
      uint32_t word;
      memcpy(&word, (char *)f->u.func->machine_code + off, 4);
      immediate_ands += (word & 0xff800000u) == 0x72000000u;
    }
    CHECK(immediate_ands == 1);
  }
  MIR_gen_finish(ctx); MIR_finish(ctx);
#undef R
}

static void test_zero_store(unsigned opt, unsigned size, int indexed) {
  MIR_context_t ctx = MIR_init();
  MIR_module_t mod = MIR_new_module(ctx, "zero");
  MIR_item_t f = MIR_new_func(ctx, "zero", 0, NULL, 2, MIR_T_P, "base", MIR_T_I64, "index");
  MIR_reg_t base = MIR_reg(ctx, "base", f->u.func), index = MIR_reg(ctx, "index", f->u.func);
  const MIR_type_t types[] = {MIR_T_U8, MIR_T_U16, MIR_T_U32, MIR_T_U64};
  MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_MOV,
      MIR_new_mem_op(ctx, types[size], indexed ? 0 : 16, base, indexed ? index : 0, 1),
      MIR_new_int_op(ctx, 0)));
  MIR_append_insn(ctx, f, MIR_new_ret_insn(ctx, 0));
  MIR_finish_func(ctx); MIR_finish_module(ctx); MIR_load_module(ctx, mod);
  MIR_gen_init(ctx); MIR_gen_set_optimize_level(ctx, opt);
  MIR_link(ctx, MIR_set_gen_interface, NULL);
  unsigned char bytes[48]; memset(bytes, 0xa5, sizeof(bytes));
  void (*run)(void *, uint64_t) = (void (*)(void *, uint64_t))f->addr;
  run(bytes, 17); /* Include unaligned indexed addresses, with surrounding canaries. */
  unsigned start = indexed ? 17 : 16;
  for (unsigned n = 0; n < sizeof(bytes); ++n)
    CHECK(bytes[n] == (n >= start && n < start + (1u << size) ? 0 : 0xa5));
  unsigned stores = 0;
  for (size_t off = 0; off + 4 <= f->u.func->machine_code_len; off += 4) {
    uint32_t word;
    memcpy(&word, (char *)f->u.func->machine_code + off, 4);
    stores += (word & 0x3f40001fu) == 0x3900001fu
           || (word & 0x3fe00c1fu) == 0x3820081fu;
  }
  if (opt > 0) CHECK(stores == 1);
  MIR_gen_finish(ctx); MIR_finish(ctx);
}
#endif

int main(void) {
  test_encoding();
#if defined(__aarch64__)
  for (unsigned opt = 0; opt <= 2; ++opt)
    for (unsigned width = 8; width <= 32; width *= 2)
      for (int short_p = 0; short_p <= 1; ++short_p)
        for (int shared = 0; shared <= 1; ++shared)
          test_and_extension(opt, width, short_p, shared);
  const uint64_t masks[] = {0, UINT64_MAX, 1, 0xff, 0xfff, 0xffff, 0x7fffffff,
      0xffff0000, 0x80000001, 0xaaaaaaaaaaaaaaaaULL, 0xff00ff00ff00ff00ULL,
      0x8000000000000001ULL, 0x00ffffffffffffffULL, 0x123456789abcdef0ULL,
      0xffffffff80000001ULL, 0xffffffff00000000ULL, 0x100000000ULL};
  const MIR_insn_code_t ops[] = {MIR_AND, MIR_OR, MIR_XOR, MIR_ANDS, MIR_ORS, MIR_XORS, MIR_MOV};
  for (unsigned opt = 0; opt <= 2; ++opt)
    for (unsigned mask = 0; mask < sizeof(masks)/sizeof(*masks); ++mask)
      test_pstate_and(opt, (uint32_t)masks[mask]);
  for (unsigned opt = 0; opt <= 2; ++opt)
    for (unsigned op = 0; op < sizeof(ops)/sizeof(*ops); ++op)
      for (unsigned mask = 0; mask < sizeof(masks)/sizeof(*masks); ++mask)
        test_generated(opt, ops[op], masks[mask], op >= 3 && op < 6);
  for (unsigned opt = 0; opt <= 2; ++opt)
    for (unsigned size = 0; size < 4; ++size)
      for (int indexed = 0; indexed <= 1; ++indexed) test_zero_store(opt, size, indexed);
#endif
  printf("logical immediate: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}

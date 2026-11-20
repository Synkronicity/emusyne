#include "mir.h"
#include "mir-gen.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static unsigned checks, failures;

/* NZCV is architectural state, not an ordinary reusable SSA value. In particular,
   invariant operands do not make a PSTATE producer invariant across a loop whose
   backedge comparison changes NZCV. Test the MIR backend without an x86 frontend,
   fault map, pinned guest registers, or instrumentation that could hide motion. */
static uint32_t flags(unsigned op, unsigned width, uint32_t a, uint32_t b) {
  uint64_t mask = (UINT64_C(1) << width) - 1, sign = UINT64_C(1) << (width - 1);
  uint64_t x = a & mask, y = b & mask, r;
  unsigned c = 0, v = 0;
  if (op == 0) {
    r = x + y; c = r > mask; r &= mask;
    v = !!(~(x ^ y) & (x ^ r) & sign);
  } else if (op == 1) {
    r = (x - y) & mask; c = x >= y;
    v = !!((x ^ y) & (x ^ r) & sign);
  } else if (op == 2) r = x & y;
  else if (op == 3) r = x | y;
  else r = x ^ y;
  return ((uint32_t)!!(r & sign) << 31) | ((uint32_t)(r == 0) << 30)
      | (c << 29) | (v << 28);
}

static unsigned condition(uint32_t f, unsigned cc) {
  unsigned n = f >> 31, z = (f >> 30) & 1, c = (f >> 29) & 1, v = (f >> 28) & 1;
  const unsigned values[] = {v,!v,c,!c,z,!z,!c||z,c&&!z,n,!n,n!=v,n==v,z||(n!=v),!z&&(n==v)};
  return values[cc];
}

static uint32_t signature(uint32_t f) {
  unsigned n = f >> 31, z = (f >> 30) & 1, c = (f >> 29) & 1, v = (f >> 28) & 1;
  return f | v | (c<<1) | ((!c)<<2) | (z<<3) | (n<<4)
      | ((n!=v)<<5) | ((z||(n!=v))<<6) | ((!c||z)<<7);
}

static void test(unsigned opt, unsigned producer, unsigned cc) {
  static const char *ops[] = {"add8pstate","add16pstate","add32pstate",
      "sub8pstate","sub16pstate","sub32pstate","and8pstate","and16pstate",
      "and32pstate","or8pstate","or16pstate","or32pstate","xor8pstate",
      "xor16pstate","xor32pstate","pstate_set","feqpstate","deqpstate",
      "fltpstate","dltpstate","fcmpx87pstate","dcmpx87pstate"};
  static const char *conds[] = {"vs","vc","cs","cc","eq","ne","ls","hi",
      "mi","pl","lt","ge","le","gt"};
  char text[4096], produce[256];
  if (producer < 15) snprintf(produce,sizeof produce,"%s result, token, a, b",ops[producer]);
  else if (producer == 15) snprintf(produce,sizeof produce,"pstate_set token, a");
  else snprintf(produce,sizeof produce,"%s result, token, fa, fb, a",ops[producer]);
  const char *fp = producer >= 16 && !(producer & 1) ? "f" : "d";
  snprintf(text,sizeof text,
      "pstate_test: module\n"
      "run: func i64, i64:a, i64:b, i64:expected, i64:taken, i64:limit, %s:fa, %s:fb\n"
      "local i64:i, i64:result, i64:token, i64:snapshot, i64:bits, i64:t, i64:actual\n"
      "mov i, 0\n"
      "again:\n%s\n"
      "pstate_b%s yes, token\nmov actual, 0\njmp joined\nyes:\nmov actual, 1\njoined:\n"
      "pstate_get snapshot, token\n"
      "pstate_o bits, token\npstate_c t, token\nlsh t, t, 1\nor bits, bits, t\n"
      "pstate_nc t, token\nlsh t, t, 2\nor bits, bits, t\n"
      "pstate_z t, token\nlsh t, t, 3\nor bits, bits, t\n"
      "pstate_s t, token\nlsh t, t, 4\nor bits, bits, t\n"
      "pstate_l t, token\nlsh t, t, 5\nor bits, bits, t\n"
      "pstate_le t, token\nlsh t, t, 6\nor bits, bits, t\n"
      "pstate_ls t, token\nlsh t, t, 7\nor bits, bits, t\n"
      "or snapshot, snapshot, bits\n"
      "bne bad_snapshot, snapshot, expected\nbne bad_branch, actual, taken\n"
      "add i, i, 1\nblt again, i, limit\nret 0\n"
      "bad_snapshot:\nret 1\nbad_branch:\nret 2\nendfunc\nendmodule\n",
      fp,fp,produce,conds[cc]);
  MIR_context_t ctx = MIR_init();
  MIR_scan_string(ctx,text);
  MIR_module_t mod = DLIST_HEAD(MIR_module_t,*MIR_get_module_list(ctx));
  MIR_item_t fn = DLIST_HEAD(MIR_item_t,mod->items);
  MIR_load_module(ctx,mod);
  MIR_gen_init(ctx); MIR_gen_set_optimize_level(ctx,opt);
  MIR_link(ctx,MIR_set_gen_interface,NULL);
  MIR_gen(ctx,fn);
  const uint32_t values[] = {0,1,0x7f,0x80,0xff,0x7fff,0x8000,0xffff,
      0x7fffffff,0x80000000,0xffffffff};
  for (unsigned i=0;i<(producer<15 ? 11u : 16u);++i)
    for (unsigned j=0;j<(producer<15 ? 11u : 1u);++j)
      for (unsigned limit=1;limit<=7;limit+=3) {
        uint32_t a = producer<15 ? values[i] : i<<28, b = values[j];
        uint32_t f = producer<15 ? flags(producer/3,8u<<(producer%3),a,b) : a;
        uint64_t result;
        if (!strcmp(fp,"f"))
          result=((uint64_t(*)(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,float,float))fn->addr)
              (a,b,signature(f),condition(f,cc),limit,1.0f,-2.0f);
        else
          result=((uint64_t(*)(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,double,double))fn->addr)
              (a,b,signature(f),condition(f,cc),limit,1.0,-2.0);
        ++checks;
        if (result) {
          if (failures<12) fprintf(stderr,"FAIL opt%u %s b%s a=%x b=%x iterations=%u error=%llu\n",
              opt,ops[producer],conds[cc],a,b,limit,(unsigned long long)result);
          ++failures;
        }
      }
  MIR_gen_finish(ctx); MIR_finish(ctx);
}

int main(void) {
#if defined(__aarch64__)
  for (unsigned opt=0;opt<=2;++opt)
    for (unsigned producer=0;producer<22;++producer)
      for (unsigned cc=0;cc<14;++cc) test(opt,producer,cc);
#endif
  printf("MIR PSTATE loop: %u checks, %u failures\n",checks,failures);
  return failures!=0;
}

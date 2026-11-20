#include "mir.h"
#include "mir-gen.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static unsigned checks, failures;
static size_t marker_offsets[3];
static unsigned marker_counts[3];
static MIR_reg_t memory_reg;
static void marker(void *data, uint64_t id, size_t offset, MIR_reg_t reg, MIR_insn_t insn) {
  (void)data;
  if (id<3) { marker_offsets[id]=offset; ++marker_counts[id]; }
  if (id==2) {
    memory_reg=reg;
    ++checks;
    if (insn!=NULL) ++failures;
  }
}

static void test(unsigned opt, MIR_insn_code_t branch, unsigned bit, unsigned backward,
                 unsigned count) {
  MIR_context_t ctx=MIR_init();
  MIR_module_t mod=MIR_new_module(ctx,"range");
  MIR_type_t type=MIR_T_I64;
  MIR_item_t fn=MIR_new_func(ctx,"range",1,&type,3,MIR_T_I64,"flags",MIR_T_I64,"value",
                           MIR_T_P,"out");
  MIR_reg_t flags=MIR_reg(ctx,"flags",fn->u.func), value=MIR_reg(ctx,"value",fn->u.func);
  MIR_reg_t out=MIR_reg(ctx,"out",fn->u.func);
  MIR_reg_t sum=MIR_new_func_reg(ctx,fn->u.func,MIR_T_I64,"sum");
  MIR_reg_t iteration=MIR_new_func_reg(ctx,fn->u.func,MIR_T_I64,"iteration");
  MIR_label_t loop=MIR_new_label(ctx), done=MIR_new_label(ctx);
#define R(v) MIR_new_reg_op(ctx,v)
#define I(v) MIR_new_int_op(ctx,v)
#define APP(...) MIR_append_insn(ctx,fn,MIR_new_insn(ctx,__VA_ARGS__))
#define BRANCH(label) do { \
    if (branch==MIR_BEQ || branch==MIR_BNE) \
      APP(branch,MIR_new_label_op(ctx,label),R(flags),I(0)); \
    else APP(branch,MIR_new_label_op(ctx,label),R(flags)); \
  } while (0)
  APP(MIR_MOV,R(sum),I(0)); APP(MIR_MOV,R(iteration),I(0));
  if (!backward) BRANCH(done);
  MIR_append_insn(ctx,fn,loop);
  MIR_op_t marker0[]={I(MIR_USE_PROFILE_MARKER),I(0)};
  MIR_append_insn(ctx,fn,MIR_new_insn_arr(ctx,MIR_USE,2,marker0));
  /* Repeated variable additions remain real instructions; no C padding helper,
     no dead NOP blob, no artificial branch-distance setting in the backend. */
  for (unsigned n=0;n<count;++n) APP(MIR_ADD,R(sum),R(sum),R(value));
  MIR_op_t marker1[]={I(MIR_USE_PROFILE_MARKER),I(1)};
  MIR_append_insn(ctx,fn,MIR_new_insn_arr(ctx,MIR_USE,2,marker1));
  if (backward) {
    APP(MIR_ADD,R(iteration),R(iteration),I(1));
    APP(MIR_BGE,MIR_new_label_op(ctx,done),R(iteration),I(3));
    BRANCH(loop);
  }
  MIR_append_insn(ctx,fn,done);
  MIR_op_t memory=MIR_new_mem_op(ctx,MIR_T_I64,0,out,0,1);
  memory.u.mem.code_marker=3;
  APP(MIR_MOV,memory,R(sum));
  MIR_append_insn(ctx,fn,MIR_new_ret_insn(ctx,1,R(sum)));
  MIR_finish_func(ctx); MIR_finish_module(ctx); MIR_load_module(ctx,mod);
  memset(marker_counts,0,sizeof marker_counts);
  fn->u.func->machine_code_marker=marker;
  MIR_gen_init(ctx); MIR_gen_set_optimize_level(ctx,opt);
  MIR_link(ctx,MIR_set_gen_interface,NULL); MIR_gen(ctx,fn);
  ++checks;
  if (marker_counts[0]!=1 || marker_counts[1]!=1 || marker_counts[2]!=1 ||
      marker_offsets[1]-marker_offsets[0]<count*4) {
    fprintf(stderr,"FAIL range markers/count opt%u back%u count%u markers%u/%u span%zu\n",
        opt,backward,count,marker_counts[0],marker_counts[1],marker_offsets[1]-marker_offsets[0]);
    ++failures;
  }
  /* A recovery marker must name the final STR and its actual address register,
     not the offset before branch growth, nor a duplicate from an earlier pass. */
  uint32_t store=0;
  if (marker_counts[2]==1 && marker_offsets[2]+4<=fn->u.func->machine_code_len)
    memcpy(&store,(const char *)fn->u.func->machine_code+marker_offsets[2],4);
  ++checks;
  const unsigned str=(store&0xffc00000u)==0xf9000000u ||
                     (store&0xffe00c00u)==0xf8200800u; /* register-offset STR */
  if (!str || ((store>>5)&31)!=memory_reg) {
    fprintf(stderr,"FAIL memory marker opt%u back%u opcode%08x reg%u\n",
            opt,backward,store,memory_reg);
    ++failures;
  }
  const unsigned sense=(branch==MIR_NZCV_BVS || branch==MIR_NZCV_BCS ||
      branch==MIR_NZCV_BEQ || branch==MIR_NZCV_BMI || branch==MIR_BT ||
      branch==MIR_BTS || branch==MIR_BNE);
  for (unsigned set=0;set<2;++set) for (unsigned v=1;v<=3;v+=2) {
    uint64_t f=(uint64_t)set<<bit;
    uint64_t stored=UINT64_MAX;
    uint64_t actual=((uint64_t(*)(uint64_t,uint64_t,uint64_t *))fn->addr)(f,v,&stored);
    unsigned taken=set==sense;
    uint64_t expected=(uint64_t)count*v*(backward ? (taken?3:1) : (taken?0:1));
    ++checks;
    if (actual!=expected || stored!=expected) {
      fprintf(stderr,"FAIL range opt%u branch%s back%u count%u set%u actual%llu expected%llu\n",
          opt,MIR_insn_name(ctx,branch),backward,count,set,
          (unsigned long long)actual,(unsigned long long)expected);
      ++failures;
    }
  }
  MIR_gen_finish(ctx); MIR_finish(ctx);
#undef APP
#undef R
#undef I
#undef BRANCH
}

struct layout { size_t offsets[4]; unsigned counts[4]; };
static void observe_layout(void *data, uint64_t id, size_t offset, MIR_reg_t reg, MIR_insn_t insn) {
  (void)reg; (void)insn;
  struct layout *l=data;
  if (id<4) { l->offsets[id]=offset; ++l->counts[id]; }
}

static void mark(MIR_context_t ctx, MIR_item_t fn, unsigned id) {
  MIR_op_t ops[]={MIR_new_int_op(ctx,MIR_USE_CODE_MARKER),MIR_new_int_op(ctx,id)};
  MIR_append_insn(ctx,fn,MIR_new_insn_arr(ctx,MIR_USE,2,ops));
}

static uint32_t word(MIR_item_t fn, size_t offset) {
  uint32_t result=0;
  if (offset+4<=fn->u.func->machine_code_len)
    memcpy(&result,(const char *)fn->u.func->machine_code+offset,4);
  return result;
}

/* The second reference is already out of range. Its extra instruction makes
   the first reference overflow only on the NEXT layout pass. Pinning these
   scratch registers makes the boundary exact without padding hooks in MIR. */
static void test_cascade(unsigned opt, unsigned count) {
  MIR_context_t ctx=MIR_init();
  MIR_module_t mod=MIR_new_module(ctx,"cascade");
  MIR_type_t type=MIR_T_I64;
  MIR_item_t fn=MIR_new_func(ctx,"cascade",1,&type,2,MIR_T_I64,"arg",MIR_T_I64,"value");
  MIR_reg_t arg=MIR_reg(ctx,"arg",fn->u.func), value=MIR_reg(ctx,"value",fn->u.func);
  MIR_reg_t sum=MIR_new_global_func_reg(ctx,fn->u.func,type,"sum","r12");
  MIR_reg_t add=MIR_new_global_func_reg(ctx,fn->u.func,type,"add","r13");
  MIR_reg_t flags=MIR_new_global_func_reg(ctx,fn->u.func,type,"flags","r14");
  MIR_label_t near=MIR_new_label(ctx), far=MIR_new_label(ctx);
#define R(v) MIR_new_reg_op(ctx,v)
#define I(v) MIR_new_int_op(ctx,v)
#define APP(...) MIR_append_insn(ctx,fn,MIR_new_insn(ctx,__VA_ARGS__))
  APP(MIR_MOV,R(sum),I(0)); APP(MIR_MOV,R(add),R(value)); APP(MIR_MOV,R(flags),R(arg));
  mark(ctx,fn,0);
  APP(MIR_NZCV_BEQ,MIR_new_label_op(ctx,near),R(flags));
  APP(MIR_NZCV_BCS,MIR_new_label_op(ctx,far),R(flags));
  mark(ctx,fn,1);
  for (unsigned n=0;n<count;++n) APP(MIR_ADD,R(sum),R(sum),R(add));
  MIR_append_insn(ctx,fn,near); mark(ctx,fn,2);
  for (unsigned n=0;n<1000;++n) APP(MIR_ADD,R(sum),R(sum),R(add));
  MIR_append_insn(ctx,fn,far); mark(ctx,fn,3);
  MIR_append_insn(ctx,fn,MIR_new_ret_insn(ctx,1,R(sum)));
  MIR_finish_func(ctx); MIR_finish_module(ctx); MIR_load_module(ctx,mod);
  struct layout layout={0};
  fn->u.func->machine_code_marker=observe_layout; fn->u.func->machine_code_marker_data=&layout;
  MIR_gen_init(ctx); MIR_gen_set_optimize_level(ctx,opt);
  MIR_link(ctx,MIR_set_gen_interface,NULL); MIR_gen(ctx,fn);
  unsigned bad=0;
  for (unsigned n=0;n<4;++n) bad|=layout.counts[n]!=1;
  bad|=layout.offsets[2]-layout.offsets[1]<4*count;
  const size_t b=layout.offsets[0];
  /* Level zero shuttles global-register operands through scratch registers;
     levels one/two retain the exact single-ADD layout used by this fixture. */
  if (opt>0 && count==8189) {
    bad|=layout.offsets[1]-b!=16;
    bad|=(word(fn,b)&0xffffffe0u)!=(0x36f00000u|(2u<<5));
    bad|=(word(fn,b+8)&0xffffffe0u)!=(0x36e80000u|(2u<<5));
    bad|=(word(fn,b+4)&0xfc000000u)!=0x14000000u;
    bad|=(word(fn,b+12)&0xfc000000u)!=0x14000000u;
  } else if (opt>0 && count==8188) {
    /* Growing reference two leaves reference one EXACTLY at imm14's positive
       limit. Do not widen this still-valid near branch gratuitously. */
    bad|=layout.offsets[1]-b!=12;
    bad|=(word(fn,b)&0xffffffe0u)!=(0x37f00000u|(8191u<<5));
  } else if (opt>0) bad|=layout.offsets[1]-b!=8;
  ++checks;
  if (bad) {
    fprintf(stderr,"FAIL cascade opt%u count%u branchspan%zu padspan%zu words%08x/%08x\n",
            opt,count,layout.offsets[1]-b,layout.offsets[2]-layout.offsets[1],word(fn,b),word(fn,b+8));
    ++failures;
  }
  for (unsigned z=0;z<2;++z) for (unsigned c=0;c<2;++c) {
    uint64_t result=((uint64_t(*)(uint64_t,uint64_t))fn->addr)(((uint64_t)z<<30)|((uint64_t)c<<29),3);
    uint64_t expected=3*(z?1000:c?0:count+1000);
    ++checks;
    if (result!=expected) { fprintf(stderr,"FAIL cascade result\n"); ++failures; }
  }
  MIR_gen_finish(ctx); MIR_finish(ctx);
#undef APP
#undef R
#undef I
}

/* ADR uses the same short label field as CBZ, but must become a literal load,
   not an inverted branch. Also exercise switch-table relocation/alignment in a
   function with an expanded label address and an expanded conditional branch. */
static void test_address(unsigned backward, unsigned count) {
  MIR_context_t ctx=MIR_init();
  MIR_module_t mod=MIR_new_module(ctx,"address");
  MIR_type_t type=MIR_T_I64;
  MIR_item_t fn=MIR_new_func(ctx,"address",1,&type,3,MIR_T_I64,"skip",MIR_T_I64,"value",MIR_T_P,"out");
  MIR_reg_t skip=MIR_reg(ctx,"skip",fn->u.func), value=MIR_reg(ctx,"value",fn->u.func);
  MIR_reg_t out=MIR_reg(ctx,"out",fn->u.func);
  MIR_reg_t sum=MIR_new_func_reg(ctx,fn->u.func,type,"sum");
  MIR_reg_t addr=MIR_new_func_reg(ctx,fn->u.func,type,"addr");
  MIR_label_t begin=MIR_new_label(ctx), end=MIR_new_label(ctx);
  MIR_label_t zero=MIR_new_label(ctx), one=MIR_new_label(ctx);
#define R(v) MIR_new_reg_op(ctx,v)
#define I(v) MIR_new_int_op(ctx,v)
#define L(v) MIR_new_label_op(ctx,v)
#define APP(...) MIR_append_insn(ctx,fn,MIR_new_insn(ctx,__VA_ARGS__))
  APP(MIR_MOV,R(sum),I(0));
  if (!backward) APP(MIR_LADDR,R(addr),L(end));
  APP(MIR_BT,L(end),R(skip));
  MIR_append_insn(ctx,fn,begin); mark(ctx,fn,0);
  for (unsigned n=0;n<count;++n) APP(MIR_ADD,R(sum),R(sum),R(value));
  MIR_append_insn(ctx,fn,end); mark(ctx,fn,1);
  if (backward) APP(MIR_LADDR,R(addr),L(begin));
  APP(MIR_MOV,MIR_new_mem_op(ctx,MIR_T_I64,0,out,0,1),R(addr));
  MIR_op_t sw[]={R(skip),L(zero),L(one)};
  MIR_append_insn(ctx,fn,MIR_new_insn_arr(ctx,MIR_SWITCH,3,sw));
  MIR_append_insn(ctx,fn,zero); MIR_append_insn(ctx,fn,MIR_new_ret_insn(ctx,1,R(sum)));
  MIR_append_insn(ctx,fn,one); APP(MIR_ADD,R(sum),R(sum),I(7));
  MIR_append_insn(ctx,fn,MIR_new_ret_insn(ctx,1,R(sum)));
  MIR_finish_func(ctx); MIR_finish_module(ctx); MIR_load_module(ctx,mod);
  struct layout layout={0};
  fn->u.func->machine_code_marker=observe_layout; fn->u.func->machine_code_marker_data=&layout;
  MIR_gen_init(ctx); MIR_gen_set_optimize_level(ctx,0);
  MIR_link(ctx,MIR_set_gen_interface,NULL); MIR_gen(ctx,fn);
  ++checks;
  if (layout.counts[0]!=1 || layout.counts[1]!=1 || layout.offsets[1]-layout.offsets[0]<4*count)
    ++failures;
  for (unsigned skip=0;skip<2;++skip) {
    uintptr_t target=0;
    uint64_t result=((uint64_t(*)(uint64_t,uint64_t,uintptr_t *))fn->addr)(skip,3,&target);
    uintptr_t expected=(uintptr_t)fn->u.func->machine_code+layout.offsets[backward?0:1];
    ++checks;
    if (result!=(skip?7:3*count) || target!=expected) {
      fprintf(stderr,"FAIL address back%u count%u skip%u result%llu target%llx expected%llx\n",
              backward,count,skip,(unsigned long long)result,(unsigned long long)target,(unsigned long long)expected);
      ++failures;
    }
  }
  MIR_gen_finish(ctx); MIR_finish(ctx);
#undef APP
#undef R
#undef I
#undef L
}

int main(void) {
#if defined(__aarch64__)
  const MIR_insn_code_t branches[]={MIR_NZCV_BVS,MIR_NZCV_BVC,MIR_NZCV_BCS,MIR_NZCV_BCC,
      MIR_NZCV_BEQ,MIR_NZCV_BNE,MIR_NZCV_BMI,MIR_NZCV_BPL};
  for (unsigned opt=0;opt<=2;++opt) for (unsigned n=0;n<8;++n)
    for (unsigned backward=0;backward<2;++backward) {
      test(opt,branches[n],28+n/2,backward,16); /* near form must remain valid */
      test(opt,branches[n],28+n/2,backward,9000);
    }
  const MIR_insn_code_t large[]={MIR_BT,MIR_BF,MIR_BTS,MIR_BFS,MIR_BEQ,MIR_BNE};
  for (unsigned n=0;n<sizeof large/sizeof *large;++n)
    for (unsigned backward=0;backward<2;++backward)
      test(0,large[n],0,backward,265000); /* beyond signed imm19's +/-1 MiB */
  for (unsigned opt=0;opt<=2;++opt) {
    test_cascade(opt,16);
    test_cascade(opt,8188);
    test_cascade(opt,8189);
  }
  for (unsigned backward=0;backward<2;++backward) {
    test_address(backward,16);
    test_address(backward,265000);
  }
#endif
  printf("MIR branch range: %u checks, %u failures\n",checks,failures);
  return failures!=0;
}

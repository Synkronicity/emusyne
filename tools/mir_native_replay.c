#include "mir.h"
#include "mir-gen.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t seams, seam_bytes;
static void observe_seam(void *data, void *code, size_t bytes, uint64_t live, size_t args) {
  (void)data; (void)code;
  ++seams;
  seam_bytes += bytes;
  fprintf(stderr, "REPLAY_SEAM live=%016llx args=%zu bytes=%zu\n",
          (unsigned long long)live, args, bytes);
}

static int fail(const char *reason) {
  fprintf(stderr, "mir-native-replay: %s\n", reason);
  return 1;
}

int main(int argc, char **argv) {
  if (argc < 4 || (strcmp(argv[3], "0") && strcmp(argv[3], "1")))
    return fail("usage: input.mir output.bin preserve-none(0|1) [light-proto ...]");
  FILE *input = fopen(argv[1], "rb");
  if (!input || fseek(input, 0, SEEK_END)) return fail("cannot open/size input");
  long size = ftell(input);
  if (size <= 0 || size > 64 * 1024 * 1024 || fseek(input, 0, SEEK_SET))
    return fail("input must be 1..64MiB");
  char *text = malloc((size_t)size + 1);
  if (!text || fread(text, 1, (size_t)size, input) != (size_t)size || fclose(input))
    return fail("cannot read input");
  text[size] = 0;
  MIR_context_t ctx = MIR_init();
  MIR_set_thunk_prefix(ctx, 16, 16);
  MIR_scan_string_with_uses(ctx, text);
  free(text);
  MIR_item_t function = NULL;
  unsigned light_found = 0, modules = 0;
  for (MIR_module_t mod = DLIST_HEAD(MIR_module_t, *MIR_get_module_list(ctx)); mod;
       mod = DLIST_NEXT(MIR_module_t, mod)) {
    if (++modules != 1) return fail("expected one module");
    for (MIR_item_t item = DLIST_HEAD(MIR_item_t, mod->items); item;
         item = DLIST_NEXT(MIR_item_t, item)) {
      if (item->item_type == MIR_expr_data_item || item->item_type == MIR_import_item)
        return fail("imports and executable data expressions are not accepted");
      if (item->item_type == MIR_func_item && item->u.func->jret_p) {
        if (function) return fail("expected exactly one JRET native block function");
        function = item;
        function->u.func->aarch64_preserve_none_p = argv[3][0] == '1';
        function->u.func->machine_code_prefix_p = 1;
        function->u.func->machine_code_seam = observe_seam;
      }
      if (item->item_type == MIR_proto_item)
        for (int n = 4; n < argc; ++n)
          if (!strcmp(MIR_item_name(ctx, item), argv[n])) {
            MIR_set_proto_light(ctx, item);
            ++light_found;
          }
    }
    MIR_load_module(ctx, mod);
  }
  if (!function || !function->u.func->jret_p) return fail("expected a JRET native block");
  if (light_found != (unsigned)(argc - 4)) return fail("light prototype not found");
  MIR_gen_init(ctx);
  MIR_gen_set_optimize_level(ctx, 2);
  MIR_gen_set_debug_file(ctx, stderr);
  const char *debug = getenv("MIR_REPLAY_DEBUG");
  MIR_gen_set_debug_level(ctx, debug ? atoi(debug) : 2);
  MIR_link(ctx, MIR_set_gen_interface, NULL);
  MIR_func_t fn = function->u.func;
  FILE *output = fopen(argv[2], "wbx");
  if (!output || fwrite(fn->machine_code, 1, fn->machine_code_len, output) != fn->machine_code_len
      || fclose(output)) return fail("cannot create output (existing outputs are not overwritten)");
  size_t body_bytes = fn->machine_code_len;
  unsigned helpers = 0;
  for (MIR_item_t item = DLIST_HEAD(MIR_item_t, function->module->items); item;
       item = DLIST_NEXT(MIR_item_t, item)) {
    if (item->item_type != MIR_func_item || item == function) continue;
    size_t path_len = strlen(argv[2]) + 32;
    char *path = malloc(path_len);
    if (!path) return fail("cannot allocate output path");
    snprintf(path, path_len, "%s.helper-%u", argv[2], ++helpers);
    MIR_func_t helper = item->u.func;
    FILE *body = fopen(path, "wbx");
    free(path);
    if (!body || fwrite(helper->machine_code, 1, helper->machine_code_len, body) != helper->machine_code_len
        || fclose(body)) return fail("cannot create outlined output (existing outputs are not overwritten)");
    body_bytes += helper->machine_code_len;
    printf("REPLAY_HELPER index=%u function=%s body_bytes=%zu\n",
           helpers, MIR_item_name(ctx, item), helper->machine_code_len);
  }
  printf("REPLAY_MODULE functions=%u body_bytes=%zu\n", helpers + 1, body_bytes);
  printf("REPLAY function=%s preserve_none=%s body_bytes=%zu seams=%zu seam_bytes=%zu\n",
         MIR_item_name(ctx, function), argv[3], fn->machine_code_len, seams, seam_bytes);
  MIR_gen_finish(ctx);
  MIR_finish(ctx);
  return 0;
}

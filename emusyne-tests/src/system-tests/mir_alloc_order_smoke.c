#include "mir-alloc-order.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

struct key { int tied; long freq; size_t length; unsigned reg; };
static int density;
static int compare(const void *a, const void *b) {
  const struct key *x = a, *y = b;
  double px = density ? (double)x->freq / (x->length ? x->length : 1) : 0;
  double py = density ? (double)y->freq / (y->length ? y->length : 1) : 0;
  return mir_alloc_order_compare(x->tied, x->freq, x->length, x->reg, px,
                                y->tied, y->freq, y->length, y->reg, py);
}

static int sign(int x) { return (x > 0) - (x < 0); }

int main(void) {
  struct key keys[] = {
      {1, 0, 0, 1}, {1, 100, 10, 2}, {0, 1000, 20, 3}, {0, 1000, 30, 4},
      {0, LONG_MAX, 1, 5}, {0, 1, 1, 6}, {1, LONG_MAX, 1, 7},
      {1, 0, 0, 1}, {0, LONG_MAX-1, 1, 8}, {0, 0, 0, 9}};
  const size_t count = sizeof keys / sizeof keys[0];
  unsigned checks = 0, failures = 0;
  for (density = 0; density <= 1; ++density) {
    for (size_t i = 0; i < count; ++i) {
      ++checks; failures += compare(keys+i, keys+i) != 0;
      for (size_t j = 0; j < count; ++j) {
        ++checks;
        failures += sign(compare(keys+i, keys+j)) != -sign(compare(keys+j, keys+i));
        for (size_t k = 0; k < count; ++k) {
          ++checks;
          failures += compare(keys+i, keys+j) < 0 && compare(keys+j, keys+k) < 0
              && compare(keys+i, keys+k) >= 0;
        }
      }
    }
    qsort(keys, count, sizeof keys[0], compare);
    for (size_t i = 1; i < count; ++i) { ++checks; failures += compare(keys+i-1, keys+i) > 0; }
    ++checks; failures += !keys[0].tied || keys[0].freq != LONG_MAX;
    struct key sparse = {0, 80, 800, 11}, scratch = {0, 2, 2, 12};
    ++checks; failures += density ? compare(&scratch, &sparse) >= 0
                                 : compare(&sparse, &scratch) >= 0;
  }
  printf("MIR allocation-order: %u checks, %u failed\n", checks, failures);
  return failures != 0;
}

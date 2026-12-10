// SPDX-License-Identifier: GPL-3.0-or-later

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

static void check_conversion(uint64_t bits, uint32_t expected, unsigned exact, uint64_t flags) {
  uint64_t value = UINT64_MAX, status;
  unsigned z;
  asm volatile("msr fpsr, xzr\n\t"
               "fmov d0, %3\n\t"
               "fjcvtzs %w0, d0\n\t"
               "cset %w1, eq\n\t"
               "mrs %2, fpsr"
               : "+&r"(value), "=&r"(z), "=r"(status) : "r"(bits) : "v0", "cc");
  assert(value == expected && z == exact && (status & 0x9f) == flags);
}

static void check_pointer_auth(void) {
  uint64_t loaded, code, repeated;
  uint64_t values[] = {0, 123};
  uint64_t* base = values;
  asm volatile("adr x9, 1f\n\t"
               "pacia x9, %4\n\t"
               "braa x9, %4\n\t"
               "brk #0\n"
               "1: ldraa %0, [%3, #8]!\n\t"
               "pacga %1, %0, %4\n\t"
               "pacga %2, %0, %4"
               : "=&r"(loaded), "=&r"(code), "=&r"(repeated), "+&r"(base)
               : "r"(0ull) : "x9", "memory");
  assert(loaded == values[1] && base == values + 1);
  assert(code == repeated && (uint32_t)code == 0);
}

int main(void) {
  check_conversion(0x4045000000000000ull, 42, 1, 0);
  check_conversion(0xc045c00000000000ull, 0xffffffd5u, 0, 1 << 4);
  check_conversion(0x8000000000000000ull, 0, 0, 0);  // Negative zero.
  check_conversion(0x41f0000000300000ull, 3, 0, 1);  // Wraps past 2^32.
  check_conversion(0x7ff8000000000000ull, 0, 0, 1);  // NaN.

  uint64_t fpcr;
  asm volatile("mrs %0, fpcr" : "=r"(fpcr));
  asm volatile("msr fpcr, %0" : : "r"(fpcr | (1ull << 24)));
  check_conversion(1, 0, 0, 1 << 7);  // Flush a subnormal input to zero.
  asm volatile("msr fpcr, %0" : : "r"(fpcr));

  check_pointer_auth();
  puts("done");
}

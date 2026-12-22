/* AXPbox Alpha Emulator
 *
 * JIT code-page write tracking.
 *
 * Tru64 issues an instruction-cache flush (IMB / IC_FLUSH) far more often than
 * it changes code: every time it maps an executable page, for instance. Each
 * flush used to force every compiled block to be re-checked and every chain
 * between blocks to break, so fork/exec-heavy work ran slower than in the
 * interpreter. Instead, every physical page that holds compiled code is
 * marked, and every write into guest RAM (CPU stores, LL/SC, DMA, WriteMem)
 * that lands on a marked page bumps a global sequence number. A flush is only
 * acted on when that number changed since the CPU's last real flush.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 */

#ifndef AXP_JIT_CODEWATCH_HPP
#define AXP_JIT_CODEWATCH_HPP

#include <cstddef>
#include <cstdint>

// One byte per 8 KB physical page; non-zero = compiled code was built from
// it. Null until a JIT allocates it (non-JIT builds never do).
inline uint8_t *axp_code_pages = nullptr;
inline uint64_t axp_code_npages = 0;
// Bumped on every write that lands on a marked page.
inline uint64_t axp_code_write_seq = 0;

static inline void axp_note_code_write(uint64_t phys, uint64_t bytes) {
  const uint8_t *cp = axp_code_pages;
  if (!cp || !bytes)
    return;
  const uint64_t e = (phys + bytes - 1) >> 13;
  for (uint64_t p = phys >> 13; p <= e && p < axp_code_npages; ++p)
    if (cp[p]) {
      __atomic_fetch_add(&axp_code_write_seq, 1, __ATOMIC_RELEASE);
      return;
    }
}

static inline bool axp_is_code_page(uint64_t phys) {
  const uint8_t *cp = axp_code_pages;
  const uint64_t p = phys >> 13;
  return cp && p < axp_code_npages && cp[p];
}

static inline uint64_t axp_code_seq() {
  return __atomic_load_n(&axp_code_write_seq, __ATOMIC_ACQUIRE);
}

#endif

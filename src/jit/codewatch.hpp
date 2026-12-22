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
 * that lands on a marked page is appended to a global log. A flush then only
 * re-checks the blocks on the pages written since the CPU's previous flush.
 *
 * The log entry must be made AFTER the write itself: a CPU that sees the entry
 * re-reads the page's bytes, and it will not look again for this write.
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
// Number of writes logged so far; entry i lives in axp_cw_log[i % kCwLog] as
// (low 32 bits of i) << 32 | physical page. The index half tells a reader
// whether the entry has been filled in yet.
inline constexpr uint64_t kCwLog = 1 << 18;
inline uint64_t axp_code_write_seq = 0;
inline uint64_t axp_cw_log[kCwLog] = {};

static inline void axp_log_code_page(uint64_t page) {
  const uint64_t i =
      __atomic_fetch_add(&axp_code_write_seq, 1, __ATOMIC_ACQ_REL);
  __atomic_store_n(&axp_cw_log[i & (kCwLog - 1)], (i << 32) | page,
                   __ATOMIC_RELEASE);
}

// Call after publishing a direct write path to a page (a data-page-cache slot
// of the write row). Another CPU may have marked the page as code since we
// looked, and cleared our slots before we filled this one. With the fence,
// either we see its mark here or its clearing comes after our fill.
template <class Slot>
static inline void axp_recheck_write_slot(Slot &d, uint64_t phys) {
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  const uint8_t *cp = axp_code_pages;
  if (cp && (phys >> 13) < axp_code_npages &&
      __atomic_load_n(&cp[phys >> 13], __ATOMIC_RELAXED)) {
    d.host_base = 0;
    d.jit_sync();
  }
}

static inline void axp_note_code_write(uint64_t phys, uint64_t bytes) {
  const uint8_t *cp = axp_code_pages;
  if (!cp || !bytes)
    return;
  const uint64_t e = (phys + bytes - 1) >> 13;
  for (uint64_t p = phys >> 13; p <= e && p < axp_code_npages; ++p)
    if (cp[p])
      axp_log_code_page(p);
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

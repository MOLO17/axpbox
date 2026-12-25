/* ES40 emulator -- JIT engine
 *
 * Per-CPU, direct-mapped cache of translation blocks. The dispatcher runs a
 * block's compiled safe-ALU prefix natively, then interprets the remainder.
 *
 * Blocks are keyed by VIRTUAL PC + ASN (like the icache), so the dispatch hot
 * path needs no address translation. A TB invalidation flushes the cache (see
 * flush()); a global (ASM) block matches any ASN.
 */
#if !defined(INCLUDED_JITENGINE_H)
#define INCLUDED_JITENGINE_H

#ifdef ES40_JIT

#include "../config_debug.hpp" // JIT_VERIFY
#include <cstdint>
#include <deque>
#include <unordered_map>
#include <vector>
#ifdef JIT_STATS
#if defined(_MSC_VER)
#include <intrin.h> // __rdtsc -- host TSC for the JIT_STATS wall-time split
#else
#include <x86intrin.h>
#endif
static inline uint64_t jit_rdtsc() { return __rdtsc(); }
#endif
#if defined(JIT_REGPROF) && !defined(JIT_STATS)
#error                                                                         \
    "JIT_REGPROF needs JIT_STATS (its report rides note_exec's 100M-instruction window)"
#endif
#ifdef JIT_DISASM
#include <cstdio> // FILE* for the per-CPU disassembly trace
#endif

class CAlphaCPU; // compiled blocks call back into the CPU for memory accesses

class CJitEngine {
public:
  // 256K slots: the OS-active CPU's block working set (50K+) thrashed the old
  // 16K direct-mapped cache
  // (~190K recompiles/100M); 64K cut that to ~14K/100M, but a 50K set in 64K
  // slots still conflict-evicts (load ~0.8). 256K drops the load to ~0.2.
  // JitBlock ~110 B -> ~28 MB/CPU of metadata.
  static constexpr int kCacheBits = 18;
  static constexpr int kCacheEntries = 1 << kCacheBits;
  static constexpr uint64_t kIndexMask = (uint64_t)kCacheEntries - 1;

  // Trace tier (M0+): a small SECOND cache, beside m_blocks, for hot superblock
  // heads. Only the hottest loop heads are promoted, so it stays small. Same
  // direct-mapped, virtual+ASN-keyed shape.
  static constexpr int kTraceBits = 12; // 4K trace heads
  static constexpr uint64_t kTraceEntries = 1 << kTraceBits;
  static constexpr uint64_t kTraceIndexMask = kTraceEntries - 1;
  static constexpr uint32_t kMaxTraceSegs =
      16; // fused blocks per trace (multi-block coherence)
  static constexpr uint32_t kMaxTraceExits =
      16; // guards / side-exits per trace

  // Compiled blocks: at most this many ops, from this many source words (a
  // block goes on past branches, see compile_block).
  static constexpr uint32_t kMaxOps = 64;
  static constexpr uint32_t kMaxSpan = 192;
  static constexpr uint32_t kRunLens = 32;

  // Reclaim executable memory once compiled code passes this many bytes, rather
  // than tearing down the asmjit runtime on every flush (see flush()).
  static constexpr uint64_t kReclaimBytes = 128 * 1024 * 1024;

  // Compiled block entry point. Runs the prefix on regs[0..31], calling back
  // into cpu for memory accesses; returns the number of instructions fully
  // completed
  typedef uint32_t (*JitFn)(CAlphaCPU *cpu, uint64_t *regs);

  struct JitBlock;
  // Chain epochs. A block entry point may be jumped to directly only while the
  // epoch it was validated under is still current:
  //  - context epoch: page-mapped code. One value per ASN, so switching back to
  //    a process brings its links back; all are dropped by any I-stream TB
  //    invalidate and whenever compiled bytes changed.
  //  - kseg epoch: PAL code and kernel superpage code, whose address IS the
  //    physical address. Only changed bytes (or I_CTL[SPE]) drop it.
  // Values come from one counter, so the two kinds never compare equal.

  // One compiled exit with a target known at compile time. Slots belong to the
  // emitted code (never to a JitBlock, which can be reused while old code still
  // runs) and are freed with it in reclaim_code().
  // Target on the same page: the exit's jump itself is patched to the target;
  // no check is needed, since code running on a page proves its mapping, and
  // recheck_page() undoes the patches if the page's bytes change. Other
  // targets: the exit jumps to body while epoch is current.
  struct LinkSlot {
    uint64_t target; // virtual PC this exit continues at
    uint64_t epoch;  // chain epoch body was validated under; 0 = never
    void *body;
    uint64_t page;  // physical page of the block the exit is in
    uint8_t *patch; // rel32 of the exit's jump, or null: not patchable
    int32_t orig;   // its unpatched value (-> the miss path)
    bool patched;
  };
  // Everything compiled from one physical page.
  struct CodeRec {
    JitBlock *b;
    void *fn; // null: compile found nothing to compile
    uint64_t tag, phys, sum;
    uint32_t len;
  };
  struct PageCode {
    std::vector<CodeRec> recs;
    std::vector<LinkSlot *> patched;
    uint64_t stamp = 0; // recheck pass that last looked at this page
  };
  static inline bool is_kseg_va(uint64_t pc) { // by address alone
    return (pc & 1) || (pc >> 41) == 0x7ffffe;
  }
  static inline bool is_kseg(const JitBlock &b) { // and really mapped that way
    return (b.tag & 1) || ((b.tag >> 41) == 0x7ffffe &&
                           (b.tag & 0x1fffffffffcULL) == b.phys);
  }
  inline uint64_t epoch_for(const JitBlock &b) const {
    return is_kseg(b) ? m_epoch_kseg : m_epoch_ctx;
  }
  // b's mapping and bytes were just validated.
  inline void stamp(JitBlock &b) const { b.vgen = epoch_for(b); }
  void link(LinkSlot *ls, const JitBlock &b);
  inline void note_asn(uint32_t asn) {
    m_cur_asn = asn & 0xff;
    uint64_t &e = m_asn_epoch[m_cur_asn];
    if (e <= m_epoch_floor)
      e = ++m_epoch_ctr;
    m_epoch_ctx = e;
    sync_epoch();
  }
  inline void invalidate_ctx_links() { // I-stream mappings changed
    m_epoch_floor = m_epoch_ctr;
    note_asn(m_cur_asn);
  }
  inline void invalidate_all_links() { // compiled bytes changed
    m_epoch_kseg = ++m_epoch_ctr;
    invalidate_ctx_links();
  }
  inline void begin_recheck() { ++m_recheck_stamp; }
  // Is b still what its source bytes say right now? (JIT_VERIFY)
  static bool source_current(const JitBlock &b, const uint8_t *dram);
  // Some byte of a page was written: drop what was compiled from bytes that
  // changed. True if anything was.
  bool recheck_page(uint64_t page, const uint8_t *dram);

  // Direct-mapped cache for computed jumps, probed inline by compiled code.
  // Same epoch rule as LinkSlot; filled by jit_indirect().
  struct JumpEntry {
    uint64_t pc;
    uint64_t epoch;
    void *body;
    uint64_t pad;
  };
  static constexpr uint32_t kJumpEntries = 4096;
  inline void jump_cache_fill(const JitBlock &b) {
    JumpEntry &j = m_jump_cache[(b.tag >> 2) & (kJumpEntries - 1)];
    j.pc = b.tag;
    j.epoch = epoch_for(b);
    j.body = b.jit_body;
  }
  // Mirror of {context, kseg} epoch inside the CPU object, so compiled code
  // reaches them with one [cpu + offset] load.
  void set_epoch_mirror(uint64_t *p) {
    m_epoch_mirror = p;
    sync_epoch();
  }

  struct JitBlock {
    uint64_t tag;     // start VIRTUAL PC (validity tag / key)
    uint64_t phys;    // start physical PC (source bytes for compilation)
    uint32_t asn;     // address space number (key; ignored when asm_global)
    bool asm_global;  // global (ASM) page: matches any ASN, like the icache
    uint32_t n_instr; // instructions in the straight-line block
    bool valid;
    JitFn code; // compiled safe-prefix, or null (prologue entry, for C calls)
    void *jit_body; // chained re-entry point (after the prologue); null when
                    // not compiled
#ifdef JIT_STATS
    uint32_t link_misses; // instrumentation: per-source link-miss count,
                          // cumulative (poly-link sizing)
    uint8_t link_fanout; // distinct re-link targets seen (saturates at 4; >4 =>
                         // a small successor cache won't help)
    uint64_t link_seen[4];
#endif
    uint32_t prefix_len; // # safe ALU ops in code
    bool compiled;       // compile has been attempted
    uint32_t body_off; // jit_body's offset within code -- restores the chained
                       // entry on revalidate
    uint64_t src_sum; // hash of the source words at compile time (revalidate vs
                      // self-mod)
    uint32_t hash_len; // word count src_sum covers -- frozen at compile time;
                       // n_instr drifts (interrupt-truncated cold passes shrink
                       // it), so it must NOT key the hash
    uint64_t vgen; // m_itb_gen + m_flush_gen at last full validation (phys +
                   // code bytes). Both counters are monotonic, so one sum
                   // compare detects either changing
                   // -- the single chain guard (see emit_chain / jit_indirect).
    uint64_t proc_gen; // m_proc_gen at last validation; a !asm_global block is
                       // dropped (lazily) when flush_non_global() bumps it
    uint64_t flush_gen; // icache-flush generation at which the code bytes were
                        // last hash-validated; stale => lookup misses and
                        // revalidate_flushed() re-hashes (lazy IC_FLUSH)
    uint32_t cold_runs; // interpreted passes since record; compiled only once
                        // this reaches the compile threshold (tiering: cold
                        // code -- boot scripts, one-shot exec -- is never
                        // worth an asmjit compile)
    uint32_t hot; // dispatches since record; at the promote threshold -> form a
                  // trace
#ifdef JIT_VERIFY
    uint8_t op_at[kMaxOps]; // source word of each compiled op
#endif
#ifdef JIT_REGPROF
    uint64_t rp_hits; // REGPROF: block executions since record (body-entry inc
                      // -- counts chained runs)
    uint32_t rp_mask; // REGPROF: Alpha GPRs touched by this block (bit r);
                      // compile-time, exec-weighted at report
    uint32_t rp_csz;  // REGPROF: emitted x86 bytes for this block -- rp_hits x
                      // rp_csz = exec-weighted expansion
#endif
  };

  // Per fused block: the source-coherence descriptor (review: multi-block
  // traces need this). A trace spans multiple blocks/pages, so a single head
  // tag + epoch is not enough -- trace_ok() re-hashes these on an epoch change,
  // mirroring revalidate_flushed, and also stores what to re-form.
  struct SourceSeg {
    uint64_t guest_pc; // segment start virtual PC
    uint64_t phys_pc;  // segment start physical PC (source bytes)
    uint32_t n_instr;  // instructions in the segment (hash length)
    bool asm_global;   // global (ASM) segment
    uint32_t asn;      // ASN (ignored when asm_global)
    uint64_t src_sum;  // hash of the segment's source words at build
  };

  // M4+: which guest regs are held in host registers (not yet committed to
  // state.r[]) at a side-exit. Empty through M3 (no register cache across
  // guards), so the side-exit needs no spill until M4.
  struct Snapshot {
    uint64_t dirty_gpr;
    uint64_t dirty_fpr;
  };

  struct TraceExit {
    uint64_t guest_pc; // resume PC handed to the block dispatcher (compile-time
                       // constant)
    Snapshot snap;     // M4+ (zero until then)
  };

  struct TraceFragment {
    uint64_t head_tag; // entry virtual PC (key)
    uint32_t asn;      // key (ignored when asm_global)
    bool asm_global;
    bool valid;
    JitFn code; // single entry; null = empty slot
    uint64_t
        vgen; // build epoch = m_itb_gen + m_flush_gen (coherence; see trace_ok)
    uint64_t flush_gen; // IC-flush epoch at build
    uint32_t n_blocks, n_instr;
    SourceSeg segs[kMaxTraceSegs];
    uint32_t n_segs;
    TraceExit exits[kMaxTraceExits];
    uint32_t n_exits;
  };

  // Byte offsets (from the CAlphaCPU*) of the fields the inline load fast path
  // reads, so compiled code can touch them via [rsi + offset]. Filled once by
  // set_offsets().
  struct JitOffsets {
    uint32_t dpc_valid, dpc_virt_page, dpc_phys_base, dpc_host_base, dpc_cm,
        dpc_asn; // offsets of READ slot [0][0]
    uint32_t dpc_stride,
        dpc_mask; // direct-mapped page cache: per-slot byte stride, index mask
    uint32_t dpc_fold, // address bits folded into the index (see dpc_index)
        dpc_user;      // byte offset of the user-mode half of a row
    uint32_t dpc_jit_tag, dpc_jit_addend, jit_epoch, jit_ctx,
        state_current_pc;
    uint32_t dpc_write_row; // byte distance from read cache [0] to write cache
                            // [1] (store fast path)
    uint32_t state_cm, state_asn0, dram_ptr, dram_size, state_pc;
    uint32_t fpen, exc_sum, fpcr,
        f_base; // FP inline path: FPSTART gate + FPCR (rounding/INE) + f[] base
                // (f[i] = f_base + i*8)
    // For chaining: the budget ceiling and the interrupt-poll flags the
    // compiled epilogue checks before jumping on; link_from is where the
    // epilogue records a link-patch request.
    uint32_t jit_budget, check_int, check_timers, link_from;
    uint32_t dpc_row; // u32[32]: page-cache row last used, per base register
    uint32_t exc_addr, pal_base,
        sde; // CALL_PAL: exc_addr save, PAL entry base, PALshadow enable
  };
  void set_offsets(const JitOffsets &o) { m_off = o; }
  // Mode the block about to be compiled was just interpreted in. Only a guess
  // of which half of the page cache it will find its entries in: the tag
  // compare includes the mode, so a wrong guess costs time, nothing else.
  void set_compile_mode(int cm) { m_compile_cm = cm; }

  // Per-op helper function pointers
  struct HelperSet {
    void *read_helper;
    void *write_helper;
    void *opcdec_helper;
    void *hw_mfpr_helper;
    void *hw_ld_helper;
    void *hw_mtpr_helper;
    void *hw_st_helper;
    void *indirect_helper;
    void *read_locked_helper;
    void *stc_helper;
    void *misc_helper;
    void *read_vpte_helper;
    void *read_wchk_helper;
    void *itof_helper;
    void *ftoi_helper;
    void *fltl_helper;
    void *fp_read_helper;
    void *fp_write_helper;
    void *fltv_helper;
  };

  explicit CJitEngine(
      int cpu_id = 0); // cpu_id tags the stats/diagnostic prints
  ~CJitEngine();

  // 2-way set associative on the virtual PC: way 0 at set, way 1 at
  // set + kWayStride. Two programs whose text sits at the same virtual
  // address (every Tru64 executable starts near 0x120000000: sh and the
  // expr/test it forks, say) used to evict each other's block on every
  // switch, so neither ever reached the compile threshold.
  static constexpr uint64_t kWayStride = (uint64_t)kCacheEntries / 2;
  static constexpr uint64_t kSetMask = kWayStride - 1;
  static inline uint64_t set_of(uint64_t virt_pc) {
    return (virt_pc >> 2) & kSetMask;
  }
  inline bool live_for(const JitBlock &b, uint64_t virt_pc,
                       uint32_t asn) const {
    return b.valid && b.flush_gen == m_flush_gen && b.tag == virt_pc &&
           (b.asm_global || (b.asn == asn && b.proc_gen == m_proc_gen));
  }
  static inline uint64_t trace_index_of(uint64_t virt_pc) {
    return (virt_pc >> 2) & kTraceIndexMask;
  }

  // Virtual+ASN keyed: no translation on the dispatch hot path. A global (ASM)
  // block matches any ASN, mirroring the icache's hit rule. flush_gen-stale
  // blocks miss here; revalidate_flushed() resurrects them after a source-hash
  // check.
  inline JitBlock *lookup(uint64_t virt_pc, uint32_t asn) {
    JitBlock *w = &m_blocks[set_of(virt_pc)];
    if (live_for(w[0], virt_pc, asn))
      return &w[0];
    if (live_for(w[kWayStride], virt_pc, asn))
      return &w[kWayStride];
    return nullptr;
  }
  // Dispatcher form: the live physical is known, so pick the way built from
  // it (the other way may hold another program's block at the same address).
  inline JitBlock *lookup_phys(uint64_t virt_pc, uint32_t asn,
                               uint64_t phys_pc) {
    JitBlock *w = &m_blocks[set_of(virt_pc)];
    if (live_for(w[0], virt_pc, asn) && w[0].phys == phys_pc)
      return &w[0];
    if (live_for(w[kWayStride], virt_pc, asn) && w[kWayStride].phys == phys_pc)
      return &w[kWayStride];
    return nullptr;
  }

  // Trace tier (M0+): the global kill-switch + the trace-cache lookup.
  // traces_enabled() is false until M1 enables a region, so the dispatcher hook
  // is inert (one predictable-not-taken branch) and the engine is bit-identical
  // to the block-only build. Unlike the block lookup, this does NOT gate on
  // flush_gen -- trace_ok() owns all staleness (so an unrelated flush
  // re-validates instead of dropping).
  inline bool traces_enabled() const { return m_traces_enabled; }
  inline void set_traces_enabled(bool e) { m_traces_enabled = e; }

  // the slot a head PC maps to (formation fills it). Unlike trace_lookup,
  // returns the slot unconditionally so  the caller decides whether to (re)form
  // into it.
  inline TraceFragment *trace_slot(uint64_t head_pc) {
    return &m_traces[trace_index_of(head_pc)];
  }
  inline void note_trace_stale() { // always defined (callable from trace_ok);
                                   // counts only under JIT_STATS
#ifdef JIT_STATS
    m_trace_stale++;
#endif
  }
  inline void
  note_link_edge(JitBlock *src,
                 uint64_t tgt_tag) { // instrument a source block's successor
                                     // fanout (poly-link sizing)
#ifdef JIT_STATS
    src->link_misses++;
    for (int i = 0; i < src->link_fanout && i < 4; ++i)
      if (src->link_seen[i] == tgt_tag)
        return; // already counted
    if (src->link_fanout < 4)
      src->link_seen[src->link_fanout] = tgt_tag;
    if (src->link_fanout < 250)
      src->link_fanout++;
#else
    (void)src;
    (void)tgt_tag;
#endif
  }
#ifdef JIT_STATS
  inline void trace_entered() { m_trace_entered++; }
  inline void trace_exited() {
    m_trace_exits++;
  } // a trace side-exited / underran its first-pass span
#endif

  inline TraceFragment *trace_lookup(uint64_t virt_pc, uint32_t asn) {
    TraceFragment &t = m_traces[trace_index_of(virt_pc)];
    return (t.valid && t.head_tag == virt_pc && (t.asm_global || t.asn == asn))
               ? &t
               : nullptr;
  }

  // Source-coherence check (review: per-segment, from M0). head_live_phys is
  // the head's freshly resolved physical; on a remap/flush since build, fall
  // back to blocks + re-form. See the .cpp.
  bool trace_ok(TraceFragment *t, uint64_t head_live_phys, const uint8_t *dram);

  // Lazy-flush survivor: hash-revalidate the slot in place (no interpreted
  // pass, no re-record).
  // Source bytes at phys still what b was compiled from? With no icache flush
  // of either kind since b was last validated they cannot have changed (the
  // record() fast path relies on the same rule); otherwise re-hash.
  bool bytes_unchanged(const JitBlock &b, uint64_t phys_pc,
                       const uint8_t *dram) const;
  JitBlock *revalidate_flushed(uint64_t virt_pc, uint32_t asn, uint64_t phys_pc,
                               const uint8_t *dram);

  JitBlock *record(uint64_t virt_pc, uint64_t phys_pc, uint32_t asn,
                   bool asm_global, uint32_t n_instr, const uint8_t *dram);
  void compile_block(JitBlock *b, const uint8_t *dram, uint64_t dram_size,
                     void *read_helper, void *write_helper, void *opcdec_helper,
                     void *hw_mfpr_helper, void *hw_ld_helper,
                     void *hw_mtpr_helper, void *hw_st_helper,
                     void *indirect_helper, void *read_locked_helper,
                     void *stc_helper, void *misc_helper,
                     void *read_vpte_helper, void *read_wchk_helper,
                     void *itof_helper, void *ftoi_helper, void *fltl_helper,
                     void *fp_read_helper, void *fp_write_helper,
                     void *fltv_helper);
  // An interpreted pass through b ran n instructions up to a jump. Counts the
  // pass; the lengths tell which way the branches in b mostly go.
  inline uint32_t note_pass(JitBlock *b, uint32_t n) {
    m_run_len[b - m_blocks][b->cold_runs % kRunLens] =
        (uint8_t)(n < 255 ? n : 255);
    return ++b->cold_runs;
  }
  void flush();

  // Per-op codegen, shared by compile_block and compile_trace
  // Block register allocator: maps each guest GPR to a host x86 reg id, or -1 =
  // the state.r[] memory slot. The 3 global pins (R26/R16/R27 -> r12/r13/r15)
  // are the static binding, live across the chain; dynamic block-local pool
  // next. host_of(r) drives emit_op's operand routing either way.
  struct RegAlloc {
    int host[32];  // host x86 reg id for guest GPR r, or -1 (memory)
    int rax_holds; // guest GPR whose value currently lives in rax
                   // (value-forward), or -1
    int host_of(int r) const { return host[r]; }

    // Copies of unpinned guest GPRs in spare host registers. regs[] in memory
    // is always written too, so exits and helpers see the true value and a
    // copy can be dropped at any time. Host ids, or -1.
    int copy[32];
    uint32_t row_ok; // guest base registers whose page-cache row is remembered
    bool fp_ready; // FP is known to be enabled and EXC_SUM zero
    // Runs of loads or stores through one base register. While on, run[0] and
    // [1] have a host register, the others a stack slot, holding the page's
    // host - va if the whole run is on one page, else 0.
#ifdef _WIN32
    static constexpr int kRuns = 2; // the slots are the callee's to use there
#else
    static constexpr int kRuns = 6;
#endif
    struct Run {
      bool on, write;
      int base;
      int disp, size; // of the access that was checked
      int lo, hi;     // bytes covered, as offsets from the base
    } run[kRuns];
    const uint32_t *words; // the ops being compiled (null: make no copies)
    uint32_t n_words;
    const uint64_t *pcs; // their virtual PCs (null: consecutive)
    int value_of(int r) const { return host[r] >= 0 ? host[r] : copy[r]; }
    void drop_copies() {
      for (int &c : copy)
        c = -1;
    }
    void init(const uint32_t *w, uint32_t n) {
      for (int &h : host)
        h = -1;
      drop_copies();
      rax_holds = -1;
      row_ok = 0;
      fp_ready = false;
      for (Run &r : run)
        r = {};
      words = w;
      n_words = n;
      pcs = nullptr;
    }
    uint32_t next_read(int r, uint32_t from) const; // op index, or kNever
    bool base_used_again(int r, uint32_t from) const;
    int base_run(uint32_t from, int base, bool write, int disp, int size,
                 int *lo, int *hi) const;
    int free_run(uint32_t from, int uses) const;
    int make_copy(int r, uint32_t i, uint32_t from); // host id, or -1
    static constexpr uint32_t kNever = ~0u;
  };

  void emit_op(void *a, const uint8_t *gpa, void *done, const HelperSet &hs,
               bool pal_block, JitBlock *b, uint32_t ins, uint32_t i,
               RegAlloc &regalloc);

  // compile an N-block trace into slot t (reuses emit_op per block; blocks
  // fused with a guard -> side-exit between them). n_blocks==1 is the
  // single-block case; the exit returns to the dispatcher.
  void compile_trace(TraceFragment *t, JitBlock **blocks, uint32_t n_blocks,
                     const uint8_t *dram, uint64_t dram_size,
                     const HelperSet &hs);

  // bytes_may_have_changed: a page holding compiled code was written since
  // the last full flush; otherwise only mappings changed.
  void flush_non_global(bool bytes_may_have_changed = true);
  void flush_clean(); // IC flush with no code-page write since the last one // flush only !asm_global blocks (the ASM-bit-clear /
                           // ASN icache flush)
  void reclaim_code();     // free ALL compiled code once past kReclaimBytes
                           // (cold-path only)
  // flush() can be reached from a compiled IC_FLUSH, so it DEFERS the reclaim
  // (sets m_reclaim_pending); the dispatcher calls this at a safe point (no
  // compiled frame live) to actually free the code.
  inline bool reclaim_if_pending() {
    if (!m_reclaim_pending)
      return false;
    m_reclaim_pending = false;
    reclaim_code();
    return true;
  }

  // ITB-generation counter for the indirect-chain staleness check
  // (jit_indirect). Bumped on every I-stream TB invalidate (tbia/tbiap/tbis,
  // ACCESS_EXEC) ... those can remap a code page WITHOUT flushing the JIT, so a
  // chained block could run stale bytes.
#ifdef AXP_JIT_WHY
  uint64_t why_itb = 0, why_flush = 0, why_fng = 0, why_reval = 0,
           why_rehash = 0, why_ind_slow = 0;
  inline void note_itb_invalidate() {
    ++m_itb_gen;
    ++why_itb;
    invalidate_ctx_links();
  }
#else
  inline void note_itb_invalidate() {
    ++m_itb_gen;
    invalidate_ctx_links();
  }
#endif
  inline uint64_t vgen() const {
    return m_itb_gen + m_flush_gen;
  } // combined validation epoch (trace tier)

  // Bail-cause counters (JIT_STATS): why a compiled chain returned to the
  // dispatcher -- a branch/ fall-through cached-link miss vs a computed-jump
  // (jit_indirect) miss. Empty when stats are off, so the call sites need no
  // #ifdef.
#ifdef JIT_STATS
  void note_link_bail() { m_bail_link++; }
  void note_jmp_attempt() { m_jmp_attempt++; }
  void note_jmp_hit() { m_jmp_hit++; }
#else
  void note_link_bail() {}
  void note_jmp_attempt() {}
  void note_jmp_hit() {}
#endif

#ifdef JIT_VERIFY
  // Differential check: compiled result (jit) vs interpreter result (interp),
  // r[0..30]. Returns the ns spent in its periodic progress printf (0
  // otherwise) so the dispatcher can exclude that stall from the
  // wall-clock-pinned RPCC (same Heisenberg fix as note_exec).
  uint64_t verify_compare(uint64_t blk_virt, const uint64_t *interp,
                          const uint64_t *jit, const uint32_t *words,
                          uint32_t nwords);
  void trace_selftest(); // M0: unit-test trace_ok's source-coherence
                         // (SMC/IMB/ITB-remap/head-remap)
#endif

#ifdef JIT_STATS
  // Accumulate native vs interpreted instruction counts; prints coverage
  // periodically. Returns the wall-clock ns spent in this call's stats-print
  // I/O (0 when it doesn't report), so the dispatcher can exclude that stall
  // from the wall-clock-pinned RPCC.
  uint64_t note_exec(uint32_t native_instr, uint32_t interp_instr,
                     uint64_t comp_tsc = 0, uint64_t interp_tsc = 0);
#endif

#ifdef JIT_REGPROF
  // Pin-selection profiler: per-block executions (rp_hits) x the block's
  // GPR-access mask (rp_mask), summed over the live cache -> an
  // execution-weighted histogram of which Alpha GPRs dominate the hot path.
  // Prints the top registers periodically so we can choose the global pin set.
  void regprof_report();
#endif

private:
  inline void sync_epoch() {
    if (m_epoch_mirror) {
      m_epoch_mirror[0] = m_epoch_ctx;
      m_epoch_mirror[1] = m_epoch_kseg;
    }
  }
  LinkSlot *new_link(uint64_t target, uint64_t page) {
    m_links.push_back({target, 0, nullptr, page, nullptr, 0, false});
    return &m_links.back(); // deque: addresses stay valid
  }
  void unpatch_page(PageCode &pc);
  uint64_t m_epoch_ctr = 2, m_epoch_floor = 0;
  uint64_t m_epoch_ctx = 1, m_epoch_kseg = 2; // epoch 0 marks an empty slot
  uint64_t m_asn_epoch[256] = {1};
  uint32_t m_cur_asn = 0;
  uint64_t m_recheck_stamp = 0;
  std::unordered_map<uint64_t, PageCode> m_pages;
  uint64_t *m_epoch_mirror = nullptr;
  std::deque<LinkSlot> m_links;
  alignas(64) JumpEntry m_jump_cache[kJumpEntries] = {};
  JitBlock m_blocks[kCacheEntries];
  uint8_t m_run_len[kCacheEntries][kRunLens]; // see note_pass()
  uint8_t m_victim[kCacheEntries / 2]; // per-set round-robin replacement way
  TraceFragment
      m_traces[kTraceEntries]; // M0+: the trace tier's cache (inert until M1)
  bool m_traces_enabled =
      false; // global kill-switch; default OFF -> bit-identical
  int m_cpu_id;
  uint64_t m_recorded;
  uint64_t m_itb_gen =
      0; // current ITB generation (bumped on every I-stream TB invalidate)
  uint64_t m_proc_gen = 0;  // bumped by flush_non_global() (lazy ASM-clear drop)
  uint64_t m_flush_gen = 0; // current icache-flush generation (bumped by
                            // flush(); lazy IC_FLUSH/IMB)
  uint64_t m_code_bytes;    // compiled bytes since last reclaim (see flush())
  bool m_reclaim_pending =
      false; // flush() hit kReclaimBytes; reclaim at the next dispatch boundary
  void *m_rt;            // asmjit::JitRuntime*
  JitOffsets m_off = {}; // field offsets for the inline load fast path
  int m_compile_cm = 0;
#ifdef JIT_DISASM
  FILE *m_disasm_fp =
      nullptr; // per-CPU disassembly trace file (jit_disasm_cpuN.txt)
#endif
#ifdef JIT_VERIFY
  uint64_t m_v_exec, m_v_fail;
#endif
#ifdef JIT_STATS
  uint64_t m_stat_native,
      m_stat_interp; // windowed: instrs run native vs interpreted
  uint64_t m_stat_hot,
      m_stat_miss; // windowed: compiled-chain dispatches, interp blocks
  uint64_t m_stat_compiled,
      m_stat_plen_sum; // cumulative: compiled blocks, sum of their lengths
  uint64_t m_stat_code_bytes; // cumulative: emitted x86 bytes (code expansion =
                              // /plen_sum)
  uint64_t m_stat_wall_last_ns; // steady_clock ns at the last window report
                                // (throughput delta)
  uint64_t m_tsc_compiled,
      m_tsc_interp; // windowed: host TSC cycles in b->code() vs interp fallback
  uint64_t m_tsc_window_start; // host TSC at window start (the time-split
                               // denominator)
  uint64_t m_bail_link, m_jmp_attempt,
      m_jmp_hit; // windowed: link-miss bails, jit_indirect attempts/hits
  uint64_t m_fresh_cold, m_fresh_tag, m_fresh_asn, m_fresh_phys,
      m_fresh_hash; // windowed: record() step-4 fresh-compile reason
  uint64_t m_trace_formed, m_trace_entered, m_trace_exits,
      m_trace_stale; // windowed: trace tier activity (M1+)
  uint64_t
      m_term_op[64]; // cumulative: opcode that ended a block's compiled prefix
  uint64_t
      m_pal_func[256]; // cumulative: CALL_PAL function code that ended a block
  uint64_t m_mtpr_func[256]; // cumulative: HW_MTPR (0x1d) IPR index that ended
                             // a block
  uint64_t m_hwld_func[16];  // cumulative: HW_LD (0x1b) form (ins>>12 & 0xf)
                             // that ended a block
  uint64_t m_misc_func[16];  // cumulative: MISC (0x18) Ra==31 form (ins>>12 &
                             // 0xf: RPCC/RC/RS) that ended a block
  bool m_first_breaker_logged; // one-shot guard for the punch-list print
#endif
};

#endif // ES40_JIT
#endif // INCLUDED_JITENGINE_H

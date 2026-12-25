# Tru64 UNIX 5.1B and Oracle 9.2 on AXPbox

This branch of AXPbox runs Tru64 UNIX 5.1B on an emulated ES40 well enough
to host an Oracle 9.2 database. It adds a disk fix that Oracle needs and a
faster JIT. It is maintained by MOLO17 and stays under the GPL-2, like
AXPbox itself.

No firmware, operating system or database media are included. You need
your own ES40 SRM ROM, Tru64 UNIX media and Oracle media, with the
licences to use them.

## What changed

| Commit | Change |
|---|---|
| Disk: raise SCSI data-phase buffers from 256 KB to 16 MB | Tru64 merges sequential writes into SCSI transfers larger than 256 KB. AXPbox rejected those, Tru64 reported an I/O error, and Oracle's log writer stopped the instance. 16 MB is the largest transfer one SCRIPTS block move can describe. |
| CPU: O(1) cache flushes, 128-entry TBs, targeted DTB-fill invalidation | Faster interpreter for a guest that flushes its caches and TLBs often, as Tru64 does. |
| JIT: compile only hot blocks; make flush_non_global() lazy | The JIT compiles only code that runs often and keeps it through Tru64's frequent TLB flushes. |
| JIT: share compiled blocks across processes | Processes that run the same program at the same address reuse each other's compiled code: fork children, shells, shared libraries and Oracle server processes. |
| JIT: keep compiled code through Tru64's frequent icache flushes | Writes to pages that hold compiled code are tracked, so a cache flush discards code only when it could have changed. |
| JIT: direct exit links, inline jump cache, single-compare memory path, cold slow paths | Compiled blocks jump straight to each other, and an ordinary load or store needs a single check. |
| JIT: per-ASN link epochs, patched same-page jumps, per-page code recheck, larger hashed TB | Process switches no longer break the links between compiled blocks. |
| JIT: raise the interrupt poll flag only when something is deliverable | Compiled code stops for interrupts only when there is one to take. |
| JIT: inline T-float arithmetic with chopped rounding | More floating-point work runs as compiled code. |
| JIT: close code-page marking race, keep fingerprints inside the page, verify stale code | Correctness fixes for guest code that is rewritten while two CPUs run. |
| JIT: fewer slow paths in system-call-heavy code | Kernel addresses, system-call exits and overflow-checking arithmetic stay in compiled code. Short SQL statements gain the most from it. |
| CPU: sleep while every guest CPU is idle | An idle Tru64 no longer keeps one host core busy per emulated CPU. |
| JIT: fewer host instructions per guest instruction | Guest registers stay in host registers, a run of stack accesses is checked once, and integer code is shorter. Loop-heavy code such as PL/SQL gains the most. |
| JIT: compiled blocks go on past branches; one check per run for any base register | Compiled blocks are longer: they follow the usual path past a branch. Runs of loads and stores off any register are checked once. Inserts, updates and short SQL statements gain the most. |
| System: decode the DIM2/DIM3 and DIR2/DIR3 addresses correctly | The SRM console no longer hangs with 3 or 4 CPUs. Starting CPU 2 used to wipe CPU 0's interrupt mask. |

## Build

Build with the JIT, as described under "x86-64 JIT" in the README, and
link asmjit statically:

```bash
git clone https://github.com/asmjit/asmjit third_party/asmjit
git -C third_party/asmjit checkout 0bd5787b54b575ed94bf32ac452153b34385c514
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DES40_DISABLE_ASMJIT=OFF -DASMJIT_STATIC=ON
cmake --build build -j$(nproc)
```

For networking on Linux, give the binary the capabilities it needs to use
a raw interface:

```bash
sudo setcap cap_net_raw,cap_net_admin+ep build/axpbox
```

## Configuration we tested

```
sys0 = tsunami
{
  memory.bits = 31;
  rom.srm = "rom/cl67srmrom.exe";
  rom.decompressed = "rom/decompressed.rom";
  rom.flash = "rom/flash.rom";
  rom.dpr = "rom/dpr.rom";
  cpu0 = ev68cb { speed = 800M; }
  cpu1 = ev68cb { speed = 800M; }
  serial0 = serial { port = 21264; action = ""; }
  pci0.15 = ali_ide { }
  pci0.7 = ali { vga_console = false; timezone = "utc+48y"; }
  pci0.4 = dec21143 { adapter = "<host interface>"; mac = "08-00-2B-E5-40-00"; }
  pci0.3 = sym53c810
  {
    disk0.0 = file { file = "disks/tru64-root.img"; }
    disk0.1 = file { file = "disks/oracle.img"; }
    disk0.5 = file { file = "media/tru64-5.1b-disc1.iso"; read_only = true; cdrom = true; }
  }
}
```

- Use the `sym53c810` SCSI controller. The IDE controller is not used for
  Tru64 here.
- Two CPUs work: Tru64 starts the second CPU, and two Oracle sessions run
  in about half the time they take on one CPU.
- Four CPUs work too: add `cpu2` and `cpu3` lines like the one for `cpu1`.
  They help when more than two sessions work at once; see "Two or four
  CPUs" below for the gain and the host cost.
- Keep `timezone = "utc+48y"`. Tru64 counts the hardware clock's year from
  1952. Without this setting it reports "preposterous time in TOY clock" at
  boot and continues from the last time saved on disk, so its clock falls
  further behind with every restart. If your system is already behind, set
  the time once as root with `date -u mmddHHMMyyyy.SS` (UTC).
- The JIT turns itself on in a JIT build. No setting is needed.
- When all emulated CPUs are idle, they sleep until the next interrupt.
  While one of them works, the others still use a full host core each. To
  turn this off, set `idle_sleep = false` on each CPU.

## Oracle setting for two CPUs

Sessions that work on separate tables, or on different rows of one table,
run side by side at full speed. Sessions that keep reading the same data
block compete for its latch (`cache buffers chains`). Our database's
default for `_spin_count` was 64: Oracle retried a busy latch 64 times,
then slept for about 20 ms. With 2000 retries the sleeps nearly disappear:

| Test (median seconds, lower is better) | 64 | 2000 |
|---|---|---|
| SQL statements, two sessions on the same block | 1.54 | 0.93 |
| SQL statements, one session | 1.17 | 1.21 |
| Update 20,000 rows | 1.53 | 1.54 |

The settings were alternated on one running system, with 12-16 timings
each. The one-session differences are within the noise. With 2000, a few
two-session timings took over twice as long. One-session timings in the
same round were slow too, so we suspect the shared host, but have not
proven it.

To change it as SYSDBA, without a restart:

```sql
alter system set "_spin_count"=2000 scope=both;
```

`scope=both` needs an spfile. If the database starts from an `init.ora`
file, use `scope=memory` and add `_spin_count=2000` to that file. To undo
it, set the value back to 64 the same way.

This is a hidden parameter, which Oracle normally wants changed only on
the advice of its support.

## Results

All results use the same Tru64 5.1B system and Oracle 9.2.0.1 database,
with 2 emulated CPUs.

A later version against the first version published here (up to "JIT:
share compiled blocks across processes"), on an Intel Xeon E5-2667 v4
host. Average seconds, lower is better. These runs predate the last two
changes in the table above, which are covered below:

| Test | First version | Later version |
|---|---|---|
| SQL statements, one session | 5.33 | 1.87 |
| SQL statements, two sessions | 7.92 | 3.37 |
| PL/SQL loop, one session | 2.18 | 0.55 |
| PL/SQL loop, two sessions | 1.85 | 0.48 |
| Statement parsing | 3.85 | 1.84 |
| Insert 20,000 rows | 1.85 | 0.94 |
| Update 20,000 rows | 6.90 | 2.32 |
| Sort | 3.16 | 1.14 |
| Cached table scan | 2.29 | 0.99 |

The host was shared and the versions ran hours apart (one run of the
first, two of the later one), so treat the gains as approximate.

An idle Tru64 with the database open used about 200% host CPU (two cores)
before the idle change and 13-15% after it. On a busy host the test system
used up to 62%. Benchmark times stayed the same.

"Fewer host instructions per guest instruction" was measured on a copy of
the system, one benchmark run before it and two after. The PL/SQL loop took 29% less time, and the other
tests 5-26% less. On the system in daily use the PL/SQL loop also got
faster, but short SQL statements showed no clear gain.

"Compiled blocks go on past branches" was measured on a copy of the system
against the version just before it, in four alternated rounds. Median of
the average seconds, lower is better:

| Test | Before | After | Change |
|---|---|---|---|
| Insert 20,000 rows | 0.84 | 0.63 | -25% |
| SQL statements, one session | 1.48 | 1.15 | -22% |
| Update 20,000 rows | 1.86 | 1.44 | -22% |
| SQL statements, two sessions | 2.68 | 2.11 | -21% |
| PL/SQL loop, two sessions | 0.35 | 0.29 | -19% |
| Statement parsing | 1.45 | 1.29 | -11% |
| Sort | 0.76 | 0.70 | -8% |

A single PL/SQL loop, cached table scans and text functions stayed about
level.

### Two or four CPUs

The same build with 2 and with 4 emulated CPUs, two rounds each, with four
Oracle sessions at once. `_spin_count` was 2000. Average seconds per
session, lower is better:

| Test, four sessions | 2 CPUs | 4 CPUs |
|---|---|---|
| SQL statements on different rows | 8.6 | 5.2 |
| PL/SQL loop | 4.1 | 2.4 |
| SQL statements on the same block | 14-23 | 9-18 |

With one or two sessions there was no clear difference. An idle Tru64 with
4 CPUs used about 29% of one host core, against 15% with 2. When any of
them works, the others spin, so plan for one host core per emulated CPU.

With 4 CPUs, four parallel runs of a set of jobs with known answers
(compression, sort, sed, awk, bc, Perl) gave the right results, three
parallel copies of a 400 MB data file were identical after a reboot, and
Oracle's `dbv` found no corrupt blocks.

### Earlier comparison

Upstream against the first version, on an older Intel Xeon host from 2013:

| Test | Upstream build with the disk fix | First version |
|---|---|---|
| Tru64 boot | 101 s | 68 s |
| One PL/SQL session (300,000-iteration loop) | 49 s | 16 s |
| Two PL/SQL sessions at once | 52 s | 42 s |
| Two inserts of 20,000 rows at once | 22 s | 13 s |

The database was created on this setup (catalog and catproc VALID, no
invalid objects), and the data survived database and system restarts with
no errors in the Oracle alert log. In the JIT's check mode
(`-DCMAKE_CXX_FLAGS=-DJIT_VERIFY`), the current version booted Tru64 and
ran the whole Oracle benchmark: 1.377 billion compiled-block runs were
compared against the interpreter with no mismatches. Check mode
leaves out the direct memory shortcuts, so the normal build was tested
separately: three parallel copies of a 400 MB data file were identical
after a reboot, and Oracle's `dbv` found no corrupt blocks in the system, undo
and user data files.

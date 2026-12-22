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
  pci0.7 = ali { vga_console = false; }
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
- The JIT turns itself on in a JIT build. No setting is needed.

## Results

Measured on an Intel Xeon host from 2013, with the same Tru64 5.1B system
and Oracle 9.2.0.1 database (2 emulated CPUs):

| Test | Upstream build with the disk fix | This branch |
|---|---|---|
| Tru64 boot | 101 s | 68 s |
| One PL/SQL session (300,000-iteration loop) | 49 s | 16 s |
| Two PL/SQL sessions at once | 52 s | 42 s |
| Two inserts of 20,000 rows at once | 22 s | 13 s |

The database was created on this setup (catalog and catproc VALID, no
invalid objects), and the data survived database and system restarts with
no errors in the Oracle alert log. In the JIT's check mode, 1.94 billion
compiled-block runs were compared against the interpreter with no
mismatches.

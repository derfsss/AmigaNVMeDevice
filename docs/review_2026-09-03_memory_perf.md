# nvme.device code review: memory system and CPU/throughput (2026-09-03)

Reviewed tree: working copy at v1.69 (Session 15 changes uncommitted, last
commit 45eab33).  Every source file under `src/` and `include/` was read in
full; `tests/` was skimmed.  No code was changed by this review.

## 0. Method and evidence tiers

The driver was cross-checked against four references.  Each finding below
names the tier its evidence comes from, because they are not equally strong:

| Tier | Source | What it can prove |
|---|---|---|
| **SDK** | AmigaOS 4.1 FE SDK autodocs + headers, extracted from `walkero/amigagccondocker:os4-gcc11` (`/opt/ppc-amigaos/ppc-amigaos/SDK/`, copied to `~/Temp/AmigaNVMeDevice/sdk_docs`, `sdk_include_h`) | The documented contract |
| **Kernel** | Reverse-engineered ExecSG, `../Rust_Qemu_ExecSG` (notes under `docs/baseline-upd2/notes/`, decompiled **X5000 debug kernel** `build/ghidra/x5000-debug-decompiled.c`) | What exec 54.30 actually does on the X5000.  The Sam460 kernel in `reference/kernels/upd3/sam460/` is a release build without the debug strings and its DMA leaf was **not** decoded; claims about it are inference, not verification. |
| **Practice** | `P96_Replacement/refs/pa6t_eth` (a working real-X1000 SANA-II driver) and QEMU `hw/nvme/ctrl.c` | What a shipping OS4 DMA driver does; what the emulator does |
| **General** | PowerPC architecture, Linux conventions, NVMe 1.4 | Not locally verified; stated as such |

## 1. Executive summary

Two findings change behaviour on real hardware.  Everything else is
hardening or performance.

1. **Every buffer the controller reads or writes on its own is ordinary
   cacheable RAM.**  The driver assumes that a buffer left `StartDMA`-pinned
   is "hence cache-inhibited" (`src/unit_task.c:960`, `:996`, `:543`,
   `src/nvme/nvme_io.c:231`, `:778`).  Neither the SDK contract nor the
   kernel does that.  `StartDMA` locks the pages and performs **one** cache
   operation at call time; `EndDMA` performs one more.  Between the two,
   the pages stay cacheable.  So the admin and I/O SQ/CQ rings, the PRP
   list pages, the DSM page, the Identify/SMART scratch page and the bounce
   buffers are only coherent with the device on machines whose bus snoops
   DMA.  X5000, X1000 and Pegasos2 do (the X5020 report is consistent with
   this); the Sam440ep/Sam460ex 44x cores do not.  On a non-snooping
   machine the admin CQ poll reads a stale cache line forever, Identify
   Controller times out, `InitNVMe` fails, and the user sees exactly the
   Sam460ex symptom: "device cannot be opened".  Section 3, finding C1.

2. **The driver never uses interrupts for I/O, and the unit task spins at
   100 % CPU for the whole life of every I/O.**  I/O CQs are created with
   `IEN=0` (`src/nvme/nvme_admin.c:356`), so the controller never asserts
   INTx for a completion (QEMU's `nvme_irq_assert` only raises the pin when
   `cq->irq_enabled`).  The ISR is dead code for NVMe traffic.  The
   "QEMU TCG does not reliably deliver INTx" rationale in
   `src/unit_task.c` is a misdiagnosis of that.  The yield-poll at
   `src/unit_task.c:792` then runs `SetSignal`/`Forbid`/`Permit`/`Harvest`
   back to back until the pipeline drains, and `Forbid`/`Permit` is not a
   scheduler yield (the project already learned this in Session 8).  This
   is the direct answer to "keep CPU use low": it is currently maximal.
   Section 3, finding C2, and section 4 for the design to move to.

Ranked list (impact on real hardware first):

| # | Severity | Finding | Where |
|---|---|---|---|
| C1 | Critical | Device-shared memory is cacheable; driver assumes CI | all ring/bounce allocations |
| C2 | Critical (CPU) | IEN=0 + spinning yield-poll; ISR never fires for I/O | `nvme_admin.c:356`, `unit_task.c:792` |
| H1 | High | `AddIntServer` at resident time can be the first server on a shared chain and enable it before the other device's driver exists (X1000 boot-hang candidate) | `Init.c:127`, `nvme_irq.c:110` |
| H2 | High | PCI device never `Lock()`ed; autodoc says a driver must | `pci_discovery.c` |
| H3 | High | 64 KiB bounce buffers assumed physically contiguous without `AVT_Contiguous`; PRP2 math depends on it | `unit_task.c:927`, `nvme_io.c:257` |
| H4 | High | MMIO store barrier is after the store; the ordering that matters is SQE stores before the doorbell | `nvme_device.h:337` |
| H5 | High | Iteration-count timeouts scale with CPU speed; on timeout the slot is freed, so a late CQE can complete the wrong request | `nvme_io.c:668`, `:692`, `unit_task.c:405`, `:530`, `:557` |
| M1 | Medium | `struct NVMeUnit` is MEMF_PRIVATE but read from the ISR and every BeginIO caller | `unit_discovery.c:55` |
| M2 | Medium | `SetMemoryAttrs` called without `SuperState`; autodoc requires supervisor mode | `nvme_mmu.c:39` |
| M3 | Medium | CQ head doorbell written per CQE inside Harvest | `nvme_io.c:727` |
| M4 | Medium | No `AddResetCallback`: no Flush / CC.SHN on reboot; no `DenounceDevice` on Expunge | `Expunge.c` |
| M5 | Medium | Set Features Number of Queues never issued; `NVMe_AdminCmd` discards CQE DW0 | `nvme_admin.c:103`, `:263` |
| M6 | Medium | `io_cq` pinned with `DMA_ReadFromRAM` (device writes the CQ) | `unit_discovery.c:124` |
| M7 | Medium | `GetCapabilities()` / `PCI_CAP_BUSMASTER` never checked | `pci_discovery.c` |
| M8 | Medium | Unit task priority 0 shares the quantum with every user task | `unit_task.c:1104` |
| M9 | Medium | Bounce/direct crossover was tuned on QEMU where cache ops are free | `nvme_io.c:105`, `nvme.h` |
| M10 | Medium | Unit task name is a pointer to a stack buffer that dies when `UnitTask_Start` returns; the task shows up with a garbled name (observed on QEMU, section 8) | `unit_task.c:1100`, `:1104` |
| L1..L9 | Low | see section 3 | |

## 2. What the AmigaOS 4 DMA API actually does

This is the ground truth the memory findings rest on.

**SDK contract (autodoc `exec.library/StartDMA`):**

> The following conditions are guaranteed to be met:
> - The memory region given is guaranteed to be mapped to physical memory.
> - The mapping will not change as long as EndDMA is not called.
> - All cache entries in this region will be flushed out.

Nothing promises coherency *during* the pin.  `CachePreDMA`/`CachePostDMA`
are marked obsolete in favour of `StartDMA`/`EndDMA`, and the
`CachePreDMA` autodoc says drivers "*MUST* use either ... *and* be prepared
for segmented transfers".  `AllocVecTags` documents `AVT_Contiguous`
(default FALSE, "necessary for DMA drivers"), `AVT_Lock` (default TRUE for
MEMF_SHARED) and `AVT_PhysicalAlignment`.  There is no allocation tag for
cache-inhibited memory; the only documented way to change cache attributes
is `IMMU->SetMemoryAttrs`, which "must be called in supervisor mode" and
only works on an existing mapping.

**Kernel (X5000 debug decompile, `FUN_01090740` = the VMArea StartDMA
leaf, `FUN_01090ed4` = the EndDMA leaf):**

| Call | What it does | Cache op |
|---|---|---|
| `StartDMA(addr, len, flags)` | lock the VMArea, verify every 4 KiB page is present, count physically contiguous runs (the return value), unlock | one `CacheClearE(addr, len, X)` where X = `CACRF_ClearD` (0x800) if `DMA_ReadFromRAM`, else `CACRF_InvalidateD` (0x8000); skipped only if `DMA_Continue` |
| `GetDMAList` | walk the pages again and fill `PhysicalAddress`/`BlockLength` runs | none |
| `EndDMA(addr, len, flags)` | | one `CacheClearE`: `CACRF_ClearD` if `DMA_ReadFromRAM` (visible in the decompile); the other branch's argument list was lost by the decompiler and `CACRF_InvalidateD` is inferred by symmetry with the StartDMA leaf |

Two consequences the code and comments get wrong:

- No page attribute is ever changed.  "DMA-pinned (hence cache-inhibited)"
  is false.  The Session 10 crash (`dcbi` over freed pages inside `EndDMA`)
  is this InvalidateD pass running on unmapped memory, which is consistent.
- `DMAF_NoModify` is not tested by the StartDMA/EndDMA leaf (only bit 3,
  `DMA_ReadFromRAM`, is).  Do not expect a performance win from it on this
  path.

**Practice (`pa6t_eth`, real X1000):** allocates its descriptor rings with
`AVT_Type MEMF_SHARED, AVT_Contiguous TRUE, AVT_Alignment 64`, DMA-maps
them once with `StartDMA`/`GetDMAList`, and then explicitly marks them
`MEMATTRF_CACHEINHIBIT | MEMATTRF_SUPER_RW_USER_RW` via `SetMemoryAttrs`
("like Linux dma_alloc_coherent"), warning on the serial console if IMMU is
unavailable ("rings NOT cache-inhibited, O-bit stall likely").  Data buffers
are `StartDMA`/`EndDMA`-bracketed per packet.  That is the pattern
nvme.device should follow for its rings.

**General knowledge, not locally verified:** Linux selects
`NOT_COHERENT_CACHE` for the 4xx family (Sam440ep/Sam460ex) and for the
original AmigaOne; the X5000 (P5020 CoreNet), X1000 (PA6T) and Pegasos2
(MV64361) have snooping DMA.  That split matches the field reports
exactly: X5020 works, Sam460ex cannot even complete Identify.

## 3. Findings

### C1. Device-shared memory is cacheable; the driver assumes it is cache-inhibited

Affected allocations, all `AllocVecTags(MEMF_SHARED, AVT_Alignment page)`
then `StartDMA` once and never touched again:

| Buffer | Alloc | Device access | CPU access | Result on a non-snooping machine |
|---|---|---|---|---|
| admin SQ | `nvme_init.c:126` | reads | `stwbrx` per SQE | device reads stale RAM: bogus admin commands |
| admin CQ | `nvme_init.c:139` | writes | `lwbrx` poll loop `nvme_admin.c:88` | poll caches the CQE line, never sees the phase flip, Identify times out with 0xFFFF |
| Identify/SMART page | `nvme_init.c:222` | writes | `memset` (`nvme_admin.c:429`) then reads | dirty lines from memset, stale reads |
| I/O SQ / CQ | `unit_discovery.c` | reads / writes | `write_io_sqe` `nvme_io.c:481`, Harvest, **ISR** `nvme_irq.c:54` | same as admin |
| PRP list pages | `unit_task.c:966` | reads | `stwbrx` per entry | device reads stale list |
| DSM page | `unit_task.c:1023` | reads | `stwbrx` (`scsi_unmap.c:175`) | stale ranges: TRIM of the wrong LBAs |
| bounce buffers | `unit_task.c:927` | both | `CopyMem` in (`nvme_io.c:236`) / out (`:787`) | writes leave dirty lines the device never sees; reads return stale lines |

The direct-DMA path is **correct**: it brackets each transfer with
`StartDMA` (flush or invalidate) and `EndDMA` (invalidate or flush), which
is exactly the documented per-transfer contract.

Evidence: SDK contract and kernel leaf in section 2.  The v1.56 history
entry ("bounce stays cache-inhibited, no CacheClearE needed") reverted the
v1.55 per-I/O `CacheClearE` design because "the first CMD_READ never
completes, bounce contents stale" under QEMU.  QEMU does not model caches,
so that failure cannot have been a cache-maintenance effect; treat the
v1.55 failure as unexplained and the v1.56 rationale as unsupported, not as
evidence against per-I/O maintenance.

Fix, in two parts:

1. **Rings and metadata pages** (admin SQ/CQ, I/O SQ/CQ, PRP list, DSM,
   Identify).  The always-correct baseline is per-access maintenance:
   `CacheClearE(sqe, 64, CACRF_ClearD)` after writing each SQE and before
   the doorbell; `CacheClearE(cqe, 16, CACRF_InvalidateD)` before every
   CQE phase read (Harvest, the ISR peek, the admin poll); the same
   flush after filling a PRP list or DSM page and the same invalidate
   before reading Identify/SMART data.  One cache-line operation per
   command is negligible and it is correct on every machine.
   Cache-inhibiting the pages is the optimisation on top, and it is what
   pa6t_eth does on the X1000 and what Linux `dma_alloc_coherent` gives:
   allocate whole pages (`AVT_Contiguous TRUE`, size rounded up to
   `page_size`, so the attribute change cannot spill onto a neighbour's
   allocation; the admin CQ is currently 1 KiB), `CacheClearE(buf, size,
   CACRF_ClearD | CACRF_InvalidateD)` to push out the lines the clearing
   store left behind, then `SuperState()` / `IMMU->SetMemoryAttrs(buf,
   size, GetMemoryAttrs(buf) | MEMATTRF_CACHEINHIBIT)` / `UserState()`.
   Gate it on `GetMemoryAttrs` reading `MEMATTRF_CACHEINHIBIT` back:
   pa6t_eth proves the call works on the hash-MMU X1000, but on the
   software-TLB machines (Sam440/460, X5000) the kernel manages TLB slots
   directly and the autodoc carries a bug note about pages being left
   unchanged, so on the very machine this targets a single-page attribute
   flip may silently not take.  If the readback does not confirm CI, keep
   the per-access path and say so in the debug log.
2. **Bounce buffers**: keep them cacheable (uncached `CopyMem` of 64 KiB
   would be far slower than the copy itself) and do the per-I/O
   maintenance the SDK describes: after the write-side `CopyMem` call
   `CacheClearE(bounce, len, CACRF_ClearD)` before the doorbell; on read
   completion call `CacheClearE(bounce, len, CACRF_InvalidateD)` before
   the copy-out.  Equivalent and simpler: replace the lifetime pin with a
   per-I/O `StartDMA`/`EndDMA` on the bounce slot with the right direction
   flag, which is what the kernel leaf does anyway.

Ordering constraint: **do this before any interrupt work.**  The ISR's
"is it ours" test (`nvme_irq.c:54`) reads CQ memory.  On a non-snooping
machine a stale line makes it answer "not ours" while the device holds the
line asserted, which is the unclaimed level-INTx storm.

Discriminator for the Sam460ex reporter: the v1.69 release-build abort
lines already separate "no usable NVMe controller" (MMIO probe failed) from
"NVMe controller found but no usable namespaces" (Identify timed out).  The
cache hypothesis predicts the second; a debug log with
`Identify Controller ... failed status=0xffff` confirms it.

### C2. I/O completion is polled by a spinning task; interrupts are unused

- `NVMe_CreateIOCQ` writes `cdw11 = NVME_CQ_FLAGS_PC` (`nvme_admin.c:356`),
  IEN clear.  QEMU (`hw/nvme/ctrl.c`, `nvme_irq_assert`) and the spec agree:
  no interrupt is ever generated for that queue.  `InstallNVMeInterrupt`
  therefore installs a handler that only runs when *another* device on the
  shared line interrupts.  `DLOG ... I/O mode = IRQ-driven` is misleading.
- With I/O inflight the event loop (`unit_task.c:792`) never blocks: it
  polls `SetSignal`, does `Forbid(); Permit();`, harvests, and loops.
  `Forbid`/`Permit` does not yield to same-priority tasks (Session 8), so
  a priority-0 Workbench task shares the CPU 50/50 with this loop for the
  duration of every I/O, and any higher-priority DOS handler that issued
  the request is fine only because it is asleep in `WaitIO`.
- The same spin appears in `wait_for_free_slot` (`unit_task.c:405`), the
  MDTS chunk wait (`:530`) and `NVMeIO_SubmitAndWait` (`nvme_io.c:668`).
- The Session 10 measurement that a post-doorbell spin *hurt* under QEMU
  is evidence *for* an interrupt-driven `Wait()` design, not against it:
  a task in `Wait()` gives QEMU's main loop the CPU immediately.

Fix: section 4.

### H1. Resident-time `AddIntServer` can enable a shared interrupt chain before its other users exist

`Init.c:127` installs the server during `RTF_COLDSTART` init.  The
`AddIntServer` autodoc: "If this is the first server on a particular
chain, interrupts will be enabled for that chain."  On the X1000 the NVMe
slot shares its line, through the OpenPIC + SB600 i8259 cascade, with the
RadeonHD GPU.  If nvme.device is the first server on that chain and the
GPU has an interrupt condition pending before its own driver installs, the
line is asserted, our handler correctly says "not ours", nobody acks, and
exec re-enters the chain forever.  TSK's hang lands "right after RadeonHD
init" and also happened with another NVMe driver.  The v1.69 INTx-disable
deferral stops *our* function asserting; it does not stop us *enabling*
the line for the GPU's assertion.

Fix: move `InstallNVMeInterrupt` next to the INTx enable in
`_manager_Open` (first open per controller), so the resident phase never
touches the interrupt controller.  Until C1 and C2 are done there is no
functional loss, because the handler does nothing for NVMe traffic today.

### H2. The PCI device is never locked

`expansion.library/pci_device/Lock`: "Any driver must do this before
using a device ... a driver wishing to service a device must lock the
device ... If it fails ... the driver should fail initialization."  The
background section repeats it.  `pci_discovery.c` calls `FindDeviceTags`,
`ReadConfig*`, `WriteConfig*`, `GetResourceRange` and starts driving the
controller with no `Lock(PCI_LOCK_EXCLUSIVE)`.  Two drivers for the same
controller (the X1000 reporter has another NVMe driver on the same box)
will both reset and re-programme it.  Fix: `Lock(PCI_LOCK_EXCLUSIVE)` after
`FindDeviceTags`, skip the controller if it fails, `Unlock()` in Expunge
and on the Init error path.

### H3. Bounce buffers are assumed physically contiguous

`unit_task.c:927` allocates 64 KiB with `AVT_Alignment page_size` only.
The `AllocVecTags` autodoc: `AVT_Contiguous` defaults to FALSE and is what
makes memory "suitable for DMA purposes when the DMA device does not
support scatter/gather".  `StartDMA` returns the fragment count and the
code ignores it (`entries` is used only to size a throw-away DMAEntry
array).  `nvme_io.c:257` and the PRP-list loop below it then compute page
k as `bounce_phys + k*page_size`.  On QEMU and on an unfragmented boot this
is true by luck.  Fix: `AVT_Contiguous TRUE` (and explicit `AVT_Lock TRUE`
for clarity), and refuse the slot if `StartDMA` reports more than one
entry.  The same tag belongs on every ring allocation in C1.

### H4. MMIO store barrier is on the wrong side of the doorbell write

`nvme_device.h:337`: `stwbrx %0,0,%1; sync`.  The store that has to be
ordered is the *earlier* SQE / PRP-list store relative to the doorbell.
PowerPC does not order stores to different addresses without a barrier
(general knowledge; Linux's `out_le32` is `sync; stwbrx` for this reason).
With the SQ cacheable this is moot on non-snooping hardware (C1 breaks it
first) but it remains wrong once the rings are CI.  Fix: `sync` (or at
least `eieio` once both sides are CI+G) *before* the doorbell store; keep a
trailing barrier only where a register write must complete before a
dependent read (CC then CSTS), which the guarded mapping already gives.
For loads, `lwbrx` followed by `twi; isync` is the Linux idiom that stops a
later dependent access from being issued early; optional here because the
BAR is guarded.

### H5. Timeouts are iteration counts, and a timed-out slot is reused

All four wait loops budget 5 000 000 iterations of `Harvest` +
`Forbid`/`Permit`.  On QEMU that is seconds; on a 2 GHz e5500 it is around
a second or two.  A real SSD legitimately exceeds that under SLC-cache
exhaustion or thermal throttling, and every NVMe host driver uses a
wall-clock timeout of tens of seconds (Linux: 30 s).  Worse, on timeout the
code does `inf->ioreq = NULL` (`unit_task.c:557`, `nvme_io.c:692`) and
returns `IOERR_ABORTED`.  The command is still in the controller; its CID
is `slot+1`; the next request to take that slot gets the same CID; when the
late CQE arrives, Harvest completes the *new* request with the *old*
command's status and, for a bounce read, the old data.  Fix: time the
budgets with `nvme_read_tbr()` against `ex_EClockFrequency` (30 s I/O,
10 s admin); on timeout issue Admin Abort (opcode 0x08, already defined in
`nvme.h`) or a controller reset, and never reuse a CID until its CQE has
been seen (a "zombie" state on the slot).

### M1. `struct NVMeUnit` is MEMF_PRIVATE

`unit_discovery.c:55`.  The autodoc: MEMF_PRIVATE "will not be visible to
any other address space"; MEMF_SHARED "will always appear at the same
address in any address space".  The unit is read by the ISR (`io_cq`,
`io_cq_head`, `io_cq_phase`, `io_wait_task`), the unit task, and every
task that calls BeginIO.  It works today because OS4 has one address space,
but pa6t_eth allocates its unit and opener structs MEMF_SHARED "unit task
reads this too" for the same reason.  Fix: MEMF_SHARED.

### M2. `SetMemoryAttrs` without `SuperState`, and only for the BAR

`nvme_mmu.c:39`.  The autodoc says "This function must be called in
supervisor mode".  Wrap in `SuperState()`/`UserState()`.  Also note the
ExecSG finding already in memory: the call flips bits on an existing
mapping and does not create one, so on a machine whose HAL never mapped
the BAR the driver cannot fix it here; the MMIO probe is the right gate.

### M3. CQ head doorbell per CQE

`nvme_io.c:727` writes the CQ head doorbell, with a full `sync`, for every
harvested entry.  The spec only needs the final head after a drain.  Move
the write after the loop (skip it when nothing was harvested).  The SQ side
already batches; this is the matching half.

### M4. No reset callback, no denounce

`AddResetCallback` (V50) runs the callback "during a Forbid()" on
`ColdReboot()`.  Without it every reboot leaves the SSD without CC.SHN and
with its volatile write cache un-flushed; SMART "unsafe shutdowns"
increments and a power cut right after a reboot request can lose data.
Fix: register a callback that writes `CC.SHN=normal` and polls `CSTS.SHST`
for completion with a short bound, directly on the registers.  It runs
under `Forbid()`, so it cannot go through the unit task, and no separate
Flush is needed because NVMe shutdown processing already commits the
volatile write cache.  Expunge also announces units via
`AnnounceDeviceTags` (`unit_discovery.c:195`) but never calls
`DenounceDevice`; the mounter autodoc expects the driver to denounce and to
never reuse the unit number while clients hold it open.

### M5. Number of Queues never negotiated; CQE DW0 discarded

The spec lets a controller default to one I/O queue pair; hosts issue Set
Features 0x07 before Create I/O CQ.  With `NVME_MAX_UNITS_PER_CTRL = 8` the
second namespace on a controller that defaults to one pair fails
`Create IOCQ`.  `NVMe_AdminCmd` returns only the 16-bit status
(`nvme_admin.c:103`) and `NVMe_GetFeature` therefore hard-codes
`*out_value = 0` (`:263`).  Fix: return DW0 through an out-parameter, issue
Set Features 0x07 with NSQR/NCQR = units-1 after Identify Controller, and
clamp `num_units` to the granted count.  Optional follow-on: Feature 0x08
Interrupt Coalescing once C2 is in.

### M6. I/O CQ pinned with the wrong direction

`unit_discovery.c:124` pins `io_cq` with `DMA_ReadFromRAM`; the device
*writes* the CQ (the admin CQ correctly uses 0 in `nvme_init.c`).  Per the
kernel leaf this means the one-time op is a flush instead of an invalidate.
After C1 it is moot for correctness but the flags on `StartDMA`, `GetDMAList`
and `EndDMA` must match by autodoc; keep them consistent.

### M7. Bus-master capability never checked

`pci_device/GetCapabilities` autodoc: "If the driver assumes busmastering,
but the device cannot do that in its current slot, the driver should fail
initialization and deliver an appropriate error."  One call after
`FindDeviceTags`; it costs nothing and it is a better always-on abort
reason than "BAR0 MMIO not reachable" for a bridge that forwards MMIO but
not DMA.

### M8. Unit task priority 0

`unit_task.c:1104`.  A completion handler at priority 0 is preempted by
every equal-priority user task for a full quantum.  Device tasks on OS4
run above user tasks (pa6t_eth uses 50, which is excessive; 5 to 10 is
typical).  With C2 fixed the task is asleep almost always, so a higher
priority is cheap.

### M9. The bounce/direct crossover was tuned where cache operations are free

`NVME_DIRECT_MIN_PAGES = 2` and `NVME_BOUNCE_SIZE = 64 KiB` were chosen from
AmigaDiskBench on QEMU.  On real hardware the bounce path gains a `dcbf` or
`dcbi` sweep per I/O (C1 part 2) and the direct path already pays one in
`StartDMA`/`EndDMA`; the "aligned single page goes through bounce" rule may
invert.  Re-measure on the X5020 after C1 and C2 land.  The 64 KiB bounce
with per-I/O maintenance also makes a smaller bounce (16 KiB) worth
measuring, which would let `NVME_MAX_INFLIGHT` grow for free.

### M10. Unit task name points at a dead stack frame

`unit_task.c:1100` builds the name in `char task_name[32]` on the
`UnitTask_Start` stack and passes it to `CreateTaskTags` (`:1104`).  The
`CreateTask` autodoc lists the name as "a null-terminated name string" and
offers no copy; classic exec stores the pointer in `ln_Name`.  On the QEMU
Pegasos2 machine the MCP task listing shows one task with a garbled name
at priority 0 and no legible nvme unit task although unit 0 is open
(section 8); the identification is by elimination, the stack-buffer
reading of the code stands on its own.
Anything that finds tasks by name, and every crash log, loses the unit.
Fix: keep the name in `struct NVMeUnit` (it is MEMF_SHARED after M1) or
use a static per-unit string.

### Low

- L1 `include/nvme.h:62` keeps the wrong `NVME_CAP_MPSMIN(cap_lo)` macro "so
  external callers don't fail to compile".  Nothing external includes this
  header; delete it.
- L2 `CLAUDE.md` "DMA pattern (persistent, pin once, use many times)" and
  the comments listed in section 7 document the false CI assumption; update
  them with C1.
- L3 `unit_task.c:651` `dg_BufMemType = MEMF_PUBLIC`; OS4 filesystems use
  `DriveGeometry64.dg_BufMemTags` (NULL here, fine).  Harmless, but
  MEMF_SHARED is the OS4 spelling.
- L4 `NVMe_AdminCmd` spins without yielding; acceptable at boot, but the
  runtime SMART refresh (`nvme_stats.c`, `scsi_ata_passthrough.c`) does it
  from an arbitrary caller's task under `io_lock`.  With M5's DW0 change,
  consider a `MicroDelay(50)` between polls (timer.device V51, usable from
  driver code).
- L5 The MDTS chunk path serialises chunks; up to `NVME_MAX_INFLIGHT`
  chunks could be in flight together.  Only matters for >2 MiB requests.
- L6 `write_io_sqe` copies a stack SQE dword by dword; building it in
  place saves 16 stores per I/O.  Micro.
- L7 The ISR signals every unit on the controller on any claim; fine, but
  after C2 it should check the **admin** CQ phase too so an admin CQE on
  the shared vector is claimed and masked rather than reported "not ours".
- L8 The `has_inflight` scan, `find_free_slot` and the AbortIO port walk
  are O(16); fine.
- L9 Release-build always-on lines in `Init.c` contain a UTF-8 dash; the
  serial console is 8-bit.  Cosmetic.

## 4. Keeping CPU low and throughput high: the design to move to

Order matters: C1 (coherent rings) first, then this.

1. **Create I/O CQs with `IEN=1`, IV=0** (`nvme_admin.c:356`).  All queues
   share INTx vector 0; that is the only vector available through
   `MapInterrupt`.
2. **ISR** (already mostly written): peek every I/O CQ *and the admin CQ*
   of this controller; on a match write `INTMS=1`, signal the unit tasks,
   return 1.  Because the rings are CI after C1 the peek is a bus read and
   cannot be stale.
3. **Unit task**: `Wait(io_port_mask | io_signal_mask | CTRL_C)` always,
   never the spin (demonstrated on QEMU, section 8 experiment 2).  On
   wake: drain messages, submit with the no-ring
   primitive, ring once, harvest, write the CQ head once (M3), then
   `INTMC=1`.  Keep the "unmask even if Harvest found nothing" rule from
   the current comment.  `wait_for_free_slot`, the chunk wait and
   `SubmitAndWait` become `Wait()` on `io_signal_mask` with a
   TBR-based deadline (H5).
4. **Admin path**: `NVMe_AdminCmd` keeps writing `INTMS=1` on entry.  On
   exit it must *not* unmask blindly (a unit task may be mid-harvest);
   leave unmasking to the unit tasks, or unmask only when no unit is open.
5. **Polling fallback** (`polling_mode`, i.e. `MapInterrupt` or
   `AddIntServer` failed): replace the spin with a `timer.device`
   `TR_ADDREQUEST` tick (1 ms while I/O is inflight, none when idle),
   which is what `docs/modernization_plan.md` Phase 3.2 specified and the
   code never implemented.
6. **Priority**: create the unit task at 5 or 10 (M8).
7. **Interrupt install**: at first Open with the INTx enable (H1), so boot
   never touches the PIC.
8. Optional after measurement: Feature 0x08 interrupt coalescing for high
   IOPS workloads; `NVME_MAX_INFLIGHT` 32 with a 16 KiB bounce (M9).

What QEMU can and cannot validate: it exercises the interrupt path (with
`IEN=1` `nvme_irq_assert` raises the pin), the `Wait()` loop, doorbell
batching and the timer fallback.  It cannot detect a single cache bug;
the C1 work has to be validated on a non-snooping machine (Sam460ex) or,
failing that, checked by reading the debug log for the attribute values
`GetMemoryAttrs` reports after `SetMemoryAttrs`.

## 5. SDK interface inventory relevant to this driver

From the autodoc tables of contents and `interfaces/*.h`.  "Used" is the
current tree.

| Interface / method | Used | Note |
|---|---|---|
| `StartDMA` / `GetDMAList` / `EndDMA` | yes | the current API; `CachePreDMA`/`PostDMA` are documented obsolete |
| `CacheClearE(addr,len,CACRF_ClearD\|InvalidateD)` | no | needed for the bounce path (C1) |
| `AllocVecTags` `AVT_Contiguous`, `AVT_Lock`, `AVT_PhysicalAlignment` | no | H3, C1 |
| `AllocSysObject ASOT_DMAENTRY` | yes | allocated MEMF_PRIVATE by exec; fine, unit-task only |
| `LockMem` / `UnlockMem` | no | explicit page wiring; not needed with `AVT_Lock` |
| `IMMU->GetMemoryAttrs` / `SetMemoryAttrs` (supervisor) / `GetPhysicalAddress` | BAR only | C1, M2 |
| `SuperState` / `UserState` | no | required around `SetMemoryAttrs` |
| `AddIntServer` / `RemIntServer` | yes | H1 for timing |
| `AddResetCallback` / `RemResetCallback` | no | M4 |
| `SetTaskPri` / `CreateTaskTags` priority | 0 | M8 |
| `MutexObtain` etc. | no | lighter than `SignalSemaphore` for `io_lock`; optional |
| `GetCPUInfo` (`GCIT_Family`, `GCIT_Model`, `GCIT_NumberOfCPUs`) | no | could select the bounce crossover per CPU family at Init |
| `SetTaskAffinity` | no | X5000 is SMP; not needed |
| `pci_device->Lock` / `Unlock` | no | H2 |
| `pci_device->GetCapabilities` (`PCI_CAP_BUSMASTER`) | no | M7 |
| `pci_device->MapInterrupt` | yes | maps `PCI_INTERRUPT_LINE` only; no MSI path is documented |
| `pci_device->FindCapability` / `GetFirstCapability` (header only, no autodoc) | no | `PCICapability_MSI.MessageAddress` exists in the header; whether any HAL programmes it is undocumented, so MSI is not a supported route today |
| `pci_device->SetEndian` | no | affects I/O-port methods only; irrelevant to BAR0 `lwbrx`/`stwbrx` |
| `mounter/AnnounceDevice` (+ `MNTA_AnnounceCompletedHook`) / `DenounceDevice` | announce only | M4; the completion hook is the documented way to hold boot until partitions are enqueued |
| `timer.device TR_ADDREQUEST`, `MicroDelay` (V51), `ReadEClock` | no | section 4 item 5, L4 |
| `pasemi_dma.resource` | no | X1000 on-chip packet DMA for the SoC MACs; PCIe endpoints bus-master themselves, so not applicable |

## 6. Proposed change order

Each step builds and is testable on QEMU unless noted.

1. Commit the v1.69 working tree as-is (it has been uncommitted since
   June) so the review baseline is reproducible.
2. C1 baseline: per-access `CacheClearE` on every ring and metadata page
   (SQE flush before doorbell, CQE invalidate before each phase read, PRP
   list / DSM / Identify likewise) plus per-I/O `CacheClearE` (or per-I/O
   `StartDMA`/`EndDMA`) on the bounce path; M6 flag fix; H3
   `AVT_Contiguous` on the bounce.  This commit is correct on every
   machine and is the one the Sam460ex reporter should test.  Update the
   comments in section 7 and `CLAUDE.md`.
3. C1 optimisation: page-rounded, contiguous, cache-inhibited rings via
   `SetMemoryAttrs` under `SuperState` (M2), enabled only where
   `GetMemoryAttrs` reads CI back, skipping the per-access ops on those
   pages.  Log the before/after attributes in the debug build.
4. H4 barrier placement, M3 CQ-head batching.
5. H2 PCI lock, M7 bus-master check, H1 defer `AddIntServer` to first Open,
   M1 MEMF_SHARED unit.
6. C2: IEN=1, ISR admin-CQ claim, `Wait()`-based loop, timer fallback,
   task priority.  Measure AmigaDiskBench and a CPU monitor on QEMU, then
   on the X5020.
7. H5 TBR-based timeouts with Admin Abort and CID quarantine.
8. M5 DW0 return + Number of Queues; M4 reset callback + denounce.
9. M9 re-tune bounce/direct on hardware.

Ask the Sam460ex reporter for a debug-build serial log now; the
`Identify Controller ... failed status=0xffff` line decides C1's diagnosis
before any of the above is built.

## 7. Places that state the false cache-inhibit assumption

- `src/unit_task.c:543`, `:960`, `:996`
- `src/nvme/nvme_io.c:231-234`, `:778`
- `CLAUDE.md` "DMA pattern (persistent, pin once, use many times)" and the
  v1.56 paragraph in `docs/history.md` Session 8
- `include/nvme_mmu.h` and `src/nvme_mmu.c` header comments are correct
  for the BAR; they must not be read as covering RAM buffers

## 8. QEMU investigation (2026-09-03)

Run after the review, through the amiga-fleet MCP, to test what QEMU can
test: the interrupt claim (C2) and general regression.  QEMU models no
caches, so C1 is out of its reach by construction.

**Environment.**  The fleet exposes seven QEMU targets (three AmigaOne,
three Pegasos2, one Sam460ex) and two real machines (X5000, A1222).  None
of the seven QEMU machine configs carries an NVMe device; the sixteen
`AmigaNVMeDevice*` suites in `../AmigaQemuTests` add one through
`qemu_extra_args`, but that harness cannot run today: its SerialShell
client (`qemu-runner/serial_client.py`) is missing, so both the Pegasos2
and Sam460ex suites boot the guest and then abort with
`No module named 'serial_client'`.  The MCP path was used instead: the
`qemu-pegasos2-sm501` target's `mcpd-peg2-upd3` image was launched by hand
with the fleet's own argv (from `amiga_fleet_mcp.qemu.build_cmdline`) plus
`-device nvme` on `nvme.raw`, `-snapshot`, and a temporary copy of its
`kickstart.zip` with `nvme.device` injected via `lib/kickstart.py`.  With
the guest listening on the target's configured ports, every MCP tool
(`exec_cmd`, `fs_upload`, `sys_tasks`, `sys_debug_ring`) works against it.
Launcher and kickstart copies are under
`~/Temp/AmigaNVMeDevice/interactive/` (swept after 14 days).

**Baseline (v1.69 build from the working tree, IEN=0).**

| Check | Result |
|---|---|
| `test_nvme 0` | 26 passed, 0 failed |
| `stress_nvme 0 4` | 14 passed, 0 failed |
| I/O commands completed | 2,266 reads+writes, 6 flushes |
| ISR calls / claimed / not ours | 1,973 / 1 / 1,972 |
| Inflight peak / unit-busy back-pressure hits | 16 / 93 |
| Mean / max submit-to-harvest latency | 588 µs / 9,241 µs |

The ISR ran almost two thousand times for other devices on the shared
line and claimed once, a coincidence (a CQE happened to be pending when
another device interrupted).  Interrupts play no part in completion.

**Experiment (same tree, one line changed: `NVME_CQ_FLAGS_IEN` set in
`NVMe_CreateIOCQ`; built in a scratch copy, repo untouched).**

| Check | Result |
|---|---|
| `test_nvme 0` | 26 passed, 0 failed |
| `stress_nvme 0 4` | 14 passed, 0 failed |
| I/O commands completed | 321 (195 reads, 123 writes, 3 flushes) |
| ISR claimed | 323, i.e. one per completion (the two extra are the SYNCHRONIZE CACHE and UNMAP commands issued through `SubmitAndWait`, which the read/write/flush counters do not include) |
| Inflight peak / unit-busy hits | 1 / 0 |
| Mean latency | 152 µs during stress, 207 µs overall |
| Storm, alert, hang | none; `sys_lastalert` clean, guest responsive |

**Experiment 2 (IEN=1 plus a second one-line change: the event loop takes
the `Wait(wait_mask)` branch whenever `ctrl->irq_installed`, so the task
never yield-polls while I/O is in flight; the three inner spin loops in
`wait_for_free_slot`, the chunk wait and `SubmitAndWait` were left alone).**

| Check | Result |
|---|---|
| `test_nvme 0` | 26 passed, 0 failed |
| `stress_nvme 0 4` | 14 passed, 0 failed |
| I/O commands completed | 280 (154 reads, 123 writes, 3 flushes) |
| ISR claimed | 265: fewer than commands because one wake-up now harvests several CQEs |
| Inflight peak / unit-busy hits | 4 / 0 |
| Mean / max latency | 195 µs / 1,141 µs |
| Hang, storm, alert | none; every `exec_cmd` returned promptly |

Conclusions.  QEMU TCG delivers a PCI INTx for every NVMe completion once
IEN is set; the existing ISR, INTMS/INTMC handshake and unit-task signal
path work unchanged; and a unit task that blocks in `Wait()` with I/O in
flight neither deadlocks nor loses completions under TCG.  Both halves of
the rationale in `unit_task.c` ("QEMU does not reliably deliver INTx", "a
pure Wait() design deadlocks") are refuted on QEMU.  The interrupt-driven
loop in section 4 is therefore a demonstrated design on the emulator, not
a proposal; real hardware still has to confirm it.  The latency and
back-pressure differences between runs are QEMU scheduling artefacts and
are not a performance claim.  Two admin-path caveats stand as written in
section 4: the ISR must also claim admin CQEs, and `NVMe_AdminCmd` must
not unmask blindly, before IEN=1 ships.  Both experiment builds live in
`~/Temp/AmigaNVMeDevice/exp_ien1/` (14-day sweep); the repository was not
modified.

**Also observed.**  The unit task appears in the task list with a garbled
name (M10).  The mounter opened unit 0 at boot and issued 4 reads (45 in
the second boot), all on the bounce path, so `open_count` is 1 from boot
and the unit task exists from the first second of the OS.

## 9. Implementation status (v1.70, same day)

Everything in sections 3 and 4 except M9 (the bounce/direct crossover,
which QEMU cannot measure) is implemented in the working tree as v1.70;
`docs/history.md` Session 16 lists the changes file by file.  The
validation matrix on the two-controller QEMU Pegasos2 machine:

| Build | test_nvme u0 / u1 / u2 | stress_nvme | errors | ISR claims / commands |
|---|---|---|---|---|
| v1.70 debug | 26 / 25 / 25 | 14/14 | 0 | 361 / 348 |
| v1.70 debug, RING_CI=1 | 26 / - / - | 14/14 | 0 | 283 / 280 |
| v1.70 release | 26 / 25 / 25 | 14/14 | 0 | 350 / 348 |
| v1.70 release, final build (allocator flushes the zero-fill before StartDMA) | 26 / 25 / - | 14/14 | 0 | 314 / 314 |

The same debug build was then booted on every other QEMU target in the
fleet (Sam460ex via the bboot config, three AmigaOne images, two more
Pegasos2 images) from temporary NVMe-equipped copies of their machine
configs; all initialise, take interrupts, and pass the suites wherever
the image has MCPd (`docs/history.md` Session 16 has the table).  That
run found the driver's `expansion.library` version requirement (54) was
too high for the Sam460ex kernel's bundled 53.x; it is now 53.

RING_CI=1 reported `attrs 0x80 -> 0x82 CI=yes` for every ring and page,
so the readback gate works on the hash-MMU Pegasos2; the flag stays off
by default.  The unit task is listed as `nvme.device unit 0` at
priority 10.  The no-NVMe boot prints the always-on abort line and
continues.  Real hardware has not run v1.70; the Sam460ex is still the
only machine that can prove C1.

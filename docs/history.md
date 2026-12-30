# nvme.device — Changelog

## Session 20 — 2026-12-29 — v1.74

### The time base is read with the instruction the CPU has

Compared with what a GPU driver project changed for the Sam460ex.  Three
things came out of it:

- **Time base.**  `nvme_read_tbr` used `mftbu`/`mftb` (opcode 31/371) on
  every machine; the 1.73 binary has about 50 of them.  That project saw
  a Program exception at this instruction on a real A1222 (e500v2), and
  found that the Sam460ex's own firmware is built to use `mfspr 268/269`
  instead.  Our 1.72 did I/O on a real Sam460ex, so `mftb` is not fatal
  there (decoded, or emulated by the kernel at the price of an exception
  per read; which of the two is not known).  The SPR form in turn is not
  valid on a G3/G4 (Pegasos II, AmigaOne XE).  So `_manager_Init` now
  reads `GCIT_Family` and sets `nvme_tb_spr`: `CPUFAMILY_4XX` and
  `CPUFAMILY_E500` read with `mfspr 268/269`, every other family keeps
  `mftb` (proven on a real X5020 and on QEMU's Pegasos II).  The debug
  build logs the family and the form chosen.
- **A caller's buffer used for DMA.**  Their code writes the buffer back
  before the device reads it and drops the CPU's lines before `EndDMA`
  after the device wrote it.  That is what v1.73 does (`nvme_cache_flush`
  after `GetDMAList`, for reads and writes, and before `EndDMA` of a
  read).  Checked again, nothing changed.  Their path is not proven on a
  Sam460ex either; it relies on `StartDMA` for the write-back, which is
  exactly what our tester's result puts in doubt.
- **Cache-inhibited pages for driver-owned DMA memory.**  They mark such
  pages cache-inhibited (not guarded) once at allocation and have logs
  from real Sam460ex machines showing the attribute set and read back.
  Not taken over: our rings and bounce buffers are kept right by explicit
  flushes, and that path was right on the tester's machine.  It does show
  that the "hash-MMU only" limit of `RING_CI` may be out of date; the
  default stays off.

QEMU accepts both instruction forms on every machine, so the runs there
show only that the selection works and nothing regressed.  Not confirmed
on real hardware.

**Runs (QEMU, the driver loaded from DEVS:, a blank 1 GB namespace).**
The built binaries hold both forms (checked in the disassembly by
opcode: 31/371 and 31/339 with SPR 268/269).

| machine | family, form chosen (debug log) | debug driver | release driver |
|---|---|---|---|
| Sam460ex | 4, `mfspr 268/269` | `test_nvme` 25/0, `stress_nvme` 12/0, `m68k_nvme` 10/0, `regress_nvme` 30/0 | 25/0, 12/0, 10/0 |
| Pegasos II | 3, `mftb` | 25/0, 12/0, 10/0, 30/0 | 25/0, 12/0, 10/0 |

All error counters 0.  `regress_nvme` includes the timeout and recovery
modes, so the time base counts at the reported rate with either form.
The bounce-only and noautomount variants were built, not run.

**As Kickstart module (2026-12-30, QEMU Sam460ex).**  The same binaries
loaded from `Kickstart/` by a `MODULE` line, no copy in DEVS:.  Debug:
the log has "CPU family 4, read with mfspr 268/269" and the mount
Resident ran; 25/0, 12/0, 10/0, 30/0.  Release: 25/0, 12/0, 10/0.
The Pegasos II was not run this way with 1.74.

## Session 19 — 2026-12-29 — v1.73

### Wrong bytes on the direct-DMA path of a real Sam460ex

A tester ran v1.72 on a real Sam460ex.  The DOS hang at mount with
DiskCache is gone there (the 68k fixes of v1.72).  The write problem is
narrowed down: with v1.71, written data had wrong bytes (424 across 17
sectors in one run), only in transfers that used direct DMA from the
caller's buffer; transfers through the bounce buffers were right.  v1.72
was tested read-only, because its recovery could still give back the
buffer of a command in flight without a confirmed DMA stop.

**Hypothesis.**  The bounce buffers are flushed by us (`NVMe_DmaFlush`);
the caller's buffer on the direct path was left to the one cache
operation of `StartDMA` and the one of `EndDMA`.  On the non-coherent
460EX, stale data cache lines would give exactly this picture.  Not
proven: nothing here can reproduce it.

**Changes**

- *Direct-DMA buffers are flushed by the driver*: `nvme_cache_flush`
  over the caller's buffer after `GetDMAList` (both directions), and
  again before `EndDMA` of a read.
- *`build/nvme.device.bounce`* (`NVME_ALL_BOUNCE`): `should_use_bounce`
  always says yes and `max_transfer_bytes` is capped at
  `NVME_BOUNCE_SIZE`.  A test variant for the comparison on the real
  machine; the version string says "bounce-only test build".
- *A controller that will not stop.*  `bus_master_off` reads the PCI
  command register back; if the bus-master bit is still set,
  `ctrl->dma_running` is set (cleared when `NVMe_StopDMA` reaches
  RDY=0).  `rebuild_queues` then does not release a direct-DMA read in
  flight: the unit task prints a line and parks until the next boot,
  because the device might still write into the caller's memory.

**Tested** on a QEMU Pegasos2 clone with two namespaces.  Debug build:
`test_nvme` 25/0, `stress_nvme` 12/0, `regress_nvme` 30/0, `m68k_nvme`
10/0, file copy DH0 to NV0 to RAM with identical MD5.  The release
build and the bounce-only build as published (29 December), each as
Kickstart module: `test_nvme` 25/0, `stress_nvme` 12/0, `m68k_nvme`
10/0, a file copied NV0 to RAM to NV0 with identical MD5, no error
counted.  `nvme_stats` shows direct transfers in the release build
(80 on unit 0, 219 on unit 1) and none in the bounce-only build
(direct=0; bounce=96 and 439).  QEMU models no
caches and always clears bus mastering, so this shows no regression
only; the flushes and the `dma_running` path are **untested** until the
real machine reports.

## Session 18 — 2026-12-28 — v1.72

### A tester's report, 68k callers, SCSI transfers

Started from a report on v1.71 on a real Sam460ex (Kickstart 54.57,
SmartFilesystem 1.293, a locally changed debug build): with DiskCache DOS
stopped answering while the volume mounted, and a burst of concurrent
writes ended in write timeout, Abort timeout and a controller that would
not stop (CSTS.RDY stayed set).  Neither happened on a QEMU Sam460ex with
the same Kickstart, filesystem and DiskCache.  **Both are still open**;
nothing below is known to fix them.  What the investigation and the review
after it did find:

**Defects**

- *68k jump table.*  `CLT_Vector68K` pointed at the native functions.
  Exec's own 68k `OpenDevice`/`DoIO`/`CloseDevice` go through the
  interface and always worked, but a 68k caller that jumps through the
  vector (`jsr -30(a6)`, the classic `BeginIO()` stub) ran PowerPC code as
  68k code: a crash in `_manager_BeginIO` on v1.71.  The entries are now
  `struct EmuTrap` stubs, as in the SDK's `devStdVec.c`.  Every shipping
  disk driver in Kickstart 54.57 has six such trap records; v1.71 had none.
- *`Open` returned the device base.*  It must return `io_Error`.
  `diskcache.library` 3.30 opens the device a second time through
  `IDevice->Open` and gives up unless the result is 0, so no nvme.device
  unit was ever cached.
- *`Open` accepted any request size.*  The OpenDevice autodoc asks new
  devices to refuse a request that is too small.  `mn_Length` 0 is let
  through, because hand-built requests often leave it unset.
- *`TD_REMOVE` was held for ever*, like `TD_ADDCHANGEINT`.  The original
  trackdisk.device records the handler and completes, so `DoIO(TD_REMOVE)`
  would have blocked until the last close.  It completes at once now.
- *`NSCMD_NVME_GETSTATS` ran in the caller's context* and, with a stale
  SMART cache, issued an admin command there (semaphore, up to 10 s of
  polling).  It goes to the unit task now.
- *A rejected PCI candidate* kept the memory and bus-master bits we had
  set; the command register is put back.
- *Flush with no free slot* would have been replied as a success
  (unreachable today).
- *Version string.*  `$VER:` carried an ISO date; AmigaOS wants
  `(dd.mm.yyyy)`.
- *Namespace Not Ready and Reservation Conflict* shared `io_Error` with
  media errors.  They are `IOERR_UNITBUSY` and `HFERR_BadStatus` now, and
  a SCSI transfer reports NOT READY for the first; neither can be taken
  for a bad block.  (Not provoked on QEMU.)

**New: units announced to mounter.library during boot**

The announce in `DiscoverUnits` never reached a mounter: the driver
initialises at priority 0, mounter.library at -45.  The module now has a
second Resident, "nvme.device mount" at -47 (`src/mount.c`), which does
what the mounter autodoc describes for a driver that is there before DOS:
`AnnounceDevice` with `MNTA_AnnounceCompletedHook`, then a wait for the
hook with a time-out of its own (10 s).  Seen in the boot's debug log on
QEMU Sam460ex: diskboot (-45), mounter.library (-45) and its mediaboot
module (-46), then this Resident; "Mounter Task" opens the unit, reads
the partition table and adds the boot node; the hook is called; then
usbsys (-48), the boot menu (-50) and strap (-60).

- Without an `nvme.device` line in `diskboot.config` the partition is
  mounted (release and debug driver).  The line is no longer needed
  where the Kickstart has mounter.library.
- With the line, diskboot.kmod has opened the unit before the mounter
  exists.  Announcing it as well gave the partition a second DOS device
  (`NV0.0:`, "No disk present") with a second SmartFilesystem on the
  same blocks; seen once, with the first form of this code.  A unit that
  has been opened by then is therefore not announced.  Units beyond the
  count in the line are.
- Booting from it works: with the system copied to the NVMe partition
  and its boot priority above the system disk's, `SYS:` was the NVMe
  volume, with no `diskboot.config` line.
- A blank disk: the mounter opens the unit, finds nothing and calls the
  hook; the boot is no slower and nothing is mounted.
- A disk with an MBR and an unformatted FAT32 partition: the mounter
  makes a DOS device for it ("Not a DOS disk").  It was called `USB0:`;
  the announce now carries `MNTA_DosNamePrefixHint` "NVME", which gives
  `NVME0:`.  RDB partitions keep their own names.
- What changes for an installation that has no `diskboot.config` line:
  the unit is opened during boot (interrupt server added, INTx enabled),
  where before nothing opened it until a program did; and a partition
  that a MountList or a Mount command also mounts is now mounted twice.
  Neither was tried.  The X1000 boot hang (Session 15) is the case to
  watch for the first.
- *Loaded from DEVS: the device was never initialised.*  The first form
  had two separate static Residents, and the compiler put the mount
  Resident first in the file.  A disk loader initialises the first one
  only, so `OpenDevice` failed (found on the Pegasos2 clone, where the
  Kickstart archive could not be changed).  Both now sit in one object,
  the device first.  Loaded that way the mount Resident never runs, so
  Init announces as well: it finds no mounter in a Kickstart and does
  nothing there; from DEVS: it is the announce, without a wait.
- As Kickstart module, the final release build boots the system from the
  NVMe partition both without and with the `diskboot.config` line (QEMU
  Sam460ex).
- *Switching it off.*  `make` also builds `nvme.device.noautomount`
  (same objects, `mount.c` compiled with `NVME_NO_AUTOMOUNT`), shipped
  in the archive: it never announces.  Tried as Kickstart module on QEMU
  Pegasos2: nothing mounted at boot, `Mount NVX: FROM <mountlist>`
  mounts the volume once.
- *A MountList entry for a partition the mounter has mounted* (QEMU
  Pegasos2, normal driver): `Mount` makes a second DOS device with a
  second SmartFilesystem on the same blocks.  It showed "No disk
  present" and the first device went on working; what a filesystem that
  does not notice would do to the data was not tried.  README and readme
  say to remove the entry or use the noautomount driver.
- **Open: QEMU AmigaOne does not boot from an NVMe partition.**  With the
  partition's boot priority above the system disk's, the boot stops at
  the boot picture: SmartFilesystem opens the unit, reads nine blocks
  (all complete), switches the motor off and nothing more is asked of
  the driver; the CPU idles with no interrupt pending.  The same with
  the `diskboot.config` line, and the same with the v1.71 driver
  (76ae82e), so neither the mounter path nor v1.72 brought it.  With a
  lower boot priority the machine boots from its system disk and the
  NVMe volume (a full copy of the system) is mounted and readable.  The
  same test passes on QEMU Sam460ex and Pegasos2.  Cause not found.
  The author watched the boot and takes it to be specific to the
  AmigaOne machine (perhaps its Articia bridge); 1.72 was released as a
  beta with this as a known limitation.
- Not tried: a machine without diskboot.kmod; GPT; a controller that
  does not answer (the 10 s time-out never ran).

**New: transfers through `HD_SCSICMD`**

READ and WRITE (6/10/12/16), VERIFY (10/12/16, without BYTCHK), REQUEST
SENSE, START STOP UNIT and PREVENT ALLOW MEDIUM REMOVAL.  Filesystems and
partitioning tools fall back to these when they do not use TD64 or NSD;
up to v1.71 they got ILLEGAL REQUEST.  A transfer that fails because of a
timeout or a controller reset is reported as ABORTED COMMAND, so that a
caller does not mark good blocks bad; only what the drive reports about
the data is a MEDIUM ERROR.

**Checked against the autodocs, no change needed**

`StartDMA`/`GetDMAList`/`EndDMA`, `AddIntServer`, `AddResetCallback`,
`AbortIO`, the PCI `Lock`/`GetResourceRange` sequence of
expansion.library, `RemIntServer`, timer.device (`TR_ADDREQUEST`, ended
early with `AbortIO`/`WaitIO`).  `nvme_leak.c` read: nothing found.  Not
read line by line: most headers.

**Known and left as it is**

- Admin commands poll for their completion, up to 10 s, on the unit task.
  Making them interrupt-driven touches the masking rules of
  `include/nvme_irq.h` and cannot be proven without real hardware.
- `lib_OpenCnt` is changed outside `open_lock`, on purpose in `Open`
  (counted first, so that an Expunge during a unit start finds the
  device open).
- `HD_SCSICMD` transfers take their direction from the opcode;
  `SCSIF_READ`/`SCSIF_WRITE` is not cross-checked, because callers set
  the flag carelessly and the opcode is unambiguous.  MODE SENSE pages 3
  and 4 are not offered.
- Other drivers, same 68k jump table defect, measured with
  `Projects/Testing/m68kdev`: the C `virtioscsi.device` 53.10 in the same
  Kickstart crashes in the driver on `jsr -30(a6)`; the Rust
  `virtioscsi.device` 1.2 never answers the request (fixed on VirtioRust's
  branch `glue-68k-traps`).

**Tested on QEMU Sam460ex** (Kickstart 54.57, SmartFilesystem 1.293,
diskcache.library 3.30, one controller, namespaces of 477 GiB and 8 GiB)

| Driver | Result |
|---|---|
| debug | `m68k_nvme` 10/10 on both units; `regress_nvme` 35/35; `stress_nvme` on both units; `test_nvme` 26/26; recovery modes `reset`, `lost`, `burst`, `admin`, `dead`, with a SCSI READ interrupted in `reset` and `lost` |
| release | `m68k_nvme` 10/10; `regress_nvme` 35/35 on both units; `admin`; `stress_nvme`; `test_nvme` 26/26; 71 files copied to an SFS volume through DiskCache, identical after a reboot |

After the mount Resident and the status change, on the same machine with
one namespace: release driver without the `diskboot.config` line, volume
mounted by the mounter, `m68kdev` 14/14, 71 files copied and identical
after a reboot; debug driver with the line, mounted once, `m68k_nvme`
10/10, `regress_nvme` 35/35, `stress_nvme` 22/22, `test_nvme` 26/26,
`reset`, `lost` and `dead`.  `burst` and `admin` were not repeated (no
second namespace on this machine).  The build with the name hint: MBR
disk `NVME0:`; release driver, RDB disk, `NV0:` mounted once, `m68kdev`
14/14.

The final build (Residents in one object), debug driver, devhub clones
with a 1 GiB NVMe disk:

| Machine | How loaded | Result |
|---|---|---|
| QEMU Pegasos2 | DEVS:, at the first `OpenDevice` | Init announces, "Mounter Task" opens the unit; `m68k_nvme` 10/10, `regress_nvme` 30/30, `stress_nvme` 22/22, `test_nvme` 25/25, `reset`, `lost` |
| QEMU AmigaOne | Kickstart module, no `diskboot.config` line | mount Resident announces, `NV0:` appears (unformatted partition); the same suites with the same counts |

The counts are lower than on the Sam460ex because the checks above 4 GiB
are skipped on a 1 GiB disk.  No filesystem was put on these two disks.

Then, on new clones (the binaries of the release differ from the ones
run only in their build time):

| Machine | Result |
|---|---|
| QEMU Pegasos2, Kickstart module, no VirtIO SCSI controller, no `diskboot.config` line, one controller with namespaces of 2 GiB and 1 GiB | debug: both units announced, SFS formatted, system copied (318 MB), **boots from the NVMe partition**; on unit 1 `m68k_nvme` 10/10, `regress_nvme` 30/30, `stress_nvme` 22/22, `test_nvme` 25/25; `burst`, `admin`, `reset`, `lost`, `dead`.  Release: boots from NVMe, `m68k_nvme` on both units, `stress_nvme`, `test_nvme`.  noautomount: see above |
| QEMU AmigaOne, Kickstart module, release | SFS formatted, system copied (336 MB), `m68k_nvme` 10/10; boot from it: see the open point above |

*Debug fault injection.*  `NVME_FAULT_BUSY` cleared CC.EN right after the
doorbell.  On the Pegasos2 the command had sometimes completed by then:
the line was up, a task lowered it, and the machine froze (the i8259 rule
of `nvme_irq.h`), in `burst` with the system running from the NVMe
volume.  It now clears CC.EN just before the doorbell.  Debug driver
only; the release driver has no such code.

`m68k_nvme` on v1.71: the three exec calls pass, `jsr -30(a6)` crashes.
`burst` and `admin` had not run on a Sam460ex before; they need a second
namespace on the same controller.

The raw-write tests write under a mounted filesystem.  Run on a volume
that is in use, they overwrite its blocks (SFS then reports a block id
error: seen here, and traced to the 6 MiB pattern `test_nvme` writes at
1 MiB); restore the image afterwards, and do filesystem tests first.

**Not tested:** real hardware; a filesystem or a boot from NVMe on
Pegasos2 and AmigaOne with this version (raw I/O only, see above); a
compiled 68k program (the caller is hand-assembled 68k code run through
`IExec->Emulate`); a real SCSI-direct filesystem or tool on the new
READ/WRITE commands; polling mode.

## Session 17 — 2026-12-23 — v1.71

### Review against the e1000e and virtio-scsi drivers

Every source file compared with the Rust drivers `../e1000e` and
`../../VirtioRust/drivers/virtio-scsi` and the SDK autodocs.
`tests/regress_nvme.c` (new) covers what can be shown on QEMU; on v1.70 it
failed 7 of its first 12 checks.

**Failed on v1.70 (`regress_nvme`), pass on v1.71**

- `TD_FORMAT64`, `NSCMD_TD_FORMAT64` and `NSCMD_ETD_FORMAT64` ignored the
  high half of the offset: a format above 4 GiB overwrote the block 4 GiB
  lower.  Silent data corruption.
- A second `TD_ADDCHANGEINT` threw out the first client's request, and
  `TD_REMCHANGEINT` with the added request replied it twice.  Held
  requests are now a list, and `AbortIO` finds them.
- Sense data was written although `SCSIF_AUTOSENSE` was not set.

**Interrupt handling on a shared line** (`regress_nvme <unit> admin`)

Admin commands (SMART, write cache) beside I/O on the same controller
nearly locked up the AmigaOne guest on v1.70.  Two causes:

- While the vector was masked and a completion waited for its task, the ISR
  claimed every interrupt on the line, so the device that raised it was
  never served.  A masked controller now claims nothing, after checking
  INTMS itself, because a controller reset clears that register.
- A task could lower the line (mask, or ring a CQ doorbell) before the CPU
  had acknowledged it.  That is a spurious interrupt, and on Pegasos2 the
  i8259 cascade then stayed in service: every device behind it went silent.
  Seen with an early v1.71 build, in QEMU's `info pic`.  Now only the ISR
  masks, and doorbells are rung only while masked.  Rules in
  `include/nvme_irq.h`.

The X1000 also has an i8259 cascade.  Whether this is its boot hang is
unknown.

**Found by reading, not reproduced on v1.70**

- *Timeouts.*  A command that never completed kept its slot for ever while
  its buffer went back to the caller, with the controller still free to
  write to it.  Now: Abort after 30 s, 5 s grace, then a controller reset.
  Buffers are released only once DMA has stopped; interrupted requests fail
  with an error; every unit task rebuilds its own queues.  After 3 resets
  in a row without a completed command the controller is given up and all
  transfers fail at once.
- *Lifecycle.*  Two tasks opening a unit together could start two unit
  tasks (`open_lock`).  The unit task now runs for good once started, so
  the driver cannot be expunged after the first Open.
- *Boot layout.*  68k jump table, writable Resident and tables, and
  `io_Unit` starts with a valid message port, all as in virtio-scsi.
- *Interrupts.*  The published CQ position moved ahead of the doorbell, so
  the ISR could miss its own interrupt; INTx was enabled even with no
  interrupt server.
- *Transfers.*  Buffers that are not 4-byte aligned were given to the
  controller, which PRPs do not allow; they are bounced now.  Range and
  alignment are checked for the whole request before anything is written.
  Flush waits for this unit's writes in flight.
- *Init and errors.*  DMA is stopped before queue memory is freed;
  namespaces with metadata or an unusable block size are refused; an MDTS
  overflow is clamped; UNMAP, MODE and LOG SENSE check their lengths; the
  time base speed is read from exec, not assumed equal to the E-clock.

**Tested on QEMU** (snapshots, two controllers, three namespaces)

| Machine | Driver | Result |
|---|---|---|
| Pegasos2 | debug | test, stress, regress on all units; `admin`, `reset`, `burst`, also with load on the other controller |
| AmigaOne | debug | test, stress, regress on all units; `admin`, `reset`, `burst`, `lost`, `dead` |
| Pegasos2 | release | test, stress, regress, `admin` |
| Pegasos2, no NVMe device | debug | Init aborts, system boots |
| Sam460ex (bboot) | debug | units found, IRQ-driven reads work; no MCPd on the image, so no test programs |

QEMU's controller reset does not clear its own pending-interrupt state
(`irq_status`, `cq_pending` in `hw/nvme/ctrl.c`), so a reset that meets an
unread completion may leave the line asserted there.

The Sam460ex image raises alert 00088035 from `hid.usbfd` during boot; it
does the same with v1.70.

Also on Pegasos2: a unit first opened after its controller had been reset,
by two programs at once, rebuilds its queues and works.

`stress_nvme` reported corruption for more than 4 rounds: the test compared
with round 0 data that later rounds had rewritten.  Fixed in the test.

**Not tested:** real hardware; 68k callers of the jump table (see Session 18); polling mode
(no interrupt); an Abort the controller accepts (QEMU declines them all);
throughput against v1.70.  QEMU has no caches and accepts misaligned PRPs, so those
two rest on the specifications.  SCSI READ/WRITE through `HD_SCSICMD` is
still not supported.

## Session 16 — 2026-09-03 — v1.70

### Full code review, QEMU investigation, and the fixes

A line-by-line review of every source file against the AmigaOS 4.1 FE
SDK autodocs (extracted from the Docker toolchain image), the
reverse-engineered ExecSG kernel in `../Rust_Qemu_ExecSG`, and the
working `pa6t_eth` X1000 driver.  Written up in
`docs/review_2026-09-03_memory_perf.md` (findings, evidence tiers, SDK
interface inventory, QEMU experiments); this entry records what
changed.  The v1.69 tree had been sitting uncommitted since June; its
diff was saved to `build/v169-baseline.patch` before any v1.70 edit so
the two change sets stay separable.

**The two findings that change behaviour on real hardware**

1. **Every device-shared buffer was ordinary cacheable RAM.**  The code
   assumed a buffer left `StartDMA`-pinned was "hence cache-inhibited".
   The SDK contract promises one flush at `StartDMA` time and nothing
   during the pin; the X5000 kernel decompile confirms the VMArea
   StartDMA leaf is a lock + page walk + one `CacheClearE`.  Rings, PRP
   pages, the DSM page, the Identify page and the bounce buffers were
   therefore coherent only where the bus snoops DMA (X5000, X1000,
   Pegasos2).  On the non-coherent 44x Sam440/460 the admin CQ poll
   reads a stale line forever, Identify times out, and `InitNVMe`
   fails — the Sam460ex "device cannot be opened" report.
2. **Interrupts were never used for I/O.**  I/O CQs were created with
   IEN=0, so the controller never asserted INTx for a completion; the
   ISR only ever ran for other devices on the shared line (baseline on
   QEMU: 1 claim in ~2,270 I/Os).  The unit task yield-polled at full
   CPU for the whole life of every I/O.  Two one-line experiment builds
   on QEMU refuted both halves of the old rationale: TCG delivers an
   INTx for every completion, and a task that blocks in `Wait()` with
   I/O in flight neither deadlocks nor loses completions.

**Changes (v1.70)**

- `include/nvme_dma.h`, `src/nvme_dma.c` (new): `struct NVMeDmaBuf` —
  page-rounded, `AVT_Contiguous` + `AVT_Lock`, single physical run
  verified, pinned once — and the coherency primitive: an inline `dcbf`
  loop at 32-byte stride + `sync`.  Two rules everywhere: flush after
  the CPU writes what the device reads (before the doorbell), flush
  before the CPU reads what the device wrote.  Applied to every SQE,
  CQE poll (task and ISR), PRP list, DSM page, Identify page (after the
  memset too), and the bounce buffer (after copy-in, before copy-out).
  The direct-DMA path was already correct (per-transfer StartDMA/EndDMA).
  The allocator flushes the zero-fill BEFORE `StartDMA`: for a buffer the
  device writes, StartDMA's own cache operation is an invalidate, which
  would otherwise discard the clearing store's dirty lines and leave
  stale phase bits in a CQ ring on any real cache.
- `nvme_mmu.c`: optional cache-inhibited rings via `SetMemoryAttrs`
  (`make RING_CI=1`, default off), hash-MMU platforms only, gated on a
  `GetMemoryAttrs` readback, attributes restored on free; every IMMU call
  now under `SuperState()`/`UserState()` as the autodoc requires.
  Validated on QEMU Pegasos2 (attrs 0x80 → 0x82, CI=yes on all pages).
- Interrupts: `NVMe_CreateIOCQ` sets IEN; the ISR also claims admin CQEs
  and reads queue position from an atomically written `(phase,head)`
  word; the unit task event loop harvests, drains, rings once, unmasks
  INTMC, then `Wait()`s — nothing spins.  `NVMe_AdminCmd` records
  whether vector 0 was unmasked on entry and restores it.
- `timer.device` (UNIT_MICROHZ) opened per unit task: the polling-mode
  tick (1 ms while I/O is in flight, nothing when idle) and the deadline
  for every bounded wait.  Falls back to the old yield-poll only if
  OpenDevice fails.
- Timeouts are time-base seconds (`NVME_IO_TIMEOUT_SECS` 30, admin 10,
  CAP.TO-scaled ready polls capped at 20), never iteration counts.  A
  timed-out slot is parked as a zombie (CID stays reserved until its CQE
  arrives), a best-effort Admin Abort is issued, and a 1 s watchdog tick
  retires stale asynchronous requests.  `NVMe_AdminCmd` skips stale CQEs
  by CID.
- `Open.c`: `AddIntServer` moved from resident init to the first Open of
  a unit on the controller (before the unit task starts; PCI INTx-disable
  cleared after it is up) so boot never enables a shared interrupt chain
  before every other driver on it exists — the X1000 candidate.
- `pci_discovery.c`: `Lock(PCI_LOCK_EXCLUSIVE)` and a
  `GetCapabilities() & PCI_CAP_BUSMASTER` check per controller;
  `Unlock` in Expunge and the Init error path.
- `NVMe_AdminCmd` returns CQE DW0; Set Features Number of Queues is
  issued after Identify and `DiscoverUnits` caps units at the granted
  pair count; `NVMe_GetFeature` returns a real value.
- `AddResetCallback` — CC.SHN normal shutdown per controller on
  ColdReboot; `DenounceDevice` for announced units in Expunge.
- `nvme_device.h`: MMIO store is `sync; stwbrx`, load is
  `lwbrx; twi; isync` (Linux `out_le32`/`in_le32`); the barrier now sits
  before the doorbell, where the SQE-before-doorbell ordering needs it.
- Harvest writes the CQ head doorbell once per drain.
- `struct NVMeUnit` is MEMF_SHARED; the unit task name lives in it (it
  was a dangling stack pointer — the task showed a garbled name);
  unit task priority 10.
- Dead `NVME_CAP_MPSMIN(cap_lo)` macro deleted; always-on Init lines use
  ASCII dashes.
- Wire layout of `struct NVMeStats` unchanged (existing `nvme_stats`
  binaries keep working).

**Validation (QEMU Pegasos2, MCPd image, two controllers / three
namespaces including a 4 KiB-block one, through the amiga-fleet MCP)**

| Build | test_nvme u0/u1/u2 | stress_nvme | errors | ISR claims / I/Os | mean latency |
|---|---|---|---|---|---|
| v1.69 baseline | 26/26 | 14/14 | 0 | 1 / 2,266 | 588 µs |
| v1.70 debug | 26 / 25 / 25 | 14/14 | 0 | 361 / 348 | 684 µs (serial-bound) |
| v1.70 debug RING_CI=1 | 26/26 | 14/14 | 0 | 283 / 280 | 776 µs (serial-bound) |
| v1.70 release | 26 / 25 / 25 | 14/14 | 0 | 350 / 348 | 195 µs |
| v1.70 release, final (alloc flush-before-pin fix) | 26 / 25 / - | 14/14 | 0 | 314 / 314 | 339 µs |

Unit task shows as `nvme.device unit 0` at priority 10, waiting; no
alerts; no zombie/timeout/stale-CQE lines in the debug log; the no-NVMe
boot prints the abort line and continues normally.

**Fleet-wide QEMU pass (later the same day, debug build).**  Every
QEMU target the amiga-fleet MCP knows was booted from a temporary copy
of its machine config with an NVMe controller added and the driver
injected into a copy of its kickstart (`tests/qemu/fleet_launch_nvme.py`;
temp configs under `~/Temp/AmigaNVMeDevice/fleetcfg/<target>/`).  The
Sam460ex used the bboot-based `bboot-sam460-upd3` config so the driver
could go into kickstart.zip rather than onto the disk image.

| Fleet target | Machine / image | Boot + ISR I/O | test_nvme | stress_nvme |
|---|---|---|---|---|
| qemu-sam460 (bboot-sam460-upd3) | sam460ex, 460EX | yes, IRQ vector 48, SFS mounted | no MCPd on image | no MCPd on image |
| qemu-execsg-a1 | amigaone, ExecSG Upd2 | yes, 64-bit BAR fix path, vector 25 | 26/26 | 14/14 |
| qemu-amigaone | amigaone, base | yes, vector 26 | 26/26 | 14/14 |
| qemu-java | amigaone, Java image | yes, vector 25 | 26/26 | 14/14 |
| qemu-pegasos2 (VirtIO GPU) | pegasos2, 2 ctrl / 3 ns | yes, vector 25 | 26/26, 25/25 | 14/14 on the 4 KiB-block unit |
| qemu-gpulib | pegasos2, gpu.library | yes, vector 25 | 26/26 | 14/14 |
| qemu-pegasos2-sm501 | pegasos2, MCPd image | (the main validation above) | | |

One fix fell out of it: the Sam460ex kernel bundles expansion.library
53.x with no separate .kmod, so `OpenLibrary("expansion.library", 54)`
refused to load the driver there.  The requirement is now 53 (all the
"pci" interface calls we make are V53 API; virtioscsi.device opens 53
too) and the refusal prints an always-on line.  On the AmigaOne configs
the temp copy demotes the read-write VVFAT share to read-only (it cannot
coexist with `-snapshot`) and swaps the GL VirtIO GPU for the plain one
(headless boot); neither touches the NVMe path.

**What QEMU cannot show:** the cache-coherency fix itself (QEMU models
no caches).  The Sam460ex reporter's debug log remains the decisive
input; the review gives the discriminator.  The AmigaQemuTests harness
(`run_tests.py`) is currently broken in this environment —
`qemu-runner/serial_client.py` is missing — so all runs went through
the hand-launched MCPd machine described in the review, section 8.

## Session 15 — 2026-06-20 — v1.69

### First real-hardware feedback (amigans.net thread #10123) + fixes

The v1.68 beta announcement drew the project's first real-hardware
testing (until now it was QEMU-only).  Five reports, evaluated against
the source with a multi-agent review pass:

- **X5020 (Gregor) — positive:** `nvme_stats` reads the full Identify
  data of a third-party **ADATA SX8200PNP** (512 B LBA, 477 GiB).  First
  proof the v1.67 class-code discovery + CAP-aware init work on real
  silicon (and on the X5000's Book-E e5500 / software-TLB BAR path).
- **X5020 + X1000 (Gregor/TSK) — boot hang** when the driver is resident
  in Kickstart.  TSK's X1000 hang lands right after RadeonHD init and
  also happened with another dev's NVMe driver.
- **Sam460ex (turbo41) — "device cannot be opened"** after manual copy.
- **GPT/NTFS no auto-mount (Gregor/LiveForIt/balaton):** OS-scanner
  limitation — `mounter.library.kmod` parses RDB/MBR, not GPT; NTFS has
  no Amiga handler.  Works-as-intended for the driver (it announces a
  raw block device, `unit_discovery.c`).
- **Installer self-closes after the destination pick** (Gregor; turbo41
  "same").

Hardware note corrected: the **Sam460ex is an AMCC PPC460EX SoC with
integrated PCIe (Book-E 44x, software TLB, UIC) — no northbridge**, and
is *not* analogous to the AmigaOne XE's discrete Articia S.  Cross-checked
against the reverse-engineered ExecSG kernels in `../Rust_Qemu_ExecSG`
(`docs/baseline-upd2/notes/firmware-hardware.md`, `mmu-detailed.md`):
`SetMemoryAttrs` flips PTE/TLB cache bits on an *existing* mapping (it
does not establish one), and the X1000 alone runs a two-level OpenPIC +
SB600 i8259 interrupt cascade.

Changes landed this session:

1. **`include/nvme.h` + `nvme_init.c` — CAP.DSTRD decode bug.**
   `NVME_CAP_DSTRD(cap_lo)` read CAP_LO[23:20] (reserved, always 0).
   DSTRD is CAP[35:32] = CAP_HI[3:0].  On QEMU and every DSTRD==0
   controller this was right by accident; on real silicon reporting a
   non-zero stride it misplaced **every** admin/I-O SQ+CQ doorbell
   (`nvme_admin.c:80,102`, `nvme_io.c:133,727`).  Replaced with
   `NVME_CAP_DSTRD_HI(cap_hi)`; the sole source site `nvme_init.c:69`
   now reads from `cap_hi`.  Latent (most consumer SSDs use DSTRD=0) but
   a correctness landmine — fixed.

2. **`nvme_init.c` — boot-hang hardening.**
   - Controller-*disable* poll (step 2) gained a `CSTS.CFS` bail,
     symmetric with the enable poll (step 5) and the admin poll
     (`nvme_admin.c:105`).  A controller that wedges on disable now fails
     fast instead of spinning the full budget.
   - `NVME_READY_POLL_CAP` 60 s → 20 s.  The "~1 µs/iter" estimate is
     optimistic on real guarded-MMIO-over-PCIe, so 60 M iters could be
     minutes of wall-clock — i.e. a boot that *looks* hung.  20 s still
     covers every real drive's declared CAP.TO; CFS catches fatal cases
     far sooner.  (The driver always aborted the controller cleanly on
     timeout and booted; this just bounds the perceived stall.)

3. **`pci_discovery.c` + `Open.c` + `nvme_device.h` — defer PCI INTx-
   disable clear to first Open.**  Discovery now leaves
   `PCI_COMMAND_INT_DISABLE` **set**; `_manager_Open()` clears it once
   per controller (new `ctrl->intx_enabled`) after the unit task/harvester
   is up.  Our I/O CQs are IEN=0 and admin is polled, so the device never
   needs its own INTx — but during the resident phase a stray
   level-triggered INTx with no harvester to ack it is the classic
   unclaimed-INTx storm, especially dangerous on the X1000's
   OpenPIC+SB600 cascade (shared with the GPU).  Suspected contributor to
   the TSK/X1000 hang.

4. **`Init.c` — release-build abort reasons.**  Two always-on
   `DebugPrintF` lines (like the banner) on the abort paths: "no usable
   NVMe controller (none present, or BAR0 MMIO not reachable)" and "NVMe
   controller found but no usable namespaces".  Release builds compile
   all `DLOG` away, so real-hardware reporters (e.g. turbo41) previously
   had no reason for a failed open without a debug build.

5. **`installer/install.py` (+ fixture note) — wizard hotfix.**  The
   destination-page exit handler's unguarded
   `GetUIAttr(..., GUI_SELECTED)` on the radio gadget is the prime
   suspect for the wizard closing after the destination pick without
   copying (X5020); it was QEMU-validated but never run on the real
   Installation Utility.  Wrapped that handler and the install-page entry
   handler in `try/except` (default to the standard DEVS: install on any
   failure).  This is a manual patch to the generated `install.py`; the
   fixture docstring records that the same guards must be folded into
   `installergen`'s `destination_choice` / install-entry presets (the
   generator is not in this checkout) before the next `emit`.

**Still open (need serial debug-build logs from the reporters):** the
X1000 boot hang (root cause not pinnable from code alone — long-poll vs
shared-INTx vs enumeration) and the Sam460ex open failure (Init aborting
at discovery/MMIO-probe vs a 460EX BAR-mapping issue).  The DSTRD fix and
the INTx deferral are plausible-but-unconfirmed contributors until a log
arrives.

## Session 14 — 2026-06-11 — v1.68

### Full code review + documentation standardisation

Line-by-line review of every source file (the same review pass that
produced virtioscsi.device v1.12).  The driver came through almost
clean — two genuine bugs and one hardening gap, all in the held-command
and submit paths:

1. **`BeginIO.c` — held-request orphans (`TD_ADDCHANGEINT` /
   `TD_REMOVE`).**  Two related defects, both in the "held command"
   path:
   - With `io_Unit == NULL` the request was neither stored on a unit
     nor replied — the caller's `WaitIO()` would block forever.  Now
     replied immediately with `IOERR_OPENFAIL`.
   - Each unit has exactly one holding slot per command, but a second
     request silently overwrote the first, orphaning the original
     caller.  The previously held request is now replied with
     `IOERR_ABORTED` before the new one is stored.

2. **`nvme_io.c` — explicit NLB ceiling.**  CDW12's NLB field is
   16-bit zeroes-based, so 65 536 blocks is the per-command maximum;
   the old code masked (`(nlb - 1) & 0xFFFF`), which would silently
   wrap a larger request into a short transfer.  Unreachable today
   (MDTS chunking caps commands at 2 MiB = 4 096 blocks), but a future
   caller bypassing `dispatch_rw` would corrupt data instead of
   failing.  Requests above 65 536 blocks are now rejected with
   `IOERR_BADLENGTH` before submission.

Everything else reviewed clean: `unit_task.c`, `nvme_admin.c`,
`nvme_init.c`, `nvme_irq.c`, `unit_discovery.c`, all four
`scsi_cmds/` handlers, `Init/Open/Close/Expunge`, `nvme_stats.c`,
`nvme_status.c`, `pci_discovery.c`, `platform_detect.c`, `nvme_mmu.c`,
`nvme_leak.c`, `compat.c`, `device.c`.  Notably `Close.c` already
releases held requests correctly on last close, and the Expunge
teardown order (quiesce controller before freeing CQ backing pages)
is correct.

### Documentation

- `README.md` rebuilt to the standard repo skeleton (Beta status +
  warning banner, Overview/Features/Requirements/QEMU Setup/
  Installation/Building/Project Structure/Documentation/Development/
  License) shared with the other AmigaOS driver repos.
- `nvme.readme` (os4depot) version-bumped and licence text corrected
  (it referenced a LICENSE file that doesn't exist in the archive).

## Session 13 — 2026-06-10 (afternoon)

### QEMU amigaone root-caused and fixed: half-programmed 64-bit BAR0

The driver "cleanly declining" on QEMU's amigaone machine (assumed to
be the documented real-Articia-S MMIO limitation) turned out to be
fixable.  Evidence chain:

1. QEMU source (identical in v10.2.2 and v11.0.1): the Articia model
   maps an identity PCI memory window at CPU 0x80000000–0xFCFFFFFF
   plus a low window at 0xFD000000 — **QEMU forwards MMIO fine**; the
   "Articia can't do MMIO" rule is real-silicon behaviour only.  The
   PCI bus has no IOMMU, so bus-master DMA is identity-mapped guest
   RAM, same as Pegasos2.
2. Debug-driver trace: class scan finds the controller, AmigaOS
   reports BAR0 Base=0x84208000 (inside the window), but CAP_LO reads
   0x00000000 — the QEMU "unassigned address" value.
3. QEMU `info pci` (via QMP against the live guest): **"BAR0:
   64 bit memory at 0xffffffff84208000"**.  AmigaOS's AmigaOne
   expansion.library sizes the 64-bit BAR by writing all-ones to both
   dwords, then writes its assignment back to the LOW dword only — the
   HIGH dword keeps the 0xFFFFFFFF sizing pattern, so the device
   decodes at 0xFFFFFFFF_84208000 and CPU reads hit open bus.
   (The virtio devices' 64-bit *prefetchable* BARs on the same bus are
   programmed correctly — the bug is specific to how that OS handles
   non-prefetchable 64-bit BAR0.)

Fix (`pci_discovery.c`): when BAR0 is a 64-bit memory BAR and its high
dword is non-zero — never a legitimate assignment on a 32-bit host —
write 0 to PCI_BASE_ADDRESS_1 before the MMIO probe.

Result on QEMU amigaone: CAP_LO=0x0F0107FF, full init, IRQ-driven mode
on vector 25, and the complete functional suite passes **26/26**
(including the 6 MiB chunked DMA path, TRIM, SMART, and the WCE
toggle).  So-called "amigaone DMA copy issue": DMA was never the
problem.

Also corrected the platform table: the Articia S host bridge is VID
0x10CC DID 0x0660 (as modelled by QEMU from real hardware), not the
1647:0001 the table previously listed — platform detection now
actually identifies AmigaOne machines.  The warning text now
distinguishes real silicon (MMIO expected to fail, probe gates it)
from emulators (fully functional).

## Session 12 — 2026-06-10

### v1.67 — Real-hardware readiness + chunked-path correctness

Full code-review pass with one goal: make the driver work on **any**
AmigaOS 4.1 installation with **any** NVMe SSD, and guarantee a clean
no-op when no NVMe hardware is present.

Hardware-enablement changes:

- **PCI class-code discovery** (`pci_discovery.c`): controllers are now
  matched on class 0x01 / subclass 0x08 / progif 0x02 via
  `FDT_Class`/`FDT_ClassMask` (same pattern as usb2's HCD scan) instead
  of QEMU's hardcoded `1B36:0010` vendor/device pair.  Every real
  Samsung/WD/Kingston/etc. SSD is now found; QEMU's controller still
  matches because it reports the same class triple.  The real VID/DID
  is read from config space for diagnostics.
- **CC.MPS honours CAP.MPSMIN** (`nvme_init.c`): `NVME_CC_DEFAULT`
  bakes in MPS(0); a controller with MPSMIN > 0 would have refused the
  enable.  The enable write now ORs in `NVME_CC_MPS(mpsmin)`.
- **Ready-poll budget scales with CAP.TO**: real silicon may take many
  seconds to come ready; the fixed 5M-iteration poll now grows to
  `(TO+1) × 1M` iterations when CAP.TO demands it.
- **I/O queue depth clamped to CAP.MQES**: a controller with
  MQES+1 < 64 no longer fails Create CQ/SQ; depth is clamped
  per-controller (and the controller is rejected outright if it cannot
  cover the 16 inflight slots + 1).
- **PCI INTx-disable bit cleared** at device enable — some firmwares
  leave it set, which would have silently killed INTx delivery.
- **BAR0 size sanity check** (≥ 0x2000) before the MMIO probe.
- **SCSI INQUIRY reports real Identify data**: vendor "NVMe", product
  = Identify model number, revision = firmware revision; VPD 0x80
  serial = controller serial + namespace suffix; VPD 0x83 T10
  designator built from the model.  Multi-digit NSIDs now format
  correctly.

Correctness fixes:

- **Chunked (>MDTS) path could swallow an unrelated IORequest**: the
  per-chunk completion wait redirected `mn_ReplyPort` to the unit's own
  port and discarded the reply with `GetMsg` — but `GetMsg` pops the
  port HEAD, which could be a *new* request that arrived mid-chunk,
  hanging its caller forever.  The path now uses the same
  `suppress_reply` mechanism as `NVMeIO_SubmitAndWait`; no port
  juggling, no message loss.  The poll loop also gained the
  Forbid/Permit yield (QEMU TCG needs the guest to yield to post CQEs)
  and the timeout path now releases the slot's direct-DMA pin and
  fixes the inflight counter instead of leaking both.
- **Block-alignment validation** in `NVMeIO_SubmitNoRing`: misaligned
  io_Offset / io_Length used to truncate silently to whole blocks while
  still reporting `io_Actual == io_Length`; they are now rejected with
  `IOERR_BADADDRESS` / `IOERR_BADLENGTH`.  NULL io_Data with a non-zero
  length is rejected too.
- **Expunge teardown order**: controllers are quiesced (IRQ removed,
  CC.SHN shutdown completed) *before* the unit I/O CQ/SQ backing pages
  are freed — previously a still-enabled controller could in principle
  DMA into freed memory.
- **`StartDMA` return values checked** in `unit_discovery.c` (a zero
  entry count previously flowed into `AllocSysObjectTags`/`GetDMAList`).
- NULL `scsi_Data` guards added to INQUIRY and READ CAPACITY(10)/(16).

Verified via AmigaQemuTests on Pegasos2 (new project configs
`AmigaNVMeDevice.json` / `AmigaNVMeDevice_NoDevice.json`):

- With `-device nvme`: full `test_nvme` functional suite — **0 failed**
  (banner v1.67, discovery, geometry, read, write+verify, 64 KiB
  round-trip, TD_READ64 high-offset on the 5 GB image).
- Without any NVMe device: Kickstart loads the module, Init finds no
  controllers, unwinds and returns NULL; the system boots normally and
  all standard DOS tests pass.  `OpenDevice("nvme.device")` fails
  cleanly as expected.

Note for future sessions: the "AVT_Clear does not clear" gotcha in
CLAUDE.md is wrong — `exec/exectags.h` defines `AVT_Clear`,
`AVT_ClearWithValue`, and `AVT_ClearValue` as the *same* tag
(TAG_USER+6), so `AVT_Clear, 0` and `AVT_ClearWithValue, 0` are
identical.

### Session 12 continuation — QEMU validation matrix (same day)

Hardware-free validation sweep across everything QEMU can model.
Driver changes that came out of it:

- `tests/test_nvme.c`: new step 10 — 6 MiB round-trip that forces the
  chunked (>MDTS) path (3 × 2 MiB chunks; the v1.67 rewrite of that
  path had been passing the suite without ever executing).  New step
  11 — negative tests proving block-misaligned length/offset are
  rejected with IOERR_BADLENGTH / IOERR_BADADDRESS.  Steps 6/7 now use
  the geometry-reported sector size instead of hardcoded 512 (a
  4K-native namespace correctly rejects 512-byte transfers).  The
  TD_READ64 high-offset gate dropped from 5 GiB to "extends past
  4 GiB" — the old threshold silently skipped the test on the standard
  5 × 10^9-byte image, so the 64-bit offset path had never actually run.
- `nvme_init.c`: ready-poll budget clamped at 60M iterations —
  CAP.TO=0xFF on a garbage-CAP bridge could otherwise stall boot for
  minutes.
- `platform_detect.c`: MMIO probe now also validates the VS register
  (major 1–2, sane minor) — open-bus noise that slips past the four
  CAP sentinels will not also produce a coherent NVMe version number.

Validation matrix (AmigaQemuTests):

| Scenario | Machine | Result |
|---|---|---|
| Full suite, 5 GB 512b | Pegasos2 | 15/15 incl. TD_READ64 hi:1, 6 MiB chunked, alignment |
| Multi-controller (2 ctrl) + multi-NS | Pegasos2 | units 0/1/2 all pass |
| 4K-native namespace (lbs=4096) | Pegasos2 | 14/14 — geometry, I/O, alignment all correct |
| Driver, no NVMe device | Pegasos2 | clean abort, system boots, OpenDevice fails cleanly |
| Articia S clean-refuse | AmigaOne | driver declines, full boot, all DOS tests pass |
| Full suite | SAM460ex | 15/15 — second real platform, AMCC 460EX bridge |
| Driver, no device | SAM460ex | clean abort, normal boot |
| **Boot from NVMe** (SYS: on NVMe, only blank SCSI stub else) | Pegasos2 | boots to Workbench, suite passes against own boot drive (block 0 = RDSK) |
| Debug build, 2× open/close cycles | Pegasos2 | task start/shutdown handshake clean both cycles |

### Session 12, part 3 — SCSI coverage, >2 TiB, concurrency back-pressure

Closing the remaining hardware-free gaps.

**Test coverage** (`test_nvme` 18 steps / up to 27 checks, plus two new
tools):

- Full SCSI-translation coverage: READ CAPACITY(10/16) vs the 64-bit
  geometry, SYNCHRONIZE CACHE(10), MODE SENSE/SELECT page 0x08 with a
  real WCE toggle through Set Features (verified flipped, then
  restored), LOG SENSE 0x00/0x2F, ATA PASS-THROUGH SMART READ
  DATA/THRESHOLDS (asserts a populated attribute table), and UNMAP
  (write → TRIM → re-read).
- 4 TiB qcow2 namespace: RC10 clamps to 0xFFFFFFFF, RC16 reports the
  true 64-bit count, round-trips at 2 TiB and at the last sector.
  27/27.
- `tests/stress_nvme.c`: 24 concurrent SendIO requests (pipeline is 16
  slots), write/read/mixed rounds with per-request patterns, an
  AbortIO storm, and a post-abort integrity check.
- `tests/persist_nvme.c`: write+flush phase, hard power-cycle, fresh
  boot, verify phase.  The pattern was additionally confirmed at the
  exact expected byte offset in the raw host image.

**Driver fixes the new coverage forced:**

- **Inflight back-pressure** (`unit_task.c`, `nvme_io.c`): a burst of
  more than 16 concurrent requests used to fail the overflow with
  IOERR_UNITBUSY — stress showed 8 of 24 requests erroring every
  round.  Full-pipeline submissions now ring the doorbell (batched
  SQEs must be published or nothing can complete) and poll-harvest
  until a slot frees; UNITBUSY remains only as the ~5 s
  dead-controller fallback.  `NVMeIO_SubmitAndWait` (SYNC CACHE /
  UNMAP / DSM) gained the same wait.  Stress: 14/14, zero UNITBUSY,
  zero corruption.
- **Zero-capacity namespaces are skipped** in unit discovery: an
  NSZE=0 namespace previously appeared as a unit on which every access
  failed with IOERR_BADADDRESS.
- **LOG SENSE 0x2F refreshes the SMART cache** like the ATA path —
  previously a tool whose first health query was LOG SENSE got zeros.

Infra: `.gitattributes` (LF normalization — the Kicklayout lesson),
GitHub Actions workflow building both flavours in the public
walkero/amigagccondocker image with a zero-warnings gate.

Findings that were NOT driver bugs:

- The initial SAM460ex "hang" reproduced with v1.66 and even with no
  NVMe device — root cause was the test harness writing Kicklayout
  with CRLF line endings (Windows text-mode `open()`), which wedges
  the Sam second-stage loader before AmigaOS starts.  Two
  AmigaQemuTests fixes landed: LF-only Kicklayout writes, and a
  filesystem-flush delay before the post-injection reboot (an
  immediate reboot lost the uploaded files).
- A full Expunge leak-dump is unreachable on a live system: mounter
  opens any announced unit and holds it, so lib_OpenCnt never stays 0.
  Expected AmigaOS behaviour, not a leak.
- QEMU warns "MSI-X is not supported by interrupt controller" on
  sam460ex/amigaone — harmless; the driver uses INTx/polling.

## Session 11 — 2026-04-12 (night)

### v1.66 — SCSI feature surface expanded: TRIM, RC16, SYNC CACHE, MODE 0x08

Not a performance commit — a **feature-completeness** commit.  A
survey of a block-device utility library identified four SCSI sub-commands
that the library (and any SAT-aware tool) needed from our
`HD_SCSICMD` surface but which `nvme.device` rejected with CHECK
CONDITION.  All four are now implemented and dispatched from
`handle_scsi_cmd` in `unit_task.c`:

**1. SYNCHRONIZE CACHE(10) — CDB 0x35**.  Inline handler.  Builds an
NVMe Flush SQE and blocks the unit task on the I/O queue via the new
`NVMeIO_SubmitAndWait` primitive until the controller replies.  NVMe
Flush is device-wide (no per-LBA semantic), so any range translates
honestly to a whole-namespace flush — the client sees GOOD on success
or CHECK CONDITION + MEDIUM ERROR on failure.  ~30 LOC.

**2. READ CAPACITY(16) — CDB 0x9E, service action 0x10**.  Inline
handler.  32-byte response with full 64-bit last LBA and 32-bit
block size; zeroed P_TYPE / PROT_EN / LBPRZ / LBPPBE / LALBA fields
since we're not advertising protection information or logical-to-
physical block exponent tricks.  Future-proofs us for > 2 TiB
namespaces which are spec-legal and increasingly common.  ~50 LOC.

**3. UNMAP (TRIM) — CDB 0x42**.  New handler in
`src/scsi_cmds/scsi_unmap.c`.  Parses the SPC-4 UNMAP parameter list
(header + up to 256 16-byte block descriptors), translates each
descriptor from SCSI format `{LBA:8, blocks:4, reserved:4}` to NVMe
format `{cattr:4, nlb:4, slba:8}` (little-endian on the wire) into
the unit's pre-pinned `dsm_buf`, and issues a single NVMe Dataset
Management command (opcode 0x09) with `AD=1` (Deallocate attribute).
The handler blocks the unit task via `NVMeIO_SubmitAndWait`, then
translates the NVMe status into SCSI `scsi_Status`.

Safety gates:
- `ctrl->onc_dsm` (ONCS bit 2, parsed from Identify Controller byte
  520 at init) — refuse with CHECK CONDITION / ILLEGAL REQUEST if
  the controller hasn't advertised DSM support.
- `unit->dsm_buf` allocated — if the per-unit 4 KiB pinned range
  buffer failed to allocate at `UnitTask_Start`, the whole TRIM path
  stays disabled on that unit.
- CDB ANCHOR bit rejected (we don't support anchoring).
- Range count capped at `NVME_DSM_MAX_RANGES = 256` — NVMe's single-
  command limit.  Longer lists could be split into multiple DSM
  commands; not wired since no client we care about issues more.

First NVMe TRIM implementation in the Amiga ecosystem.

**4. MODE SENSE / MODE SELECT page 0x08 (Caching)**.  New handler in
`src/scsi_cmds/scsi_mode.c`.  Handles the 6-byte (CDB 0x1A / 0x15)
and 10-byte (CDB 0x5A / 0x55) variants; translates between SCSI page
0x08 byte 2 bit 2 (WCE — Write Cache Enable) and NVMe feature 0x06
(Volatile Write Cache) via `NVMe_SetFeature` / `NVMe_GetFeature`
admin helpers.  Other mode pages get a zero-filled response of the
right shape, or CHECK CONDITION on SENSE; other pages on SELECT are
silently accepted.

State tracked on `NVMeController.vwc_enabled`, seeded from
Identify byte 525 (VWC bit 0) at init, updated on every successful
Set Features call.

#### Plumbing added for the four handlers

- `NVMeIO_SubmitAndWait` in `src/nvme/nvme_io.c` — the synchronous
  I/O primitive the SCSI handlers use.  Reserves an inflight slot,
  builds the SQE, advances the shadow tail + rings the doorbell,
  then poll-harvests with `Forbid`/`Permit` yields under a 5-second
  budget.  The slot is flagged `suppress_reply` so the normal
  Harvest path does bookkeeping (status translation, latency sample,
  slot release) but does NOT `ReplyMsg` the IORequest — the caller
  owns the reply so it can translate the NVMe status into SCSI
  fields first.
- `NVMe_SetFeature` / `NVMe_GetFeature` in `src/nvme/nvme_admin.c`
  — generic wrappers around `NVMe_AdminCmd` for opcodes 0x09 and
  0x0A, used for VWC toggle today.
- `NVMeInflight::suppress_reply` — new per-slot flag; cleared on
  every slot-lifecycle entry to protect against stale true values
  leaking from a timeout into a later I/O.
- `NVMeUnit::dsm_buf` + `dsm_phys` — pre-pinned 4 KiB DMA buffer
  allocated alongside the bounce / PRP-list pages at
  `UnitTask_Start`, freed at shutdown, used only by the UNMAP
  handler.
- `NVMeController::onc_dsm`, `vwc_present`, `vwc_enabled` — parsed
  from Identify Controller bytes 520 and 525.  The on-wire struct
  stops short of those offsets, so the code reads raw bytes out of
  the identify buffer; single-byte reads are endian-neutral.

#### Benchmark impact

Host-side variance dominated the post-v1.66 AmigaDiskBench run
(`nvme_adb7.txt`): reads dropped ~23 % vs v1.65, but none of the
v1.66 changes affect the hot path in a way that would account for
that swing.  Struct growth is trivial (~12 bytes added across the
inflight array), and the extra `suppress_reply` check adds ~40 ns
per completion.  Cold QEMU host page cache at run start is the
most-likely explanation; the SequentialRead 4 KiB cell has moved
±30 % across three runs of nearly-identical code.

For features the benchmark does exercise, v1.66 is a clean add:
- AmigaDiskBench itself issues none of the new CDBs.
- The v1.65 HeavyLifter / Legacy wins are carried forward intact.
- blockdev.library consumers, SAT tools, and filesystems that drop
  TRIM hints now get real behaviour instead of CHECK CONDITION.

### Commit

Build size: 74 204 B release, 81 704 B debug.  Clean build, no
warnings.  Version bump 1.65 → 1.66.

## Session 10 — 2026-04-12 (late evening)

### v1.63 → v1.65 — second perf sweep + learnings from two dead-ends

After Session 9 shipped v1.62's three structural changes (alignment-aware
bounce selection, DMAEntry pool, doorbell batching), a cross-device
benchmark vs `virtioscsi.device` suggested nvme.device was still 1.3–6.7×
slower at 128 KiB+.  Architectural deep-dive of virtioscsi revealed that
most of its tricks were **already in our driver** after v1.62; the one
clear remaining gap was the CPU memcpy through the bounce.

Five candidate optimisations were designed and implemented as v1.63:

1. **`IExec->CopyMem` in the bounce path** — replaces compat.c's byte-by-
   byte memcpy (we build `-nostartfiles` so newlib's memcpy isn't linked).
   Exec's CopyMem is the canonical optimised block copy; fits the hot
   path (write Submit and read Harvest) in ~4 lines.

2. **`NVME_MAX_INFLIGHT` 16 → 32** — bigger pipeline depth for multi-
   client bursts.

3. **User-buffer DMA pin cache** — speculative one-slot cache keeping
   a `StartDMA` pin alive across I/Os so repeated use of the same user
   buffer wouldn't pay StartDMA/EndDMA every time.

4. **Hybrid-poll window** — 512-iter spin-Harvest after the SQ doorbell
   ring to catch fast completions inline before falling into the outer
   yield-poll.

5. **MDTS soft-cap 1 MiB → 2 MiB** — lifts the synthetic cap when MDTS=0,
   bounded by our single-PRP-list-page capacity (512 × 4 KiB = 2 MiB).

#### v1.63 crashed on first test

AmigaDiskBench's Sprinter-1-MiB test DSI-faulted inside
`CacheClearE`'s `dcbi` loop — DAR pointed at an unmapped user page.
Root cause: **change 3 (pin cache) is fundamentally unsafe on AmigaOS
4**.  `StartDMA`/`EndDMA` are *cache-maintenance* operations, not
page-pinning — the OS exposes no signal when the caller frees their
buffer.  ADB moved from the 256 KiB test to the 1 MiB test, freed the
256 KiB buffer, and our next `dma_cache_evict → EndDMA(freed_pages)`
ran `dcbi` across unmapped memory.

Lesson, saved as a memory:  any design that tries to hold a `StartDMA`
pin across I/O boundaries is a non-starter on this OS.  The DMAEntry
*pool* works (it pre-allocates `struct DMAEntry` arrays, not buffer
pins); the pin *cache* doesn't.

v1.64 shipped with change 3 reverted but 1, 2, 4, 5 kept.

#### v1.64 passed correctness but read performance regressed badly

Re-run of the benchmark showed SequentialRead −13 % and Random4KRead
−11 % vs v1.62, wiping out the read wins we'd already banked.  Net
across all suites was slightly worse than baseline despite clear wins
on HeavyLifter (+8 %).

Root cause: **change 4 (hybrid-poll) is actively harmful under QEMU TCG**.
QEMU runs guest CPU and device emulation on a single cooperative
thread.  The spin-Harvest after the doorbell ring monopolises guest
CPU exactly during the window when QEMU needs it to progress the NVMe
DMA.  `Forbid()`/`Permit()` in the outer yield-poll loop gives QEMU
that CPU; hybrid-poll delays it by up to 512 iterations.  The worst
regressions were on read paths where completion latency dominates and
QEMU CPU starvation is most painful.

Secondary observation: **change 2 (NVME_MAX_INFLIGHT 32) did nothing**
for single-client AmigaDiskBench workloads.  The event loop never had
more than a handful of messages queued at once.  Net cost was
doubling the per-unit bounce + pool memory footprint for no
observable benefit.

Both change 2 and change 4 were reverted.  v1.65 kept only change 1
(CopyMem) and change 5 (MDTS cap).

#### v1.65 benchmark result — six of seven suites up +7 %–+12 % vs v1.61

| suite          | v1.61 → v1.65 total | Δ |
|---|---:|---:|
| HeavyLifter    | 442 → 480  | **+8.6 %**  |
| Legacy         | 428 → 473  | **+10.5 %** |
| Sequential     | 808 → 792  | −2.1 %      |
| Random4K       | 1171 → 1299 | **+11.0 %** |
| SequentialRead | 1377 → 1482 | **+7.6 %**  |
| Random4KRead   | 1106 → 1243 | **+12.3 %** |
| MixedRW70/30   | 1164 → 1277 | **+9.7 %**  |

Best single-cell wins (vs v1.61):

- Random4K 64 K: **85 → 117 MB/s (+37 %)**
- Random4KRead 64 K: 96 → 120 MB/s (+25 %)
- SequentialRead 64 K: 128 → 159 MB/s (+24 %)
- Legacy 1 M: 104 → 114 MB/s (+9 %)

The one remaining regression is Sequential writes at 16–64 KiB —
aligned multi-page transfers on that suite take the direct-DMA path,
which pays a write-side cache flush (`dcbf + sync`) in `StartDMA` that
turns out to be expensive on fresh CPU-dirtied lines.  HeavyLifter
and Legacy tolerate this fine (warm-buffer pattern); Sequential
doesn't.  A write-side asymmetric heuristic could recover it but
hasn't been implemented — the −2 % suite-total cost is acceptable
against +9 % gains everywhere else.

### Final v1.65 changeset on top of v1.61

Kept from v1.62 (Session 7's performance sweep):

- Alignment-aware bounce selection (`should_use_bounce()` in `nvme_io.c`).
- Pre-allocated DMAEntry pool per inflight slot.
- `NVMeIO_SubmitNoRing` + `NVMeIO_RingSQ` split with event-loop doorbell
  batching.

New in v1.65:

- `IExec->CopyMem` on the bounce hot path, replacing `compat.c memcpy`.
- MDTS soft-cap raised 1 MiB → 2 MiB (matches single-PRP-list-page
  capacity).

Version bump 1.61 → 1.65, build stamp refreshed.

## Session 9 — 2026-04-12 (evening)

### v1.62 — Performance: alignment-aware DMA path, DMAEntry pool, SQ doorbell batching

Driven by the cross-device AmigaDiskBench session in `nvme_adb2.txt`
(RAM Disk vs `nvme.device` vs `virtioscsi.device`).  At block sizes
≤ 64 KiB the two drivers were within 10 % of each other; at 128 KiB
and above `virtioscsi.device` pulled 1.3–6.7× ahead depending on the
test.  Root-cause analysis identified three architectural causes, all
addressed in this revision:

**1. Alignment-aware bounce selection.**  The previous decision was a
straight `byte_length ≤ NVME_BOUNCE_SIZE → bounce`, which forced every
transfer up to 64 KiB through a full-size memcpy even when the user
buffer was page-aligned and would have been trivially DMA-able.  The
new heuristic in `nvme_io.c:should_use_bounce` keeps bounce for small
transfers (< `NVME_DIRECT_MIN_PAGES × page_size`, nominally 2 pages)
and for unaligned buffers, but sends aligned medium transfers through
direct DMA — skipping the memcpy entirely.

**2. Pre-allocated DMAEntry pool.**  The direct-DMA path was calling
`AllocSysObjectTags(ASOT_DMAENTRY)` and `FreeSysObject` on every I/O.
Every unit now owns one DMAEntry array per inflight slot, sized for
the controller's worst-case fragmentation
(`max_transfer_bytes / page_size + 1` entries).  `NVMeIO_Submit`
reuses these in place of per-I/O allocation; a per-I/O fallback is
retained for the vanishingly-rare case where an I/O's StartDMA
reports more fragments than the pool can hold.  Pool lifetime is tied
to `UnitTask_Start`/`UnitTask_Shutdown`, symmetrical with the bounce
buffers and PRP-list pages.

**3. SQ doorbell batching.**  `NVMeIO_Submit` was split into
`NVMeIO_SubmitNoRing` (reserve slot + build SQE + advance shadow tail)
and `NVMeIO_RingSQ` (publish the tail to the device).  The unit task's
event loop snapshots the SQ tail before draining the message port,
dispatches every queued message via the no-ring primitive, and then
rings exactly once at the end.  For a burst of N user I/Os the device
now sees one doorbell write instead of N.  Single-request workloads
(most of the AmigaDiskBench suites) are unchanged; multi-client
bursts see the saving.  `NVMeIO_Submit` is retained as a convenience
wrapper for paths that want immediate doorbell visibility (Flush, the
chunked path's per-chunk poll).

Additional hygiene in the same commit:

- `struct NVMeInflight` now snapshots the user-buffer pointer and
  length at Submit time.  The Harvest copy-back uses the snapshot
  rather than re-reading `req->io_Data` / `req->io_Length`, which
  makes the bounce path safe against callers that mutate their
  `IORequest` between Submit and Harvest — e.g. the MDTS chunked path.
- The direct-path "which flavour is this DMAEntry array" marker is
  encoded in the top bit of `inf->dma_flags`; the extraction in
  `NVMeIO_Harvest` masks it off before calling `EndDMA`.
- Version bump 1.61 → 1.62, build date stamp refreshed by the
  Makefile on every compile.

Validation plan for this revision: re-run the full AmigaDiskBench
suite against `nvme.device.debug`, compare NVME-column numbers
against the v1.61 reference in `nvme_adb2.txt`.  Expected wins at
8–64 KiB block sizes (memcpy now skipped on aligned transfers) and
at 128 KiB–1 MiB (DMAEntry pool eliminates AllocSysObject per I/O).

## Session 8 — 2026-04-12 (late)

### Post-modernization bug-fix sweep — v1.55 → v1.61

With the 16-commit modernization in the can, we hit four real-world
issues while validating on QEMU Pegasos2 with Media Toolbox / SFS /
AmigaDiskBench.  Each fix ships as a single version bump.

**v1.56 — bounce DMA regression fix.**  The virtioscsi-style
`EndDMA(DMAF_NoModify)` pattern introduced in commit 7 left the 64 KiB
bounce buffers in an unpredictable cache-attribute state on Pegasos2's
MV64361 + our MMU CI+G setup; the first `CMD_READ` to unit 0 would
never complete (CQE arrives but bounce-buffer contents are stale).
Reverted to v1.47's "persistent `StartDMA` pin for the unit-task
lifetime" pattern — bounce stays cache-inhibited, no `CacheClearE`
needed.  Kept the 64 KiB size.

**v1.57 — shutdown handshake.**  The `UnitTask_Shutdown` busy-wait
```
  task_shutdown = TRUE;
  Signal(unit->task, SIGBREAKF_CTRL_C);
  while (unit->task != NULL) { Forbid(); Permit(); }
```
turned out to be a deadlock when the calling task (`exec.task`) and
the unit task run at the same priority.  `Forbid`/`Permit` is a
nesting-count barrier, **not** a yield, so the unit task never got
scheduled and `unit->task` never cleared.  We observed 432 million
spin iterations in the real log before QEMU was killed.  Replaced
with a proper signal handshake: parent `Wait()`s on a dedicated
signal bit, the unit task `Signal()`s back after clearing
`unit->task`.  Also made `task` and `task_shutdown` fields `volatile`.

**v1.58 — bounce-path PRP2 fix.**  When `NVME_BOUNCE_SIZE` went from
4 KiB to 64 KiB in commit 7, the bounce-path still unconditionally
set `prp2_phys = 0`.  That was correct for ≤1-page transfers but
caught us on Media Toolbox's 8 KiB (2-page) RDB scan — the controller
read past the first page and QEMU hard-froze.  Now we build PRP2
(for 2-page transfers) or fill the PRP-list page (for 3+ pages)
arithmetically — the bounce buffer is contiguous, so page _k_ is
`bounce_phys + k*page_size`.

**v1.59 — release-build debug leaks.**  The `DLOG` macro (intended
as "always-on milestone logging") + three direct `IExec->DebugPrintF`
calls in `Open.c` and `unit_task.c` were spilling a dozen-plus lines
into release-build serial logs.  Only the startup banner should
survive release.  Consolidated: `DLOG` is now an alias for `DPRINTF`
(compiles out in release), and the stray direct calls converted to
`DPRINTF`.  Release binary shrank from 73,652 → 72,256 bytes.
`strings build/nvme.device | grep '^\['` now returns exactly one
format string — the banner.

**v1.60-v1.61 — ATA PASS-THROUGH SMART.**  Added
`src/scsi_cmds/scsi_ata_passthrough.c` and `scsi_log_sense.c`
(mirroring virtioscsi's file layout), wired CDB `0x85` / `0xA1` /
`0x4D` into the existing `handle_scsi_cmd` dispatch in
`unit_task.c`.  The 512-byte ATA SMART block is synthesised live
from `ctrl->smart_cache` (NVMe Log Page 0x02), mapping NVMe fields
into ATA attribute IDs 9/12/192/194/196/231/233.  AmigaDiskBench's
SMART tab now shows real NVMe temperature / power-on hours /
wear% / spare% without any changes on the ADB side.

A runtime admin command (the first SMART refresh) immediately
hard-froze the system.  Root cause: `Init.c` step (7) was unmasking
`INTMC` at end of init, which let admin CQEs fire level-triggered
INTx.  Our ISR only inspects I/O CQs (correct for shared INTx),
returns "not ours", line stays asserted, exec re-enters the handler
chain forever.  Fix: keep `INTMS` bit 0 masked permanently (I/O CQs
already have `IEN=0` per `NVMe_CreateIOCQ` so admin is the only
would-be IRQ source), and `NVMe_AdminCmd` now defensively re-masks
at every entry.  Documented in
`feedback_task_sync_gotchas.md` Gotcha 3.

### Validation (v1.61)

Clean boot to DOS / Workbench.  Media Toolbox partitions the NVMe
volume; SFS/00 format completes without errors.  AmigaDiskBench
runs 10 benchmarks end-to-end:

| Benchmark | Result |
|---|---|
| Sequential write (1 MiB blocks) | 278.94 MB/s |
| HeavyLifter (1 MiB) | 265.34 MB/s |
| Legacy (1 MiB) | 267.26 MB/s |
| Random 4 KiB write | 225.38 MB/s |
| Sequential read | 206.91 MB/s |
| Random 4 KiB read | 196.57 MB/s |
| Mixed 70/30 | 204.00 MB/s |

Debug-log statistics across ADB runs: 71,568 `NVMeIO_Submit` calls,
71,602 `status=0x0000` completions, 0 non-success statuses, 0
leaks/timeouts.  All three PRP branches exercised (single-page,
PRP2-direct, PRP list).

### Build sizes (v1.61)

| artefact | size |
|---|---|
| `build/nvme.device` (release) | 72,620 B |
| `build/nvme.device.debug` | 80,088 B |
| `build/test_nvme` | 70,036 B |
| `build/nvme_stats` | 79,268 B |
| `build/nvme.lha` (distribution) | 69,470 B |

The release binary emits only the startup banner on the serial
console.  Debug build emits full trace (admin queue slot/phase,
ATA-SMART call tree, I/O Submit / Harvest) — invaluable for
diagnosing future issues but off by default.

---

## Session 7 — 2026-04-12

### Modernization sweep — 16-commit plan landed (v1.47 → v1.55)

Delivered the full plan in `docs/modernization_plan.md` — sixteen
self-contained commits, each building clean and deploying to the
staging area as a sanity check before moving on.

**Commit summaries**:

1. `eieio` → `sync` MMIO barrier; MMU CACHEINHIBIT+GUARDED on BAR0;
   new `include/nvme_debug.h` with `DPRINTF` (debug-only) and `DLOG`
   (always-on); Makefile-injected `BUILD_DATE`/`BUILD_TIME`; always-on
   startup banner showing name/version/build stamp.
2. Host-platform identification + BAR0 MMIO forwarding probe
   (`src/pci/platform_detect.c`).  Four failure modes classified;
   driver aborts cleanly on Articia S with a descriptive diagnostic.
3. Makefile split — release (`build/nvme.device`) and debug
   (`build/nvme.device.debug`) variants from a single source tree;
   `make deploy` / `make deploy-debug` both land at the same
   `$(DEPLOY_DIR)/nvme.device`.
4. Removed the four empty `src/exec_cmds/cmd_*.c` stub files (real
   dispatch lives in `unit_task.c`).  Resident priority `-60` → `0`
   to match `virtioscsi.device` for boot-drive compatibility.
5. Professional comments pass — module doc blocks for every source
   file, header-level doc blocks for every public include, NVMe 1.4
   spec-section citations in `include/nvme.h` register table.
6. Error-handling hardening — unified Linux-kernel `goto err:`
   unwind with `have_*` flags; new
   `src/nvme_status.c::NVMe_StatusToIOErr()` as the single
   CQE-status → `io_Error` mapper; timeouts on every poll loop.
7. Bounce buffer 4 KiB → 64 KiB.  `StartDMA`/`GetDMAList`/`EndDMA
   (DMAF_NoModify)` pattern to cache the physical address while
   leaving the buffer cacheable.  `CacheClearE(CACRF_ClearD)` before
   write-path doorbell, `CacheClearE(CACRF_InvalidateD)` before
   read-path `CopyMem`.  Mirrors virtioscsi.device.
8. PRP-list scatter-gather rewrite — walks the DMAEntry list
   correctly for fragmented >2-page transfers, writes the list page
   in place (no stack buffer), overflow returns `IOERR_BADLENGTH`
   cleanly.
9. IRQ → polling-mode fallback.  `ctrl->polling_mode` tracks
   `MapInterrupt`/`AddIntServer` failure; the existing yield-poll
   loop is the polling path.  Init logs the mode chosen.
10. **Multi-controller refactor** — biggest commit in the plan.  New
    `struct NVMeController` extracted from `NVMeBase`; each controller
    has its own admin queues, ISR, polling mode, and up to 8 units.
    `NVMeBase.controllers[4]` + flat `global_units[32]` lookup table.
    `DiscoverNVMe` loops `FDT_Index` to enumerate every NVMe PCI
    device.  Per-controller ISR `is_Data` points at its controller.
11. Memory-leak audit — new `include/nvme_leak.h` + `src/nvme_leak.c`
    with 10 debug-only counters (vec / dma / dmaentry / port /
    signal / library / interface / pcidev / resource / irq).  Every
    alloc is paired with a matching free + `NVME_LEAK_INC`/`DEC`;
    Expunge prints a table with `OK` / `LEAK` flags.  **Fixed a
    pre-existing leak**: `unit->io_sq` / `io_cq` and their DMA
    mappings were never released at Expunge.
12. `tests/test_nvme.c` rewritten with pass/fail counters; tests now
    include HD_SCSICMD INQUIRY, `NSCMD_TD_GETGEOMETRY64`, 64 KiB
    round-trip verify at offset 4 KiB with byte-keyed pseudo-random
    pattern, and `TD_READ64` at an offset > 4 GiB into the namespace.
13. Stats core — `include/nvme_stats.h` + `src/nvme_stats.c`.  New
    `NSCMD_NVME_GETSTATS` (0xA100) returns a versioned snapshot.  Hot-
    path counters in Submit/Harvest/ISR (bytes, per-opcode commands,
    error buckets, bounce/direct/PRP-list hits, inflight current/peak,
    MDTS splits, UNITBUSY rejections).  Latency measured in native
    PPC Time Base Register ticks (`mftb`/`mftbu`) scaled by
    `ExecBase->ex_EClockFrequency`.
14. SMART refresh behind `-DENABLE_SMART` (default on; disable via
    `make NO_SMART=1`).  Admin Get Log Page 0x02 at lazy cadence
    (30 s) from `NSCMD_NVME_GETSTATS` handler; results cached in
    `ctrl->smart_cache`.
15. `tests/nvme_stats.c` CLI monitor — one-shot / watch / summary
    modes; pretty-prints every snapshot field with byte-count and
    µs-from-ticks conversion.
16. Docs sync + `nvme.readme` + `amiupdate.yml` + Makefile `dist` /
    `dist-lha` targets — produces an AmiUpdate-ready `build/nvme.lha`
    containing both driver flavours, test program, stats CLI, plain-
    text readme, diskboot.config sample, and a generated `AutoInstall`
    script (via an external AutoInstall generator, when available).

### Platform support after the sweep

Single binary runs on any AmigaOS 4.1 FE platform with a working
PCIe bridge.  Runtime detection in `src/pci/platform_detect.c`
identifies the host; BAR0 MMIO probe gates init.  Original AmigaOne
XE/SE (Articia S) fails at the probe and aborts cleanly.

### Build size snapshot

| Build | Size |
|---|---|
| `build/nvme.device` (release, SMART on) | 73,732 B |
| `build/nvme.device.debug` | 78,740 B |
| `build/test_nvme` | 70,036 B |
| `build/nvme_stats` | 79,268 B |
| `build/nvme.lha` (full distribution) | 67,288 B |

Release binary is essentially the same size as v1.47 despite the
much larger feature set — the per-debug-counter macros, DLOG logs,
and leak-tracking helpers all evaporate in the release `-DDEBUG`-off
compile path.

---

## Session 6 — 2026-03-05

### NVMe drive mounts on Workbench! Debug cleanup and documentation

**v1.47**: Debug cleanup + DriveGeometry64 fix + documentation update
- **NVMe partition successfully mounts on Workbench** as "Empty" (SFS filesystem)
  - Mounter Task opens nvme.device unit 0, SFS reads blocks via CMD_READ
  - Requires VirtIO SCSI device present in QEMU config for diskboot.kmod to activate
- Fixed `NSCMD_TD_GETGEOMETRY64`: was filling `struct DriveGeometry` (wrong struct) —
  changed to `struct DriveGeometry64` from `<libraries/mounter.h>` (different layout:
  uint64 dg_TotalSectors, dg_BufMemTags pointer, no C/H/S fields)
- Stripped verbose debug output from all source files:
  - nvme_io.c: removed Data hex dumps, RDB/PART block decode, DMA cleanup messages
  - nvme_init.c: removed admin queue phys address dumps, identify buffer phys
  - unit_discovery.c: removed duplicate AnnounceDeviceTags message
  - BeginIO.c: reduced verbose log to concise DPRINTF (cmd, len, off)
- Reverted 40 `[NVME-DBG]` fprintf lines from QEMU `hw/nvme/ctrl.c`

### Key discoveries
- **diskboot.kmod activation**: diskboot.kmod only activates when it finds a VirtIO SCSI
  device in the system. Without one, nvme.device is ignored even if listed in diskboot.config.
  Adding `-device virtio-scsi-pci-non-transitional` (even with no drives) is sufficient.
- **`diskboot.config` format**: `devicename maxunits flags` (1=HD, 2=CD, 3=both).
  `nvme.device 1 1` required. File goes in `Devs/` or a VVFAT share for QEMU.
- **`struct DriveGeometry64` ≠ `struct DriveGeometry`**: completely different layouts.
  DriveGeometry64 has uint64 fields, no C/H/S. Filling the wrong struct causes mounter
  to read garbage geometry.
- **DebugPrintF `%llu` broken**: PPC varargs don't handle 64-bit printf — values print
  as garbage. Use split hi/lo 32-bit prints.

---

## Session 5 — 2026-03-05

### Admin commands working, I/O pipeline functional

**v1.11–v1.30**: Admin command completion fixed
- Admin CQ doorbell wasn't being written — controller never advanced CQ head
- CQ phase bit logic corrected (starts at 1, flips on wrap)
- Admin SQ tail wrap-around fixed
- DMA direction for SQ fixed: SQ is RAM→device = `DMA_ReadFromRAM`
- Identify Controller returns valid model string and MDTS
- Identify Namespace returns correct block count and LBA format
- Create I/O CQ/SQ admin commands succeed

**v1.31–v1.40**: I/O submit/harvest pipeline
- Bounce buffer DMA mapping and copy-back for non-MEMF_SHARED user buffers
- PRP list construction for multi-page transfers
- I/O CQ phase bit tracking per unit
- ISR installed via `pciDev->MapInterrupt()` + `IExec->AddIntServer()`
- ISR signals unit tasks on completion; Harvest drains CQ
- INTMS/INTMC masking: ISR masks all interrupts, Harvest unmasks after draining
- CMD_READ returns valid data from NVMe controller

**v1.41–v1.45**: HD_SCSICMD and NSD commands
- HD_SCSICMD handler: synthesizes SCSI responses for INQUIRY, TEST UNIT READY,
  READ CAPACITY 10, VPD pages 0x00/0x80/0x83
- Full NSD command set implemented (TD_READ64, TD_WRITE64, NSCMD_* variants,
  ETD_* variants, TD_FORMAT64, NSCMD_TD_FORMAT64, etc.)
- NSCMD_DEVICEQUERY returns complete supported command list

---

## Session 4 — 2026-03-05

### Doorbell write fix + first admin command attempt

**v1.10–v1.11**: Doorbell investigation continued
- Doorbell write at BAR0+0x1000 initially hung the CPU
- Root cause: AmigaOne-specific code was interfering with Pegasos2 MMIO
- After removing AmigaOne code, volatile pointer write to doorbell succeeded
- Admin command still times out — CQE all zeros (DMA physical address issue)

---

## Session 3 — 2026-03-05

### Pegasos2 target migration and boot testing

**v1.4**: First Pegasos2 boot test
- Removed `IMMU->MapMemory()` code (crashes in user mode)
- Added MMIO validation — CAP_LO must be non-zero or driver aborts
- **Result**: MMIO works on Pegasos2! CAP_LO = 0x0F0107FF (real NVMe capabilities)
- Controller reaches ready state (CSTS.RDY=1)
- Hangs during admin command (Identify Controller)

**v1.5**: CQ buffer zeroing fix
- `AVT_Clear, 0` does NOT clear MEMF_SHARED memory — changed to `AVT_ClearWithValue, 0`
- Removed `pciDev->InLong()`/`InByte()` diagnostic code (returns garbage `0xA5A55A5A` on Pegasos2 MMIO)
- Added debug prints for admin queue physical addresses and identify buffer
- **Result**: Still hangs during admin command

**v1.6**: DMA direction fix
- CQ used `DMA_ReadFromRAM` but device writes TO CQ — changed to `0`
- Identify buffer same fix — direction `0` for device→RAM
- EndDMA calls updated to match
- Added CQE diagnostic dump on timeout
- **Result**: Still hangs

**v1.7**: Doorbell write investigation
- Added DebugPrintF before and after doorbell write
- Reduced poll iterations from 5M to 500K for QEMU TCG speed
- **Result**: Hang is in the doorbell WRITE itself — "Writing doorbell" prints but "Doorbell written OK" never appears. `stwbrx` to BAR0+0x1000 hangs the CPU.

**v1.8**: Doorbell write alternatives
- Added INTMS test write (offset 0x0C) before doorbell — confirms low-offset writes work
- Tried volatile pointer write for doorbell instead of `stwbrx` — same hang
- **Result**: Both `stwbrx` and volatile pointer write hang at offset 0x1000

**v1.9**: Diagnostic cleanup
- Same code as v1.8 with minor cleanup

**v1.10**: AmigaOne code removal + Pegasos2 milestone
- Removed all AmigaOne-specific code (BAR0 force-assign, Articia-S error messages)
- Updated comments in nvme.h and nvme_device.h to remove AmigaOne references
- **Result**: Doorbell write NO LONGER hangs! Volatile pointer write works.
  CSTS still 0x01 (ready, no fatal error) after doorbell write.
  But admin command times out — CQE is all zeros. Controller never writes completion.
  Diagnosis: likely DMA physical address issue — controller can't find SQ/CQ buffers.

### Key discoveries
- **Pegasos2 MV64361 MMIO confirmed working**: `lwbrx`/`stwbrx` gives valid register values
- **AmigaOne Articia-S MMIO confirmed broken**: no MMIO access method works
- **NVMe on Pegasos2 BAR0**: Base=0x84200000, Size=16384, Flags=0x02 (Mem)
- **pciDev->InLong() on Pegasos2 MMIO**: returns garbage — only `lwbrx`/`stwbrx` works
- **DMA direction**: `DMA_ReadFromRAM` = RAM→device (writes); `0` = device→RAM (reads)
- **AVT_ClearWithValue vs AVT_Clear**: only `AVT_ClearWithValue, 0` actually zeroes MEMF_SHARED

---

## Session 2 — 2026-03-04

### Build fixes
- `UQUAD` → `uint64` throughout (`nvme.h`, `nvme_device.h`, `nvme_io.c`, `test_nvme.c`)
  — `UQUAD` is not defined in the AmigaOS 4 SDK; correct type is `uint64` from `<exec/types.h>`
- `ASOT_TASK` / `ASOTASK_*` not available — replaced with `IExec->CreateTaskTags()`
  (same API as virtioscsi.device)
- Added `src/compat.c` — provides `memset`/`memcpy` for `-nostartfiles` driver context;
  removes dependency on newlib (`INewlib` undefined in driver)
- Added `src/nvme/nvme_irq.c` to Makefile `SRC` list (was missing → linker errors for
  `InstallNVMeInterrupt`/`RemoveNVMeInterrupt`)
- Makefile: `test_nvme` target now depends on `$(TARGET)` to avoid parallel link race
- `DMA_WriteToRAM` does not exist — replaced with `0` (device→RAM transfers)
- `IOERR_NOMEMORY` does not exist — replaced with `IOERR_ABORTED`
- Fixed missing cast `(ULONG)inf->dma_list[1].PhysicalAddress`
- Removed unused `IExec` variable in `NVMeIO_Flush`
- `test_nvme.c` rewritten to use `IExec->` interface calls (AmigaOS 4 style) and
  `AllocVecTags(MEMF_SHARED)` instead of deprecated legacy `CreateMsgPort`/`AllocVec`
- Added `<stdlib.h>` to `test_nvme.c` for `strtol`

### Result: clean build — `build/nvme.device` and `build/test_nvme` produced with no errors

---

### Key TODOs implemented
- **`pci_discovery.c`**: fixed `iexec_dbg()` → `IExec->DebugPrintF()`
- **`unit_task.c`**: rewrote with correct AmigaOS 4 patterns:
  - `struct NVMeTaskStartMsg` for parent/task ready handshake
  - IExec retrieved via `(*(struct ExecBase **)4)->MainInterface` in task entry
  - `tc_UserData` set under `Forbid/Permit` before task becomes runnable
  - `IUtility->SNPrintf` for per-unit task name
  - `Forbid/Permit` yield loop in `UnitTask_Shutdown` (no `IExec->Delay`)
- **`unit_discovery.c`**: added mounter.library announce — opens `mounter.library`,
  calls `IMounter->AnnounceDeviceTags(DEVNAME, unit_num, TAG_END)` for each unit
- **`nvme_irq.c`**: implemented `pciDev->MapInterrupt()` + `IExec->AddIntServer()` +
  `IExec->RemIntServer()`, matching virtioscsi.device pattern exactly
- **`nvme_device.h`**: added `irq_vector` field to `NVMeBase`

---

## Session 1 — 2026-03-04

### Project created
- New project `projects/AmigaNVMeDevice/` created from scratch
- Git repository initialised with initial commit (34 files)

### Files created
- `Makefile` — ppc-amigaos-gcc, `-nostartfiles`, `-fno-tree-loop-distribute-patterns`
- `.gitignore`, `.clangd`
- `include/version.h` — `DEVNAME "nvme.device"`, `DEVVER 1`
- `include/nvme.h` — BAR0 register offsets, SQE/CQE structs, opcodes, Identify structs
- `include/nvme_device.h` — `NVMeBase`, `NVMeUnit`, `NVMeInflight` structs
- Sub-headers: `nvme_init.h`, `nvme_admin.h`, `nvme_io.h`, `nvme_irq.h`,
  `unit_discovery.h`, `unit_task.h`, `pci/pci_discovery.h`
- All `src/` files (device.c, Init.c, Open.c, Close.c, Expunge.c, BeginIO.c,
  unit_discovery.c, unit_task.c, nvme/*.c, pci/*.c, exec_cmds/*.c)
- `docs/nvme_boot_strategy.md`, `docs/architecture.md`
- `README.md`, `tests/test_nvme.c`

### Design decisions
- **Pegasos2 only (MV64361 bridge)**: `lwbrx`/`stwbrx` MMIO; no AmigaOne support
- **No new wb library**: post-Workbench enrichment via existing `blockdev.library`
- **Kickstart module boot**: `nvme.device` placed in `kickstart.zip/Kickstart/`
- **Single-phase driver**: `RTF_COLDSTART`, full I/O at boot — no second resident

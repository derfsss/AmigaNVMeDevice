#ifndef NVME_IO_H
#define NVME_IO_H

/*
 * nvme_io.h — I/O queue submission, flush, harvest, and bounded waits.
 *
 * Each NVMeUnit owns a dedicated I/O SQ/CQ pair (queue ID = unit_num+1).
 * I/O commands are asynchronous: BeginIO queues an IORequest to the
 * unit's message port, the unit task calls NVMeIO_SubmitNoRing (below)
 * which reserves an inflight slot, and then rings the SQ tail doorbell; completion
 * is delivered by NVMeIO_Harvest, called from the unit task when the
 * ISR signals arrival of one or more CQEs (or on the polling tick).
 *
 * Data-transfer options depend on the transfer length and buffer
 * alignment (selected by should_use_bounce() in nvme_io.c):
 *
 *   Bounce path   — small (≤ NVME_DIRECT_MIN_PAGES × page_size) OR
 *                   unaligned buffer with size ≤ NVME_BOUNCE_SIZE.
 *                   CPU CopyMem between the user buffer and a pre-
 *                   pinned bounce, no per-I/O StartDMA.  The bounce is
 *                   cacheable: flushed after the copy-in on a write and
 *                   before the copy-out on a read (nvme_dma.h).
 *
 *   Direct path   — aligned buffer with size ≥ one page, or any
 *                   transfer > NVME_BOUNCE_SIZE.
 *                   StartDMA / GetDMAList on the user buffer using
 *                   the slot's pre-allocated DMAEntry pool (no per-I/O
 *                   AllocSysObject); build PRP1 / PRP2 or a PRP list;
 *                   EndDMA in Harvest.  StartDMA/EndDMA do the cache
 *                   maintenance for the user buffer.
 *
 * All PRP values are 64-bit device-physical addresses (little-endian in
 * the SQE).
 *
 * PRP rules (NVMe 1.4 §4.3):
 *   - transfer fits in one page  → PRP1 = page phys, PRP2 = 0
 *   - transfer fits in two pages → PRP1 = page1 phys, PRP2 = page2 phys
 *   - transfer > two pages       → PRP1 = page1 phys,
 *                                  PRP2 = phys of a pre-allocated PRP
 *                                  list page holding the remainder
 *
 * Timeouts: a command that exceeds NVME_IO_TIMEOUT_SECS is aborted; if
 * the controller does not complete it even then, the controller is reset.
 * Its IORequest is replied, and its buffer released, only once the
 * controller can no longer write to it.
 */

#include "nvme_device.h"
#include <exec/io.h>

/*
 * NVMeIO_SubmitNoRing — reserve an inflight slot and build an NVMe Read or
 * Write SQE.  `byte_offset`, `data` and `length` say what to transfer
 * (ioreq's own fields are not looked at, so that one request can be split
 * over several commands); the caller has checked range and alignment, and
 * `length` is at most ctrl->max_transfer_bytes.  A transfer larger than
 * NVME_BOUNCE_SIZE needs a 4-byte aligned buffer (PRP rule).
 *
 * With `sync` the completion does not reply ioreq; the caller waits for
 * NVMeIO_SlotDone and reads inflight[slot].result.
 *
 * Context: unit task only.  Must not be called from ISR.
 *
 * Returns >= 0 — submitted.  With `sync`, the slot number + 1.
 *           -1 — no free slot.  Caller waits (NVMeIO_WaitUntil with
 *                NVMeIO_AnySlotFree) and retries.
 *         < -1 — hard error (io_Error already set, caller replies now).
 *
 * Does NOT ring the SQ tail doorbell: the caller MUST follow up with
 * NVMeIO_RingSQ (or NVMeIO_WaitUntil, which does it).
 */
LONG NVMeIO_SubmitNoRing(struct NVMeBase *devBase, struct NVMeUnit *unit,
                         struct IOStdReq *ioreq, BOOL is_write,
                         uint64 byte_offset, APTR data, ULONG length,
                         BOOL sync);

/*
 * NVMeIO_RingSQ — publish the unit's current SQ tail to the controller
 * via a doorbell write.  Safe (and idempotent) to call when no new
 * SQEs have been placed since the last ring.
 *
 * Context: unit task only (the tail counter is per-unit and unlocked).
 */
void NVMeIO_RingSQ(struct NVMeUnit *unit);

/*
 * NVMeIO_Flush — submit an NVMe Flush (opcode 0x00) on unit's I/O queue.
 * Same slot/async semantics as Submit; returns 0 on success, <0 on error.
 */
LONG NVMeIO_Flush(struct NVMeBase *devBase, struct NVMeUnit *unit,
                  struct IOStdReq *ioreq);

/*
 * NVMeIO_SubmitAndWait — synchronous variant for internal-to-driver
 * I/O commands that need to block the unit task until the controller
 * replies.  Used by the SCSI translation layer (SYNCHRONIZE CACHE,
 * UNMAP) where the SCSI response depends on the NVMe status.
 *
 * Caller supplies a pre-built SQE (opcode + nsid + prp1/prp2 + cdw10-15);
 * the CID is assigned internally.  The slot is flagged `sync`
 * so the ordinary Harvest path does not ReplyMsg the owning IORequest —
 * the caller owns that and will reply it once it has translated the
 * NVMe status into SCSI fields.
 *
 * Context: unit task only.
 *
 * Returns 0 or the io_Error value the NVMe status translates to.
 */
LONG NVMeIO_SubmitAndWait(struct NVMeBase *devBase, struct NVMeUnit *unit,
                          struct IOStdReq *ioreq, struct nvme_sqe *sqe);

/*
 * NVMeIO_Harvest — drain all pending CQEs on unit's I/O CQ.
 *
 * Context: unit task only.  For each CQE whose phase bit matches the
 * expected value:
 *   - Match CID back to an inflight slot
 *   - Translate NVMe status → io_Error
 *   - Copy bounce → user buffer (on read completions) or EndDMA
 *   - Call ReplyMsg on the held IORequest
 * The CQ head doorbell is written once after the drain.  Unmasking the
 * interrupt vector is the caller's job (the event loop does it right
 * before it sleeps).
 */
void NVMeIO_Harvest(struct NVMeBase *devBase, struct NVMeUnit *unit);

/* ------------------------------------------------------------------ */
/* Bounded waits                                                       */
/* ------------------------------------------------------------------ */

typedef BOOL (*NVMeIO_Pred)(struct NVMeUnit *unit, APTR arg);

/* Predicates for NVMeIO_WaitUntil. */
BOOL NVMeIO_AnySlotFree(struct NVMeUnit *unit, APTR unused);
BOOL NVMeIO_NoneInflight(struct NVMeUnit *unit, APTR unused);
BOOL NVMeIO_SlotDone(struct NVMeUnit *unit, APTR slot_as_ptr); /* inflight[slot].ioreq == NULL */

/*
 * NVMeIO_WaitUntil — publish batched SQEs, then harvest, run the watchdog
 * and sleep until `pred` is TRUE.  Always returns: the watchdog ends every
 * command in bounded time.  Unmasks the interrupt before each sleep.
 *
 * Context: unit task only.
 */
void NVMeIO_WaitUntil(struct NVMeBase *devBase, struct NVMeUnit *unit,
                      NVMeIO_Pred pred, APTR arg);

/* Watchdog tick while I/O is in flight and interrupts do the waking. */
#define NVME_WATCHDOG_TICK_US  1000000u

/*
 * NVMeIO_Sleep — the unit task's one sleep primitive.  Waits for the
 * ISR signal, any bits in `extra_mask`, and — when `tick_us` is
 * non-zero — a timer.device tick of that length (used as the
 * polling-mode CQ tick and as the deadline guard).  Falls back to a
 * Forbid/Permit yield-poll if timer.device could not be opened.
 * Returns the signals received.
 */
ULONG NVMeIO_Sleep(struct NVMeBase *devBase, struct NVMeUnit *unit,
                   ULONG extra_mask, ULONG tick_us);

/*
 * NVMeIO_Watchdog — recovery.  Cheap when there is nothing to do; call it
 * on every pass of a loop that waits.
 *
 *   - commands older than NVME_IO_TIMEOUT_SECS: Abort, and if that does
 *     not complete them within NVME_ABORT_GRACE_SECS, reset the controller;
 *   - a controller that is gone, in a fatal state or not ready while we
 *     have commands in flight: reset it at once;
 *   - after a reset (ours or another unit's): fail what was in flight with
 *     TDERR_NotSpecified and re-create this unit's queues.
 */
void NVMeIO_Watchdog(struct NVMeBase *devBase, struct NVMeUnit *unit);

#endif /* NVME_IO_H */

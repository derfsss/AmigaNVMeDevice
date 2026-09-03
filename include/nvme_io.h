#ifndef NVME_IO_H
#define NVME_IO_H

/*
 * nvme_io.h — I/O queue submission, flush, harvest, and bounded waits.
 *
 * Each NVMeUnit owns a dedicated I/O SQ/CQ pair (queue ID = unit_num+1).
 * I/O commands are asynchronous: BeginIO queues an IORequest to the
 * unit's message port, the unit task calls NVMeIO_Submit (below) which
 * reserves an inflight slot and rings the SQ tail doorbell; completion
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
 * Timeouts: every wait is bounded by the time base (NVME_IO_TIMEOUT_SECS).
 * A command that times out has its slot parked as a "zombie" — the
 * controller still owns the CID, so the slot is not reused until the CQE
 * arrives — and a best-effort Admin Abort is issued.
 */

#include "nvme_device.h"
#include <exec/io.h>

/*
 * NVMeIO_Submit — reserve an inflight slot, build an NVMe Read or Write
 * SQE for ioreq, and ring the SQ tail doorbell.
 *
 * Context: unit task only.  Must not be called from ISR.
 *
 * Returns  0 — slot reserved, IORequest held; completion will arrive via
 *               NVMeIO_Harvest → ReplyMsg.
 *         -1 — no free slot.  Caller should wait (NVMeIO_WaitUntil with
 *              NVMeIO_AnySlotFree) and retry.
 *       < -1 — hard error (io_Error already set, caller replies now).
 *
 * Internally this is a wrapper that calls NVMeIO_SubmitNoRing followed
 * immediately by NVMeIO_RingSQ; callers that need to batch several
 * submissions behind a single doorbell write should invoke those two
 * primitives directly instead.
 */
LONG NVMeIO_Submit(struct NVMeBase *devBase, struct NVMeUnit *unit,
                   struct IOStdReq *ioreq, BOOL is_write);

/*
 * NVMeIO_SubmitNoRing — identical semantics to NVMeIO_Submit but does
 * NOT ring the SQ tail doorbell.  The caller MUST follow up with a
 * call to NVMeIO_RingSQ(unit) before any submitted command can make
 * progress on the device; failing to ring leaves the I/O stalled.
 */
LONG NVMeIO_SubmitNoRing(struct NVMeBase *devBase, struct NVMeUnit *unit,
                         struct IOStdReq *ioreq, BOOL is_write);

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
 * the CID is assigned internally.  The slot is flagged `suppress_reply`
 * so the ordinary Harvest path does not ReplyMsg the owning IORequest —
 * the caller owns that and will reply it once it has translated the
 * NVMe status into SCSI fields.
 *
 * Context: unit task only.
 *
 * Returns the NVMe 16-bit status word (0 = success; 0xFFFE = no free
 * slot; 0xFFFD = timeout; 0xFFxx = device-side NVMe error).
 */
UWORD NVMeIO_SubmitAndWait(struct NVMeBase *devBase, struct NVMeUnit *unit,
                           struct IOStdReq *ioreq, struct nvme_sqe *sqe);

/*
 * NVMeIO_Harvest — drain all pending CQEs on unit's I/O CQ.
 *
 * Context: unit task only.  For each CQE whose phase bit matches the
 * expected value:
 *   - Match CID back to an inflight slot (a zombie slot is released)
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
BOOL NVMeIO_AnySlotFree(struct NVMeUnit *unit, APTR unused);   /* a non-zombie free slot */
BOOL NVMeIO_SlotDone(struct NVMeUnit *unit, APTR slot_as_ptr); /* inflight[slot].ioreq == NULL */

/*
 * NVMeIO_WaitUntil — harvest, test `pred`, and if not yet satisfied
 * sleep until the ISR signals a completion or the polling tick fires,
 * repeating until `pred` is TRUE or `timeout_secs` have elapsed on the
 * time base.  Unmasks the interrupt vector before each sleep.
 *
 * Context: unit task only.  Returns TRUE if pred was satisfied.
 */
BOOL NVMeIO_WaitUntil(struct NVMeBase *devBase, struct NVMeUnit *unit,
                      NVMeIO_Pred pred, APTR arg, ULONG timeout_secs);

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
 * NVMeIO_TimeoutSlot — park a timed-out slot: release its DMA pin,
 * mark it zombie (the CID stays reserved until the CQE arrives), bump
 * the timeout counter, and issue a best-effort Admin Abort.  Does NOT
 * reply the IORequest; the caller still holds that pointer and does.
 */
void NVMeIO_TimeoutSlot(struct NVMeBase *devBase, struct NVMeUnit *unit,
                        LONG slot);

/*
 * NVMeIO_CheckTimeouts — for every asynchronous inflight slot older
 * than NVME_IO_TIMEOUT_SECS, park it and reply its IORequest with
 * IOERR_ABORTED.  Called by the event loop's watchdog tick.
 */
void NVMeIO_CheckTimeouts(struct NVMeBase *devBase, struct NVMeUnit *unit);

#endif /* NVME_IO_H */

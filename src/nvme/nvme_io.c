/*
 * nvme_io.c — I/O SQ submission, Flush, CQ harvesting, bounded waits.
 *
 * The I/O hot path for every namespace.  A unit has NVME_MAX_INFLIGHT
 * pipelined command slots, each with its own pre-allocated bounce
 * buffer, PRP list page, and DMAEntry pool.  Submission is split into
 * two primitives so that callers can batch:
 *
 *   NVMeIO_SubmitNoRing — reserve a slot, build the SQE, advance the
 *                         shadow SQ tail.  Does NOT write the doorbell.
 *   NVMeIO_RingSQ       — publish the shadow tail to the controller.
 *
 * NVMeIO_Submit is a convenience wrapper that does both back-to-back.
 *
 * NVMeIO_Harvest drains the CQ: match CID to slot, translate status,
 * reply the held IORequest, and write the CQ-head doorbell once.
 *
 * Coherency (see include/nvme_dma.h): every SQE and PRP-list entry is
 * flushed after it is written; every CQE is flushed before it is read;
 * a bounce buffer is flushed after the copy-in on a write and before
 * the copy-out on a read.  On a cache-inhibited ring those calls are
 * no-ops; on a non-snooping machine they are what makes the driver
 * work at all.
 *
 * Transfer strategy — see should_use_bounce() below.  PRP construction
 * follows NVMe 1.4 §4.3 rules — see nvme_io.h for the one / two / >two-
 * page branching table.
 */

#include "nvme_io.h"
#include "nvme_admin.h"
#include "nvme_device.h"
#include "nvme_status.h"
#include <exec/exec.h>
#include <exec/execbase.h>
#include <exec/memory.h>
#include <devices/newstyle.h>
#include <devices/timer.h>
#include <string.h>

/* NVMe DMA buffer accesses (SQE writes, CQE reads) must use LE byte-swap on PPC */
static inline void dma_w32(void *addr, ULONG val)
{
    __asm__ volatile ("stwbrx %0, 0, %1" : : "r"(val), "r"(addr) : "memory");
}

static inline ULONG dma_r32(const void *addr)
{
    ULONG val;
    __asm__ volatile ("lwbrx %0, 0, %1" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

/* Write a SQE into the unit's SQ at the current shadow tail and push it
 * out of the cache (nvme_dma.h rule 1). */
static void place_sqe(struct NVMeUnit *unit, const struct nvme_sqe *src)
{
    const ULONG *s   = (const ULONG *)src;
    ULONG        off = (ULONG)unit->io_sq_tail * NVME_SQE_SIZE;
    ULONG       *d   = (ULONG *)((UBYTE *)unit->io_sq.virt + off);
    for (int i = 0; i < 16; i++)
        dma_w32(&d[i], s[i]);
    NVMe_DmaFlush(&unit->io_sq, off, NVME_SQE_SIZE);
}

/* Find a free, non-zombie inflight slot for unit. Returns index or -1. */
static LONG find_free_slot(struct NVMeUnit *unit)
{
    for (int i = 0; i < NVME_MAX_INFLIGHT; i++) {
        if (unit->inflight[i].ioreq == NULL && !unit->inflight[i].zombie)
            return i;
    }
    return -1;
}

static inline void stamp_submit(struct NVMeInflight *inf)
{
    uint64 tbr = nvme_read_tbr();
    inf->submit_ticks_hi = (uint32)(tbr >> 32);
    inf->submit_ticks_lo = (uint32)(tbr & 0xFFFFFFFFu);
}

static inline uint64 submit_ticks(const struct NVMeInflight *inf)
{
    return ((uint64)inf->submit_ticks_hi << 32) | (uint64)inf->submit_ticks_lo;
}

/*
 * Pick the DMA path for this transfer.
 *
 * The bounce path amortises a persistent DMA pin: at submit time we
 * only pay a CopyMem between the user buffer and a pre-pinned bounce
 * plus a cache flush of the same length.
 *
 * The direct path skips the copy but pays StartDMA/GetDMAList/EndDMA
 * per I/O.  On AmigaOS 4 those calls include cache-maintenance work
 * proportional to the buffer size, plus a fixed setup cost that tends
 * to dominate for tiny transfers.
 *
 * Heuristic:
 *   - byte_length > NVME_BOUNCE_SIZE      → direct (must — the bounce
 *                                           is too small to hold it).
 *   - byte_length < NVME_DIRECT_MIN_SIZE  → bounce (the fixed setup
 *                                           cost of StartDMA dominates).
 *   - unaligned buffer                    → bounce (simpler PRP list
 *                                           from a single contiguous
 *                                           allocation).
 *   - aligned medium transfer             → direct.
 *
 * The crossover was measured on QEMU, where cache operations are free;
 * it should be re-measured on hardware (review M9).
 */
static BOOL should_use_bounce(ULONG byte_length, APTR data_virt,
                              ULONG page_size)
{
    if (byte_length > NVME_BOUNCE_SIZE)
        return FALSE;

    ULONG min_direct = NVME_DIRECT_MIN_PAGES * page_size;
    if (byte_length < min_direct)
        return TRUE;

    ULONG page_offset = ((ULONG)data_virt) & (page_size - 1);
    return (page_offset != 0);
}

/*
 * NVMeIO_RingSQ — publish the current shadow tail to the device.
 * Idempotent; the doorbell register tolerates redundant writes of the
 * same value.  nvme_w32 issues `sync` before the store, so every SQE
 * and PRP-list store (and its flush) is globally performed first.
 */
void NVMeIO_RingSQ(struct NVMeUnit *unit)
{
    struct NVMeController *ctrl = unit->ctrl;
    NVME_W32_DB(ctrl->pciDevice, ctrl->iobase,
                NVME_SQ_TAIL_DB(unit->queue_id, ctrl->cap_dstrd),
                unit->io_sq_tail);
}

/* Release a slot's direct-DMA pin (and any per-I/O DMAEntry array). */
static void release_direct_dma(struct ExecIFace *IExec, struct NVMeInflight *inf)
{
    if (inf->use_bounce || !inf->dma_list)
        return;
    BOOL  is_pool    = (inf->dma_flags & 0x80000000u) != 0;
    ULONG end_flags  = inf->dma_flags & ~0x80000000u;
    IExec->EndDMA(inf->dma_buf, inf->dma_size, end_flags);
    NVME_LEAK_DEC(nvme_leak_dma);
    if (!is_pool) {
        IExec->FreeSysObject(ASOT_DMAENTRY, inf->dma_list);
        NVME_LEAK_DEC(nvme_leak_dmaentry);
    }
    inf->dma_list = NULL;
}

/*
 * NVMeIO_SubmitNoRing — reserve a slot and build the SQE without
 * ringing the SQ doorbell.  Callers batch-ring via NVMeIO_RingSQ.
 */
LONG NVMeIO_SubmitNoRing(struct NVMeBase *devBase, struct NVMeUnit *unit,
                         struct IOStdReq *ioreq, BOOL is_write)
{
    struct NVMeController *ctrl  = unit->ctrl;
    struct ExecIFace      *IExec = devBase->IExec;

    LONG slot = find_free_slot(unit);
    if (slot < 0)
        return -1; /* no free slot — caller waits and retries */

    /* Compute LBA and block count from IOStdReq */
    uint64 byte_offset;
    ULONG byte_length = ioreq->io_Length;

    if (ioreq->io_Command == TD_READ64 || ioreq->io_Command == TD_WRITE64 ||
        ioreq->io_Command == NSCMD_TD_READ64 || ioreq->io_Command == NSCMD_TD_WRITE64 ||
        ioreq->io_Command == NSCMD_ETD_READ64 || ioreq->io_Command == NSCMD_ETD_WRITE64) {
        /* 64-bit offset: io_Offset = low 32 bits, io_Actual = high 32 bits */
        byte_offset = ((uint64)ioreq->io_Actual << 32) | (uint64)ioreq->io_Offset;
    } else {
        byte_offset = (uint64)ioreq->io_Offset;
    }

    /* Reject anything not block-aligned rather than silently rounding:
     * a truncated nlb would report io_Actual == io_Length for a partial
     * transfer, which a filesystem has no way to detect. */
    ULONG block_mask = unit->block_size - 1;
    if ((ULONG)(byte_offset & block_mask) != 0) {
        ioreq->io_Error  = IOERR_BADADDRESS;
        ioreq->io_Actual = 0;
        return -5;
    }
    if ((byte_length & block_mask) != 0 ||
        (byte_length != 0 && ioreq->io_Data == NULL)) {
        ioreq->io_Error  = IOERR_BADLENGTH;
        ioreq->io_Actual = 0;
        return -5;
    }

    uint64 start_lba = byte_offset >> unit->block_shift;
    ULONG nlb        = (byte_length >> unit->block_shift); /* block count */
    if (nlb == 0) {
        ioreq->io_Error  = 0;
        ioreq->io_Actual = 0;
        return -2; /* nothing to do */
    }
    /* CDW12 NLB is a 16-bit zeroes-based field, so 65536 blocks is the
     * absolute ceiling per command.  The MDTS chunking in dispatch_rw
     * (2 MiB cap = 4096 blocks at 512 B) keeps real traffic far below
     * this; reject rather than mask if a future caller bypasses it. */
    if (nlb > 0x10000UL) {
        ioreq->io_Error  = IOERR_BADLENGTH;
        ioreq->io_Actual = 0;
        return -5;
    }

    struct NVMeInflight *inf = &unit->inflight[slot];
    inf->ioreq    = ioreq;
    inf->is_write = is_write;
    inf->use_bounce = FALSE;
    inf->dma_list   = NULL;
    inf->bounce_user_buf = NULL;
    inf->bounce_user_len = 0;
    inf->suppress_reply  = FALSE;

    APTR   data_virt = ioreq->io_Data;
    ULONG  prp1_phys, prp2_phys;
    ULONG  page_size = ctrl->page_size;

    if (should_use_bounce(byte_length, data_virt, page_size)) {
        struct NVMeDmaBuf *bb = &unit->bounce[slot];

        unit->stats.bounce_hits++;
        inf->use_bounce = TRUE;
        /* Snapshot the user-buffer destination so Harvest's copy-back
         * works even if the caller later mutates its IORequest (the
         * MDTS chunking path in unit_task.c does exactly this). */
        inf->bounce_user_buf = data_virt;
        inf->bounce_user_len = byte_length;

        /* Exec's CopyMem is the optimised block copy; compat.c's
         * fallback memcpy is a byte loop.  The bounce is ordinary
         * cacheable RAM: after copying in, flush so the controller reads
         * what we wrote (nvme_dma.h rule 1). */
        if (is_write) {
            IExec->CopyMem(data_virt, bb->virt, byte_length);
            NVMe_DmaFlush(bb, 0, byte_length);
        }

        prp1_phys = bb->phys;

        /* Build PRP2 (or a PRP list) when the transfer spans more than
         * one page.  The bounce buffer is a single contiguous physical
         * allocation (AVT_Contiguous, verified at alloc) so the k-th
         * page is simply phys + k*page_size. */
        if (byte_length <= page_size) {
            prp2_phys = 0;
        } else if (byte_length <= 2 * page_size) {
            prp2_phys = prp1_phys + page_size;
        } else {
            ULONG num_pages   = (byte_length + page_size - 1) / page_size;
            ULONG extra_pages = num_pages - 1;   /* pages after PRP1 */
            ULONG max_prp     = page_size / 8;

            if (extra_pages > max_prp) {
                DPRINTF(IExec, "[nvme.device:io] bounce PRP list overflow:"
                        " %lu bytes → %lu extra pages > %lu\n",
                        byte_length, extra_pages, max_prp);
                inf->ioreq      = NULL;
                ioreq->io_Error = IOERR_BADLENGTH;
                return -4;
            }

            struct NVMeDmaBuf *pl = &unit->prp_list[slot];
            ULONG *prp_list = (ULONG *)pl->virt;
            for (ULONG p = 0; p < extra_pages; p++) {
                ULONG page_phys = prp1_phys + (p + 1) * page_size;
                dma_w32(&prp_list[p * 2],     page_phys);
                dma_w32(&prp_list[p * 2 + 1], 0);
            }
            NVMe_DmaFlush(pl, 0, extra_pages * 8);
            prp2_phys = pl->phys;
            unit->stats.prp_list_hits++;
        }
    } else {
        unit->stats.direct_dma_hits++;
        /* Direct DMA — StartDMA on the user buffer itself.
         *   DMA_ReadFromRAM = device reads from RAM (write command)
         *   0               = device writes to RAM (read command)
         * StartDMA flushes (or invalidates) the user buffer, EndDMA in
         * Harvest does the matching operation — this is the documented
         * per-transfer contract and needs no help from us.
         *
         * We reuse the slot's pre-allocated DMAEntry pool whenever the
         * reported entry count fits; a per-I/O AllocSysObjectTags call
         * is used as a safety fallback for the rare case where the user
         * buffer is so fragmented that it exceeds dma_entry_pool_capacity.
         * `dma_list_is_pool` is encoded in the top bit of dma_flags so
         * Harvest knows whether to FreeSysObject.
         *
         * We never cache StartDMA pins across I/Os: the OS gives no
         * signal when the caller frees its buffer, and EndDMA on freed
         * pages runs `dcbi` over unmapped memory (history.md Session 10). */
        ULONG flags = is_write ? DMA_ReadFromRAM : 0;
        ULONG entries = IExec->StartDMA(data_virt, byte_length, flags);
        if (entries == 0) {
            inf->ioreq = NULL;
            ioreq->io_Error = IOERR_ABORTED;
            return -3;
        }
        NVME_LEAK_INC(nvme_leak_dma);

        struct DMAEntry *dma_list = NULL;
        BOOL dma_list_is_pool = FALSE;

        if (entries <= unit->dma_entry_pool_capacity &&
            unit->dma_entry_pool[slot] != NULL) {
            dma_list         = unit->dma_entry_pool[slot];
            dma_list_is_pool = TRUE;
        } else {
            dma_list = IExec->AllocSysObjectTags(ASOT_DMAENTRY,
                ASODMAE_NumEntries, entries, TAG_DONE);
            if (!dma_list) {
                IExec->EndDMA(data_virt, byte_length, flags);
                NVME_LEAK_DEC(nvme_leak_dma);
                inf->ioreq = NULL;
                ioreq->io_Error = IOERR_ABORTED;
                return -3;
            }
            NVME_LEAK_INC(nvme_leak_dmaentry);
        }

        IExec->GetDMAList(data_virt, byte_length, flags, dma_list);
        inf->dma_list    = dma_list;
        inf->dma_flags   = flags | (dma_list_is_pool ? 0x80000000u : 0u);
        inf->dma_buf     = data_virt;
        inf->dma_phys    = (ULONG)dma_list[0].PhysicalAddress;
        inf->dma_size    = byte_length;
        inf->dma_entries = entries;

        prp1_phys = inf->dma_phys;

        /* Build PRP2 / PRP list (NVMe 1.4 §4.3) by walking the scatter-
         * gather list: for every host-page boundary past PRP1's
         * coverage, emit a PRP-list entry pointing at that page.  Each
         * DMA entry is physically contiguous for BlockLength bytes.
         *
         *   pg == 0 → transfer fits in PRP1 alone → PRP2 = 0.
         *   pg == 1 → PRP2 = that page's physical address directly.
         *   pg >  1 → PRP2 = phys of our PRP list page. */
        ULONG page_mask        = page_size - 1;
        ULONG prp1_offset      = prp1_phys & page_mask;
        ULONG first_page_bytes = (prp1_offset == 0) ? page_size
                                                    : (page_size - prp1_offset);
        ULONG max_prp_entries  = page_size / 8;  /* 64-bit entries */

        if (byte_length <= first_page_bytes) {
            prp2_phys = 0;
        } else {
            struct NVMeDmaBuf *pl = &unit->prp_list[slot];
            ULONG *prp_list = (ULONG *)pl->virt;
            ULONG  pg       = 0;
            ULONG  first_extra_phys = 0;
            ULONG  global_off       = 0;   /* bytes consumed so far */
            BOOL   overflow         = FALSE;

            for (ULONG e = 0; e < inf->dma_entries; e++) {
                ULONG ebase     = (ULONG)inf->dma_list[e].PhysicalAddress;
                ULONG elen      = (ULONG)inf->dma_list[e].BlockLength;
                ULONG entry_end = global_off + elen;

                if (entry_end <= first_page_bytes) {
                    global_off = entry_end;
                    continue;
                }

                ULONG scan = (global_off < first_page_bytes)
                           ? first_page_bytes : global_off;

                while (scan < entry_end) {
                    ULONG page_phys = ebase + (scan - global_off);

                    if (pg == 0)
                        first_extra_phys = page_phys;

                    if (pg >= max_prp_entries) {
                        overflow = TRUE;
                        break;
                    }
                    dma_w32(&prp_list[pg * 2],     page_phys);
                    dma_w32(&prp_list[pg * 2 + 1], 0);
                    pg++;
                    scan += page_size;
                }
                global_off = entry_end;
                if (overflow) break;
            }

            if (overflow) {
                DPRINTF(IExec, "[nvme.device:io] PRP list overflow:"
                        " %lu-byte transfer needs more than %lu PRP entries\n",
                        byte_length, max_prp_entries);
                release_direct_dma(IExec, inf);
                inf->ioreq    = NULL;
                ioreq->io_Error = IOERR_BADLENGTH;
                return -4;
            }

            if (pg == 1) {
                prp2_phys = first_extra_phys;
            } else {
                NVMe_DmaFlush(pl, 0, pg * 8);
                prp2_phys = pl->phys;
                unit->stats.prp_list_hits++;
            }
        }
    }

    /* Assign command ID = (slot + 1) to avoid 0 */
    UWORD cid = (UWORD)(slot + 1);
    inf->cmd_id = cid;

    /* Build I/O SQE and write with LE byte-swap */
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.cdw0    = (is_write ? NVME_CMD_WRITE : NVME_CMD_READ) | ((ULONG)cid << 16);
    sqe.nsid    = unit->nsid;
    sqe.prp1_lo = prp1_phys;
    sqe.prp1_hi = 0;
    sqe.prp2_lo = prp2_phys;
    sqe.prp2_hi = 0;
    sqe.cdw10   = (ULONG)(start_lba & 0xFFFFFFFF);
    sqe.cdw11   = (ULONG)(start_lba >> 32);
    sqe.cdw12   = (nlb - 1) & 0xFFFF;

    place_sqe(unit, &sqe);

    DPRINTF(IExec, "[nvme.device:io] Submit: %s slot=%ld lba=%lu nlb=%lu\n",
                       is_write ? "WRITE" : "READ", slot,
                       (ULONG)(start_lba & 0xFFFFFFFF), nlb);

    stamp_submit(inf);

    if (is_write) {
        unit->stats.writes++;
        unit->stats.write_bytes += (uint64)byte_length;
    } else {
        unit->stats.reads++;
        unit->stats.read_bytes  += (uint64)byte_length;
    }
    unit->stats.inflight_current++;
    if (unit->stats.inflight_current > unit->stats.inflight_peak)
        unit->stats.inflight_peak = unit->stats.inflight_current;

    /* Advance the shadow SQ tail.  The caller publishes it via
     * NVMeIO_RingSQ so that bursts share a single doorbell write. */
    unit->io_sq_tail = (unit->io_sq_tail + 1) % unit->queue_depth;

    return 0; /* submitted; Harvest will ReplyMsg when done */
}

LONG NVMeIO_Submit(struct NVMeBase *devBase, struct NVMeUnit *unit,
                   struct IOStdReq *ioreq, BOOL is_write)
{
    LONG rc = NVMeIO_SubmitNoRing(devBase, unit, ioreq, is_write);
    if (rc == 0)
        NVMeIO_RingSQ(unit);
    return rc;
}

LONG NVMeIO_Flush(struct NVMeBase *devBase, struct NVMeUnit *unit,
                  struct IOStdReq *ioreq)
{
    struct ExecIFace *IExec = devBase->IExec;

    LONG slot = find_free_slot(unit);
    if (slot < 0) {
        DPRINTF(IExec, "[nvme.device:io] Flush: no free slot\n");
        return -1;
    }

    UWORD cid = (UWORD)(slot + 1);
    struct NVMeInflight *inf = &unit->inflight[slot];
    inf->ioreq           = ioreq;
    inf->cmd_id          = cid;
    inf->is_write        = FALSE;
    inf->use_bounce      = FALSE;
    inf->dma_list        = NULL;
    inf->bounce_user_buf = NULL;
    inf->bounce_user_len = 0;
    inf->suppress_reply  = FALSE;

    struct nvme_sqe sqe_flush;
    memset(&sqe_flush, 0, sizeof(sqe_flush));
    sqe_flush.cdw0 = NVME_CMD_FLUSH | ((ULONG)cid << 16);
    sqe_flush.nsid = unit->nsid;

    place_sqe(unit, &sqe_flush);

    DPRINTF(IExec, "[nvme.device:io] Flush: slot=%ld cid=%u tail=%u\n",
            slot, cid, unit->io_sq_tail);

    stamp_submit(inf);
    unit->stats.flushes++;
    unit->stats.inflight_current++;
    if (unit->stats.inflight_current > unit->stats.inflight_peak)
        unit->stats.inflight_peak = unit->stats.inflight_current;

    unit->io_sq_tail = (unit->io_sq_tail + 1) % unit->queue_depth;
    /* Flush is a control command — the caller expects it on the wire
     * immediately. */
    NVMeIO_RingSQ(unit);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Bounded waits                                                       */
/* ------------------------------------------------------------------ */

BOOL NVMeIO_AnySlotFree(struct NVMeUnit *unit, APTR unused)
{
    (void)unused;
    return find_free_slot(unit) >= 0;
}

BOOL NVMeIO_SlotDone(struct NVMeUnit *unit, APTR slot_as_ptr)
{
    LONG slot = (LONG)slot_as_ptr;
    return unit->inflight[slot].ioreq == NULL;
}

ULONG NVMeIO_Sleep(struct NVMeBase *devBase, struct NVMeUnit *unit,
                   ULONG extra_mask, ULONG tick_us)
{
    struct ExecIFace *IExec = devBase->IExec;
    ULONG mask = unit->io_signal_mask | extra_mask;

    if (tick_us == 0)
        return IExec->Wait(mask);

    if (!unit->timer_ok) {
        /* No timer.device: the legacy yield-poll.  Forbid/Permit is not
         * a scheduler yield on OS4 but it does let QEMU's main loop and
         * interrupts run; this path only exists so a unit still works
         * if OpenDevice("timer.device") failed. */
        IExec->Forbid();
        IExec->Permit();
        return IExec->SetSignal(0, mask) & mask;
    }

    if (!unit->timer_pending) {
        struct TimeRequest *tr = unit->timer_req;
        tr->Request.io_Command = TR_ADDREQUEST;
        tr->Time.Seconds       = tick_us / 1000000u;
        tr->Time.Microseconds  = tick_us % 1000000u;
        IExec->SendIO((struct IORequest *)tr);
        unit->timer_pending = TRUE;
    }
    mask |= unit->timer_mask;

    ULONG sig = IExec->Wait(mask);
    if (sig & unit->timer_mask) {
        while (IExec->GetMsg(unit->timer_port) != NULL)
            ;
        unit->timer_pending = FALSE;
    }
    return sig;
}

BOOL NVMeIO_WaitUntil(struct NVMeBase *devBase, struct NVMeUnit *unit,
                      NVMeIO_Pred pred, APTR arg, ULONG timeout_secs)
{
    struct NVMeController *ctrl = unit->ctrl;
    uint64 deadline = nvme_read_tbr() + nvme_secs_to_ticks(timeout_secs);

    for (;;) {
        NVMeIO_Harvest(devBase, unit);
        if (pred(unit, arg))
            return TRUE;
        if (nvme_read_tbr() >= deadline)
            return FALSE;

        /* Unmask before sleeping so a completion can wake us; the ISR
         * re-masks when it claims.  In polling mode the timer tick does
         * the waking; in IRQ mode the tick is only a deadline guard. */
        if (ctrl->irq_installed)
            nvme_w32(ctrl->iobase + NVME_REG_INTMC, 1);
        NVMeIO_Sleep(devBase, unit, 0,
                     ctrl->irq_installed ? 100000u : NVME_POLL_TICK_US);
    }
}

void NVMeIO_TimeoutSlot(struct NVMeBase *devBase, struct NVMeUnit *unit,
                        LONG slot)
{
    struct ExecIFace    *IExec = devBase->IExec;
    struct NVMeInflight *inf   = &unit->inflight[slot];

    DPRINTF(IExec, "[nvme.device:io] slot %ld cid %u timed out — parking\n",
            slot, inf->cmd_id);

    release_direct_dma(IExec, inf);
    inf->suppress_reply = FALSE;
    inf->ioreq          = NULL;
    inf->zombie         = TRUE;
    unit->zombies++;
    if (unit->stats.inflight_current > 0)
        unit->stats.inflight_current--;
    unit->stats.err_timeout++;

    /* Best effort; the slot stays parked until its CQE arrives either way. */
    NVMe_AbortCmd(unit->ctrl, unit->queue_id, inf->cmd_id);
}

void NVMeIO_CheckTimeouts(struct NVMeBase *devBase, struct NVMeUnit *unit)
{
    struct ExecIFace *IExec  = devBase->IExec;
    uint64            now    = nvme_read_tbr();
    uint64            budget = nvme_secs_to_ticks(NVME_IO_TIMEOUT_SECS);

    for (LONG i = 0; i < NVME_MAX_INFLIGHT; i++) {
        struct NVMeInflight *inf = &unit->inflight[i];
        if (!inf->ioreq || inf->suppress_reply)
            continue;   /* free, zombie, or owned by a synchronous waiter */
        if (now - submit_ticks(inf) < budget)
            continue;
        struct IOStdReq *req = inf->ioreq;
        NVMeIO_TimeoutSlot(devBase, unit, i);
        req->io_Error  = IOERR_ABORTED;
        req->io_Actual = 0;
        IExec->ReplyMsg((struct Message *)req);
    }
}

UWORD NVMeIO_SubmitAndWait(struct NVMeBase *devBase, struct NVMeUnit *unit,
                           struct IOStdReq *ioreq, struct nvme_sqe *sqe)
{
    struct ExecIFace *IExec = devBase->IExec;

    LONG slot = find_free_slot(unit);
    if (slot < 0) {
        /* Pipeline full — publish anything batched so it can complete,
         * then wait for a slot. */
        NVMeIO_RingSQ(unit);
        if (!NVMeIO_WaitUntil(devBase, unit, NVMeIO_AnySlotFree, NULL,
                              NVME_IO_TIMEOUT_SECS)) {
            DPRINTF(IExec, "[nvme.device:io] SubmitAndWait: no free slot\n");
            return 0xFFFEu;
        }
        slot = find_free_slot(unit);
    }

    UWORD cid = (UWORD)(slot + 1);
    struct NVMeInflight *inf = &unit->inflight[slot];
    inf->ioreq           = ioreq;
    inf->cmd_id          = cid;
    inf->is_write        = FALSE;
    inf->use_bounce      = FALSE;
    inf->dma_list        = NULL;
    inf->bounce_user_buf = NULL;
    inf->bounce_user_len = 0;
    inf->suppress_reply  = TRUE;  /* caller will reply after translating status */

    /* Embed the CID in cdw0[31:16] without disturbing the caller-supplied
     * opcode and fuse/PSDT bits in the low half. */
    sqe->cdw0 = (sqe->cdw0 & 0x0000FFFFu) | ((ULONG)cid << 16);

    place_sqe(unit, sqe);

    DPRINTF(IExec, "[nvme.device:io] SubmitAndWait: slot=%ld cid=%u opcode=0x%02lx tail=%u\n",
            slot, cid, (ULONG)(sqe->cdw0 & 0xFFu), unit->io_sq_tail);

    stamp_submit(inf);
    unit->stats.inflight_current++;
    if (unit->stats.inflight_current > unit->stats.inflight_peak)
        unit->stats.inflight_peak = unit->stats.inflight_current;

    unit->io_sq_tail = (unit->io_sq_tail + 1) % unit->queue_depth;
    NVMeIO_RingSQ(unit);

    /* Wait until Harvest releases our slot (it clears ioreq
     * unconditionally after processing; suppress_reply just stops the
     * ReplyMsg).  The translated status is in ioreq->io_Error. */
    if (NVMeIO_WaitUntil(devBase, unit, NVMeIO_SlotDone, (APTR)slot,
                         NVME_IO_TIMEOUT_SECS))
        return (ioreq->io_Error == 0) ? 0u : 0xFF00u;

    DPRINTF(IExec, "[nvme.device:io] SubmitAndWait: timeout (cid=%u slot=%ld)\n",
            cid, slot);
    NVMeIO_TimeoutSlot(devBase, unit, slot);
    return 0xFFFDu;
}

/* ISR counters — declared in nvme_irq.c */
extern volatile ULONG nvme_isr_count;
extern volatile ULONG nvme_isr_claimed;
extern volatile ULONG nvme_isr_not_ours;

void NVMeIO_Harvest(struct NVMeBase *devBase, struct NVMeUnit *unit)
{
    struct NVMeController *ctrl  = unit->ctrl;
    struct ExecIFace      *IExec = devBase->IExec;
    ULONG                  base  = ctrl->iobase;

    UBYTE *cq_base    = (UBYTE *)unit->io_cq.virt;
    ULONG  harvested  = 0;
    BOOL   head_moved = FALSE;

    while (1) {
        ULONG  off   = (ULONG)unit->io_cq_head * NVME_CQE_SIZE;
        UBYTE *entry = cq_base + off;
        /* Drop any stale copy of this line before reading what the
         * controller wrote (nvme_dma.h rule 2). */
        NVMe_DmaFlush(&unit->io_cq, off, NVME_CQE_SIZE);
        /* CQE dword3 (bytes 12-15) in LE: [15:0]=cid, [31:16]=status */
        ULONG dw3 = dma_r32(entry + 12);
        UWORD status_le = (UWORD)(dw3 >> 16);
        UWORD cid       = (UWORD)(dw3 & 0xFFFF);
        if (NVME_CQE_PHASE(status_le) != unit->io_cq_phase)
            break;

        UWORD status = status_le;

        /* Advance CQ head; publish (phase,head) atomically for the ISR.
         * The doorbell itself is written once after the loop. */
        unit->io_cq_head = (unit->io_cq_head + 1) % unit->queue_depth;
        if (unit->io_cq_head == 0)
            unit->io_cq_phase ^= 1;
        unit->io_cq_isr_pos = ((ULONG)unit->io_cq_phase << 16) | unit->io_cq_head;
        head_moved = TRUE;

        /* Find inflight slot by cid (cid = slot + 1) */
        LONG slot = (LONG)cid - 1;
        if (slot < 0 || slot >= NVME_MAX_INFLIGHT) {
            DPRINTF(IExec, "[nvme.device:io] Harvest: bogus cid %u\n", cid);
            continue;
        }

        struct NVMeInflight *inf = &unit->inflight[slot];

        if (inf->zombie) {
            /* The completion of a command that timed out earlier.  Its
             * IORequest is long gone; just give the slot back. */
            DPRINTF(IExec, "[nvme.device:io] Harvest: zombie slot %ld released"
                           " (status=0x%04x)\n", slot, status);
            inf->zombie = FALSE;
            if (unit->zombies > 0) unit->zombies--;
            continue;
        }
        if (!inf->ioreq) {
            DPRINTF(IExec, "[nvme.device:io] Harvest: unmatched cid %u\n", cid);
            continue;
        }

        struct IOStdReq *req = inf->ioreq;

        harvested++;
        DPRINTF(IExec, "[nvme.device:io] Harvest: slot=%ld cid=%u status=0x%04x phase=%u head=%u\n",
                           slot, cid, NVME_CQE_SC(status),
                           (ULONG)unit->io_cq_phase, (ULONG)unit->io_cq_head);

        /* Decode completion status via the shared mapper so every
         * completion path agrees on what each NVMe error becomes. */
        LONG ioerr = NVMe_StatusToIOErr(status);
        if (ioerr == 0) {
            req->io_Error  = 0;
            req->io_Actual = req->io_Length;
        } else {
            DPRINTF(IExec, "[nvme.device:io] Harvest: %s (status=0x%04x)"
                    " for slot %ld -> io_Error=%ld\n",
                    NVMe_StatusDescribe(status), status, slot, ioerr);
            req->io_Error  = ioerr;
            req->io_Actual = 0;
            if (ioerr == IOERR_ABORTED)          unit->stats.err_abort++;
            else                                  unit->stats.err_status++;
        }

        /* Latency accumulator: now-ticks minus submit-ticks. */
        {
            uint64 nowv = nvme_read_tbr();
            uint64 subv = submit_ticks(inf);
            if (nowv >= subv) {
                uint64 elapsed = nowv - subv;
                unit->stats.total_io_ticks += elapsed;
                if (elapsed > unit->stats.max_io_ticks)
                    unit->stats.max_io_ticks = elapsed;
            }
        }
        if (unit->stats.inflight_current > 0)
            unit->stats.inflight_current--;

        /* Clean up DMA / bounce — only copy back on a clean read.  The
         * copy-back uses the Submit-time snapshot so a caller that has
         * since mutated its IORequest (the MDTS chunking path does
         * this) still targets the correct bytes. */
        if (inf->use_bounce) {
            if (!inf->is_write && ioerr == 0 && inf->bounce_user_buf) {
                struct NVMeDmaBuf *bb = &unit->bounce[slot];
                /* Drop stale lines before reading the controller's data. */
                NVMe_DmaFlush(bb, 0, inf->bounce_user_len);
                IExec->CopyMem(bb->virt, inf->bounce_user_buf,
                               inf->bounce_user_len);
            }
        } else {
            release_direct_dma(IExec, inf);
        }

        /* If suppress_reply is set, a synchronous caller inside the
         * unit task (NVMeIO_SubmitAndWait) is waiting on this slot and
         * will reply the IORequest once it has translated the NVMe
         * status into SCSI response fields.  Otherwise reply here. */
        BOOL was_suppressed = inf->suppress_reply;
        inf->suppress_reply = FALSE;
        inf->ioreq = NULL; /* free slot */
        if (!was_suppressed)
            IExec->ReplyMsg((struct Message *)req);
    }

    /* One CQ-head doorbell per drain (each is a sync-fenced MMIO write). */
    if (head_moved)
        NVME_W32_DB(ctrl->pciDevice, base,
                    NVME_CQ_HEAD_DB(unit->queue_id, ctrl->cap_dstrd),
                    unit->io_cq_head);

    if (harvested > 0) {
        DPRINTF(IExec, "[nvme.device:io] Harvest: reaped %lu CQEs (ISR: total=%lu claimed=%lu not_ours=%lu)\n",
                harvested, nvme_isr_count, nvme_isr_claimed, nvme_isr_not_ours);
    }
}

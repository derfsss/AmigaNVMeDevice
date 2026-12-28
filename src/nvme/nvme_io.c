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
#include "nvme_init.h"
#include "nvme_irq.h"
#include "nvme_device.h"
#include "nvme_status.h"
#include <exec/exec.h>
#include <exec/execbase.h>
#include <exec/memory.h>
#include <devices/newstyle.h>
#include <devices/timer.h>
#include <devices/trackdisk.h>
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

/* Find a free inflight slot for unit. Returns index or -1. */
static LONG find_free_slot(struct NVMeUnit *unit)
{
    for (int i = 0; i < NVME_MAX_INFLIGHT; i++) {
        if (unit->inflight[i].ioreq == NULL)
            return i;
    }
    return -1;
}

static BOOL any_inflight(const struct NVMeUnit *unit)
{
    for (int i = 0; i < NVME_MAX_INFLIGHT; i++) {
        if (unit->inflight[i].ioreq != NULL)
            return TRUE;
    }
    return FALSE;
}

/* Do this unit's queues exist on the controller? */
static inline BOOL queues_live(const struct NVMeUnit *unit)
{
    return unit->epoch == unit->ctrl->reset_epoch && !unit->ctrl->dead;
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
#ifdef NVME_ALL_BOUNCE
    /* Test variant (build/nvme.device.bounce): never direct DMA.  The
     * transfer size is capped at NVME_BOUNCE_SIZE (nvme_admin.c). */
    return TRUE;
#endif

    ULONG min_direct = NVME_DIRECT_MIN_PAGES * page_size;
    if (byte_length < min_direct)
        return TRUE;

    ULONG page_offset = ((ULONG)data_virt) & (page_size - 1);
    return (page_offset != 0);
}

/*
 * NVMeIO_RingSQ — publish the current shadow tail to the device, unless
 * it already has it.  nvme_w32 issues `sync` before the store, so every
 * SQE and PRP-list store (and its flush) is globally performed first.
 */
void NVMeIO_RingSQ(struct NVMeUnit *unit)
{
    struct NVMeController *ctrl = unit->ctrl;
    if (unit->io_sq_tail == unit->io_sq_rung || !queues_live(unit))
        return;
#ifdef DEBUG
    if (unit->fault_disable) {
        /* Take the controller away just before the doorbell: the commands
         * count as in flight and never complete.  Not after it: a command
         * that has completed by then has raised the interrupt line, and
         * lowering it from a task silences the i8259 (nvme_irq.h); seen as
         * a frozen QEMU Pegasos2. */
        unit->fault_disable = FALSE;
        nvme_w32(ctrl->iobase + NVME_REG_CC,
                 nvme_r32(ctrl->iobase + NVME_REG_CC) & ~NVME_CC_EN);
    }
#endif
    NVME_W32_DB(ctrl->pciDevice, ctrl->iobase,
                NVME_SQ_TAIL_DB(unit->queue_id, ctrl->cap_dstrd),
                unit->io_sq_tail);
    unit->io_sq_rung = unit->io_sq_tail;
}

/* Release a slot's direct-DMA pin (and any per-I/O DMAEntry array). */
static void release_direct_dma(struct ExecIFace *IExec, struct NVMeInflight *inf)
{
    if (inf->use_bounce || !inf->dma_list)
        return;
    BOOL  is_pool    = (inf->dma_flags & 0x80000000u) != 0;
    ULONG end_flags  = inf->dma_flags & ~0x80000000u;
    /* After a read: drop any line of the buffer that came into the cache
     * while the controller was writing the memory under it (see the
     * submit side). */
    if (!inf->is_write)
        nvme_cache_flush(inf->dma_buf, inf->dma_size);
    IExec->EndDMA(inf->dma_buf, inf->dma_size, end_flags);
    NVME_LEAK_DEC(nvme_leak_dma);
    if (!is_pool) {
        IExec->FreeSysObject(ASOT_DMAENTRY, inf->dma_list);
        NVME_LEAK_DEC(nvme_leak_dmaentry);
    }
    inf->dma_list = NULL;
}

/* End one command: copy or unpin its data, free the slot, then reply the
 * IORequest or leave the result to the waiter (inf->sync).  Only for a
 * command the controller no longer owns. */
static void finish_slot(struct NVMeBase *devBase, struct NVMeUnit *unit,
                        LONG slot, LONG ioerr)
{
    struct ExecIFace    *IExec = devBase->IExec;
    struct NVMeInflight *inf   = &unit->inflight[slot];
    struct IOStdReq     *req   = inf->ioreq;

    if (inf->use_bounce) {
        if (!inf->is_write && ioerr == 0) {
            struct NVMeDmaBuf *bb = &unit->bounce[slot];
            /* Drop stale lines before reading the controller's data. */
            NVMe_DmaFlush(bb, 0, inf->length);
            IExec->CopyMem(bb->virt, inf->user_buf, inf->length);
        }
    } else {
        release_direct_dma(IExec, inf);
    }

    if (unit->stats.inflight_current > 0)
        unit->stats.inflight_current--;

    inf->ioreq = NULL;   /* free slot */
    if (inf->sync) {
        inf->result = ioerr;
        return;
    }
    req->io_Error  = (BYTE)ioerr;
    req->io_Actual = (ioerr == 0) ? inf->length : 0;
    IExec->ReplyMsg((struct Message *)req);
}

/* Give a slot to `ioreq` and clear everything a previous command left. */
static struct NVMeInflight *claim_slot(struct NVMeUnit *unit, LONG slot,
                                       struct IOStdReq *ioreq, BOOL is_write,
                                       BOOL sync)
{
    struct NVMeInflight *inf = &unit->inflight[slot];
    inf->ioreq      = ioreq;
    inf->cmd_id     = (UWORD)(slot + 1);   /* never 0 */
    inf->is_write   = is_write;
    inf->abort_sent = FALSE;
    inf->use_bounce = FALSE;
    inf->dma_list   = NULL;
    inf->user_buf   = NULL;
    inf->length     = 0;
    inf->sync       = sync;
    inf->result     = 0;
    return inf;
}

/* Account for a placed SQE and advance the shadow tail. */
static void commit_slot(struct NVMeUnit *unit, struct NVMeInflight *inf)
{
    stamp_submit(inf);
    unit->stats.inflight_current++;
    if (unit->stats.inflight_current > unit->stats.inflight_peak)
        unit->stats.inflight_peak = unit->stats.inflight_current;
    unit->io_sq_tail = (unit->io_sq_tail + 1) % unit->queue_depth;
}

/*
 * NVMeIO_SubmitNoRing — reserve a slot and build the SQE without
 * ringing the SQ doorbell.  Callers batch-ring via NVMeIO_RingSQ.
 */
LONG NVMeIO_SubmitNoRing(struct NVMeBase *devBase, struct NVMeUnit *unit,
                         struct IOStdReq *ioreq, BOOL is_write,
                         uint64 byte_offset, APTR data_virt,
                         ULONG byte_length, BOOL sync)
{
    struct NVMeController *ctrl  = unit->ctrl;
    struct ExecIFace      *IExec = devBase->IExec;

    if (ctrl->dead) {
        ioreq->io_Error = TDERR_NotSpecified;
        return -3;
    }

    LONG slot = find_free_slot(unit);
    if (slot < 0)
        return -1; /* no free slot — caller waits and retries */

    uint64 start_lba = byte_offset >> unit->block_shift;
    ULONG  nlb       = byte_length >> unit->block_shift;

    /* CDW12 NLB is a 16-bit zeroes-based field.  dispatch_rw's chunking
     * keeps real traffic far below this; reject rather than mask if a
     * future caller bypasses it. */
    if (nlb == 0 || nlb > 0x10000UL) {
        ioreq->io_Error = IOERR_BADLENGTH;
        return -5;
    }

    struct NVMeInflight *inf = claim_slot(unit, slot, ioreq, is_write, sync);
    inf->user_buf = data_virt;
    inf->length   = byte_length;

    ULONG  prp1_phys, prp2_phys;
    ULONG  page_size = ctrl->page_size;

    if (should_use_bounce(byte_length, data_virt, page_size)) {
        struct NVMeDmaBuf *bb = &unit->bounce[slot];

        unit->stats.bounce_hits++;
        inf->use_bounce = TRUE;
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
         * StartDMA is documented to flush (or invalidate) the user buffer
         * and EndDMA in Harvest to do the matching operation.  Since v1.73
         * we do not rely on that: see the nvme_cache_flush below.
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
            unit->stats.err_dma++;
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
                unit->stats.err_dma++;
                inf->ioreq = NULL;
                ioreq->io_Error = IOERR_ABORTED;
                return -3;
            }
            NVME_LEAK_INC(nvme_leak_dmaentry);
        }

        IExec->GetDMAList(data_virt, byte_length, flags, dma_list);
        /* v1.73: do not rely on StartDMA for the caller's buffer.  A write
         * on a real Sam460ex (v1.71) left wrong bytes on the disk only on
         * this path; the bounce path, which flushes its buffer itself,
         * was right.  Write: push the caller's data out of the cache
         * before the controller reads the memory.  Read: no dirty line
         * may be left to be written back over the controller's data. */
        nvme_cache_flush(data_virt, byte_length);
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

    /* Build I/O SQE and write with LE byte-swap */
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.cdw0    = (is_write ? NVME_CMD_WRITE : NVME_CMD_READ) | ((ULONG)inf->cmd_id << 16);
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

    if (is_write) {
        unit->stats.writes++;
        unit->stats.write_bytes += (uint64)byte_length;
    } else {
        unit->stats.reads++;
        unit->stats.read_bytes  += (uint64)byte_length;
    }

    /* The caller publishes the tail via NVMeIO_RingSQ so that bursts
     * share a single doorbell write. */
    commit_slot(unit, inf);

    return sync ? slot + 1 : 0;
}

LONG NVMeIO_Flush(struct NVMeBase *devBase, struct NVMeUnit *unit,
                  struct IOStdReq *ioreq)
{
    struct ExecIFace *IExec = devBase->IExec;

    if (unit->ctrl->dead) {
        ioreq->io_Error = TDERR_NotSpecified;
        return -3;
    }

    LONG slot = find_free_slot(unit);
    if (slot < 0) {
        /* The callers wait for an empty pipeline first.  Should that ever
         * change, the request must not come back as a flush that worked. */
        DPRINTF(IExec, "[nvme.device:io] Flush: no free slot\n");
        ioreq->io_Error = IOERR_UNITBUSY;
        return -1;
    }

    struct NVMeInflight *inf = claim_slot(unit, slot, ioreq, FALSE, FALSE);

    struct nvme_sqe sqe_flush;
    memset(&sqe_flush, 0, sizeof(sqe_flush));
    sqe_flush.cdw0 = NVME_CMD_FLUSH | ((ULONG)inf->cmd_id << 16);
    sqe_flush.nsid = unit->nsid;

    place_sqe(unit, &sqe_flush);

    DPRINTF(IExec, "[nvme.device:io] Flush: slot=%ld tail=%u\n",
            slot, unit->io_sq_tail);

    unit->stats.flushes++;
    commit_slot(unit, inf);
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

BOOL NVMeIO_NoneInflight(struct NVMeUnit *unit, APTR unused)
{
    (void)unused;
    return !any_inflight(unit);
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
        unit->tick_harvest  = TRUE;
    }
    return sig;
}

void NVMeIO_WaitUntil(struct NVMeBase *devBase, struct NVMeUnit *unit,
                      NVMeIO_Pred pred, APTR arg)
{
    struct NVMeController *ctrl = unit->ctrl;

    /* Whatever we wait for may still be batched behind the doorbell. */
    NVMeIO_RingSQ(unit);

    /* No deadline of its own: the watchdog ends every command, by abort or
     * by controller reset, so each predicate comes true in bounded time. */
    for (;;) {
        NVMeIO_Harvest(devBase, unit);
        if (pred(unit, arg))
            return;
        NVMeIO_Watchdog(devBase, unit);
        if (pred(unit, arg))
            return;

        /* Unmask before sleeping so a completion can wake us; the ISR
         * re-masks when it claims.  In polling mode the timer tick does
         * the waking; in IRQ mode the tick only drives the watchdog. */
        NVMe_UnmaskVector(ctrl);
        NVMeIO_Sleep(devBase, unit, 0,
                     ctrl->irq_installed ? NVME_WATCHDOG_TICK_US : NVME_POLL_TICK_US);
    }
}

/* The controller was reset: whatever we had in flight is gone, and so are
 * our queues.  Fail the requests, then create the queues again. */
static void rebuild_queues(struct NVMeBase *devBase, struct NVMeUnit *unit)
{
    struct NVMeController *ctrl  = unit->ctrl;
    ULONG                  epoch = ctrl->reset_epoch;

    unit->io_cq_isr_pos = NVME_ISR_POS_NONE;

    /* NVMe_ResetController raised the epoch only after it had stopped all
     * DMA, so the buffers can go back to their owners now.
     *
     * Unless it could not stop it (v1.73): the controller neither disabled
     * nor lost bus mastering.  A read that went straight into its caller's
     * memory may then still be written by the controller, and replying the
     * request would let the caller free that memory.  Nothing is safe to
     * hand back, so this unit stops for good with its requests unanswered.
     * A unit with no such read in flight carries on and fails fast. */
    if (ctrl->dma_running) {
        for (LONG i = 0; i < NVME_MAX_INFLIGHT; i++) {
            struct NVMeInflight *inf = &unit->inflight[i];
            if (inf->ioreq && !inf->use_bounce && !inf->is_write && inf->dma_list) {
                devBase->IExec->DebugPrintF(
                    "[%s] unit %lu: a read is in flight into caller memory and"
                    " the controller cannot be stopped - this unit answers no"
                    " more requests until the next boot\n",
                    DEVNAME, unit->unit_num);
                for (;;)
                    devBase->IExec->Wait(0);
            }
        }
    }
    for (LONG i = 0; i < NVME_MAX_INFLIGHT; i++) {
        if (unit->inflight[i].ioreq) {
            unit->stats.err_abort++;
            finish_slot(devBase, unit, i, TDERR_NotSpecified);
        }
    }

    if (ctrl->dead) {
        unit->epoch = epoch;
        return;
    }

    memset(unit->io_sq.virt, 0, unit->io_sq.size);
    memset(unit->io_cq.virt, 0, unit->io_cq.size);
    NVMe_DmaFlush(&unit->io_sq, 0, unit->io_sq.size);
    NVMe_DmaFlush(&unit->io_cq, 0, unit->io_cq.size);
    unit->io_sq_tail  = 0;
    unit->io_sq_rung  = 0;
    unit->io_cq_head  = 0;
    unit->io_cq_phase = 1;

    if (!NVMe_CreateIOCQ(ctrl, unit) || !NVMe_CreateIOSQ(ctrl, unit)) {
        /* Counts towards NVME_MAX_RESETS, so this ends. */
        NVMe_ResetController(ctrl, epoch, "cannot re-create an I/O queue");
        return;
    }

    unit->io_cq_isr_pos = (1u << 16) | 0u;
    unit->epoch         = epoch;
}

/* Aborting, resetting and re-creating queues all poll, for seconds if the
 * controller is in a bad way: do that at priority 0, not at our usual one,
 * so the system stays usable.  Returns the priority to restore. */
static BYTE recovery_pri(struct ExecIFace *IExec)
{
    return IExec->SetTaskPri(IExec->FindTask(NULL), 0);
}

/* Look for commands that never completed and for a controller that has
 * failed.  Returns the reason to reset it, or NULL. */
static const char *check_inflight(struct NVMeBase *devBase, struct NVMeUnit *unit)
{
    struct NVMeController *ctrl  = unit->ctrl;
    struct ExecIFace      *IExec = devBase->IExec;

    ULONG csts = nvme_r32(ctrl->iobase + NVME_REG_CSTS);
    if (csts == 0xFFFFFFFFu)
        return "it does not answer (all ones)";
    if (csts & NVME_CSTS_CFS)
        return "it reports a fatal error (CSTS.CFS)";
    if (!(csts & NVME_CSTS_RDY))
        return "it is no longer ready";

    for (LONG i = 0; i < NVME_MAX_INFLIGHT; i++) {
        struct NVMeInflight *inf = &unit->inflight[i];
        if (!inf->ioreq)
            continue;
        if (inf->abort_sent) {
            if (nvme_read_tbr() - inf->abort_ticks >=
                nvme_secs_to_ticks(NVME_ABORT_GRACE_SECS))
                return "a command timed out and could not be aborted";
            continue;
        }
        if (nvme_read_tbr() - submit_ticks(inf) <
            nvme_secs_to_ticks(NVME_IO_TIMEOUT_SECS))
            continue;

        IExec->DebugPrintF("[%s] unit %lu: %s timed out after %lu s - aborting it\n",
                           DEVNAME, unit->unit_num,
                           inf->is_write ? "write" : "command",
                           (ULONG)NVME_IO_TIMEOUT_SECS);
        unit->stats.err_timeout++;
        inf->abort_sent = TRUE;
        BYTE pri = recovery_pri(IExec);
        (void)NVMe_AbortCmd(ctrl, unit->queue_id, inf->cmd_id);
        IExec->SetTaskPri(IExec->FindTask(NULL), pri);
        inf->abort_ticks = nvme_read_tbr();
        if (ctrl->admin_dead)
            return "a command and its Abort timed out";
    }
    return NULL;
}

void NVMeIO_Watchdog(struct NVMeBase *devBase, struct NVMeUnit *unit)
{
    struct NVMeController *ctrl  = unit->ctrl;
    struct ExecIFace      *IExec = devBase->IExec;

    if (ctrl->admin_dead && !ctrl->dead)
        NVMe_DrainAdminCQ(ctrl);

    const char *why = NULL;
    if (unit->epoch == ctrl->reset_epoch) {
        /* At most twice a second: this runs on every pass of the loop. */
        uint64 now = nvme_read_tbr();
        if (now - unit->last_check < nvme_secs_to_ticks(1) / 2)
            return;
        unit->last_check = now;
        if (ctrl->dead || !any_inflight(unit))
            return;
        why = check_inflight(devBase, unit);
        if (!why && unit->epoch == ctrl->reset_epoch)
            return;
    }

    BYTE pri = recovery_pri(IExec);
    if (why)
        NVMe_ResetController(ctrl, unit->epoch, why);
    while (unit->epoch != ctrl->reset_epoch)
        rebuild_queues(devBase, unit);
    IExec->SetTaskPri(IExec->FindTask(NULL), pri);
}

LONG NVMeIO_SubmitAndWait(struct NVMeBase *devBase, struct NVMeUnit *unit,
                          struct IOStdReq *ioreq, struct nvme_sqe *sqe)
{
    struct ExecIFace *IExec = devBase->IExec;

    NVMeIO_WaitUntil(devBase, unit, NVMeIO_AnySlotFree, NULL);
    if (unit->ctrl->dead)
        return TDERR_NotSpecified;

    LONG slot = find_free_slot(unit);
    struct NVMeInflight *inf = claim_slot(unit, slot, ioreq, FALSE, TRUE);

    /* Embed the CID in cdw0[31:16] without disturbing the caller-supplied
     * opcode and fuse/PSDT bits in the low half. */
    sqe->cdw0 = (sqe->cdw0 & 0x0000FFFFu) | ((ULONG)inf->cmd_id << 16);

    place_sqe(unit, sqe);

    DPRINTF(IExec, "[nvme.device:io] SubmitAndWait: slot=%ld opcode=0x%02lx tail=%u\n",
            slot, (ULONG)(sqe->cdw0 & 0xFFu), unit->io_sq_tail);

    commit_slot(unit, inf);
    NVMeIO_WaitUntil(devBase, unit, NVMeIO_SlotDone, (APTR)slot);
    return inf->result;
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

    if (!queues_live(unit))
        return;   /* NVMeIO_Watchdog fails what was in flight */

    /* Not masked: the ISR will come for whatever is there.  After a timer
     * tick, look anyway, in case interrupts do not work. */
    BOOL force = unit->tick_harvest;
    unit->tick_harvest = FALSE;
    if (!NVMe_HoldVector(ctrl, force))
        return;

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

        nvme_rmb();   /* the data only after the phase bit announcing it */
        UWORD status = status_le;

        /* Advance CQ head.  The doorbell, and the ISR's view of the
         * position, follow once after the loop. */
        unit->io_cq_head = (unit->io_cq_head + 1) % unit->queue_depth;
        if (unit->io_cq_head == 0)
            unit->io_cq_phase ^= 1;
        head_moved = TRUE;

        /* Find inflight slot by cid (cid = slot + 1) */
        LONG slot = (LONG)cid - 1;
        if (slot < 0 || slot >= NVME_MAX_INFLIGHT) {
            DPRINTF(IExec, "[nvme.device:io] Harvest: bogus cid %u\n", cid);
            continue;
        }

        struct NVMeInflight *inf = &unit->inflight[slot];

        if (!inf->ioreq) {
            DPRINTF(IExec, "[nvme.device:io] Harvest: unmatched cid %u\n", cid);
            continue;
        }

#ifdef DEBUG
        if (unit->fault_lose) {
            /* Regression test: this completion never arrived. */
            unit->fault_lose = FALSE;
            continue;
        }
#endif

        harvested++;
        DPRINTF(IExec, "[nvme.device:io] Harvest: slot=%ld cid=%u status=0x%04x phase=%u head=%u\n",
                           slot, cid, NVME_CQE_SC(status),
                           (ULONG)unit->io_cq_phase, (ULONG)unit->io_cq_head);

        /* Decode completion status via the shared mapper so every
         * completion path agrees on what each NVMe error becomes. */
        LONG ioerr = NVMe_StatusToIOErr(status);
        if (ioerr == 0) {
            ctrl->resets_in_row = 0;
        } else {
            DPRINTF(IExec, "[nvme.device:io] Harvest: %s (status=0x%04x)"
                    " for slot %ld -> io_Error=%ld\n",
                    NVMe_StatusDescribe(status), status, slot, ioerr);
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

        finish_slot(devBase, unit, slot, ioerr);
    }

    /* One CQ-head doorbell per drain (each is a sync-fenced MMIO write). */
    if (head_moved)
        NVME_W32_DB(ctrl->pciDevice, base,
                    NVME_CQ_HEAD_DB(unit->queue_id, ctrl->cap_dstrd),
                    unit->io_cq_head);
    /* Only now: published before the doorbell, an interrupt in between
     * would find the line asserted and nothing pending, and a shared
     * level-triggered line that nobody claims is an interrupt storm. */
    if (head_moved)
        unit->io_cq_isr_pos = ((ULONG)unit->io_cq_phase << 16) | unit->io_cq_head;
    NVMe_DropVector(ctrl);

    if (harvested > 0) {
        DPRINTF(IExec, "[nvme.device:io] Harvest: reaped %lu CQEs (ISR: total=%lu claimed=%lu not_ours=%lu)\n",
                harvested, nvme_isr_count, nvme_isr_claimed, nvme_isr_not_ours);
    }
}

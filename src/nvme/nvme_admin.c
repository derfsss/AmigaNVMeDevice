/*
 * nvme_admin.c — Admin SQ/CQ command submission and the specific
 * Identify / Create-CQ / Create-SQ / Set Features / Abort wrappers.
 *
 * All entries on a given controller are issued serially under
 * ctrl->io_lock, and all completions are consumed by polling the
 * admin CQ phase bit.
 *
 * Interrupts: vector 0 is masked on entry and, once an interrupt server
 * exists, always unmasked on exit.  Leaving it masked could strand a unit
 * task that is asleep in Wait() with I/O in flight.  A unit task may
 * unmask it meanwhile; the ISR then masks it again for a pending admin
 * CQE without waking anybody, and our exit undoes that too.
 *
 * The CPU sees SQE memory as big-endian bytes; NVMe expects little-
 * endian.  dma_w32 / dma_r32 below apply the swap per 32-bit DWORD.
 * Every SQE is flushed after it is written and every CQE is flushed
 * before it is read — see include/nvme_dma.h for why.
 */

#include "nvme_admin.h"
#include "nvme_irq.h"
#include "nvme_device.h"
#include "nvme_stats.h"
#include <exec/exec.h>
#include <string.h>

/* NVMe SQE/CQE structures in DMA memory are little-endian.
 * Use stwbrx/lwbrx to byte-swap each 32-bit word on PPC. */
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

/* Write a SQE (16 × ULONG) into the DMA queue buffer with LE byte-swap */
static void write_sqe(struct nvme_sqe *dst, const struct nvme_sqe *src)
{
    const ULONG *s = (const ULONG *)src;
    ULONG       *d = (ULONG *)dst;
    for (int i = 0; i < 16; i++)
        dma_w32(&d[i], s[i]);
}

/* The Identify / Get Log Page scratch page is written by the CPU
 * (memset) and by the controller.  Flushing the whole page before a
 * command pushes out any dirty CPU lines (rule 1); flushing it after
 * completion drops the now-stale clean lines so the reads below see
 * what the controller wrote (rule 2). */
static inline void identify_sync(struct NVMeController *ctrl)
{
    NVMe_DmaFlush(&ctrl->identify, 0, ctrl->identify.size);
}

/* Consume one admin CQE if there is one.  Caller holds io_lock. */
static BOOL reap_admin_cqe(struct NVMeController *ctrl, UWORD *cid,
                           UWORD *status, ULONG *dw0, uint64 *seen)
{
    ULONG  off   = (ULONG)ctrl->admin_cq_head * NVME_CQE_SIZE;
    UBYTE *entry = (UBYTE *)ctrl->admin_cq.virt + off;

    NVMe_DmaFlush(&ctrl->admin_cq, off, NVME_CQE_SIZE);
    ULONG dw3          = dma_r32(entry + 12);
    UWORD phase_status = (UWORD)(dw3 >> 16);
    if (NVME_CQE_PHASE(phase_status) != ctrl->admin_cq_phase)
        return FALSE;

    /* The doorbell below needs the vector masked (nvme_irq.h).  If it is
     * not, the ISR is about to do that; 10 ms without it means that
     * interrupts do not work, and then there is nothing to upset. */
    if (*seen == 0)
        *seen = nvme_read_tbr();
    if (!NVMe_HoldVector(ctrl, nvme_read_tbr() - *seen >
                               nvme_secs_to_ticks(1) / 100))
        return FALSE;
    *seen = 0;
    nvme_rmb();   /* the rest of the entry only after its phase bit */

    *cid    = (UWORD)(dw3 & 0xFFFF);
    *status = NVME_CQE_STATUS(phase_status);
    *dw0    = dma_r32(entry + 0);

    ctrl->admin_cq_head = (ctrl->admin_cq_head + 1) % NVME_ADMIN_QUEUE_DEPTH;
    if (ctrl->admin_cq_head == 0)
        ctrl->admin_cq_phase ^= 1;
    /* Doorbell first, then the ISR's view: the other way round an
     * interrupt in between would find the line asserted and nothing
     * pending, i.e. answer "not ours" to our own interrupt. */
    nvme_w32(ctrl->iobase + NVME_CQ_HEAD_DB(0, ctrl->cap_dstrd), ctrl->admin_cq_head);
    ctrl->admin_cq_isr_pos = ((ULONG)ctrl->admin_cq_phase << 16) | ctrl->admin_cq_head;
    NVMe_DropVector(ctrl);
    return TRUE;
}

void NVMe_DrainAdminCQ(struct NVMeController *ctrl)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    if (!IExec->AttemptSemaphore(&ctrl->io_lock))
        return;
    if (ctrl->admin_dead && !ctrl->dead) {
        UWORD cid, status;
        ULONG dw0;
        uint64 seen = 0;
        while (reap_admin_cqe(ctrl, &cid, &status, &dw0, &seen)) {
            DPRINTF(IExec, "[nvme.device:admin] late CQE cid=%u - admin queue"
                           " is alive after all\n", cid);
            ctrl->admin_dead = FALSE;
        }
    }
    IExec->ReleaseSemaphore(&ctrl->io_lock);
}

UWORD NVMe_AdminCmd(struct NVMeController *ctrl, struct nvme_sqe *sqe,
                    ULONG *dw0_out)
{
    struct NVMeBase  *devBase = ctrl->dev_base;
    struct ExecIFace *IExec   = devBase->IExec;
    ULONG             base    = ctrl->iobase;

    if (dw0_out) *dw0_out = 0;

    /* A controller that lost one admin command would cost every further
     * caller the full timeout. */
    if (ctrl->admin_dead || ctrl->dead)
        return 0xFFFF;

    UWORD cid = ctrl->next_cmd_id++;
    if (ctrl->next_cmd_id == 0) ctrl->next_cmd_id = 1;
    sqe->cdw0 = (sqe->cdw0 & 0xFFFF) | ((ULONG)cid << 16);

    UWORD slot = ctrl->admin_sq_tail;
    DPRINTF(IExec, "[nvme.device:admin] enter cid=%u slot=%u sq_tail=%u"
                   " cq_head=%u cq_phase=%u opcode=0x%02lx\n",
            cid, slot, ctrl->admin_sq_tail, ctrl->admin_cq_head,
            (ULONG)ctrl->admin_cq_phase, (ULONG)(sqe->cdw0 & 0xFF));

    /* Copy SQE into admin submission queue with LE byte-swap, then push
     * it out of the cache so the controller reads what we wrote. */
    struct nvme_sqe *sq = (struct nvme_sqe *)ctrl->admin_sq.virt;
    write_sqe(&sq[slot], sqe);
    NVMe_DmaFlush(&ctrl->admin_sq, (ULONG)slot * NVME_SQE_SIZE, NVME_SQE_SIZE);

    /* Advance tail and ring doorbell. */
    ctrl->admin_sq_tail = (slot + 1) % NVME_ADMIN_QUEUE_DEPTH;
    nvme_w32(base + NVME_SQ_TAIL_DB(0, ctrl->cap_dstrd), ctrl->admin_sq_tail);

    /* Poll admin CQ — wall-clock bounded to protect against a dead
     * controller.  Iteration counts are a different number of seconds
     * on every CPU in the fleet. */
    uint64  deadline = nvme_read_tbr() + nvme_secs_to_ticks(NVME_ADMIN_TIMEOUT_SECS);
    UWORD   status   = 0xFFFF;
    ULONG   spins    = 0;
    uint64  seen     = 0;

    for (;;) {
        UWORD cqe_cid, cqe_status;
        ULONG dw0;

        if (reap_admin_cqe(ctrl, &cqe_cid, &cqe_status, &dw0, &seen)) {
            if (cqe_cid != cid) {
                /* A completion for an earlier, timed-out admin command.
                 * Consume it and keep waiting for ours. */
                DPRINTF(IExec, "[nvme.device:admin] stale CQE cid=%u (want %u)"
                               " status=0x%04lx — skipped\n",
                        cqe_cid, cid, (ULONG)cqe_status);
                continue;
            }

            status = cqe_status;
            if (dw0_out) *dw0_out = dw0;
            DPRINTF(IExec, "[nvme.device:admin] CQE cid=%u status=0x%04lx"
                           " dw0=0x%08lx\n", cid, (ULONG)status, dw0);
            break;
        }

        /* Every ~4k spins: CFS watchdog + deadline. */
        if ((++spins & 0xFFF) == 0) {
            ULONG csts = NVME_R32(base, NULL, NVME_REG_CSTS);
            if (csts & NVME_CSTS_CFS) {
                DPRINTF(IExec, "[nvme.device:admin] CFS asserted — abandoning cid=%u\n", cid);
                break;
            }
            if (nvme_read_tbr() >= deadline) {
                DPRINTF(IExec, "[nvme.device:admin] Admin cmd timeout (cid=%u, ctrl=%lu)\n",
                        cid, ctrl->ctrl_idx);
                break;
            }
        }
    }

    if (status == 0xFFFF)
        ctrl->admin_dead = TRUE;

    /* The ISR masked for our completion and woke nobody. */
    NVMe_UnmaskVector(ctrl);

    return status;
}

BOOL NVMe_IdentifyController(struct NVMeController *ctrl)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.cdw0    = NVME_ADMIN_IDENTIFY;
    sqe.nsid    = 0;
    sqe.prp1_lo = ctrl->identify.phys;
    sqe.cdw10   = NVME_ID_CNS_CONTROLLER;

    IExec->ObtainSemaphore(&ctrl->io_lock);
    identify_sync(ctrl);
    UWORD status = NVMe_AdminCmd(ctrl, &sqe, NULL);
    identify_sync(ctrl);
    IExec->ReleaseSemaphore(&ctrl->io_lock);

    if (status != NVME_STATUS_SUCCESS) {
        DLOG(IExec, "[nvme.device:admin] Identify Controller (ctrl %lu)"
                    " failed status=0x%04x\n", ctrl->ctrl_idx, status);
        return FALSE;
    }

    struct nvme_id_ctrl *id = (struct nvme_id_ctrl *)ctrl->identify.virt;

    /* Extract model / serial / firmware into the controller struct so
     * the stats snapshot can copy them without re-running Identify. */
    memcpy(ctrl->model,  id->mn, 40); ctrl->model[40]  = '\0';
    memcpy(ctrl->serial, id->sn, 20); ctrl->serial[20] = '\0';
    memcpy(ctrl->fw_rev, id->fr,  8); ctrl->fw_rev[8]  = '\0';
    for (int i = 39; i >= 0 && ctrl->model[i]  == ' '; i--) ctrl->model[i]  = '\0';
    for (int i = 19; i >= 0 && ctrl->serial[i] == ' '; i--) ctrl->serial[i] = '\0';
    for (int i =  7; i >= 0 && ctrl->fw_rev[i] == ' '; i--) ctrl->fw_rev[i] = '\0';

    const char *mn = ctrl->model;
    const char *fr = ctrl->fw_rev;

    /* MDTS=0 → unlimited; cap at a local sanity maximum to bound
     * per-unit memory (bounce, PRP-list, DMAEntry pools all scale
     * with this).  MDTS>0 → max transfer = 2^MDTS × page_size bytes.
     *
     * Local cap picked at 2 MiB to match our single-PRP-list-page
     * capacity: one 4 KiB PRP-list page holds 4096/8 = 512 entries,
     * each covering page_size = 4 KiB, for 512 × 4 KiB = 2 MiB of
     * contiguous coverage past PRP1.  Going above 2 MiB would need
     * a chained PRP-list-of-PRP-lists which we don't implement. */
    ctrl->max_transfer_bytes = 2u * 1024u * 1024u;
    /* mdts is a full byte; from 2^20 pages up the product would wrap. */
    if (id->mdts > 0 && id->mdts < 16) {
        uint64 mdts_bytes = (uint64)ctrl->page_size << id->mdts;
        if (mdts_bytes < ctrl->max_transfer_bytes)
            ctrl->max_transfer_bytes = (ULONG)mdts_bytes;
    }
#ifdef NVME_ALL_BOUNCE
    /* Test variant: every transfer must fit a bounce buffer. */
    if (ctrl->max_transfer_bytes > NVME_BOUNCE_SIZE)
        ctrl->max_transfer_bytes = NVME_BOUNCE_SIZE;
#endif

    /* NVMe 1.4 Identify Controller puts Optional NVM Command Support
     * (ONCS) at bytes 520-521 and Volatile Write Cache (VWC) at byte
     * 525.  Our `struct nvme_id_ctrl` stops at byte 270 with a bulk
     * `reserved270[]`, so read the raw bytes out of the identify
     * buffer directly.  Endianness on the wire is little-endian; for
     * single-byte bits that's a no-op.
     *
     *   ONCS bit 2 — Dataset Management supported (required for TRIM).
     *   VWC  bit 0 — Volatile Write Cache is present.  Defaults to
     *                enabled on reset per spec; we mirror that in
     *                vwc_enabled and update on Set Features from the
     *                SCSI Mode Select page 0x08 path. */
    {
        UBYTE *idb = (UBYTE *)ctrl->identify.virt;
        ctrl->onc_dsm     = (idb[520] >> 2) & 1;
        ctrl->vwc_present =  idb[525]       & 1;
        ctrl->vwc_enabled = ctrl->vwc_present ? TRUE : FALSE;
    }

    DLOG(IExec, "[nvme.device:admin] ctrl %lu: \"%s\" FW \"%s\""
                " MDTS=%u max_xfer=%lu DSM=%lu VWC=%lu\n",
         ctrl->ctrl_idx, mn, fr, id->mdts, ctrl->max_transfer_bytes,
         (ULONG)ctrl->onc_dsm, (ULONG)ctrl->vwc_present);

    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Set / Get Features                                                  */
/* ------------------------------------------------------------------ */

UWORD NVMe_SetFeature(struct NVMeController *ctrl, ULONG fid,
                      ULONG cdw11, ULONG cdw12)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.cdw0  = NVME_ADMIN_SET_FEATURES;
    sqe.nsid  = 0;                 /* global scope for the features we use */
    sqe.cdw10 = fid & 0xFFu;       /* feature identifier (bits 7:0) */
    sqe.cdw11 = cdw11;
    sqe.cdw12 = cdw12;

    IExec->ObtainSemaphore(&ctrl->io_lock);
    UWORD status = NVMe_AdminCmd(ctrl, &sqe, NULL);
    IExec->ReleaseSemaphore(&ctrl->io_lock);

    if (status != NVME_STATUS_SUCCESS) {
        DLOG(IExec, "[nvme.device:admin] SetFeature fid=0x%02lx failed"
                    " status=0x%04x\n", fid, status);
    }
    return status;
}

UWORD NVMe_GetFeature(struct NVMeController *ctrl, ULONG fid, ULONG sel,
                      ULONG *out_value)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.cdw0  = NVME_ADMIN_GET_FEATURES;
    sqe.nsid  = 0;
    sqe.cdw10 = (fid & 0xFFu) | ((sel & 0x7u) << 8);

    ULONG dw0 = 0;
    IExec->ObtainSemaphore(&ctrl->io_lock);
    UWORD status = NVMe_AdminCmd(ctrl, &sqe, &dw0);
    IExec->ReleaseSemaphore(&ctrl->io_lock);

    if (out_value) *out_value = (status == NVME_STATUS_SUCCESS) ? dw0 : 0;

    if (status != NVME_STATUS_SUCCESS) {
        DLOG(IExec, "[nvme.device:admin] GetFeature fid=0x%02lx failed"
                    " status=0x%04x\n", fid, status);
    }
    return status;
}

ULONG NVMe_SetNumQueues(struct NVMeController *ctrl, ULONG want)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    if (want == 0) want = 1;
    ULONG zb = want - 1;   /* both fields are zero-based */

    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.cdw0  = NVME_ADMIN_SET_FEATURES;
    sqe.cdw10 = NVME_FEATURE_NUM_QUEUES;
    sqe.cdw11 = (zb & 0xFFFFu) | ((zb & 0xFFFFu) << 16);

    ULONG dw0 = 0;
    IExec->ObtainSemaphore(&ctrl->io_lock);
    UWORD status = NVMe_AdminCmd(ctrl, &sqe, &dw0);
    IExec->ReleaseSemaphore(&ctrl->io_lock);

    if (status != NVME_STATUS_SUCCESS) {
        DLOG(IExec, "[nvme.device:admin] ctrl %lu: Set Features Number of"
                    " Queues failed status=0x%04x\n", ctrl->ctrl_idx, status);
        return 0;
    }

    ULONG sq = NVME_NQ_SQ(dw0);
    ULONG cq = NVME_NQ_CQ(dw0);
    ULONG granted = (sq < cq) ? sq : cq;
    if (granted == 0) granted = 1;

    DLOG(IExec, "[nvme.device:admin] ctrl %lu: asked %lu I/O queue pairs,"
                " granted %lu (NSQA=%lu NCQA=%lu)\n",
         ctrl->ctrl_idx, want, granted, sq, cq);
    return granted;
}

UWORD NVMe_AbortCmd(struct NVMeController *ctrl, UWORD sqid, UWORD cid)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    if (ctrl->admin_dead) {
        DPRINTF(IExec, "[nvme.device:admin] Abort skipped — admin queue dead\n");
        return 0xFFFF;
    }

    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.cdw0  = NVME_ADMIN_ABORT;
    sqe.cdw10 = NVME_ABORT_CDW10(sqid, cid);

    ULONG dw0 = 0;
    IExec->ObtainSemaphore(&ctrl->io_lock);
    UWORD status = NVMe_AdminCmd(ctrl, &sqe, &dw0);
    IExec->ReleaseSemaphore(&ctrl->io_lock);

    DLOG(IExec, "[nvme.device:admin] Abort sqid=%u cid=%u -> status=0x%04x"
                " %s\n", sqid, cid, status,
         (status == 0 && (dw0 & 1u)) ? "(controller declined)" : "");
    return status;
}

ULONG NVMe_IdentifyNSList(struct NVMeController *ctrl, ULONG *nsids, ULONG max_nsids)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.cdw0    = NVME_ADMIN_IDENTIFY;
    sqe.nsid    = 0;
    sqe.prp1_lo = ctrl->identify.phys;
    sqe.cdw10   = NVME_ID_CNS_NS_LIST;

    IExec->ObtainSemaphore(&ctrl->io_lock);
    identify_sync(ctrl);
    UWORD status = NVMe_AdminCmd(ctrl, &sqe, NULL);
    identify_sync(ctrl);
    IExec->ReleaseSemaphore(&ctrl->io_lock);

    if (status != NVME_STATUS_SUCCESS) {
        DLOG(IExec, "[nvme.device:admin] Identify NS list (ctrl %lu)"
                    " failed status=0x%04x\n", ctrl->ctrl_idx, status);
        return 0;
    }

    ULONG *list  = (ULONG *)ctrl->identify.virt;
    ULONG  count = 0;
    for (ULONG i = 0; i < 1024 && count < max_nsids; i++) {
        ULONG nsid = dma_r32(&list[i]);
        if (nsid == 0) break;
        nsids[count++] = nsid;
    }

    DLOG(IExec, "[nvme.device:admin] ctrl %lu: %lu namespace(s)\n",
         ctrl->ctrl_idx, count);
    return count;
}

BOOL NVMe_IdentifyNamespace(struct NVMeController *ctrl, struct NVMeUnit *unit)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.cdw0    = NVME_ADMIN_IDENTIFY;
    sqe.nsid    = unit->nsid;
    sqe.prp1_lo = ctrl->identify.phys;
    sqe.cdw10   = NVME_ID_CNS_NAMESPACE;

    IExec->ObtainSemaphore(&ctrl->io_lock);
    identify_sync(ctrl);
    UWORD status = NVMe_AdminCmd(ctrl, &sqe, NULL);
    identify_sync(ctrl);
    IExec->ReleaseSemaphore(&ctrl->io_lock);

    if (status != NVME_STATUS_SUCCESS) {
        DLOG(IExec, "[nvme.device:admin] Identify NS %lu (ctrl %lu) failed"
                    " status=0x%04x\n", unit->nsid, ctrl->ctrl_idx, status);
        return FALSE;
    }

    UBYTE *buf = (UBYTE *)ctrl->identify.virt;

    ULONG nsze_lo = dma_r32(buf + 0);
    ULONG nsze_hi = dma_r32(buf + 4);
    unit->total_blocks = ((uint64)nsze_hi << 32) | nsze_lo;

    /* FLBAS [3:0] is the format index; bits [6:5] extend it when the
     * controller lists more than 16 formats. */
    ULONG flbas_idx = buf[26] & 0xF;
    if (buf[25] > 15)
        flbas_idx |= (ULONG)(buf[26] & 0x60) >> 1;
    ULONG lbaf_val  = dma_r32(buf + 128 + flbas_idx * 4);
    ULONG lbads     = NVME_LBAF_LBADS(lbaf_val);
    ULONG meta      = NVME_LBAF_MS(lbaf_val);

    /* Metadata would travel with every block (or need a buffer of its
     * own) and overrun the caller's memory; a block must fit the bounce
     * buffer and one command.  Always logged: the user can reformat. */
    if (meta != 0 || lbads < 9 || lbads > 16 ||
        (1u << lbads) > ctrl->max_transfer_bytes) {
        IExec->DebugPrintF("[%s] controller %lu namespace %lu: unsupported"
                           " format (2^%lu-byte blocks, %lu bytes metadata)"
                           " - skipped\n",
                           DEVNAME, ctrl->ctrl_idx, unit->nsid, lbads, meta);
        return FALSE;
    }
    unit->block_size  = 1u << lbads;
    unit->block_shift = lbads;

    DLOG(IExec, "[nvme.device:admin] ctrl %lu NS %lu: blocks=(hi:%lu lo:%lu)"
                " bytes/block=%lu\n",
         ctrl->ctrl_idx, unit->nsid,
         (ULONG)(unit->total_blocks >> 32), (ULONG)(unit->total_blocks & 0xFFFFFFFFu),
         unit->block_size);
    return TRUE;
}

BOOL NVMe_CreateIOCQ(struct NVMeController *ctrl, struct NVMeUnit *unit)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.cdw0    = NVME_ADMIN_CREATE_CQ;
    sqe.prp1_lo = unit->io_cq.phys;
    sqe.cdw10   = ((ULONG)(unit->queue_depth - 1) << 16) | unit->queue_id;
    /* PC=1 (physically contiguous), IEN=1 on interrupt vector 0 (the
     * only vector INTx has; IV field [31:16] = 0).  The ISR masks the
     * vector and signals the unit task; the task harvests and unmasks. */
    sqe.cdw11   = NVME_CQ_FLAGS_PC | NVME_CQ_FLAGS_IEN;

    IExec->ObtainSemaphore(&ctrl->io_lock);
    UWORD status = NVMe_AdminCmd(ctrl, &sqe, NULL);
    IExec->ReleaseSemaphore(&ctrl->io_lock);

    if (status != NVME_STATUS_SUCCESS) {
        DLOG(IExec, "[nvme.device:admin] Create IOCQ ctrl %lu qid %u failed"
                    " status=0x%04x\n", ctrl->ctrl_idx, unit->queue_id, status);
        return FALSE;
    }
    return TRUE;
}

BOOL NVMe_DeleteIOCQ(struct NVMeController *ctrl, struct NVMeUnit *unit)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.cdw0  = NVME_ADMIN_DELETE_CQ;
    sqe.cdw10 = unit->queue_id;

    IExec->ObtainSemaphore(&ctrl->io_lock);
    UWORD status = NVMe_AdminCmd(ctrl, &sqe, NULL);
    IExec->ReleaseSemaphore(&ctrl->io_lock);
    return status == NVME_STATUS_SUCCESS;
}

BOOL NVMe_CreateIOSQ(struct NVMeController *ctrl, struct NVMeUnit *unit)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.cdw0    = NVME_ADMIN_CREATE_SQ;
    sqe.prp1_lo = unit->io_sq.phys;
    sqe.cdw10   = ((ULONG)(unit->queue_depth - 1) << 16) | unit->queue_id;
    sqe.cdw11   = NVME_SQ_FLAGS_PC | NVME_SQ_PRIO_LOW |
                  ((ULONG)unit->queue_id << 16);

    IExec->ObtainSemaphore(&ctrl->io_lock);
    UWORD status = NVMe_AdminCmd(ctrl, &sqe, NULL);
    IExec->ReleaseSemaphore(&ctrl->io_lock);

    if (status != NVME_STATUS_SUCCESS) {
        DLOG(IExec, "[nvme.device:admin] Create IOSQ ctrl %lu qid %u failed"
                    " status=0x%04x\n", ctrl->ctrl_idx, unit->queue_id, status);
        return FALSE;
    }
    return TRUE;
}

#ifdef ENABLE_SMART

/* Read a 64-bit little-endian value from a DMA buffer using the
 * existing per-dword LE reader. */
static uint64 read_le64(const UBYTE *p)
{
    ULONG lo = dma_r32(p + 0);
    ULONG hi = dma_r32(p + 4);
    return ((uint64)hi << 32) | (uint64)lo;
}

BOOL NVMe_RefreshSMART(struct NVMeController *ctrl)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    DPRINTF(IExec, "[nvme.device:smart] Refresh: enter ctrl=%lu\n", ctrl->ctrl_idx);

    /* SMART log is 512 bytes.  Reuse the identify page as the
     * destination — admin commands are serialised under io_lock so no
     * race with any concurrent Identify. */
    ULONG log_bytes     = 512;
    ULONG num_dwords_m1 = (log_bytes / 4) - 1;   /* NUMDL field */

    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.cdw0    = NVME_ADMIN_GET_LOG_PAGE;
    sqe.nsid    = 0xFFFFFFFFu;      /* controller-wide SMART */
    sqe.prp1_lo = ctrl->identify.phys;
    sqe.cdw10   = (num_dwords_m1 << 16) | 0x02;  /* LID=0x02 (SMART) */
    sqe.cdw11   = 0;
    sqe.cdw12   = 0;                /* log page offset lo */
    sqe.cdw13   = 0;                /* log page offset hi */

    IExec->ObtainSemaphore(&ctrl->io_lock);
    /* The memset dirties the page; identify_sync (rule 1) pushes those
     * lines out before the controller writes the log into it. */
    memset(ctrl->identify.virt, 0, log_bytes);
    identify_sync(ctrl);
    UWORD status = NVMe_AdminCmd(ctrl, &sqe, NULL);
    identify_sync(ctrl);

    if (status != NVME_STATUS_SUCCESS) {
        IExec->ReleaseSemaphore(&ctrl->io_lock);
        DPRINTF(IExec, "[nvme.device:admin] ctrl %lu SMART refresh failed"
                       " status=0x%04x\n", ctrl->ctrl_idx, status);
        return FALSE;
    }

    /* Parse the Health Information Log (NVMe 1.4 §5.14.1.2) while the
     * page is still ours: the next admin command reuses it. */
    UBYTE *b = (UBYTE *)ctrl->identify.virt;
    struct NVMeSMARTCache fresh;
    struct NVMeSMARTCache *sc = &fresh;

    sc->critical_warning = b[0];
    sc->temp_k           = (UWORD)(b[1] | (b[2] << 8));
    sc->spare_pct        = b[3];
    sc->spare_threshold  = b[4];
    sc->life_used_pct    = b[5];

    /* Each 16-byte total field is a 128-bit LE integer — we read the
     * low 64 bits only, which covers any non-enterprise device. */
    sc->data_read_units    = read_le64(b + 32);
    sc->data_written_units = read_le64(b + 48);
    sc->host_reads         = read_le64(b + 64);
    sc->host_writes        = read_le64(b + 80);
    sc->power_cycles       = read_le64(b + 112);
    sc->power_on_hours     = read_le64(b + 128);
    sc->unsafe_shutdowns   = read_le64(b + 144);
    sc->media_errors       = read_le64(b + 160);

    sc->last_refresh_tbr = nvme_read_tbr();
    sc->valid            = TRUE;
    IExec->ReleaseSemaphore(&ctrl->io_lock);

    IExec->Forbid();
    ctrl->smart_cache = fresh;
    IExec->Permit();

    DPRINTF(IExec, "[nvme.device:admin] ctrl %lu SMART: temp=%luK"
                   " spare=%u%% life=%u%% pcycles(lo)=%lu poh(lo)=%lu\n",
            ctrl->ctrl_idx, (ULONG)sc->temp_k,
            (ULONG)sc->spare_pct, (ULONG)sc->life_used_pct,
            (ULONG)(sc->power_cycles   & 0xFFFFFFFFu),
            (ULONG)(sc->power_on_hours & 0xFFFFFFFFu));
    return TRUE;
}

#endif /* ENABLE_SMART */

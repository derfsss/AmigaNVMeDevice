/*
 * nvme_init.c — per-controller reset / enable / admin-queue bring-up.
 *
 * Sequence (NVMe 1.4 §3.5.1), applied independently to each controller:
 *
 *   1. Read CAP — extract MQES, DSTRD, MPSMIN
 *   2. Disable (CC.EN=0), wait CSTS.RDY=0
 *   3. Allocate admin SQ + CQ (device-shared, see nvme_dma.h),
 *      write ASQ/ACQ/AQA
 *   4. Program CC (page size, entry sizes) and set CC.EN=1
 *   5. Wait CSTS.RDY=1
 *   6. Allocate the 4 KiB Identify scratch page
 *   7. Admin Identify Controller — populate MDTS / model / FW
 *   8. Set Features Number of Queues — how many I/O queue pairs we may
 *      create (ctrl->io_queues_avail)
 *
 * Namespace enumeration and per-unit I/O queue creation happen later
 * in unit_discovery.c on a per-controller basis.
 *
 * Every wait is bounded by the time base, never by an iteration count.
 */

#include "nvme_init.h"
#include "nvme_admin.h"
#include "nvme_device.h"
#include <exec/exec.h>
#include <exec/memory.h>
#include <expansion/pci.h>
#include <string.h>

/* Ready-poll budget in time-base ticks: CAP.TO is in 500 ms units;
 * allow double the declared worst case, floored and capped
 * (NVME_READY_TIMEOUT_MIN_S / _MAX_S).  TO can legally be 0xFF
 * (127.5 s); a controller that never readies must not look like a
 * minute-plus boot hang.  CFS detection aborts a fatal controller far
 * sooner. */
static uint64 ready_budget_ticks(ULONG cap_lo)
{
    ULONG to      = NVME_CAP_TO(cap_lo);
    ULONG secs    = (to + 1) ;                 /* 2 × (TO+1) × 0.5 s */
    if (secs < NVME_READY_TIMEOUT_MIN_S) secs = NVME_READY_TIMEOUT_MIN_S;
    if (secs > NVME_READY_TIMEOUT_MAX_S) secs = NVME_READY_TIMEOUT_MAX_S;
    return nvme_secs_to_ticks(secs);
}

/* Poll CSTS until (csts & mask) == want, the controller is gone (all
 * ones), CFS is set (if cfs_fails), or the deadline passes.  Returns TRUE on the wanted state. */
static BOOL wait_csts(struct NVMeController *ctrl, ULONG mask, ULONG want,
                      uint64 budget_ticks, BOOL cfs_fails, const char *what)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;
    ULONG  base     = ctrl->iobase;
    uint64 deadline = nvme_read_tbr() + budget_ticks;
    ULONG  spins    = 0;

    for (;;) {
        ULONG csts = NVME_R32(base, NULL, NVME_REG_CSTS);
        if (csts == 0xFFFFFFFFu) {
            DLOG(IExec, "[nvme.device:init] ctrl %lu: no answer during %s\n",
                 ctrl->ctrl_idx, what);
            return FALSE;
        }
        if (cfs_fails && (csts & NVME_CSTS_CFS)) {
            DLOG(IExec, "[nvme.device:init] ctrl %lu: CSTS.CFS during %s\n",
                 ctrl->ctrl_idx, what);
            return FALSE;
        }
        if ((csts & mask) == want)
            return TRUE;
        if ((++spins & 0x3FF) == 0 && nvme_read_tbr() >= deadline) {
            DLOG(IExec, "[nvme.device:init] ctrl %lu: %s timeout (CSTS=0x%08lx)\n",
                 ctrl->ctrl_idx, what, csts);
            return FALSE;
        }
    }
}

/* The last resort: without bus mastering no DMA can reach memory. */
static void bus_master_off(struct NVMeController *ctrl)
{
    UWORD cmd = ctrl->pciDevice->ReadConfigWord(PCI_COMMAND);
    cmd &= (UWORD)~PCI_COMMAND_MASTER;
    ctrl->pciDevice->WriteConfigWord(PCI_COMMAND, cmd);
    /* The buffers of the commands in flight go back to their owners only
     * if this took (nvme_io.c:rebuild_queues). */
    if (ctrl->pciDevice->ReadConfigWord(PCI_COMMAND) & PCI_COMMAND_MASTER) {
        struct ExecIFace *IExec = ctrl->dev_base->IExec;
        ctrl->dma_running = TRUE;
        IExec->DebugPrintF("[%s] controller %lu: bus mastering could not be"
                           " turned off - its DMA is NOT known to have stopped\n",
                           DEVNAME, ctrl->ctrl_idx);
    }
}

BOOL NVMe_StopDMA(struct NVMeController *ctrl)
{
    ULONG base = ctrl->iobase;
    ULONG cc   = NVME_R32(base, NULL, NVME_REG_CC);

    /* CFS is no reason to give up here: a reset is what clears it. */
    if (cc != 0xFFFFFFFFu) {
        if (cc & NVME_CC_EN)
            NVME_W32(base, NULL, NVME_REG_CC, cc & ~NVME_CC_EN);
        if (wait_csts(ctrl, NVME_CSTS_RDY, 0, ctrl->ready_ticks, FALSE, "stop")) {
            ctrl->dma_running = FALSE;
            return TRUE;
        }
    }
    bus_master_off(ctrl);
    return FALSE;
}

/* Steps 3b-5: put the (already allocated) admin rings into their initial
 * state, program them, enable, and wait for ready.  The controller must be
 * disabled.  Used at init and after a reset. */
static BOOL start_controller(struct NVMeController *ctrl)
{
    ULONG base = ctrl->iobase;

    ctrl->admin_cq_isr_pos = NVME_ISR_POS_NONE;
    memset(ctrl->admin_sq.virt, 0, ctrl->admin_sq.size);
    memset(ctrl->admin_cq.virt, 0, ctrl->admin_cq.size);
    NVMe_DmaFlush(&ctrl->admin_sq, 0, ctrl->admin_sq.size);
    NVMe_DmaFlush(&ctrl->admin_cq, 0, ctrl->admin_cq.size);

    ctrl->admin_sq_tail    = 0;
    ctrl->admin_cq_head    = 0;
    ctrl->admin_cq_phase   = 1;
    ctrl->next_cmd_id      = 1;
    ctrl->admin_dead       = FALSE;

    /* Program ASQ / ACQ / AQA. */
    NVME_W32(base, NULL, NVME_REG_ASQ_LO, ctrl->admin_sq.phys);
    NVME_W32(base, NULL, NVME_REG_ASQ_HI, 0);
    NVME_W32(base, NULL, NVME_REG_ACQ_LO, ctrl->admin_cq.phys);
    NVME_W32(base, NULL, NVME_REG_ACQ_HI, 0);
    NVME_W32(base, NULL, NVME_REG_AQA,
             NVME_AQA_ASQS(NVME_ADMIN_QUEUE_DEPTH) |
             NVME_AQA_ACQS(NVME_ADMIN_QUEUE_DEPTH));

    /* 4. Enable controller.  CC.MPS must encode the page size we are
     * actually using; NVME_CC_DEFAULT bakes in MPS(0) (4 KiB), which a
     * controller whose CAP.MPSMIN > 0 would reject at enable time. */
    NVME_W32(base, NULL, NVME_REG_CC,
             NVME_CC_DEFAULT | NVME_CC_MPS(ctrl->mpsmin) | NVME_CC_EN);

    /* 5. Wait CSTS.RDY=1; abort on CFS. */
    if (!wait_csts(ctrl, NVME_CSTS_RDY, NVME_CSTS_RDY, ctrl->ready_ticks,
                   TRUE, "enable"))
        return FALSE;

    /* Mask every interrupt vector.  Vector 0 (the only one INTx has) is
     * unmasked by a unit task once it is able to harvest. */
    NVME_W32(base, NULL, NVME_REG_INTMS, 0xFFFFFFFF);
    ctrl->irq_masked       = TRUE;
    ctrl->admin_cq_isr_pos = (1u << 16) | 0u;
    return TRUE;
}

void NVMe_ResetController(struct NVMeController *ctrl, ULONG seen_epoch,
                          const char *why)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    IExec->ObtainSemaphore(&ctrl->io_lock);
    if (ctrl->dead || ctrl->reset_epoch != seen_epoch) {
        IExec->ReleaseSemaphore(&ctrl->io_lock);
        return;
    }

    IExec->DebugPrintF("[%s] controller %lu: %s - resetting it\n",
                       DEVNAME, ctrl->ctrl_idx, why);

    ctrl->admin_cq_isr_pos = NVME_ISR_POS_NONE;
    nvme_w32(ctrl->iobase + NVME_REG_INTMS, 0xFFFFFFFF);
    ctrl->irq_masked = TRUE;

    /* From here on nothing the old queues referenced is written again. */
    BOOL ok = NVMe_StopDMA(ctrl);

    if (ok && ++ctrl->resets_in_row > NVME_MAX_RESETS)
        ok = FALSE;
    if (ok) {
        ok = start_controller(ctrl);
        if (ok) {
            /* A reset returns every feature to its default. */
            (void)NVMe_SetNumQueues(ctrl, NVME_MAX_UNITS_PER_CTRL);
            if (ctrl->vwc_present && !ctrl->vwc_enabled)
                (void)NVMe_SetFeature(ctrl, NVME_FEATURE_VOLATILE_WRITE_CACHE, 0, 0);
            ok = !ctrl->admin_dead;
        }
        if (!ok)
            (void)NVMe_StopDMA(ctrl);
    }
    if (!ok) {
        ctrl->admin_cq_isr_pos = NVME_ISR_POS_NONE;
        ctrl->dead = TRUE;
        IExec->DebugPrintF("[%s] controller %lu does not recover - its units"
                           " fail all transfers until the next boot\n",
                           DEVNAME, ctrl->ctrl_idx);
    }

    ctrl->reset_epoch++;
    IExec->ReleaseSemaphore(&ctrl->io_lock);

    for (ULONG i = 0; i < ctrl->num_units; i++) {
        struct NVMeUnit *unit = ctrl->units[i];
        if (unit && unit->io_wait_task)
            IExec->Signal(unit->io_wait_task, unit->io_signal_mask);
    }
}

BOOL InitNVMe(struct NVMeController *ctrl)
{
    struct NVMeBase  *devBase = ctrl->dev_base;
    struct ExecIFace *IExec   = devBase->IExec;
    ULONG             base    = ctrl->iobase;

    ULONG sq_bytes = NVME_ADMIN_QUEUE_DEPTH * NVME_SQE_SIZE;
    ULONG cq_bytes = NVME_ADMIN_QUEUE_DEPTH * NVME_CQE_SIZE;

    /* 1. Read CAP. */
    ULONG cap_lo = NVME_R32(base, NULL, NVME_REG_CAP_LO);
    ULONG cap_hi = NVME_R32(base, NULL, NVME_REG_CAP_HI);

    ctrl->cap_mqes  = NVME_CAP_MQES(cap_lo) + 1;
    ctrl->cap_dstrd = NVME_CAP_DSTRD_HI(cap_hi);   /* CAP[35:32], NOT CAP_LO */

    ULONG mpsmin = NVME_CAP_MPSMIN_HI(cap_hi);
    ctrl->mpsmin    = mpsmin;
    ctrl->page_size = 4096u << mpsmin;

    /* Per-controller I/O queue depth: our compile-time depth, clamped
     * to what the controller actually supports.  The inflight pipeline
     * keys cids 1..NVME_MAX_INFLIGHT to SQ slots, so the queue must be
     * strictly deeper than the inflight count or the SQ could fill. */
    ctrl->io_queue_depth = (ctrl->cap_mqes < NVME_IO_QUEUE_DEPTH)
                         ? (UWORD)ctrl->cap_mqes : NVME_IO_QUEUE_DEPTH;
    if (ctrl->io_queue_depth <= NVME_MAX_INFLIGHT) {
        DLOG(IExec, "[nvme.device:init] ctrl %lu: MQES=%lu too shallow for"
                    " %u inflight slots — rejecting controller\n",
             ctrl->ctrl_idx, ctrl->cap_mqes, NVME_MAX_INFLIGHT);
        return FALSE;
    }

    ctrl->ready_ticks = ready_budget_ticks(cap_lo);

    DLOG(IExec, "[nvme.device:init] ctrl %lu CAP: MQES=%lu DSTRD=%lu"
                " MPSMIN=%lu page_size=%lu io_qdepth=%u TO=%lu\n",
         ctrl->ctrl_idx, ctrl->cap_mqes, ctrl->cap_dstrd, mpsmin,
         ctrl->page_size, ctrl->io_queue_depth, NVME_CAP_TO(cap_lo));

    /* 2. Disable controller, wait CSTS.RDY=0 (CFS aborts fast). */
    ULONG cc = NVME_R32(base, NULL, NVME_REG_CC);
    if (cc & NVME_CC_EN) {
        NVME_W32(base, NULL, NVME_REG_CC, cc & ~NVME_CC_EN);
        if (!wait_csts(ctrl, NVME_CSTS_RDY, 0, ctrl->ready_ticks, TRUE, "disable")) {
            /* Still running with queues some earlier owner set up. */
            bus_master_off(ctrl);
            return FALSE;
        }
    }

    /* 3. Allocate admin SQ + CQ.  The controller reads the SQ and writes
     *    the CQ; both are page-rounded, contiguous, and kept coherent by
     *    the flush helpers (or CI when NVME_RING_CI confirms it). */
    if (!NVMe_DmaBufAlloc(devBase, &ctrl->admin_sq, sq_bytes,
                          DMA_ReadFromRAM, ctrl->page_size, TRUE)) {
        DLOG(IExec, "[nvme.device:init] ctrl %lu: admin SQ alloc failed\n",
             ctrl->ctrl_idx);
        goto err;
    }
    if (!NVMe_DmaBufAlloc(devBase, &ctrl->admin_cq, cq_bytes,
                          0, ctrl->page_size, TRUE)) {
        DLOG(IExec, "[nvme.device:init] ctrl %lu: admin CQ alloc failed\n",
             ctrl->ctrl_idx);
        goto err;
    }

    /* 3b-5. Program the rings, enable, wait for ready. */
    if (!start_controller(ctrl))
        goto err;

    DLOG(IExec, "[nvme.device:init] ctrl %lu ready — VS=0x%08lx\n",
         ctrl->ctrl_idx, NVME_R32(base, NULL, NVME_REG_VS));

    /* 6. Identify / Get Log Page scratch page (controller writes it). */
    if (!NVMe_DmaBufAlloc(devBase, &ctrl->identify, 4096,
                          0, ctrl->page_size, TRUE))
        goto err;

    /* 7. Identify Controller. */
    if (!NVMe_IdentifyController(ctrl))
        goto err;

    /* 8. Number of Queues.  A controller may default to a single I/O
     *    queue pair; asking first is what every host does before Create
     *    I/O CQ.  If the feature command itself fails we keep the old
     *    behaviour (try to create up to NVME_MAX_UNITS_PER_CTRL) rather
     *    than regress single-namespace controllers. */
    ctrl->io_queues_avail = NVMe_SetNumQueues(ctrl, NVME_MAX_UNITS_PER_CTRL);
    if (ctrl->io_queues_avail == 0)
        ctrl->io_queues_avail = NVME_MAX_UNITS_PER_CTRL;

    return TRUE;

err:
    /* The controller may be enabled and hold these addresses. */
    (void)NVMe_StopDMA(ctrl);
    NVMe_DmaBufFree(devBase, &ctrl->identify);
    NVMe_DmaBufFree(devBase, &ctrl->admin_cq);
    NVMe_DmaBufFree(devBase, &ctrl->admin_sq);
    return FALSE;
}

void NVMe_ShutdownController(struct NVMeController *ctrl)
{
    ULONG base = ctrl->iobase;

    if (!ctrl->admin_sq.virt)
        return;   /* never initialised */
    if (ctrl->dead)
        return;   /* already stopped */

    /* Nothing may raise the line from here on: there is no harvester for
     * it while we shut down, nor after a warm restart. */
    NVME_W32(base, NULL, NVME_REG_INTMS, 0xFFFFFFFF);

    /* Request normal shutdown; wait for CSTS.SHST = 10b (complete),
     * bounded — the backing memory may be about to be freed, or the
     * machine is about to reset. */
    ULONG cc = NVME_R32(base, NULL, NVME_REG_CC);
    NVME_W32(base, NULL, NVME_REG_CC, (cc & ~(3 << 14)) | NVME_CC_SHN_NORM);

    uint64 deadline = nvme_read_tbr() + nvme_secs_to_ticks(NVME_SHUTDOWN_TIMEOUT_S);
    ULONG  spins    = 0;
    for (;;) {
        if (NVME_CSTS_SHST(NVME_R32(base, NULL, NVME_REG_CSTS)) == 2)
            break;
        if ((++spins & 0x3FF) == 0 && nvme_read_tbr() >= deadline) {
            DLOG(ctrl->dev_base->IExec,
                 "[nvme.device:init] ctrl %lu shutdown poll timed out\n",
                 ctrl->ctrl_idx);
            break;
        }
    }

    /* Whether or not it confirmed: the memory is about to be freed or
     * handed to the next boot. */
    (void)NVMe_StopDMA(ctrl);
}

void CleanupNVMe(struct NVMeController *ctrl)
{
    struct NVMeBase *devBase = ctrl->dev_base;

    if (!ctrl->admin_sq.virt) return;   /* never initialised */

    NVMe_ShutdownController(ctrl);

    NVMe_DmaBufFree(devBase, &ctrl->identify);
    NVMe_DmaBufFree(devBase, &ctrl->admin_sq);
    NVMe_DmaBufFree(devBase, &ctrl->admin_cq);
}

/*
 * nvme_irq.c — per-controller PCI INTx ISR + install/remove plumbing.
 *
 * Each NVMeController installs its own IRQ server — `is_Data` points
 * at the owning struct NVMeController, and the ISR only inspects its
 * own controller's queues.  On systems with multiple NVMe controllers
 * sharing an INTx line, each ISR claims independently.
 *
 * Runs in interrupt context: no allocations, no DebugPrintF, no locks.
 * Claim criterion: any I/O CQ of THIS controller, or its admin CQ, has
 * a CQE whose phase bit matches the expected value.  The admin CQ is
 * checked too: admin commands are polled, and their completion raises the
 * line like any other.  A shared level line must never be left with an NVMe
 * completion nobody claims (the storm that froze Pegasos2 in history.md
 * Session 8).  Nor may we claim it while masked: see nvme_irq.h.
 *
 * On claim: mask INTMS (this controller only) so the IRQ line can
 * de-assert while the task drains; signal each
 * unit task whose CQ has an entry; return 1.
 * The unit task unmasks INTMC after harvesting, before it sleeps.
 *
 * The CQE peek flushes the line first (nvme_dma.h rule 2); on a
 * cache-inhibited ring the helper is a no-op.  Queue position is read
 * from the single-word *_isr_pos snapshots so a torn head/phase pair
 * can never make us answer "not ours" while the line is asserted.
 *
 * Install timing: the server is added at the first Open of a unit on
 * the controller, not at resident init.  AddIntServer enables the
 * interrupt chain if we are its first server, and doing that during
 * the resident phase — before every other driver on a shared line has
 * initialised — is a plausible X1000 boot-hang mechanism (OpenPIC +
 * SB600 cascade shared with the GPU).
 */

#include "nvme_irq.h"
#include "nvme_device.h"
#include <exec/exec.h>
#include <exec/interrupts.h>
#include <expansion/pci.h>

static inline ULONG isr_dma_r32(const void *addr)
{
    ULONG val;
    __asm__ volatile ("lwbrx %0, 0, %1" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

/* ISR-visible statistics.  Volatile so debug readers see fresh values.
 * These are global rather than per-controller for simplicity; a
 * multi-controller setup will see aggregate counts. */
volatile ULONG nvme_isr_count    = 0;
volatile ULONG nvme_isr_claimed  = 0;
volatile ULONG nvme_isr_not_ours = 0;

/* Does the CQ at `ring` have a pending entry at the (phase,head) pair
 * packed in `pos`? */
static inline BOOL cq_has_pending(const struct NVMeDmaBuf *ring, ULONG pos)
{
    if (pos == NVME_ISR_POS_NONE)
        return FALSE;
    ULONG head  = pos & 0xFFFFu;
    ULONG phase = (pos >> 16) & 1u;
    ULONG off   = head * NVME_CQE_SIZE;
    NVMe_DmaFlush(ring, off, NVME_CQE_SIZE);
    ULONG dw3    = isr_dma_r32((const UBYTE *)ring->virt + off + 12);
    UWORD status = (UWORD)(dw3 >> 16);
    return NVME_CQE_PHASE(status) == phase;
}

static ULONG nvme_irq_handler(struct ExceptionContext *ctx,
                              struct ExecBase *exec, APTR data)
{
    struct NVMeController *ctrl = (struct NVMeController *)data;
    struct ExecIFace *IExec =
        (struct ExecIFace *)((struct ExecBase *)*((ULONG *)4))->MainInterface;
    (void)ctx; (void)exec;

    nvme_isr_count++;

    /* Masked, so the line is somebody else's.  Claiming it because one of
     * our CQEs is waiting for its task would end the server chain before
     * the device that asserts it is served, over and over.  But ask the
     * register: a controller reset clears it (NVMe 1.4, 3.1.3), and one
     * that failed may do that by itself.  All ones, from a controller that
     * is gone, reads as masked. */
    if (ctrl->irq_masked) {
        if (nvme_r32(ctrl->iobase + NVME_REG_INTMS) & 1) {
            nvme_isr_not_ours++;
            return 0;
        }
        nvme_isr_claimed++;
        nvme_w32(ctrl->iobase + NVME_REG_INTMS, 1);
        for (ULONG i = 0; i < ctrl->num_units; i++) {
            struct NVMeUnit *unit = ctrl->units[i];
            if (unit && unit->io_wait_task)
                IExec->Signal(unit->io_wait_task, unit->io_signal_mask);
        }
        return 1;
    }

    /* Which of this controller's CQs have something?  A unit is woken only
     * for its own completions; each woken task harvests and unmasks. */
    BOOL ours = FALSE;
    /* An admin completion normally wakes nobody: whoever issued the command
     * is polling for it and unmasks the vector when done.  After an admin
     * timeout there is no such poller, so a unit task must drain it. */
    BOOL admin = ctrl->admin_cq.virt &&
                 cq_has_pending(&ctrl->admin_cq, ctrl->admin_cq_isr_pos);
    BOOL wake_all = admin && ctrl->admin_dead;

    for (ULONG i = 0; i < ctrl->num_units; i++) {
        struct NVMeUnit *unit = ctrl->units[i];
        if (!unit || !unit->io_cq.virt)
            continue;
        BOOL pending = cq_has_pending(&unit->io_cq, unit->io_cq_isr_pos);
        if (pending)
            ours = TRUE;
        if ((pending || wake_all) && unit->io_wait_task)
            IExec->Signal(unit->io_wait_task, unit->io_signal_mask);
    }

    if (!ours && !admin) {
        nvme_isr_not_ours++;
        return 0;
    }

    nvme_isr_claimed++;

    /* Mask THIS controller's INTx vector.  Other NVMe controllers on the
     * shared line continue to assert independently. */
    nvme_w32(ctrl->iobase + NVME_REG_INTMS, 1);
    ctrl->irq_masked = TRUE;

    return 1;
}

BOOL NVMe_HoldVector(struct NVMeController *ctrl, BOOL force)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;
    BOOL ok;

    IExec->Forbid();
    ok = !ctrl->irq_installed || ctrl->irq_masked || force;
    if (ok)
        ctrl->irq_holds++;
    IExec->Permit();
    return ok;
}

/* Under Forbid.  The flag first: the interrupt may come with the write. */
static void unmask_now(struct NVMeController *ctrl)
{
    ctrl->irq_unmask_due = FALSE;
    ctrl->irq_masked     = FALSE;
    nvme_w32(ctrl->iobase + NVME_REG_INTMC, 1);
}

void NVMe_DropVector(struct NVMeController *ctrl)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    IExec->Forbid();
    if (--ctrl->irq_holds == 0 && ctrl->irq_unmask_due)
        unmask_now(ctrl);
    IExec->Permit();
}

void NVMe_UnmaskVector(struct NVMeController *ctrl)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    if (!ctrl->irq_installed)
        return;
    IExec->Forbid();
    if (ctrl->irq_holds > 0)
        ctrl->irq_unmask_due = TRUE;
    else if (ctrl->irq_masked)
        unmask_now(ctrl);
    IExec->Permit();
}

BOOL InstallNVMeInterrupt(struct NVMeController *ctrl)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    ctrl->irq_attempted = TRUE;

    /* Default to polling; only clear it on full success. */
    ctrl->polling_mode  = TRUE;
    ctrl->irq_installed = FALSE;

    if (!ctrl->pciDevice) return FALSE;

    ULONG irq = ctrl->pciDevice->MapInterrupt();
    if (irq == 0) {
        DLOG(IExec, "[nvme.device:irq] ctrl %lu: MapInterrupt returned 0 —"
                    " polling fallback\n", ctrl->ctrl_idx);
        return FALSE;
    }

    ctrl->irq_handler.is_Node.ln_Type = NT_INTERRUPT;
    ctrl->irq_handler.is_Node.ln_Pri  = 0;
    ctrl->irq_handler.is_Node.ln_Name = "nvme.device irq";
    ctrl->irq_handler.is_Code         = (VOID (*)())nvme_irq_handler;
    ctrl->irq_handler.is_Data         = ctrl;

    if (!IExec->AddIntServer(irq, &ctrl->irq_handler)) {
        DLOG(IExec, "[nvme.device:irq] ctrl %lu: AddIntServer(%lu) failed —"
                    " polling fallback\n", ctrl->ctrl_idx, irq);
        return FALSE;
    }
    NVME_LEAK_INC(nvme_leak_irq);

    ctrl->irq_vector    = irq;
    ctrl->irq_installed = TRUE;
    ctrl->polling_mode  = FALSE;

    DLOG(IExec, "[nvme.device:irq] ctrl %lu: INTx installed on vector %lu\n",
         ctrl->ctrl_idx, irq);
    return TRUE;
}

void RemoveNVMeInterrupt(struct NVMeController *ctrl)
{
    struct ExecIFace *IExec = ctrl->dev_base->IExec;

    if (!ctrl->irq_installed) return;

    /* Mask before removing so a late CQE cannot call into the
     * soon-to-be-freed Interrupt struct. */
    nvme_w32(ctrl->iobase + NVME_REG_INTMS, 1);

    IExec->RemIntServer(ctrl->irq_vector, &ctrl->irq_handler);
    NVME_LEAK_DEC(nvme_leak_irq);
    ctrl->irq_installed = FALSE;
    ctrl->polling_mode  = TRUE;

    DLOG(IExec, "[nvme.device:irq] ctrl %lu: INTx removed from vector %lu\n",
         ctrl->ctrl_idx, ctrl->irq_vector);
}

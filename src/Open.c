/*
 * Open.c — driver-manager Open vector (_manager_Open).
 *
 * Called by OpenDevice() for every unit open.  On the FIRST open of a
 * given unit it lazily spawns the unit's async I/O task (bringing up
 * DMA bounces, PRP pages, and the message port).  On subsequent opens
 * it just bumps the unit's open_count.  open_lock serialises all of it
 * with other opens and closes: starting the task Waits, which would let a
 * second opener start a second one.
 *
 * The first open of any unit on a controller also arms interrupts for
 * that controller, in this order:
 *
 *   1. InstallNVMeInterrupt — AddIntServer on the shared INTx line.
 *      Done here rather than at resident init so we never enable a
 *      shared interrupt chain before every other driver on it exists
 *      (the X1000's OpenPIC + SB600 cascade shares the line with the
 *      GPU).  Note the mounter opens unit 0 during boot, so this is
 *      still a boot-time event — but a late one.
 *   2. UnitTask_Start — the task reads ctrl->irq_installed to choose
 *      between Wait()-driven and timer-tick harvesting, so the install
 *      must precede it.
 *   3. Clear PCI INTx-disable — only now is there a harvester for
 *      whatever the function asserts.
 *
 * Always clears LIBF_DELEXP — if Expunge was deferred while the device
 * was fully closed, a new open must re-claim it.
 *
 * On failure the IORequest is poisoned (io_Unit = -1, io_Device = -1)
 * per exec convention so the caller detects the error via OpenDevice's
 * return code.
 */

#include "nvme_device.h"
#include "nvme_irq.h"
#include "unit_task.h"
#include <exec/errors.h>
#include <exec/exec.h>
#include <expansion/pci.h>

/* Returns io_Error, 0 for success.  The SDK now declares Open as VOID, but
 * it used to return the error, and diskcache.library 3.30 still goes by
 * that: for a native device it calls this vector itself, with a second
 * request, and gives the device up if the result is not 0.  Up to v1.71 we
 * returned the device base, so DiskCache never cached an nvme.device unit. */
LONG _manager_Open(struct DeviceManagerInterface *Self, struct IOStdReq *ioreq,
                   ULONG unitNum, ULONG flags)
{
    struct NVMeBase *devBase = (struct NVMeBase *)Self->Data.LibBase;
    struct NVMeUnit *unit;

    /* Counted first, so an Expunge while the unit starts finds it open. */
    devBase->dev_Base.dd_Library.lib_OpenCnt++;
    devBase->IExec->ObtainSemaphore(&devBase->open_lock);

#ifdef DEBUG
    {
        struct Task *caller = devBase->IExec->FindTask(NULL);
        DPRINTF(devBase->IExec,
                "[nvme.device:Open] Open unit %lu requested by task '%s' (flags=%lu)\n",
                unitNum,
                caller && caller->tc_Node.ln_Name ? caller->tc_Node.ln_Name : "(null)",
                flags);
    }
#endif

    /* "New devices should always check the mn_Length field and refuse to
     * open when its smaller than the minimum required" (exec OpenDevice).
     * 0 is let through: a request built by hand often leaves it unset. */
    if (ioreq->io_Message.mn_Length != 0 &&
        ioreq->io_Message.mn_Length < sizeof(struct IOStdReq)) {
        ioreq->io_Error = IOERR_BADLENGTH;
        goto bailout;
    }

    if (unitNum >= devBase->num_global_units) {
        ioreq->io_Error = IOERR_OPENFAIL;
        goto bailout;
    }

    unit = devBase->global_units[unitNum];
    if (unit == NULL) {
        ioreq->io_Error = IOERR_OPENFAIL;
        goto bailout;
    }

    /* Start unit task on the first open ever; it stays from then on. */
    if (unit->task == NULL) {
        struct NVMeController *ctrl = unit->ctrl;

        if (ctrl && !ctrl->irq_attempted) {
            InstallNVMeInterrupt(ctrl);
            DLOG(devBase->IExec, "[nvme.device:Open] ctrl %lu: I/O mode = %s\n",
                 ctrl->ctrl_idx,
                 ctrl->polling_mode ? "POLLING (timer tick, no IRQ)" : "IRQ-driven");
        }

        if (!UnitTask_Start(devBase, unit)) {
            DPRINTF(devBase->IExec, "[nvme.device:Open] UnitTask_Start failed for unit %lu\n", unitNum);
            ioreq->io_Error = IOERR_OPENFAIL;
            goto bailout;
        }

        /* A harvester now exists for this controller, so it is finally
         * safe to let the function drive INTx.  The PCI INTx-disable
         * bit was left SET through resident init (pci_discovery.c).
         * Without an interrupt server it stays set: nobody would claim. */
        if (ctrl && ctrl->pciDevice && ctrl->irq_installed && !ctrl->intx_enabled) {
            UWORD cmd = ctrl->pciDevice->ReadConfigWord(PCI_COMMAND);
            cmd &= (UWORD)~PCI_COMMAND_INT_DISABLE;
            ctrl->pciDevice->WriteConfigWord(PCI_COMMAND, cmd);
            ctrl->intx_enabled = TRUE;
        }
    }

    unit->open_count++;
    unit->unit_Base.unit_OpenCnt++;
    ioreq->io_Unit                        = (struct Unit *)unit;
    ioreq->io_Error                       = 0;
    ioreq->io_Message.mn_Node.ln_Type     = NT_REPLYMSG;

    devBase->dev_Base.dd_Library.lib_Flags &= ~LIBF_DELEXP;
    devBase->IExec->ReleaseSemaphore(&devBase->open_lock);
    return 0;

bailout:
    devBase->IExec->ReleaseSemaphore(&devBase->open_lock);
    ioreq->io_Unit   = (struct Unit *)-1;
    ioreq->io_Device = (struct Device *)-1;
    devBase->dev_Base.dd_Library.lib_OpenCnt--;
    return ioreq->io_Error;
}

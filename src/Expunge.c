/*
 * Expunge.c — driver-manager Expunge vector (_manager_Expunge).
 *
 * Called when exec tries to reclaim the library's memory.  If OpenCnt
 * is non-zero we set LIBF_DELEXP and return 0 so the caller defers.
 * Once all opens have released we walk every controller and unit,
 * freeing resources in strict reverse-allocation order:
 *
 *   Denounce every announced unit from mounter.library
 *   Remove the reset callback
 *   For each unit:
 *       Shutdown unit task (frees bounce/PRP pages, message port, timer)
 *   For each controller:
 *       RemoveNVMeInterrupt, CleanupNVMe (CC.SHN + free admin rings)
 *   For each unit:
 *       Free I/O rings and the unit struct
 *   For each controller:
 *       Free BAR0 resource range, Unlock + release PCIDevice
 *   Close utility, expansion; DeleteLibrary.
 *
 * Returns the driver seglist on a true unload; returns 0 when deferred.
 */

#include "nvme_device.h"
#include "nvme_init.h"
#include "nvme_irq.h"
#include "unit_task.h"
#include <exec/exec.h>
#include <interfaces/mounter.h>
#include <libraries/mounter.h>

static void denounce_units(struct NVMeBase *devBase)
{
    struct ExecIFace *IExec = devBase->IExec;

    struct Library      *MounterBase = IExec->OpenLibrary("mounter.library", 0);
    struct MounterIFace *IMounter    = MounterBase ?
        (struct MounterIFace *)IExec->GetInterface(MounterBase, "main", 1, NULL)
                                                  : NULL;
    if (IMounter) {
        for (ULONG u = 0; u < devBase->num_global_units; u++) {
            struct NVMeUnit *unit = devBase->global_units[u];
            if (unit && unit->announced) {
                IMounter->DenounceDevice(DEVNAME, unit->unit_num);
                unit->announced = FALSE;
            }
        }
        IExec->DropInterface((struct Interface *)IMounter);
    }
    if (MounterBase)
        IExec->CloseLibrary(MounterBase);
}

BPTR _manager_Expunge(struct DeviceManagerInterface *Self)
{
    struct NVMeBase  *devBase = (struct NVMeBase *)Self->Data.LibBase;
    struct ExecIFace *IExec   = devBase->IExec;
    BPTR              seglist = (BPTR)NULL;

    DPRINTF(IExec, "[nvme.device:Expunge] OpenCnt=%u\n",
            devBase->dev_Base.dd_Library.lib_OpenCnt);

    if (devBase->dev_Base.dd_Library.lib_OpenCnt != 0) {
        devBase->dev_Base.dd_Library.lib_Flags |= LIBF_DELEXP;
        DPRINTF(IExec, "[nvme.device:Expunge] Deferred (LIBF_DELEXP set)\n");
        return 0;
    }

    seglist = devBase->dev_SegList;
    IExec->Remove((struct Node *)devBase);

    denounce_units(devBase);

    if (devBase->reset_cb_installed) {
        IExec->RemResetCallback(&devBase->reset_cb);
        devBase->reset_cb_installed = FALSE;
    }

    /* Shut down every unit task first so nothing submits new I/O. */
    for (ULONG u = 0; u < devBase->num_global_units; u++) {
        struct NVMeUnit *unit = devBase->global_units[u];
        if (unit)
            UnitTask_Shutdown(devBase, unit);
    }

    /* Quiesce every controller BEFORE freeing the unit queue memory:
     * RemoveNVMeInterrupt masks INTx, CleanupNVMe requests a normal
     * NVMe shutdown (CC.SHN) and waits for SHST=complete.  Until that
     * point the controller may still DMA into the I/O CQs, so the
     * backing pages must stay mapped. */
    for (ULONG c = 0; c < devBase->num_controllers; c++) {
        RemoveNVMeInterrupt(&devBase->controllers[c]);
        CleanupNVMe(&devBase->controllers[c]);
    }

    /* Free each unit's I/O SQ/CQ backing and release the unit struct. */
    for (ULONG u = 0; u < devBase->num_global_units; u++) {
        struct NVMeUnit *unit = devBase->global_units[u];
        if (!unit) continue;

        NVMe_DmaBufFree(devBase, &unit->io_sq);
        NVMe_DmaBufFree(devBase, &unit->io_cq);

        IExec->FreeVec(unit);
        NVME_LEAK_DEC(nvme_leak_vec);
        devBase->global_units[u] = NULL;
    }
    devBase->num_global_units = 0;

    /* Per-controller PCI resource release (IRQ + admin teardown already
     * happened in the quiesce loop above). */
    for (ULONG c = 0; c < devBase->num_controllers; c++) {
        struct NVMeController *ctrl = &devBase->controllers[c];

        if (ctrl->pciDevice) {
            if (ctrl->bar0) {
                ctrl->pciDevice->FreeResourceRange(ctrl->bar0);
                NVME_LEAK_DEC(nvme_leak_resource);
            }
            if (ctrl->pci_locked) {
                ctrl->pciDevice->Unlock();
                ctrl->pci_locked = FALSE;
            }
            devBase->IPCI->FreeDevice(ctrl->pciDevice);
            NVME_LEAK_DEC(nvme_leak_pcidev);
            ctrl->pciDevice = NULL;
            ctrl->bar0      = NULL;
        }
        ctrl->num_units = 0;
    }
    devBase->num_controllers = 0;

    if (devBase->IUtility) {
        IExec->DropInterface((struct Interface *)devBase->IUtility);
        NVME_LEAK_DEC(nvme_leak_interface);
    }
    if (devBase->UtilityBase) {
        IExec->CloseLibrary(devBase->UtilityBase);
        NVME_LEAK_DEC(nvme_leak_library);
    }
    if (devBase->IPCI) {
        IExec->DropInterface((struct Interface *)devBase->IPCI);
        NVME_LEAK_DEC(nvme_leak_interface);
    }
    if (devBase->ExpansionBase) {
        IExec->CloseLibrary(devBase->ExpansionBase);
        NVME_LEAK_DEC(nvme_leak_library);
    }

    /* Final audit — debug builds only.  Any non-zero count is a leak. */
    NVMe_DumpLeakStats(IExec);

    IExec->DeleteLibrary((struct Library *)devBase);
    return seglist;
}

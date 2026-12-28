/*
 * unit_discovery.c — enumerate namespaces on one NVMe controller,
 * build NVMeUnit structs, provision per-unit I/O queues, and announce
 * to mounter.library.
 *
 * Called once per controller from _manager_Init after that controller's
 * admin-queue bring-up.  For each active NSID returned by Identify
 * CNS=2 (capped at NVME_MAX_UNITS_PER_CTRL and at the number of I/O
 * queue pairs the controller granted in Set Features 0x07):
 *
 *   1. AllocVec the NVMeUnit (MEMF_SHARED: the ISR and every BeginIO
 *      caller read it); record flat unit_num, nsid, queue_id, and
 *      back-pointers (ctrl + dev_base).
 *   2. Identify Namespace (CNS=0) — populates block_size / total_blocks.
 *   3. Allocate the I/O SQ and CQ (device-shared, see nvme_dma.h).
 *   4. Admin Create I/O CQ (IEN=1), then Admin Create I/O SQ.
 *   5. Add unit to devBase->global_units[] and announce via mounter,
 *      if it is there: in Kickstart 54.57 mounter.library initialises
 *      after us, and partitions are found through diskboot.config.
 *
 * Unit tasks are NOT spawned here — they start lazily on first Open().
 *
 * Returns the number of units successfully brought up on this controller.
 */

#include "unit_discovery.h"
#include "nvme_admin.h"
#include "nvme_device.h"
#include "version.h"
#include <exec/exec.h>
#include <exec/memory.h>
#include <interfaces/mounter.h>
#include <libraries/mounter.h>

static void free_unit(struct NVMeBase *devBase, struct NVMeUnit *unit)
{
    struct ExecIFace *IExec = devBase->IExec;
    NVMe_DmaBufFree(devBase, &unit->io_sq);
    NVMe_DmaBufFree(devBase, &unit->io_cq);
    IExec->FreeVec(unit);
    NVME_LEAK_DEC(nvme_leak_vec);
}

ULONG DiscoverUnits(struct NVMeController *ctrl)
{
    struct NVMeBase  *devBase = ctrl->dev_base;
    struct ExecIFace *IExec   = devBase->IExec;

    ULONG nsids[NVME_MAX_UNITS_PER_CTRL];
    ULONG count = NVMe_IdentifyNSList(ctrl, nsids, NVME_MAX_UNITS_PER_CTRL);
    if (count == 0) {
        DLOG(IExec, "[nvme.device:discovery] ctrl %lu: no namespaces\n",
             ctrl->ctrl_idx);
        return 0;
    }

    /* One I/O queue pair per unit; never more than the controller granted. */
    if (count > ctrl->io_queues_avail) {
        DLOG(IExec, "[nvme.device:discovery] ctrl %lu: %lu namespaces but"
                    " only %lu I/O queue pair(s) granted — exposing %lu\n",
             ctrl->ctrl_idx, count, ctrl->io_queues_avail, ctrl->io_queues_avail);
        count = ctrl->io_queues_avail;
    }

    ULONG brought_up = 0;

    for (ULONG i = 0; i < count; i++) {
        if (devBase->num_global_units >= NVME_MAX_GLOBAL_UNITS) {
            DLOG(IExec, "[nvme.device:discovery] Global unit cap %u"
                        " reached; dropping NSIDs on ctrl %lu\n",
                 NVME_MAX_GLOBAL_UNITS, ctrl->ctrl_idx);
            break;
        }

        struct NVMeUnit *unit = IExec->AllocVecTags(sizeof(struct NVMeUnit),
            AVT_Type,           MEMF_SHARED,
            AVT_ClearWithValue, 0,
            TAG_DONE);
        if (!unit) {
            DLOG(IExec, "[nvme.device:discovery] AllocVec NVMeUnit failed\n");
            continue;
        }
        NVME_LEAK_INC(nvme_leak_vec);

        /* A struct Unit starts with a message port; make it a valid one. */
        struct MsgPort *up = &unit->unit_Base.unit_MsgPort;
        up->mp_Node.ln_Type = NT_MSGPORT;
        up->mp_Flags        = PA_IGNORE;
        IExec->NewList(&up->mp_MsgList);
        IExec->NewList((struct List *)&unit->held);

        unit->unit_num    = devBase->num_global_units;  /* flat numbering */
        unit->nsid        = nsids[i];
        unit->queue_id    = (UWORD)(ctrl->num_units + 1);  /* 1-based, local */
        unit->queue_depth = ctrl->io_queue_depth;  /* MQES-clamped in InitNVMe */
        unit->ctrl        = ctrl;
        unit->dev_base    = devBase;

        if (!NVMe_IdentifyNamespace(ctrl, unit)) {
            free_unit(devBase, unit);
            continue;
        }

        /* A namespace with NSZE=0 has no addressable blocks — exposing
         * it as a unit would only produce LBA-out-of-range errors on
         * every access.  Skip it. */
        if (unit->total_blocks == 0) {
            DLOG(IExec, "[nvme.device:discovery] ctrl %lu NS %lu has zero"
                        " capacity — skipping\n", ctrl->ctrl_idx, nsids[i]);
            free_unit(devBase, unit);
            continue;
        }

        ULONG sq_bytes = NVME_IO_QUEUE_DEPTH * NVME_SQE_SIZE;
        ULONG cq_bytes = NVME_IO_QUEUE_DEPTH * NVME_CQE_SIZE;

        /* The controller reads the SQ and writes the CQ. */
        if (!NVMe_DmaBufAlloc(devBase, &unit->io_sq, sq_bytes,
                              DMA_ReadFromRAM, ctrl->page_size, TRUE) ||
            !NVMe_DmaBufAlloc(devBase, &unit->io_cq, cq_bytes,
                              0, ctrl->page_size, TRUE)) {
            DLOG(IExec, "[nvme.device:discovery] I/O queue alloc failed"
                        " for NS %lu\n", nsids[i]);
            free_unit(devBase, unit);
            continue;
        }

        unit->io_sq_tail    = 0;
        unit->io_cq_head    = 0;
        unit->io_cq_phase   = 1;
        unit->io_cq_isr_pos = (1u << 16) | 0u;
        unit->epoch         = ctrl->reset_epoch;

        BOOL cq_ok = NVMe_CreateIOCQ(ctrl, unit);
        if (!cq_ok || !NVMe_CreateIOSQ(ctrl, unit)) {
            /* The rings may go back only if the controller surely does not
             * know them: after a timeout it might, and a completion queue
             * outlives the failure of its submission queue. */
            BOOL forgotten = !ctrl->admin_dead &&
                             (!cq_ok || NVMe_DeleteIOCQ(ctrl, unit));
            if (forgotten)
                free_unit(devBase, unit);
            else
                DLOG(IExec, "[nvme.device:discovery] ctrl %lu: keeping the"
                            " rings of queue %u, the controller may still"
                            " use them\n", ctrl->ctrl_idx, unit->queue_id);
            continue;
        }

        /* Register unit in both the per-controller and the flat table. */
        ctrl->units[ctrl->num_units++]                 = unit;
        devBase->global_units[devBase->num_global_units++] = unit;
        brought_up++;

        DLOG(IExec, "[nvme.device:discovery] ctrl %lu unit %lu (NS %lu):"
                    " blocks=(hi:%lu lo:%lu) bytes/block=%lu\n",
             ctrl->ctrl_idx, unit->unit_num, unit->nsid,
             (ULONG)(unit->total_blocks >> 32),
             (ULONG)(unit->total_blocks & 0xFFFFFFFFu),
             unit->block_size);
    }

    /* Announce each unit on this controller to mounter.library. */
    if (brought_up == 0) return 0;

    struct Library      *MounterBase = IExec->OpenLibrary("mounter.library", 0);
    struct MounterIFace *IMounter    = MounterBase ?
        (struct MounterIFace *)IExec->GetInterface(MounterBase, "main", 1, NULL)
                                                  : NULL;

    if (IMounter) {
        for (ULONG i = ctrl->num_units - brought_up; i < ctrl->num_units; i++) {
            struct NVMeUnit *u = ctrl->units[i];
            DLOG(IExec, "[nvme.device:discovery] Announcing unit %lu\n",
                 u->unit_num);
            u->announced = IMounter->AnnounceDeviceTags(DEVNAME, u->unit_num,
                                                        TAG_END) ? TRUE : FALSE;
        }
        IExec->DropInterface((struct Interface *)IMounter);
    } else {
        DLOG(IExec, "[nvme.device:discovery] mounter.library unavailable\n");
    }

    if (MounterBase)
        IExec->CloseLibrary(MounterBase);

    return brought_up;
}

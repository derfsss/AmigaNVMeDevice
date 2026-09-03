#ifndef NVME_INIT_H
#define NVME_INIT_H

/*
 * nvme_init.h — NVMe controller reset, enable, and admin-queue setup.
 *
 * The InitNVMe → DiscoverUnits pair is the complete bring-up sequence:
 *
 *   InitNVMe(ctrl)
 *     1. Read CAP — MQES, DSTRD, MPSMIN (NVMe 1.4 §3.1.1)
 *     2. Disable controller (CC.EN=0); wait CSTS.RDY=0
 *     3. Allocate admin SQ + CQ, DMA-map, program ASQ/ACQ/AQA
 *     4. Program CC (page size, SQ/CQ entry sizes) and set CC.EN=1
 *     5. Wait CSTS.RDY=1
 *     6. Allocate the shared 4 KiB Identify scratch buffer
 *     7. Identify Controller (CNS=1) — extract MDTS, model, FW
 *     8. Set Features Number of Queues — learn how many I/O queue
 *        pairs the controller grants (ctrl->io_queues_avail)
 *
 *   DiscoverUnits(ctrl)  (in unit_discovery.c)
 *     9. Identify Active NSID List (CNS=2)
 *    10. For each NSID (up to the granted queue count): Identify
 *        Namespace (CNS=0), allocate I/O SQ+CQ, Admin Create CQ, Admin
 *        Create SQ, announce to mounter.library.
 *
 * All admin commands use polling; interrupt vector 0 stays masked until
 * a unit task is running and unmasks it.
 */

#include "nvme_device.h"

/* Full per-controller initialisation (steps 1-8).  Returns TRUE on
 * success.  Called once for each controller discovered on the PCI bus. */
BOOL InitNVMe(struct NVMeController *ctrl);

/* Graceful controller shutdown — issues CC.SHN normal shutdown, waits
 * for SHST=complete, then frees admin queues and the identify buffer. */
void CleanupNVMe(struct NVMeController *ctrl);

/* CC.SHN normal shutdown + bounded CSTS.SHST poll, nothing else.  Used
 * by CleanupNVMe and by the exec reset callback (runs under Forbid on
 * ColdReboot, so it touches registers only). */
void NVMe_ShutdownController(struct NVMeController *ctrl);

#endif /* NVME_INIT_H */

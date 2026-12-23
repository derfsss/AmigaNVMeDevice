#ifndef NVME_ADMIN_H
#define NVME_ADMIN_H

/*
 * nvme_admin.h — Admin Submission/Completion queue command helpers.
 *
 * All admin commands in this driver are serialised via ctrl->io_lock
 * and use synchronous polling of the admin CQ phase bit (NVMe 1.4 §4.6).
 *
 * Interrupt vector 0 is masked for the duration of every admin command
 * and restored afterwards to whatever it was; the ISR also claims (and
 * masks) an admin CQE it happens to see, so an admin completion can
 * never be an unclaimed level interrupt on a shared line.
 *
 * NVMe specification references use "NVMe 1.4 §x.y" throughout this
 * code base.  Register field layouts match that revision.
 */

#include "nvme_device.h"

/*
 * NVMe_AdminCmd — submit one admin SQE to `ctrl` and poll for its
 * completion.  Caller fills opcode / NSID / PRP / cdwN; this function
 * assigns a command ID, writes the SQE with LE byte-swap, flushes it,
 * rings the SQ tail doorbell, and polls the matching CQE phase bit for
 * up to NVME_ADMIN_TIMEOUT_SECS (time-base clock, not iterations).
 *
 * dw0_out (may be NULL) receives the CQE's DW0 — the value returned by
 * Get Features and Set Features (Number of Queues), and the abort
 * result of Abort.
 *
 * Caller must hold ctrl->io_lock.  Returns the 16-bit status word
 * (0 = success, 0xFFFF = timeout).
 */
UWORD NVMe_AdminCmd(struct NVMeController *ctrl, struct nvme_sqe *sqe,
                    ULONG *dw0_out);

/*
 * NVMe_IdentifyController — Admin Identify, CNS=1.
 * Populates ctrl->identify and extracts MDTS into
 * ctrl->max_transfer_bytes.  Returns TRUE on success.
 */
BOOL NVMe_IdentifyController(struct NVMeController *ctrl);

/* Admin Identify, CNS=2 — fills caller-supplied array with up to
 * max_nsids active namespace IDs; returns count (0 on error). */
ULONG NVMe_IdentifyNSList(struct NVMeController *ctrl, ULONG *nsids, ULONG max_nsids);

/* Admin Identify, CNS=0, NSID=unit->nsid.  Populates block_size,
 * total_blocks, block_shift on *unit. */
BOOL NVMe_IdentifyNamespace(struct NVMeController *ctrl, struct NVMeUnit *unit);

/* Admin Create I/O Completion Queue (unit->queue_id), IEN=1 on vector 0. */
BOOL NVMe_CreateIOCQ(struct NVMeController *ctrl, struct NVMeUnit *unit);

/* Admin Delete I/O Completion Queue, for when Create SQ failed after it. */
BOOL NVMe_DeleteIOCQ(struct NVMeController *ctrl, struct NVMeUnit *unit);

/* After an admin timeout (ctrl->admin_dead): consume completions that
 * turned up late.  If any did, the admin queue is usable again. */
void NVMe_DrainAdminCQ(struct NVMeController *ctrl);

/* Admin Create I/O Submission Queue, paired with the CQ of the same
 * queue ID. */
BOOL NVMe_CreateIOSQ(struct NVMeController *ctrl, struct NVMeUnit *unit);

/*
 * NVMe_SetNumQueues — Set Features 0x07.  Asks for `want` I/O queue
 * pairs and returns the number the controller actually granted
 * (min(NSQA, NCQA) + 1, at least 1).  On command failure returns 0 and
 * the caller decides how to proceed.
 */
ULONG NVMe_SetNumQueues(struct NVMeController *ctrl, ULONG want);

/*
 * NVMe_AbortCmd — Admin Abort (opcode 0x08) for (sqid, cid).  Best
 * effort: a controller may decline (DW0 bit 0 set) and the command may
 * still complete later — which is exactly why timed-out slots stay
 * reserved until their CQE arrives.  Skipped once ctrl->admin_dead.
 */
UWORD NVMe_AbortCmd(struct NVMeController *ctrl, UWORD sqid, UWORD cid);

#ifdef ENABLE_SMART
/* Admin Get Log Page 0x02 (SMART / Health Information, NVMe 1.4 §5.14.1.2).
 * Populates ctrl->smart_cache; stamps the TBR tick when done so the
 * next call within NVME_SMART_REFRESH_SECS is skipped.  Acquires
 * ctrl->io_lock internally; caller MUST NOT hold it. */
BOOL NVMe_RefreshSMART(struct NVMeController *ctrl);
#endif

/* ------------------------------------------------------------------ */
/* Set/Get Features (Admin opcodes 0x09 / 0x0A)                        */
/* ------------------------------------------------------------------ */

/*
 * NVMe_SetFeature — issue an Admin Set Features command for feature
 * identifier `fid` (e.g. NVME_FEATURE_VOLATILE_WRITE_CACHE).  cdw11
 * carries the feature-specific value (for VWC, bit 0 = 1 enables the
 * write cache).  cdw12 is reserved for features that need it (most
 * leave it zero).
 *
 * Acquires ctrl->io_lock internally; the caller must NOT be holding it.
 * Returns the 16-bit NVMe status (0 = success).
 */
UWORD NVMe_SetFeature(struct NVMeController *ctrl, ULONG fid,
                      ULONG cdw11, ULONG cdw12);

/*
 * NVMe_GetFeature — issue an Admin Get Features command for feature
 * identifier `fid` with the given `sel` (selector: 0=current, 1=default,
 * 2=saved, 3=supported capabilities).  On success, writes the CQE DW0
 * (which carries the feature value for most identifiers) to *out_value.
 *
 * Acquires ctrl->io_lock internally.  Returns the 16-bit NVMe status.
 */
UWORD NVMe_GetFeature(struct NVMeController *ctrl, ULONG fid, ULONG sel,
                      ULONG *out_value);

#endif /* NVME_ADMIN_H */

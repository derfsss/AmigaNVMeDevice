/*
 * unit_task.c — per-unit async I/O task, SCSI-command synthesis, and
 * the dispatch of every "real" IORequest that BeginIO cannot finish
 * inline.
 *
 * The task owns:
 *   - unit->io_port         — message port BeginIO PutMsg's to
 *   - unit->inflight[]      — NVME_MAX_INFLIGHT command slots
 *   - unit->bounce[]        — pre-pinned bounce buffers
 *   - unit->prp_list[]      — one pre-allocated PRP list page per slot
 *   - unit->timer_*         — a timer.device request for ticks/deadlines
 *
 * Event loop (interrupt-driven): harvest, drain the port, ring once,
 * harvest again, unmask INTMC, Wait().  The ISR masks the vector and
 * signals us on every completion; nothing spins.  With no IRQ
 * available the same loop sleeps on a 1 ms timer.device tick while
 * I/O is in flight and on Wait() when idle.  A 1 s watchdog tick
 * while I/O is in flight retires commands older than
 * NVME_IO_TIMEOUT_SECS (nvme_io.c).
 *
 * Startup uses a one-shot handshake (NVMeTaskStartMsg passed through
 * the new task's tc_UserData) so UnitTask_Start blocks until the task
 * has claimed its resources.  Shutdown raises SIGBREAKF_CTRL_C and
 * waits on an ack signal.
 *
 * HD_SCSICMD is handled here because NVMe is not SCSI but several
 * Workbench tools (Media Toolbox, HDToolbox, SFSCheck) still expect
 * SCSI responses.  We synthesise INQUIRY (standard + VPD 0x00/0x80/
 * 0x83), READ CAPACITY 10/16, TEST UNIT READY, SYNCHRONIZE CACHE;
 * MODE SENSE/SELECT, LOG SENSE, UNMAP and ATA PASS-THROUGH live in
 * src/scsi_cmds/.  Anything else returns CHECK CONDITION with
 * ILLEGAL REQUEST sense.
 */

#include "unit_task.h"
#include "nvme_io.h"
#include "nvme_device.h"
#include "nvme_cmds.h"
#include "nvme_scsi.h"
#include <exec/exec.h>
#include <exec/memory.h>
#include <devices/timer.h>
#include <devices/trackdisk.h>
#include <devices/scsidisk.h>
#include <devices/newstyle.h>
#include <libraries/mounter.h>
#include <string.h>

/* Above the filesystem handlers that feed us (SFS runs at 10/11), below
 * input.device (20).  A completion handler at priority 0 would be
 * preempted by every user task for a full quantum. */
#define NVME_UNIT_TASK_PRI   10
#define NVME_UNIT_TASK_STACK 16384

/* Watchdog tick while I/O is in flight and interrupts do the waking. */
#define NVME_WATCHDOG_TICK_US  1000000u

/* ------------------------------------------------------------------ */
/* Start message — passed via tc_UserData for handshake               */
/* ------------------------------------------------------------------ */

struct NVMeTaskStartMsg {
    struct NVMeBase *devBase;
    struct NVMeUnit *unit;
    struct Task     *parent_task;
    ULONG            ready_mask; /* signal mask to send to parent when ready */
    LONG             ready_bit;  /* signal bit allocated by parent */
};

/* ------------------------------------------------------------------ */
/* HD_SCSICMD: synthesize SCSI responses for Media Toolbox et al.     */
/* NVMe is not SCSI, but many AmigaOS tools expect HD_SCSICMD.        */
/* ------------------------------------------------------------------ */

/* Legacy shim — the actual sense filler lives in scsi_cmds/scsi_log_sense.c
 * (shared with the ATA PASS-THROUGH handler). */
static inline void fill_auto_sense(struct SCSICmd *scsiCmd, UBYTE sense_key,
                                   UBYTE asc, UBYTE ascq)
{
    NVMe_SCSI_FillSense(scsiCmd, sense_key, asc, ascq);
}

#define SCSI_SENSE_ILLEGAL_REQUEST NVME_SSK_ILLEGAL_REQUEST

/* Copy a NUL-terminated identify string into a fixed-width SCSI field,
 * space-padding the tail (SPC requires ASCII fields padded with 0x20). */
static void scsi_pad_copy(UBYTE *dst, const char *src, ULONG width)
{
    ULONG i = 0;
    while (i < width && src[i] != '\0') { dst[i] = (UBYTE)src[i]; i++; }
    while (i < width) dst[i++] = ' ';
}

/* Append an unsigned decimal to a byte buffer; returns chars written. */
static ULONG fmt_ulong(UBYTE *dst, ULONG v)
{
    UBYTE tmp[10];
    ULONG n = 0;
    do { tmp[n++] = (UBYTE)('0' + v % 10u); v /= 10u; } while (v);
    for (ULONG i = 0; i < n; i++) dst[i] = tmp[n - 1 - i];
    return n;
}

static void handle_scsi_cmd(struct NVMeBase *devBase, struct NVMeUnit *unit,
                            struct IOStdReq *ioreq)
{
    struct ExecIFace *IExec = devBase->IExec;

    if (!ioreq->io_Data || ioreq->io_Length < sizeof(struct SCSICmd)) {
        ioreq->io_Error = IOERR_BADLENGTH;
        return;
    }

    struct SCSICmd *scsiCmd = (struct SCSICmd *)ioreq->io_Data;
    if (!scsiCmd->scsi_Command || scsiCmd->scsi_CmdLength == 0) {
        ioreq->io_Error = HFERR_BadStatus;
        return;
    }

    scsiCmd->scsi_Status     = 0;
    scsiCmd->scsi_CmdActual  = scsiCmd->scsi_CmdLength;
    scsiCmd->scsi_SenseActual = 0;

    UBYTE opcode = scsiCmd->scsi_Command[0];

    DPRINTF(IExec, "[nvme.device:scsi] opcode=0x%02lx len=%lu\n",
            (ULONG)opcode, (ULONG)scsiCmd->scsi_Length);

    switch (opcode) {

    case 0x00: /* TEST UNIT READY */
        scsiCmd->scsi_Status = 0; /* GOOD */
        scsiCmd->scsi_Actual = 0;
        ioreq->io_Error = 0;
        return;

    case 0x12: { /* INQUIRY */
        UBYTE *cdb = scsiCmd->scsi_Command;
        UBYTE evpd = cdb[1] & 1;
        UBYTE page = cdb[2];
        UBYTE *buf = (UBYTE *)scsiCmd->scsi_Data;
        ULONG alloc_len = scsiCmd->scsi_Length;
        struct NVMeController *ctrl = unit->ctrl;

        if (!buf || alloc_len == 0) {
            scsiCmd->scsi_Status = 2; /* CHECK CONDITION */
            fill_auto_sense(scsiCmd, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
            ioreq->io_Error = HFERR_BadStatus;
            return;
        }

        if (evpd) {
            /* VPD pages */
            switch (page) {
            case 0x00: { /* Supported VPD pages */
                UBYTE resp[7];
                memset(resp, 0, sizeof(resp));
                resp[0] = 0x00; /* peripheral qualifier + device type (direct access) */
                resp[1] = 0x00; /* page code */
                resp[3] = 3;    /* page length */
                resp[4] = 0x00; /* page 0x00 */
                resp[5] = 0x80; /* page 0x80 */
                resp[6] = 0x83; /* page 0x83 */
                ULONG copy = alloc_len < 7 ? alloc_len : 7;
                memcpy(buf, resp, copy);
                scsiCmd->scsi_Actual = copy;
                ioreq->io_Actual = copy;
                ioreq->io_Error = 0;
                return;
            }
            case 0x80: { /* Unit Serial Number — real controller serial
                          * from Identify, suffixed with the namespace
                          * so multi-NS controllers stay distinct. */
                UBYTE resp[40];
                memset(resp, 0, sizeof(resp));
                resp[0] = 0x00; /* device type */
                resp[1] = 0x80; /* page code */
                ULONG slen = 0;
                const char *sn = (ctrl->serial[0] != '\0') ? ctrl->serial
                                                           : "NVME";
                while (sn[slen] != '\0' && slen < 20) {
                    resp[4 + slen] = (UBYTE)sn[slen];
                    slen++;
                }
                resp[4 + slen++] = '-';
                resp[4 + slen++] = 'N';
                resp[4 + slen++] = 'S';
                slen += fmt_ulong(&resp[4 + slen], unit->nsid);
                resp[3] = (UBYTE)slen;
                ULONG total = 4 + slen;
                ULONG copy = alloc_len < total ? alloc_len : total;
                memcpy(buf, resp, copy);
                scsiCmd->scsi_Actual = copy;
                ioreq->io_Actual = copy;
                ioreq->io_Error = 0;
                return;
            }
            case 0x83: { /* Device Identification — T10 vendor-ID
                          * designator built from the Identify model. */
                UBYTE id[40];
                scsi_pad_copy(&id[0], "NVMe    ", 8);   /* T10 vendor */
                scsi_pad_copy(&id[8], ctrl->model, 16); /* vendor-specific */
                ULONG idlen = 24;
                id[idlen++] = 'N';
                id[idlen++] = 'S';
                idlen += fmt_ulong(&id[idlen], unit->nsid);
                UBYTE resp[56];
                memset(resp, 0, sizeof(resp));
                resp[0] = 0x00;
                resp[1] = 0x83;
                ULONG desig_len = 4 + idlen;
                resp[3] = (UBYTE)desig_len;
                resp[4] = 0x02; /* ASCII */
                resp[5] = 0x01; /* T10 vendor ID */
                resp[6] = 0x00;
                resp[7] = (UBYTE)idlen;
                memcpy(&resp[8], id, idlen);
                ULONG total = 4 + desig_len;
                ULONG copy = alloc_len < total ? alloc_len : total;
                memcpy(buf, resp, copy);
                scsiCmd->scsi_Actual = copy;
                ioreq->io_Actual = copy;
                ioreq->io_Error = 0;
                return;
            }
            default:
                scsiCmd->scsi_Status = 2; /* CHECK CONDITION */
                fill_auto_sense(scsiCmd, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
                ioreq->io_Error = HFERR_BadStatus;
                return;
            }
        }

        /* Standard INQUIRY — synthesized from the controller's real
         * Identify data so Media Toolbox / HDToolbox show the actual
         * drive.  Vendor "NVMe" follows the SCSI-to-NVMe translation
         * convention; product is the Identify model number. */
        UBYTE resp[36];
        memset(resp, 0, sizeof(resp));
        resp[0] = 0x00;  /* peripheral: direct access block device */
        resp[1] = 0x00;  /* not removable */
        resp[2] = 0x05;  /* SPC-3 */
        resp[3] = 0x02;  /* response data format */
        resp[4] = 31;    /* additional length */
        /* Vendor (bytes 8-15) */
        scsi_pad_copy(&resp[8], "NVMe", 8);
        /* Product (bytes 16-31) — Identify MN, "NVMe Disk" if empty */
        scsi_pad_copy(&resp[16],
                      (ctrl->model[0] != '\0') ? ctrl->model : "NVMe Disk",
                      16);
        /* Revision (bytes 32-35) — Identify firmware revision */
        scsi_pad_copy(&resp[32],
                      (ctrl->fw_rev[0] != '\0') ? ctrl->fw_rev : "1.0", 4);

        ULONG copy = alloc_len < 36 ? alloc_len : 36;
        memcpy(buf, resp, copy);
        scsiCmd->scsi_Actual = copy;
        ioreq->io_Actual = copy;
        ioreq->io_Error = 0;
        return;
    }

    case 0x4D:  /* LOG SENSE */
        NVMe_SCSI_HandleLogSense(devBase, unit, ioreq);
        return;

    case 0x85:  /* ATA PASS-THROUGH (16) */
    case 0xA1:  /* ATA PASS-THROUGH (12) */
        NVMe_SCSI_HandleATAPassthrough(devBase, unit, ioreq);
        return;

    case 0x42:  /* UNMAP — SCSI TRIM passed through to NVMe DSM */
        NVMe_SCSI_HandleUnmap(devBase, unit, ioreq);
        return;

    case 0x1A:  /* MODE SENSE (6) */
    case 0x5A:  /* MODE SENSE (10) */
        NVMe_SCSI_HandleModeSense(devBase, unit, ioreq);
        return;

    case 0x15:  /* MODE SELECT (6) */
    case 0x55:  /* MODE SELECT (10) */
        NVMe_SCSI_HandleModeSelect(devBase, unit, ioreq);
        return;

    case 0x25: { /* READ CAPACITY (10) */
        if (!scsiCmd->scsi_Data || scsiCmd->scsi_Length < 8) {
            scsiCmd->scsi_Status = 2;
            ioreq->io_Error = HFERR_BadStatus;
            return;
        }
        UBYTE *buf = (UBYTE *)scsiCmd->scsi_Data;
        /* Last LBA (big-endian uint32).
         * Per SCSI spec, return 0xFFFFFFFF for disks > 2TB to signal
         * that READ CAPACITY(16) should be used instead. */
        ULONG last_lba = (unit->total_blocks > 0xFFFFFFFFULL)
                         ? 0xFFFFFFFF : (ULONG)(unit->total_blocks - 1);
        buf[0] = (UBYTE)(last_lba >> 24);
        buf[1] = (UBYTE)(last_lba >> 16);
        buf[2] = (UBYTE)(last_lba >> 8);
        buf[3] = (UBYTE)(last_lba);
        /* Block size (big-endian uint32) */
        buf[4] = (UBYTE)(unit->block_size >> 24);
        buf[5] = (UBYTE)(unit->block_size >> 16);
        buf[6] = (UBYTE)(unit->block_size >> 8);
        buf[7] = (UBYTE)(unit->block_size);
        scsiCmd->scsi_Actual = 8;
        ioreq->io_Actual = 8;
        ioreq->io_Error = 0;
        return;
    }

    case 0x9E: { /* READ CAPACITY (16) — service action 0x10, required
                  * for > 2 TiB namespaces.  Sub-opcode lives in
                  * scsi_Command[1] bits [4:0].  We accept service action
                  * 0x10 (READ CAPACITY) and reject the others. */
        UBYTE *cdb = (UBYTE *)scsiCmd->scsi_Command;
        UBYTE service_action = cdb[1] & 0x1Fu;
        if (service_action != 0x10) {
            scsiCmd->scsi_Status = 2;
            fill_auto_sense(scsiCmd, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
            ioreq->io_Error = HFERR_BadStatus;
            return;
        }
        if (!scsiCmd->scsi_Data || scsiCmd->scsi_Length < 32) {
            scsiCmd->scsi_Status = 2;
            ioreq->io_Error = HFERR_BadStatus;
            return;
        }

        uint64 last_lba = (unit->total_blocks > 0) ? (unit->total_blocks - 1) : 0;
        ULONG  lbs      = unit->block_size;
        UBYTE *buf      = (UBYTE *)scsiCmd->scsi_Data;
        memset(buf, 0, 32);

        /* Bytes 0-7: last LBA, 64-bit big-endian. */
        buf[0] = (UBYTE)(last_lba >> 56);
        buf[1] = (UBYTE)(last_lba >> 48);
        buf[2] = (UBYTE)(last_lba >> 40);
        buf[3] = (UBYTE)(last_lba >> 32);
        buf[4] = (UBYTE)(last_lba >> 24);
        buf[5] = (UBYTE)(last_lba >> 16);
        buf[6] = (UBYTE)(last_lba >> 8);
        buf[7] = (UBYTE)(last_lba);
        /* Bytes 8-11: block size, 32-bit big-endian. */
        buf[8]  = (UBYTE)(lbs >> 24);
        buf[9]  = (UBYTE)(lbs >> 16);
        buf[10] = (UBYTE)(lbs >> 8);
        buf[11] = (UBYTE)(lbs);
        /* Byte 12: P_TYPE (0 = no protection), PROT_EN=0.
         * Byte 13: LBPRZ=0 in bit 6, LBPPBE=0 in bits [3:0].
         * Bytes 14-15: LALBA=0 (16 bits, lowest aligned LBA).
         * Bytes 16-31: reserved.  All zero already from memset. */

        scsiCmd->scsi_Actual = 32;
        ioreq->io_Actual     = 32;
        ioreq->io_Error      = 0;
        return;
    }

    case 0x35: { /* SYNCHRONIZE CACHE (10) — range-specific flush.  NVMe
                  * Flush is device-wide (no per-LBA semantic), so we
                  * honestly translate any range to a whole-namespace
                  * flush.  Block the unit task until the flush completes
                  * so we can translate the NVMe status into SCSI status
                  * before replying the IORequest. */
        struct nvme_sqe sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.cdw0 = NVME_CMD_FLUSH;      /* cid embedded by SubmitAndWait */
        sqe.nsid = unit->nsid;

        UWORD nvme_status = NVMeIO_SubmitAndWait(devBase, unit, ioreq, &sqe);
        if (nvme_status == 0) {
            scsiCmd->scsi_Status = 0;   /* GOOD */
            scsiCmd->scsi_Actual = 0;
            ioreq->io_Actual     = 0;
            ioreq->io_Error      = 0;
        } else {
            scsiCmd->scsi_Status = 2;   /* CHECK CONDITION */
            /* MEDIUM ERROR with ASC 0x00 ASCQ 0x00 — generic "nope". */
            fill_auto_sense(scsiCmd, 0x03 /* MEDIUM ERROR */, 0x00, 0x00);
            ioreq->io_Actual     = 0;
            if (ioreq->io_Error == 0)
                ioreq->io_Error = HFERR_BadStatus;
        }
        return;
    }

    default:
        /* Unsupported SCSI opcode — CHECK CONDITION with auto-sense */
        DPRINTF(IExec, "[nvme.device:scsi] Unsupported opcode 0x%02lx\n",
                (ULONG)opcode);
        scsiCmd->scsi_Status = 2; /* CHECK CONDITION */
        fill_auto_sense(scsiCmd, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
        ioreq->io_Error = HFERR_BadStatus;
        return;
    }
}

/* ------------------------------------------------------------------ */
/* Inflight back-pressure                                              */
/*                                                                      */
/* The pipeline has NVME_MAX_INFLIGHT slots.  When a burst of async    */
/* requests exceeds that, the correct behaviour is to WAIT for a slot  */
/* (the caller used SendIO precisely because it wants queueing), not   */
/* to fail with IOERR_UNITBUSY.  The shadow SQ tail may hold batched-  */
/* but-unpublished SQEs, so ring FIRST — otherwise the very commands   */
/* that will free the slots are invisible to the controller.           */
/* ------------------------------------------------------------------ */

static BOOL wait_for_free_slot(struct NVMeBase *devBase, struct NVMeUnit *unit)
{
    NVMeIO_RingSQ(unit);   /* publish anything batched so it can complete */
    return NVMeIO_WaitUntil(devBase, unit, NVMeIO_AnySlotFree, NULL,
                            NVME_IO_TIMEOUT_SECS);
}

/* ------------------------------------------------------------------ */
/* Read/Write dispatch with MDTS chunking                              */
/*                                                                      */
/* If the transfer exceeds the controller's max_transfer_bytes (MDTS), */
/* split into multiple NVMe commands. Each chunk is submitted and then */
/* waited for before sending the next.  The original IOStdReq is       */
/* replied once all chunks complete (or on first error).               */
/* ------------------------------------------------------------------ */

static void dispatch_rw(struct NVMeBase *devBase, struct NVMeUnit *unit,
                        struct IOStdReq *ioreq, BOOL is_write,
                        struct ExecIFace *IExec)
{
    ULONG total_len = ioreq->io_Length;
    ULONG max_chunk = unit->ctrl->max_transfer_bytes;

    /* Fast path: transfer fits in one NVMe command.  Use the no-ring
     * primitive so the event loop can batch a burst of submissions
     * behind a single doorbell write.  A full pipeline applies
     * back-pressure (wait for a slot) rather than failing. */
    if (total_len <= max_chunk) {
        LONG rc = NVMeIO_SubmitNoRing(devBase, unit, ioreq, is_write);
        if (rc == -1) {
            unit->stats.unitbusy_hits++;
            if (wait_for_free_slot(devBase, unit))
                rc = NVMeIO_SubmitNoRing(devBase, unit, ioreq, is_write);
        }
        if (rc == 0) return; /* async — Harvest will ReplyMsg */
        if (rc == -1)
            ioreq->io_Error = IOERR_UNITBUSY;   /* pipeline dead for 30 s */
        IExec->ReplyMsg((struct Message *)ioreq);
        return;
    }

    /* Transfer exceeds MDTS — will need chunking. */
    unit->stats.mdts_splits++;

    /* Chunked path: split into max_chunk-sized pieces.
     * We temporarily modify the IOStdReq fields for each chunk,
     * then restore them before replying. */
    ULONG orig_offset = ioreq->io_Offset;
    ULONG orig_actual = ioreq->io_Actual; /* high 32 of 64-bit offset, or 0 */
    APTR  orig_data   = ioreq->io_Data;
    ULONG orig_length = ioreq->io_Length;

    ULONG done = 0;
    ioreq->io_Error = 0;

    DPRINTF(IExec, "[nvme.device:dispatch] Chunking %s: %lu bytes into %lu-byte chunks\n",
            is_write ? "WRITE" : "READ", total_len, max_chunk);

    while (done < total_len) {
        ULONG chunk = total_len - done;
        if (chunk > max_chunk)
            chunk = max_chunk;

        /* Compute 64-bit byte offset for this chunk */
        uint64 base_off = ((uint64)orig_actual << 32) | (uint64)orig_offset;
        uint64 chunk_off = base_off + done;

        /* Set up IOStdReq for this chunk */
        ioreq->io_Offset = (ULONG)(chunk_off & 0xFFFFFFFF);
        ioreq->io_Actual = (ULONG)(chunk_off >> 32);
        ioreq->io_Data   = (APTR)((UBYTE *)orig_data + done);
        ioreq->io_Length = chunk;

        LONG rc = NVMeIO_Submit(devBase, unit, ioreq, is_write);
        if (rc == -1) {
            /* Pipeline full of other requests — wait for a slot. */
            unit->stats.unitbusy_hits++;
            if (wait_for_free_slot(devBase, unit))
                rc = NVMeIO_Submit(devBase, unit, ioreq, is_write);
        }
        if (rc != 0) {
            /* Submit failed — no inflight to harvest */
            if (rc == -1)
                ioreq->io_Error = IOERR_UNITBUSY;
            break;
        }

        /* Find which slot has this ioreq */
        LONG slot = -1;
        for (int i = 0; i < NVME_MAX_INFLIGHT; i++) {
            if (unit->inflight[i].ioreq == ioreq) {
                slot = i;
                break;
            }
        }

        if (slot < 0) {
            /* Should not happen — Submit returned 0 */
            ioreq->io_Error = IOERR_ABORTED;
            break;
        }

        /* Suppress the normal ReplyMsg for this chunk: we wait for the
         * slot from inside the unit task, exactly like
         * NVMeIO_SubmitAndWait does, and reply the IORequest ourselves
         * once all chunks are done.  Harvest only ever runs on this
         * task, so setting the flag after Submit is race-free. */
        unit->inflight[slot].suppress_reply = TRUE;

        if (!NVMeIO_WaitUntil(devBase, unit, NVMeIO_SlotDone, (APTR)slot,
                              NVME_IO_TIMEOUT_SECS)) {
            /* Timed out: park the slot (it releases the DMA pin and
             * issues Abort); the request is failed as a whole. */
            NVMeIO_TimeoutSlot(devBase, unit, slot);
            ioreq->io_Error = IOERR_ABORTED;
            break;
        }

        if (ioreq->io_Error != 0)
            break; /* NVMe error on this chunk */

        done += chunk;
    }

    /* Restore original IOStdReq fields */
    ioreq->io_Offset = orig_offset;
    ioreq->io_Actual = (ioreq->io_Error == 0) ? orig_length : 0;
    ioreq->io_Data   = orig_data;
    ioreq->io_Length = orig_length;

    IExec->ReplyMsg((struct Message *)ioreq);
}

/* ------------------------------------------------------------------ */
/* Unit task dispatch — handle a single IOStdReq from the message port */
/* ------------------------------------------------------------------ */

static void dispatch_ioreq(struct NVMeBase *devBase, struct NVMeUnit *unit,
                             struct IOStdReq *ioreq)
{
    struct ExecIFace *IExec = devBase->IExec;

    DPRINTF(IExec, "[nvme.device:dispatch] cmd=%u offset=%lu len=%lu data=0x%08lx\n",
            (ULONG)ioreq->io_Command, (ULONG)ioreq->io_Offset,
            (ULONG)ioreq->io_Length, (ULONG)ioreq->io_Data);

    switch (ioreq->io_Command) {

    case CMD_READ:
    case TD_READ64:
    case NSCMD_TD_READ64:
    case NSCMD_ETD_READ64:
    case ETD_READ: {
        dispatch_rw(devBase, unit, ioreq, FALSE, IExec);
        return;
    }

    case CMD_WRITE:
    case TD_WRITE64:
    case NSCMD_TD_WRITE64:
    case NSCMD_ETD_WRITE64:
    case ETD_WRITE:
    case TD_FORMAT:
    case ETD_FORMAT:
    case TD_FORMAT64:
    case NSCMD_TD_FORMAT64:
    case NSCMD_ETD_FORMAT64: {
        dispatch_rw(devBase, unit, ioreq, TRUE, IExec);
        return;
    }

    case CMD_UPDATE:
    case CMD_FLUSH:
    case ETD_UPDATE: {
        LONG rc = NVMeIO_Flush(devBase, unit, ioreq);
        if (rc == -1) {
            unit->stats.unitbusy_hits++;
            if (wait_for_free_slot(devBase, unit))
                rc = NVMeIO_Flush(devBase, unit, ioreq);
        }
        if (rc == 0) return;
        if (rc == -1)
            ioreq->io_Error = IOERR_UNITBUSY;
        IExec->ReplyMsg((struct Message *)ioreq);
        return;
    }

    case TD_GETGEOMETRY: {
        struct DriveGeometry *dg = (struct DriveGeometry *)ioreq->io_Data;
        if (dg && ioreq->io_Length >= sizeof(struct DriveGeometry)) {
            ULONG sectors_per_track = 16;
            ULONG heads = 4;
            ULONG cyl_sectors = heads * sectors_per_track;
            ULONG total32 = (unit->total_blocks > 0xFFFFFFFFULL)
                            ? 0xFFFFFFFF : (ULONG)unit->total_blocks;
            ULONG cylinders = total32 / cyl_sectors;
            if (cylinders == 0) cylinders = 1;

            dg->dg_SectorSize   = unit->block_size;
            dg->dg_TotalSectors = total32;
            dg->dg_Cylinders    = cylinders;
            dg->dg_CylSectors   = cyl_sectors;
            dg->dg_Heads        = heads;
            dg->dg_TrackSectors = sectors_per_track;
            dg->dg_BufMemType   = MEMF_PUBLIC;
            dg->dg_DeviceType   = DG_DIRECT_ACCESS;
            dg->dg_Flags        = 0;
            ioreq->io_Actual    = sizeof(struct DriveGeometry);
            ioreq->io_Error     = 0;
        } else {
            ioreq->io_Error = IOERR_BADLENGTH;
        }
        IExec->ReplyMsg((struct Message *)ioreq);
        return;
    }

    case NSCMD_TD_GETGEOMETRY64: {
        struct DriveGeometry64 *dg64 = (struct DriveGeometry64 *)ioreq->io_Data;
        if (dg64 && ioreq->io_Length >= sizeof(struct DriveGeometry64)) {
            dg64->dg_SectorSize   = unit->block_size;
            dg64->dg_Reserved1    = 0;
            dg64->dg_TotalSectors = unit->total_blocks;
            dg64->dg_BufMemTags   = NULL;
            dg64->dg_DeviceType   = DG_DIRECT_ACCESS;
            dg64->dg_Flags        = 0;
            dg64->dg_Reserved2    = 0;
            ioreq->io_Actual      = sizeof(struct DriveGeometry64);
            ioreq->io_Error       = 0;

            DPRINTF(IExec, "[nvme.device:dispatch] GETGEOMETRY64: SectorSize=%lu TotalSectors=%lu\n",
                    dg64->dg_SectorSize, (ULONG)dg64->dg_TotalSectors);
        } else {
            ioreq->io_Error = IOERR_BADLENGTH;
        }
        IExec->ReplyMsg((struct Message *)ioreq);
        return;
    }

    case NSCMD_ETD_SEEK64:
        /* NSD no-op for fixed media */
        ioreq->io_Error = 0;
        IExec->ReplyMsg((struct Message *)ioreq);
        return;

    case HD_SCSICMD:
        handle_scsi_cmd(devBase, unit, ioreq);
        IExec->ReplyMsg((struct Message *)ioreq);
        return;

    default:
        DPRINTF(IExec, "[nvme.device:dispatch] UNSUPPORTED cmd=%u — IOERR_NOCMD\n",
                (ULONG)ioreq->io_Command);
        ioreq->io_Error = IOERR_NOCMD;
        IExec->ReplyMsg((struct Message *)ioreq);
        return;
    }
}

/* ------------------------------------------------------------------ */
/* timer.device for the unit task                                      */
/* ------------------------------------------------------------------ */

static BOOL open_unit_timer(struct ExecIFace *IExec, struct NVMeUnit *unit)
{
    unit->timer_ok      = FALSE;
    unit->timer_pending = FALSE;

    unit->timer_port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    if (!unit->timer_port)
        return FALSE;

    unit->timer_req = IExec->AllocSysObjectTags(ASOT_IOREQUEST,
        ASOIOR_Size,      sizeof(struct TimeRequest),
        ASOIOR_ReplyPort, unit->timer_port,
        TAG_DONE);
    if (!unit->timer_req) {
        IExec->FreeSysObject(ASOT_PORT, unit->timer_port);
        unit->timer_port = NULL;
        return FALSE;
    }

    if (IExec->OpenDevice("timer.device", UNIT_MICROHZ,
                          (struct IORequest *)unit->timer_req, 0) != 0) {
        IExec->FreeSysObject(ASOT_IOREQUEST, unit->timer_req);
        IExec->FreeSysObject(ASOT_PORT, unit->timer_port);
        unit->timer_req  = NULL;
        unit->timer_port = NULL;
        return FALSE;
    }

    unit->timer_mask = 1UL << unit->timer_port->mp_SigBit;
    unit->timer_ok   = TRUE;
    return TRUE;
}

static void close_unit_timer(struct ExecIFace *IExec, struct NVMeUnit *unit)
{
    if (!unit->timer_ok)
        return;
    if (unit->timer_pending) {
        IExec->AbortIO((struct IORequest *)unit->timer_req);
        IExec->WaitIO((struct IORequest *)unit->timer_req);
        unit->timer_pending = FALSE;
    }
    IExec->CloseDevice((struct IORequest *)unit->timer_req);
    IExec->FreeSysObject(ASOT_IOREQUEST, unit->timer_req);
    IExec->FreeSysObject(ASOT_PORT, unit->timer_port);
    unit->timer_req  = NULL;
    unit->timer_port = NULL;
    unit->timer_mask = 0;
    unit->timer_ok   = FALSE;
}

/* ------------------------------------------------------------------ */
/* Unit task entry point                                               */
/* ------------------------------------------------------------------ */

static void unit_task_entry(void)
{
    /* Retrieve IExec from the system base (valid in any context) */
    struct ExecIFace *IExec =
        (struct ExecIFace *)((struct ExecBase *)*((ULONG *)4))->MainInterface;

    struct Task *self = IExec->FindTask(NULL);

    /* Retrieve start message passed via tc_UserData */
    struct NVMeTaskStartMsg *startMsg =
        (struct NVMeTaskStartMsg *)self->tc_UserData;

    struct NVMeBase *devBase   = startMsg->devBase;
    struct NVMeUnit *unit      = startMsg->unit;
    struct Task     *parent    = startMsg->parent_task;
    ULONG            ready_mask = startMsg->ready_mask;
    struct NVMeController *ctrl = unit->ctrl;

    /* Allocate message port */
    unit->io_port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    if (!unit->io_port) {
        DPRINTF(IExec, "[nvme.device:unit_task] Failed to create message port\n");
        unit->task = NULL;
        IExec->Signal(parent, ready_mask);
        return;
    }
    NVME_LEAK_INC(nvme_leak_port);
    unit->io_port_mask = 1UL << unit->io_port->mp_SigBit;

    /* Allocate persistent ISR signal bit */
    LONG sig = IExec->AllocSignal(-1);
    if (sig < 0) {
        DPRINTF(IExec, "[nvme.device:unit_task] Failed to allocate signal bit\n");
        IExec->FreeSysObject(ASOT_PORT, unit->io_port);
        NVME_LEAK_DEC(nvme_leak_port);
        unit->io_port = NULL;
        unit->task = NULL;
        IExec->Signal(parent, ready_mask);
        return;
    }
    NVME_LEAK_INC(nvme_leak_signal);
    unit->io_signal_mask = 1UL << sig;
    unit->io_wait_task   = self; /* ISR will signal self */

    /* timer.device: polling tick + deadlines.  Failure is not fatal —
     * NVMeIO_Sleep falls back to a yield-poll. */
    if (!open_unit_timer(IExec, unit))
        DLOG(IExec, "[nvme.device:task%lu] timer.device unavailable —"
                    " yield-poll fallback\n", unit->unit_num);

    /* Signal parent that we're ready */
    IExec->Signal(parent, ready_mask);

    ULONG extra_mask = unit->io_port_mask | SIGBREAKF_CTRL_C;
    struct IOStdReq *req;

    /* Main event loop.
     *
     * IRQ mode: the ISR masks vector 0 and signals us on every
     * completion; we harvest, unmask INTMC, and Wait().  The unmask
     * happens BEFORE the sleep so a CQE that landed after our last
     * harvest re-asserts the level line and wakes us immediately.
     * While I/O is in flight a 1 s watchdog tick retires commands that
     * have exceeded NVME_IO_TIMEOUT_SECS.
     *
     * Polling mode (no IRQ): identical, except that a 1 ms timer.device
     * tick does the waking while I/O is in flight.
     *
     * Either way an idle unit sits in Wait() and costs nothing. */
    while (!unit->task_shutdown) {
        /* Always harvest first — handles ISR wakeup and stray CQEs */
        NVMeIO_Harvest(devBase, unit);

        /* Dispatch pending I/O requests.  dispatch_ioreq may submit an
         * NVMe SQE via the no-ring primitive; we snapshot io_sq_tail
         * before the drain and ring the doorbell exactly once if any
         * SQEs were queued.  Callers that need an immediate doorbell
         * write (Flush, the chunked path) ring themselves; the second
         * ring here is a no-op write of the same value. */
        UWORD tail_before = unit->io_sq_tail;
        while ((req = (struct IOStdReq *)IExec->GetMsg(unit->io_port)) != NULL) {
            dispatch_ioreq(devBase, unit, req);
        }
        if (unit->io_sq_tail != tail_before)
            NVMeIO_RingSQ(unit);

        /* Harvest again to catch fast completions and to retire anything
         * that has been waiting too long. */
        NVMeIO_Harvest(devBase, unit);
        NVMeIO_CheckTimeouts(devBase, unit);

        BOOL has_inflight = unit->zombies != 0;
        for (int i = 0; i < NVME_MAX_INFLIGHT && !has_inflight; i++)
            if (unit->inflight[i].ioreq != NULL) has_inflight = TRUE;

        ULONG tick = 0;
        if (has_inflight)
            tick = ctrl->irq_installed ? NVME_WATCHDOG_TICK_US : NVME_POLL_TICK_US;

        /* Unmask before sleeping (never after: an interrupt raised while
         * we were masked would otherwise have nobody to wake). */
        if (ctrl->irq_installed)
            nvme_w32(ctrl->iobase + NVME_REG_INTMC, 1);

        ULONG signals = NVMeIO_Sleep(devBase, unit, extra_mask, tick);

        if (signals & SIGBREAKF_CTRL_C)
            break;

        DPRINTF(IExec, "[nvme.device:task%lu] Woke: signals=0x%08lx (%s%s%s)\n",
                unit->unit_num, signals,
                (signals & unit->io_signal_mask) ? "ISR " : "",
                (signals & unit->io_port_mask)   ? "MSG " : "",
                (signals & unit->timer_mask)     ? "TICK " : "");
    }

    DLOG(IExec, "[nvme.device:task%lu] exit: draining port\n", unit->unit_num);

    /* Drain any pending I/O with abort */
    while ((req = (struct IOStdReq *)IExec->GetMsg(unit->io_port)) != NULL) {
        req->io_Error = IOERR_ABORTED;
        IExec->ReplyMsg((struct Message *)req);
    }

    /* Stop the ISR from signalling a task that is about to vanish. */
    unit->io_wait_task = NULL;
    close_unit_timer(IExec, unit);

    DLOG(IExec, "[nvme.device:task%lu] exit: freeing port+signal\n", unit->unit_num);

    IExec->FreeSignal(sig);
    NVME_LEAK_DEC(nvme_leak_signal);
    IExec->FreeSysObject(ASOT_PORT, unit->io_port);
    NVME_LEAK_DEC(nvme_leak_port);
    unit->io_port        = NULL;
    unit->io_signal_mask = 0;

    DLOG(IExec, "[nvme.device:task%lu] exit: clearing unit->task (terminating)\n",
         unit->unit_num);

    /* Snapshot the ack destination before clearing unit->task — the
     * parent may free those fields as soon as it unblocks from Wait. */
    struct Task *ack_task = unit->shutdown_ack_task;
    ULONG        ack_mask = unit->shutdown_ack_mask;

    /* Publish task=NULL first.  When the parent unblocks it checks
     * unit->task and expects it to already be NULL. */
    unit->task = NULL;

    /* Fallback-spin path has NULL ack fields — parent spins on
     * unit->task, which we just cleared, so it'll exit shortly. */
    if (ack_task && ack_mask)
        IExec->Signal(ack_task, ack_mask);
}

/* ------------------------------------------------------------------ */
/* UnitTask_Start / UnitTask_Shutdown                                  */
/* ------------------------------------------------------------------ */

static void free_unit_buffers(struct NVMeBase *devBase, struct NVMeUnit *unit)
{
    struct ExecIFace *IExec = devBase->IExec;

    for (int i = 0; i < NVME_MAX_INFLIGHT; i++) {
        NVMe_DmaBufFree(devBase, &unit->bounce[i]);
        NVMe_DmaBufFree(devBase, &unit->prp_list[i]);
        if (unit->dma_entry_pool[i]) {
            IExec->FreeSysObject(ASOT_DMAENTRY, unit->dma_entry_pool[i]);
            NVME_LEAK_DEC(nvme_leak_dmaentry);
            unit->dma_entry_pool[i] = NULL;
        }
    }
    unit->dma_entry_pool_capacity = 0;
    NVMe_DmaBufFree(devBase, &unit->dsm);
}

BOOL UnitTask_Start(struct NVMeBase *devBase, struct NVMeUnit *unit)
{
    struct ExecIFace    *IExec     = devBase->IExec;
    struct UtilityIFace *IUtility  = devBase->IUtility;
    ULONG                page_size = unit->ctrl->page_size;

    /* Bounce buffers and PRP list pages, one per inflight slot.  Both
     * are pinned for the unit's lifetime; neither is cache-inhibited by
     * that (nvme_dma.h).  The bounce stays cacheable on purpose — an
     * uncached 64 KiB CopyMem would cost far more than the flush the
     * I/O path does per transfer.  The PRP page is a candidate for CI. */
    for (int i = 0; i < NVME_MAX_INFLIGHT; i++) {
        if (!NVMe_DmaBufAlloc(devBase, &unit->bounce[i], NVME_BOUNCE_SIZE,
                              0, page_size, FALSE))
            goto fail;
        if (!NVMe_DmaBufAlloc(devBase, &unit->prp_list[i], page_size,
                              DMA_ReadFromRAM, page_size, TRUE))
            goto fail;
    }

    /* Per-unit DSM (Dataset Management) range-descriptor page.  Failure
     * is non-fatal: the UNMAP handler refuses with CHECK CONDITION. */
    if (!NVMe_DmaBufAlloc(devBase, &unit->dsm, page_size,
                          DMA_ReadFromRAM, page_size, TRUE))
        DPRINTF(IExec, "[nvme.device:unit_task] DSM page alloc failed — TRIM disabled\n");

    /* Pre-allocate one DMAEntry array per inflight slot so the direct-
     * DMA path in NVMeIO_Submit does not need an AllocSysObjectTags
     * call on every I/O.  Failure is non-fatal (per-I/O fallback). */
    {
        ULONG max_xfer    = unit->ctrl->max_transfer_bytes;
        ULONG worst_frags = (max_xfer + page_size - 1) / page_size + 1u;
        unit->dma_entry_pool_capacity = worst_frags;

        for (int i = 0; i < NVME_MAX_INFLIGHT; i++) {
            unit->dma_entry_pool[i] = IExec->AllocSysObjectTags(ASOT_DMAENTRY,
                ASODMAE_NumEntries, worst_frags, TAG_DONE);
            if (unit->dma_entry_pool[i]) {
                NVME_LEAK_INC(nvme_leak_dmaentry);
            } else if (i == 0) {
                DPRINTF(IExec, "[nvme.device:unit_task] dma_entry_pool alloc"
                        " failed (worst_frags=%lu) — falling back to per-I/O\n",
                        worst_frags);
            }
        }
    }

    /* Reset the pipeline bookkeeping for this (re)start. */
    for (int i = 0; i < NVME_MAX_INFLIGHT; i++) {
        unit->inflight[i].ioreq  = NULL;
        unit->inflight[i].zombie = FALSE;
    }
    unit->zombies = 0;

    /* Allocate a ready signal bit in the current (parent) task */
    LONG ready_bit = IExec->AllocSignal(-1);
    if (ready_bit < 0) goto fail;

    /* Build the start message on the stack — task entry reads before we return */
    struct NVMeTaskStartMsg startMsg;
    startMsg.devBase     = devBase;
    startMsg.unit        = unit;
    startMsg.parent_task = IExec->FindTask(NULL);
    startMsg.ready_bit   = ready_bit;
    startMsg.ready_mask  = 1UL << ready_bit;

    unit->task_shutdown = FALSE;

    /* The task name lives in the (MEMF_SHARED) unit: CreateTask keeps
     * the pointer, it does not copy the string. */
    IUtility->SNPrintf(unit->task_name, sizeof(unit->task_name),
                       "nvme.device unit %lu", unit->unit_num);

    /* Create the unit task under Forbid so we can set tc_UserData before it runs */
    struct Task *t;
    IExec->Forbid();
    t = IExec->CreateTaskTags(unit->task_name, NVME_UNIT_TASK_PRI,
                              unit_task_entry, NVME_UNIT_TASK_STACK, TAG_DONE);
    if (t) {
        t->tc_UserData = &startMsg;
        unit->task = t;
    }
    IExec->Permit();

    if (!t) {
        IExec->FreeSignal(ready_bit);
        goto fail;
    }

    /* Wait for task to signal us when ready (or on failure) */
    IExec->Wait(startMsg.ready_mask);
    IExec->FreeSignal(ready_bit);

    if (!unit->io_port) {
        /* Task failed to initialise */
        unit->task = NULL;
        goto fail;
    }

    return TRUE;

fail:
    free_unit_buffers(devBase, unit);
    return FALSE;
}

void UnitTask_Shutdown(struct NVMeBase *devBase, struct NVMeUnit *unit)
{
    struct ExecIFace *IExec = devBase->IExec;

    DLOG(IExec, "[nvme.device:shutdown] enter unit=%lu task=%p\n",
         unit->unit_num, unit->task);

    if (!unit->task) {
        DLOG(IExec, "[nvme.device:shutdown] already stopped — early return\n");
        return;
    }

    /* Signal handshake.  We can't just busy-wait on unit->task because
     * Forbid/Permit is a nest-count barrier, NOT a yield.  Instead we
     * block in Wait() while the unit task signals us back before it
     * clears unit->task. */
    LONG ack_bit = IExec->AllocSignal(-1);
    if (ack_bit < 0) {
        DLOG(IExec, "[nvme.device:shutdown] AllocSignal failed —"
                    " falling back to spin\n");
        unit->shutdown_ack_task = NULL;
        unit->shutdown_ack_mask = 0;
        unit->task_shutdown = TRUE;
        IExec->Signal(unit->task, SIGBREAKF_CTRL_C);
        while (unit->task != NULL) {
            IExec->Forbid();
            IExec->Permit();
        }
        free_unit_buffers(devBase, unit);
        return;
    }

    unit->shutdown_ack_task = IExec->FindTask(NULL);
    unit->shutdown_ack_mask = 1UL << ack_bit;

    /* Memory-barrier ordering: publish ack fields BEFORE setting
     * task_shutdown, so the task never sees shutdown without the ack
     * target.  Forbid/Permit pair is the cheapest portable barrier. */
    IExec->Forbid();
    unit->task_shutdown = TRUE;
    IExec->Permit();

    IExec->Signal(unit->task, SIGBREAKF_CTRL_C);
    DLOG(IExec, "[nvme.device:shutdown] signalled CTRL_C; Wait()ing for ack\n");

    IExec->Wait(unit->shutdown_ack_mask);
    IExec->FreeSignal(ack_bit);
    unit->shutdown_ack_task = NULL;
    unit->shutdown_ack_mask = 0;

    DLOG(IExec, "[nvme.device:shutdown] ack received — task=%p\n", unit->task);

    /* Release the persistent DMA pins, then the backing memory. */
    free_unit_buffers(devBase, unit);
}

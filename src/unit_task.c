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
 * Event loop (interrupt-driven): harvest, watchdog, drain the port, ring
 * once, harvest again, unmask INTMC, Wait().  The ISR masks the vector and
 * signals us on every completion; nothing spins.  With no IRQ available
 * the same loop sleeps on a 1 ms timer.device tick while I/O is in flight
 * and on Wait() when idle.  While I/O is in flight a 1 s tick keeps the
 * watchdog running (NVMeIO_Watchdog: timeouts, controller recovery).
 *
 * Startup uses a one-shot handshake (NVMeTaskStartMsg passed through the
 * new task's tc_UserData) so UnitTask_Start blocks until the task has
 * claimed its resources.  There is no shutdown: once started the task
 * runs until the machine does (see Close.c).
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
#include "nvme_irq.h"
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

/* CDB length by opcode group (SAM: bits 7:5); 0 = no fixed length. */
static ULONG cdb_length(UBYTE opcode)
{
    switch (opcode >> 5) {
    case 0:  return 6;
    case 1:
    case 2:  return 10;
    case 4:  return 16;
    case 5:  return 12;
    default: return 0;
    }
}

/* Copy a synthesised response out, no more than the CDB's allocation
 * length and the caller's buffer allow, and complete with GOOD. */
static void scsi_respond(struct IOStdReq *ioreq, const UBYTE *resp,
                         ULONG len, ULONG alloc_len)
{
    struct SCSICmd *scsi = (struct SCSICmd *)ioreq->io_Data;
    if (len > alloc_len)         len = alloc_len;
    if (len > scsi->scsi_Length) len = scsi->scsi_Length;
    if (len > 0)
        memcpy(scsi->scsi_Data, resp, len);
    scsi->scsi_Actual = len;
    ioreq->io_Actual  = len;
    ioreq->io_Error   = 0;
}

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

static void scsi_read_write(struct NVMeBase *devBase, struct NVMeUnit *unit,
                            struct IOStdReq *ioreq, BOOL is_write);
static void scsi_verify(struct NVMeUnit *unit, struct IOStdReq *ioreq);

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

    scsiCmd->scsi_Actual     = 0;

    UBYTE opcode = scsiCmd->scsi_Command[0];

    /* The handlers index the CDB up to its full length. */
    if (scsiCmd->scsi_CmdLength < cdb_length(opcode)) {
        scsiCmd->scsi_Status = 2; /* CHECK CONDITION */
        fill_auto_sense(scsiCmd, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
        ioreq->io_Error = HFERR_BadStatus;
        return;
    }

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
        ULONG alloc_len = ((ULONG)cdb[3] << 8) | cdb[4];
        struct NVMeController *ctrl = unit->ctrl;

        if (!scsiCmd->scsi_Data || scsiCmd->scsi_Length == 0) {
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
                scsi_respond(ioreq, resp, sizeof(resp), alloc_len);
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
                scsi_respond(ioreq, resp, total, alloc_len);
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
                scsi_respond(ioreq, resp, total, alloc_len);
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

        scsi_respond(ioreq, resp, sizeof(resp), alloc_len);
        return;
    }

    case 0x03: { /* REQUEST SENSE: every error here is reported with the
                  * command that caused it (auto-sense or not at all), so
                  * there is never deferred sense to hand out. */
        UBYTE resp[18];
        memset(resp, 0, sizeof(resp));
        resp[0] = 0x70;     /* current error, fixed format */
        resp[7] = 10;       /* additional sense length */
        if (!scsiCmd->scsi_Data) {
            scsiCmd->scsi_Status = 2;
            fill_auto_sense(scsiCmd, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
            ioreq->io_Error = HFERR_BadStatus;
            return;
        }
        scsi_respond(ioreq, resp, sizeof(resp), scsiCmd->scsi_Command[4]);
        return;
    }

    case 0x1B:  /* START STOP UNIT: nothing spins, nothing ejects */
    case 0x1E:  /* PREVENT ALLOW MEDIUM REMOVAL: the medium is fixed */
        scsiCmd->scsi_Status = 0;
        ioreq->io_Actual = 0;
        ioreq->io_Error  = 0;
        return;

    case 0x2F:  /* VERIFY (10) */
    case 0xAF:  /* VERIFY (12) */
    case 0x8F:  /* VERIFY (16) */
        scsi_verify(unit, ioreq);
        return;

    case 0x08:  /* READ (6)  */
    case 0x28:  /* READ (10) */
    case 0xA8:  /* READ (12) */
    case 0x88:  /* READ (16) */
        scsi_read_write(devBase, unit, ioreq, FALSE);
        return;

    case 0x0A:  /* WRITE (6)  */
    case 0x2A:  /* WRITE (10) */
    case 0xAA:  /* WRITE (12) */
    case 0x8A:  /* WRITE (16) */
        scsi_read_write(devBase, unit, ioreq, TRUE);
        return;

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
            fill_auto_sense(scsiCmd, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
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
        ULONG alloc_len = ((ULONG)cdb[10] << 24) | ((ULONG)cdb[11] << 16) |
                          ((ULONG)cdb[12] << 8)  |  (ULONG)cdb[13];
        if (!scsiCmd->scsi_Data) {
            scsiCmd->scsi_Status = 2;
            fill_auto_sense(scsiCmd, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
            ioreq->io_Error = HFERR_BadStatus;
            return;
        }

        uint64 last_lba = (unit->total_blocks > 0) ? (unit->total_blocks - 1) : 0;
        ULONG  lbs      = unit->block_size;
        UBYTE  buf[32];
        memset(buf, 0, sizeof(buf));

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

        scsi_respond(ioreq, buf, sizeof(buf), alloc_len);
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

        /* Flush covers only commands that have completed. */
        NVMeIO_WaitUntil(devBase, unit, NVMeIO_NoneInflight, NULL);
        unit->stats.flushes++;
        LONG err = NVMeIO_SubmitAndWait(devBase, unit, ioreq, &sqe);
        if (err == 0) {
            scsiCmd->scsi_Status = 0;   /* GOOD */
            scsiCmd->scsi_Actual = 0;
            ioreq->io_Actual     = 0;
            ioreq->io_Error      = 0;
        } else {
            scsiCmd->scsi_Status = 2;   /* CHECK CONDITION */
            /* MEDIUM ERROR with ASC 0x00 ASCQ 0x00 — generic "nope". */
            fill_auto_sense(scsiCmd, 0x03 /* MEDIUM ERROR */, 0x00, 0x00);
            ioreq->io_Actual     = 0;
            ioreq->io_Error      = (BYTE)err;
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
/* Read/Write dispatch                                                 */
/* ------------------------------------------------------------------ */

/* The 64-bit byte offset of a transfer.  Only the 64-bit commands carry a
 * high half, in io_Actual; for the others that field is leftover from an
 * earlier use of the request and must be ignored. */
static uint64 request_offset(const struct IOStdReq *ioreq)
{
    switch (ioreq->io_Command) {
    case TD_READ64:
    case TD_WRITE64:
    case TD_FORMAT64:
    case NSCMD_TD_READ64:
    case NSCMD_TD_WRITE64:
    case NSCMD_TD_FORMAT64:
    case NSCMD_ETD_READ64:
    case NSCMD_ETD_WRITE64:
    case NSCMD_ETD_FORMAT64:
        return ((uint64)ioreq->io_Actual << 32) | (uint64)ioreq->io_Offset;
    default:
        return (uint64)ioreq->io_Offset;
    }
}

/* Is the transfer whole blocks, inside the namespace, from a buffer?
 * Checked before anything is submitted, so that a bad request can never
 * complete partly.  Returns 0 or the io_Error. */
static LONG check_transfer(const struct NVMeUnit *unit,
                           const struct IOStdReq *ioreq, uint64 offset)
{
    ULONG block_mask = unit->block_size - 1;

    if (((ULONG)offset & block_mask) != 0)
        return IOERR_BADADDRESS;
    if ((ioreq->io_Length & block_mask) != 0 ||
        (ioreq->io_Length != 0 && ioreq->io_Data == NULL))
        return IOERR_BADLENGTH;

    uint64 lba  = offset >> unit->block_shift;
    ULONG  nblk = ioreq->io_Length >> unit->block_shift;
    if (lba > unit->total_blocks || nblk > unit->total_blocks - lba)
        return IOERR_BADADDRESS;
    return 0;
}

/* Submit, waiting for a slot while the pipeline is full.  The caller used
 * SendIO because it wants queueing, so a burst is back-pressure, not an
 * error. */
static LONG submit_waiting(struct NVMeBase *devBase, struct NVMeUnit *unit,
                           struct IOStdReq *ioreq, BOOL is_write,
                           uint64 offset, UBYTE *data, ULONG length, BOOL sync)
{
    LONG rc;
    while ((rc = NVMeIO_SubmitNoRing(devBase, unit, ioreq, is_write,
                                     offset, data, length, sync)) == -1) {
        unit->stats.unitbusy_hits++;
        NVMeIO_WaitUntil(devBase, unit, NVMeIO_AnySlotFree, NULL);
    }
    return rc;
}

/* Transfer `length` bytes at `offset`, one command after the other, and
 * wait for each.  Returns 0 or the io_Error; *done_out is what arrived. */
static LONG transfer_sync(struct NVMeBase *devBase, struct NVMeUnit *unit,
                          struct IOStdReq *ioreq, BOOL is_write,
                          uint64 offset, UBYTE *data, ULONG length,
                          ULONG *done_out)
{
    ULONG max_chunk = unit->ctrl->max_transfer_bytes;
    ULONG done      = 0;
    LONG  err       = 0;

    /* As in dispatch_rw: an unaligned buffer can only be bounced. */
    if (((ULONG)data & 3) != 0 && max_chunk > NVME_BOUNCE_SIZE)
        max_chunk = NVME_BOUNCE_SIZE;

    while (done < length) {
        ULONG chunk = length - done;
        if (chunk > max_chunk)
            chunk = max_chunk;

        LONG rc = submit_waiting(devBase, unit, ioreq, is_write,
                                 offset + done, data + done, chunk, TRUE);
        if (rc < 0) {
            err = ioreq->io_Error ? ioreq->io_Error : TDERR_NotSpecified;
            break;
        }
        LONG slot = rc - 1;
        NVMeIO_WaitUntil(devBase, unit, NVMeIO_SlotDone, (APTR)slot);
        err = unit->inflight[slot].result;
        if (err != 0)
            break;
        done += chunk;
    }
    *done_out = done;
    return err;
}

/* READ and WRITE (6/10/12/16) through HD_SCSICMD: what a filesystem or a
 * partitioning tool falls back to when it does not trust TD64 or NSD.
 * DPO and FUA are ignored; a caller that needs the data on the medium
 * sends SYNCHRONIZE CACHE, as with every other write here. */
static void scsi_read_write(struct NVMeBase *devBase, struct NVMeUnit *unit,
                            struct IOStdReq *ioreq, BOOL is_write)
{
    struct SCSICmd *scsi = (struct SCSICmd *)ioreq->io_Data;
    const UBYTE    *cdb  = (const UBYTE *)scsi->scsi_Command;
    uint64 lba;
    uint64 nblk;

    switch (cdb[0] >> 5) {
    case 0:     /* 6 bytes: 21-bit LBA, a count of 0 means 256 */
        lba  = ((ULONG)(cdb[1] & 0x1F) << 16) | ((ULONG)cdb[2] << 8) | cdb[3];
        nblk = cdb[4] ? cdb[4] : 256;
        break;
    case 1:     /* 10 bytes */
        lba  = ((ULONG)cdb[2] << 24) | ((ULONG)cdb[3] << 16) |
               ((ULONG)cdb[4] << 8)  |  (ULONG)cdb[5];
        nblk = ((ULONG)cdb[7] << 8) | cdb[8];
        break;
    case 5:     /* 12 bytes */
        lba  = ((ULONG)cdb[2] << 24) | ((ULONG)cdb[3] << 16) |
               ((ULONG)cdb[4] << 8)  |  (ULONG)cdb[5];
        nblk = ((ULONG)cdb[6] << 24) | ((ULONG)cdb[7] << 16) |
               ((ULONG)cdb[8] << 8)  |  (ULONG)cdb[9];
        break;
    default:    /* 16 bytes */
        lba  = ((uint64)cdb[2] << 56) | ((uint64)cdb[3] << 48) |
               ((uint64)cdb[4] << 40) | ((uint64)cdb[5] << 32) |
               ((uint64)cdb[6] << 24) | ((uint64)cdb[7] << 16) |
               ((uint64)cdb[8] << 8)  |  (uint64)cdb[9];
        nblk = ((ULONG)cdb[10] << 24) | ((ULONG)cdb[11] << 16) |
               ((ULONG)cdb[12] << 8)  |  (ULONG)cdb[13];
        break;
    }

    /* Whole request checked before anything moves. */
    if (lba > unit->total_blocks || nblk > unit->total_blocks - lba) {
        scsi->scsi_Status = 2;
        fill_auto_sense(scsi, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
        ioreq->io_Error = HFERR_BadStatus;
        return;
    }
    if (nblk == 0) {            /* legal: no data is transferred */
        scsi->scsi_Status = 0;
        ioreq->io_Actual  = 0;
        ioreq->io_Error   = 0;
        return;
    }
    uint64 bytes = nblk << unit->block_shift;
    if (!scsi->scsi_Data || bytes > scsi->scsi_Length) {
        scsi->scsi_Status = 2;
        fill_auto_sense(scsi, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
        ioreq->io_Error = HFERR_BadStatus;
        return;
    }

    ULONG done = 0;
    LONG  err  = transfer_sync(devBase, unit, ioreq, is_write,
                               lba << unit->block_shift,
                               (UBYTE *)scsi->scsi_Data, (ULONG)bytes, &done);
    scsi->scsi_Actual = done;
    ioreq->io_Actual  = done;
    if (err == 0) {
        scsi->scsi_Status = 0;
        ioreq->io_Error   = 0;
    } else {
        /* Only what the drive itself reported about the data is a MEDIUM
         * ERROR (unrecovered read error / write error).  A timeout or a
         * controller reset says nothing about the blocks, and a caller
         * must not mark them bad for it: ABORTED COMMAND. */
        scsi->scsi_Status = 2;
        if (err == IOERR_BADADDRESS)
            fill_auto_sense(scsi, NVME_SSK_MEDIUM_ERROR,
                            is_write ? 0x0C : 0x11, 0x00);
        else if (err == IOERR_UNITBUSY)     /* Namespace Not Ready */
            fill_auto_sense(scsi, NVME_SSK_NOT_READY, 0x04, 0x00);
        else
            fill_auto_sense(scsi, NVME_SSK_ABORTED_COMMAND, 0x00, 0x00);
        ioreq->io_Error = HFERR_BadStatus;
    }
}

/* VERIFY (10/12/16) without BYTCHK: the medium is checked by the drive on
 * every read, so a range check is all there is to do.  BYTCHK=1 would
 * need a compare against the caller's data; refused. */
static void scsi_verify(struct NVMeUnit *unit, struct IOStdReq *ioreq)
{
    struct SCSICmd *scsi = (struct SCSICmd *)ioreq->io_Data;
    const UBYTE    *cdb  = (const UBYTE *)scsi->scsi_Command;
    uint64 lba, nblk;

    if (cdb[0] == 0x8F) {
        lba  = ((uint64)cdb[2] << 56) | ((uint64)cdb[3] << 48) |
               ((uint64)cdb[4] << 40) | ((uint64)cdb[5] << 32) |
               ((uint64)cdb[6] << 24) | ((uint64)cdb[7] << 16) |
               ((uint64)cdb[8] << 8)  |  (uint64)cdb[9];
        nblk = ((ULONG)cdb[10] << 24) | ((ULONG)cdb[11] << 16) |
               ((ULONG)cdb[12] << 8)  |  (ULONG)cdb[13];
    } else {
        lba  = ((ULONG)cdb[2] << 24) | ((ULONG)cdb[3] << 16) |
               ((ULONG)cdb[4] << 8)  |  (ULONG)cdb[5];
        nblk = (cdb[0] == 0xAF)
             ? (((ULONG)cdb[6] << 24) | ((ULONG)cdb[7] << 16) |
                ((ULONG)cdb[8] << 8)  |  (ULONG)cdb[9])
             : (((ULONG)cdb[7] << 8) | cdb[8]);
    }

    scsi->scsi_Actual = 0;
    ioreq->io_Actual  = 0;
    if (cdb[1] & 0x06) {                        /* BYTCHK */
        scsi->scsi_Status = 2;
        fill_auto_sense(scsi, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
        ioreq->io_Error = HFERR_BadStatus;
    } else if (lba > unit->total_blocks || nblk > unit->total_blocks - lba) {
        scsi->scsi_Status = 2;
        fill_auto_sense(scsi, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
        ioreq->io_Error = HFERR_BadStatus;
    } else {
        scsi->scsi_Status = 0;
        ioreq->io_Error   = 0;
    }
}

static void dispatch_rw(struct NVMeBase *devBase, struct NVMeUnit *unit,
                        struct IOStdReq *ioreq, BOOL is_write,
                        struct ExecIFace *IExec)
{
    uint64 offset    = request_offset(ioreq);
    UBYTE *data      = (UBYTE *)ioreq->io_Data;
    ULONG  total_len = ioreq->io_Length;
    ULONG  max_chunk = unit->ctrl->max_transfer_bytes;

    LONG err = check_transfer(unit, ioreq, offset);
    if (err != 0 || total_len == 0)
        goto reply;

    /* A PRP entry must be dword aligned (NVMe 1.4 §4.3), so a buffer that
     * is not can only go through the bounce buffer. */
    if (((ULONG)data & 3) != 0 && max_chunk > NVME_BOUNCE_SIZE)
        max_chunk = NVME_BOUNCE_SIZE;

    /* Fast path: one command.  Not rung here, so the event loop can put a
     * burst of submissions behind a single doorbell write. */
    if (total_len <= max_chunk) {
        if (submit_waiting(devBase, unit, ioreq, is_write, offset, data,
                           total_len, FALSE) >= 0)
            return; /* async — Harvest will ReplyMsg */
        err = ioreq->io_Error;
        goto reply;
    }

    /* Several commands, one after the other.  The request itself stays as
     * the caller wrote it; we reply it when all are done, or on the first
     * error. */
    unit->stats.mdts_splits++;
    DPRINTF(IExec, "[nvme.device:dispatch] Chunking %s: %lu bytes into %lu-byte chunks\n",
            is_write ? "WRITE" : "READ", total_len, max_chunk);

    ULONG done;
    err = transfer_sync(devBase, unit, ioreq, is_write, offset, data,
                        total_len, &done);

reply:
    ioreq->io_Error  = (BYTE)err;
    ioreq->io_Actual = (err == 0) ? total_len : 0;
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
        /* Flush covers only commands that have completed, and the caller
         * means every write it queued before this. */
        NVMeIO_WaitUntil(devBase, unit, NVMeIO_NoneInflight, NULL);
        if (NVMeIO_Flush(devBase, unit, ioreq) == 0)
            return;
        ioreq->io_Actual = 0;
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
            dg->dg_Reserved     = 0;   /* SFS looks at it */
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

    case NSCMD_NVME_GETSTATS:
        NVMe_HandleGetStats(devBase, unit, ioreq);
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

    ULONG extra_mask = unit->io_port_mask;
    struct IOStdReq *req;

    /* Main event loop.
     *
     * IRQ mode: the ISR masks vector 0 and signals us on every
     * completion; we harvest, unmask INTMC, and Wait().  The unmask
     * happens BEFORE the sleep so a CQE that landed after our last
     * harvest re-asserts the level line and wakes us immediately.
     * While I/O is in flight a 1 s tick keeps the watchdog looking.
     *
     * Polling mode (no IRQ): identical, except that a 1 ms timer.device
     * tick does the waking while I/O is in flight.
     *
     * Either way an idle unit sits in Wait() and costs nothing. */
    for (;;) {
        /* Always harvest first — handles ISR wakeup and stray CQEs.  The
         * watchdog comes before any submission: after a controller reset
         * it is what gives us queues again. */
        NVMeIO_Harvest(devBase, unit);
        NVMeIO_Watchdog(devBase, unit);

        /* Dispatch pending I/O requests: they are submitted without a
         * doorbell, and rung once for the whole burst. */
        while ((req = (struct IOStdReq *)IExec->GetMsg(unit->io_port)) != NULL)
            dispatch_ioreq(devBase, unit, req);
        NVMeIO_RingSQ(unit);

        /* Harvest again to catch fast completions. */
        NVMeIO_Harvest(devBase, unit);
        NVMeIO_Watchdog(devBase, unit);

        ULONG tick = 0;
        if (!NVMeIO_NoneInflight(unit, NULL))
            tick = ctrl->irq_installed ? NVME_WATCHDOG_TICK_US : NVME_POLL_TICK_US;

        /* Unmask before sleeping (never after: an interrupt raised while
         * we were masked would otherwise have nobody to wake). */
        NVMe_UnmaskVector(ctrl);

        ULONG signals = NVMeIO_Sleep(devBase, unit, extra_mask, tick);

        (void)signals;   /* only logged */
        DPRINTF(IExec, "[nvme.device:task%lu] Woke: signals=0x%08lx (%s%s%s)\n",
                unit->unit_num, signals,
                (signals & unit->io_signal_mask) ? "ISR " : "",
                (signals & unit->io_port_mask)   ? "MSG " : "",
                (signals & unit->timer_mask)     ? "TICK " : "");
    }

}

/* ------------------------------------------------------------------ */
/* UnitTask_Start                                                      */
/* ------------------------------------------------------------------ */

/* Only for a start that failed: a running unit never gives these back. */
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

    for (int i = 0; i < NVME_MAX_INFLIGHT; i++) {
        unit->inflight[i].ioreq = NULL;
    }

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

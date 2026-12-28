/*
 * BeginIO.c — driver-manager BeginIO and AbortIO vectors.
 *
 * Three kinds of command are dispatched here:
 *
 *   Inline-reply commands
 *       Fast trackdisk no-ops and queries (MOTOR, SEEK, EJECT,
 *       CHANGENUM, CHANGESTATE, GETDRIVETYPE, NSCMD_DEVICEQUERY, …).
 *       Filled in immediately and replied (or left IOF_QUICK) without
 *       ever touching the unit task.
 *
 *   Held commands
 *       TD_ADDCHANGEINT puts the IORequest on the unit's held list (any
 *       number of clients) and is NOT replied: fixed media never
 *       changes.  TD_REMCHANGEINT, AbortIO or the last close hands it
 *       back.  TD_REMOVE completes at once.
 *
 *   Async I/O commands
 *       CMD_READ/WRITE/UPDATE, their TD_*64 and NSCMD_* variants, and
 *       HD_SCSICMD — all PutMsg'd to unit->io_port and handled by the
 *       unit task so BeginIO never blocks on actual I/O.
 *
 * AbortIO finds a held or queued IORequest and removes it before it's picked
 * up; once a request is committed to the NVMe SQ it cannot be aborted
 * and the function returns a nonzero error.
 */

#include "nvme_device.h"
#include "nvme_cmds.h"
#include "nvme_stats.h"
#include <devices/newstyle.h>
#include <devices/scsidisk.h>
#include <exec/errors.h>

/* NSD supported command list */
static const UWORD nvme_supported_cmds[] = {
    CMD_READ, CMD_WRITE, CMD_UPDATE, CMD_CLEAR, CMD_FLUSH,
    CMD_START, CMD_STOP,
    TD_MOTOR, TD_SEEK, TD_EJECT, TD_FORMAT,
    TD_GETGEOMETRY, TD_GETNUMTRACKS, TD_GETDRIVETYPE,
    TD_ADDCHANGEINT, TD_REMCHANGEINT, TD_REMOVE,
    TD_CHANGENUM, TD_CHANGESTATE, TD_PROTSTATUS,
    TD_READ64, TD_WRITE64, TD_SEEK64, TD_FORMAT64,
    HD_SCSICMD,
    ETD_READ, ETD_WRITE, ETD_UPDATE, ETD_CLEAR, ETD_MOTOR,
    ETD_SEEK, ETD_FORMAT,
    NSCMD_DEVICEQUERY,
    NSCMD_TD_READ64, NSCMD_TD_WRITE64,
    NSCMD_TD_SEEK64, NSCMD_TD_FORMAT64,
    NSCMD_TD_GETGEOMETRY64,
    NSCMD_ETD_READ64, NSCMD_ETD_WRITE64,
    NSCMD_ETD_SEEK64, NSCMD_ETD_FORMAT64,
    /* Custom stats interface — 0xA006/0xA007 are stubbed for now, the
     * one currently useful command is GETSTATS. */
    NSCMD_NVME_GETSTATS,
    0
};

/* Hold a request until ReleaseHeld* / AbortIO.  NT_MESSAGE makes CheckIO
 * and WaitIO see it as pending. */
static void hold_request(struct ExecIFace *IExec, struct NVMeUnit *unit,
                         struct IOStdReq *ioreq)
{
    ioreq->io_Flags &= ~IOF_QUICK;
    IExec->Forbid();
    ioreq->io_Message.mn_Node.ln_Type = NT_MESSAGE;
    IExec->AddTail((struct List *)&unit->held, &ioreq->io_Message.mn_Node);
    IExec->Permit();
}

/* Take `ioreq` off the held list.  FALSE if it is not on it. */
static BOOL unhold_request(struct ExecIFace *IExec, struct NVMeUnit *unit,
                           struct IOStdReq *ioreq)
{
    BOOL found = FALSE;
    IExec->Forbid();
    for (struct Node *n = (struct Node *)unit->held.mlh_Head; n->ln_Succ; n = n->ln_Succ) {
        if (n == &ioreq->io_Message.mn_Node) {
            IExec->Remove(n);
            found = TRUE;
            break;
        }
    }
    IExec->Permit();
    return found;
}

/* A client that removes its handler with a different IORequest: find the
 * one it added by the Interrupt both point to.  If there is no such
 * match but only one request is held, it must be that one. */
static struct IOStdReq *unhold_by_data(struct ExecIFace *IExec,
                                       struct NVMeUnit *unit, APTR data)
{
    struct IOStdReq *match = NULL;
    IExec->Forbid();
    struct Node *first = (struct Node *)unit->held.mlh_Head;
    for (struct Node *n = first; n->ln_Succ; n = n->ln_Succ) {
        struct IOStdReq *r = (struct IOStdReq *)n;
        if (r->io_Command == TD_ADDCHANGEINT && r->io_Data == data) {
            match = r;
            break;
        }
    }
    if (!match && first->ln_Succ && !first->ln_Succ->ln_Succ)
        match = (struct IOStdReq *)first;
    if (match)
        IExec->Remove(&match->io_Message.mn_Node);
    IExec->Permit();
    return match;
}

void NVMe_ReleaseHeld(struct NVMeBase *devBase, struct NVMeUnit *unit)
{
    struct ExecIFace *IExec = devBase->IExec;
    struct IOStdReq  *req;

    IExec->Forbid();
    while ((req = (struct IOStdReq *)IExec->RemHead((struct List *)&unit->held)) != NULL) {
        req->io_Error = 0;
        IExec->ReplyMsg((struct Message *)req);
    }
    IExec->Permit();
}

/* Helper: inline reply for quick commands */
static void inline_reply(struct ExecIFace *IExec, struct IOStdReq *ioreq)
{
    if (ioreq->io_Flags & IOF_QUICK)
        return;
    IExec->ReplyMsg((struct Message *)ioreq);
}

void _manager_BeginIO(struct DeviceManagerInterface *Self, struct IOStdReq *ioreq)
{
    struct NVMeBase *libBase = (struct NVMeBase *)Self->Data.LibBase;
    struct ExecIFace *IExec  = libBase->IExec;
    struct NVMeUnit  *unit   = (struct NVMeUnit *)ioreq->io_Unit;

    ioreq->io_Error = 0;

    DPRINTF(IExec, "[nvme.device:BeginIO] Cmd %u len=%lu off=%lu\n",
            (ULONG)ioreq->io_Command,
            (ULONG)ioreq->io_Length, (ULONG)ioreq->io_Offset);

    switch (ioreq->io_Command) {

    /* ---- Held change-notification commands ---- */

    case TD_ADDCHANGEINT:
        /* NVMe fixed media — hold the request; never fire a change
         * notification.  Without a unit there is nowhere to hold it:
         * reply with an error rather than orphaning the caller. */
        if (!unit) {
            ioreq->io_Error = IOERR_OPENFAIL;
            inline_reply(IExec, ioreq);
            return;
        }
        hold_request(IExec, unit, ioreq);
        return; /* Do NOT reply */

    case TD_REMOVE:
        if (!unit) {
            ioreq->io_Error = IOERR_OPENFAIL;
            inline_reply(IExec, ioreq);
            return;
        }
        /* The old single-client way to install a change handler: the
         * original trackdisk.device records io_Data and completes at once,
         * so a caller may well DoIO() it.  Nothing here ever changes, so
         * there is nothing to record. */
        ioreq->io_Error = 0;
        inline_reply(IExec, ioreq);
        return;

    case TD_REMCHANGEINT:
        /* Normally this is the very request that was added (trackdisk
         * autodoc): it then completes once, as this command. */
        if (unit && !unhold_request(IExec, unit, ioreq)) {
            struct IOStdReq *held = unhold_by_data(IExec, unit, ioreq->io_Data);
            if (held) {
                held->io_Error = 0;
                IExec->ReplyMsg((struct Message *)held);
            }
        }
        ioreq->io_Error = 0;
        inline_reply(IExec, ioreq);
        return;

    /* ---- Simple inline commands ---- */

    case CMD_START:
    case CMD_STOP:
    case TD_MOTOR:
    case ETD_MOTOR:
        DPRINTF(IExec, "[nvme.device:BeginIO] MOTOR/START/STOP (cmd %u): motor=on\n",
                (ULONG)ioreq->io_Command);
        ioreq->io_Actual = 1; /* motor always on */
        ioreq->io_Error  = 0;
        inline_reply(IExec, ioreq);
        return;

    case TD_SEEK:
    case TD_SEEK64:
    case NSCMD_TD_SEEK64:
    case ETD_SEEK:
        DPRINTF(IExec, "[nvme.device:BeginIO] no-op: SEEK (cmd %u)\n",
                (ULONG)ioreq->io_Command);
        ioreq->io_Error = 0;
        inline_reply(IExec, ioreq);
        return;

    case TD_EJECT:
        DPRINTF(IExec, "[nvme.device:BeginIO] no-op: TD_EJECT\n");
        ioreq->io_Error = 0;
        inline_reply(IExec, ioreq);
        return;

    case CMD_CLEAR:
    case ETD_CLEAR:
        DPRINTF(IExec, "[nvme.device:BeginIO] no-op: CMD_CLEAR (cmd %u)\n",
                (ULONG)ioreq->io_Command);
        ioreq->io_Error = 0;
        inline_reply(IExec, ioreq);
        return;

    case TD_CHANGENUM:
        DPRINTF(IExec, "[nvme.device:BeginIO] TD_CHANGENUM: 0 (fixed media)\n");
        ioreq->io_Actual = 0; /* no disk changes ever */
        ioreq->io_Error  = 0;
        inline_reply(IExec, ioreq);
        return;

    case TD_CHANGESTATE:
        DPRINTF(IExec, "[nvme.device:BeginIO] TD_CHANGESTATE: 0 (disk present)\n");
        ioreq->io_Actual = 0; /* 0 = disk present */
        ioreq->io_Error  = 0;
        inline_reply(IExec, ioreq);
        return;

    case TD_PROTSTATUS:
        DPRINTF(IExec, "[nvme.device:BeginIO] TD_PROTSTATUS: 0 (read-write)\n");
        ioreq->io_Actual = 0; /* 0 = not write-protected */
        ioreq->io_Error  = 0;
        inline_reply(IExec, ioreq);
        return;

    case TD_GETDRIVETYPE:
        DPRINTF(IExec, "[nvme.device:BeginIO] TD_GETDRIVETYPE: DRIVE_NEWSTYLE\n");
        ioreq->io_Actual = DRIVE_NEWSTYLE; /* 0x4E535459 'NSTY' */
        ioreq->io_Error  = 0;
        inline_reply(IExec, ioreq);
        return;

    case TD_GETNUMTRACKS: {
        /* Return cylinder count; zero means "media removed" to mounter */
        ULONG tracks = 32768; /* safe fallback */
        if (unit && unit->total_blocks > 0) {
            ULONG cyl_sectors = 4 * 16; /* heads * sectors_per_track */
            ULONG total32 = (unit->total_blocks > 0xFFFFFFFFULL)
                            ? 0xFFFFFFFF : (ULONG)unit->total_blocks;
            tracks = total32 / cyl_sectors;
            if (tracks == 0) tracks = 1;
        }
        DPRINTF(IExec, "[nvme.device:BeginIO] TD_GETNUMTRACKS: %lu\n", tracks);
        ioreq->io_Actual = tracks;
        ioreq->io_Error  = 0;
        inline_reply(IExec, ioreq);
        return;
    }

    case NSCMD_DEVICEQUERY: {
        struct NSDeviceQueryResult *qr = (struct NSDeviceQueryResult *)ioreq->io_Data;
        if (qr && ioreq->io_Length >= sizeof(struct NSDeviceQueryResult)) {
            qr->DevQueryFormat    = 0;
            qr->SizeAvailable     = sizeof(struct NSDeviceQueryResult);
            qr->DeviceType        = NSDEVTYPE_TRACKDISK;
            qr->DeviceSubType     = 0;
            qr->SupportedCommands = (UWORD *)nvme_supported_cmds;
            ioreq->io_Actual      = sizeof(struct NSDeviceQueryResult);
            ioreq->io_Error       = 0;
        } else {
            ioreq->io_Error = IOERR_BADLENGTH;
        }
        inline_reply(IExec, ioreq);
        return;
    }

    /* ---- Async I/O commands — queued to unit task ---- */

    case CMD_READ:
    case CMD_WRITE:
    case CMD_UPDATE:
    case CMD_FLUSH:
    case ETD_READ:
    case ETD_WRITE:
    case ETD_UPDATE:
    case TD_FORMAT:
    case ETD_FORMAT:
    case TD_FORMAT64:
    case NSCMD_TD_FORMAT64:
    case TD_GETGEOMETRY:
    case TD_READ64:
    case TD_WRITE64:
    case NSCMD_TD_READ64:
    case NSCMD_TD_WRITE64:
    case NSCMD_ETD_READ64:
    case NSCMD_ETD_WRITE64:
    case NSCMD_ETD_SEEK64:
    case NSCMD_ETD_FORMAT64:
    case NSCMD_TD_GETGEOMETRY64:
    case HD_SCSICMD:
        if (!unit || !unit->io_port) {
            ioreq->io_Error = IOERR_OPENFAIL;
            inline_reply(IExec, ioreq);
            return;
        }
        ioreq->io_Flags &= ~IOF_QUICK; /* caller must not touch ioreq until ReplyMsg */
        IExec->PutMsg(unit->io_port, (struct Message *)ioreq);
        return;

    case NSCMD_NVME_GETSTATS:
        /* Goes to the unit task: a stale SMART cache makes the snapshot
         * issue an admin command, which may take seconds and must not
         * run in whatever context called BeginIO. */
        if (!unit || !unit->io_port) {
            ioreq->io_Error = IOERR_OPENFAIL;
            inline_reply(IExec, ioreq);
            return;
        }
        ioreq->io_Flags &= ~IOF_QUICK;
        IExec->PutMsg(unit->io_port, (struct Message *)ioreq);
        return;

#ifdef DEBUG
    case NSCMD_NVME_TESTFAULT:
        /* tests/regress_nvme.c: provoke the failures that recovery is for. */
        if (!unit) {
            ioreq->io_Error = IOERR_OPENFAIL;
        } else if (ioreq->io_Offset == NVME_FAULT_DISABLE) {
            ULONG cc = nvme_r32(unit->ctrl->iobase + NVME_REG_CC);
            nvme_w32(unit->ctrl->iobase + NVME_REG_CC, cc & ~NVME_CC_EN);
        } else if (ioreq->io_Offset == NVME_FAULT_LOSE) {
            unit->fault_lose = TRUE;
        } else if (ioreq->io_Offset == NVME_FAULT_BUSY) {
            unit->fault_disable = TRUE;
        } else {
            ioreq->io_Error = IOERR_NOCMD;
        }
        inline_reply(IExec, ioreq);
        return;
#endif

    case NSCMD_TD_ADDSTATCALLBACK:
    case NSCMD_TD_REMSTATCALLBACK:
        /* Callback mechanism is declared for wire-compatibility with
         * usb2; periodic-tick firing is not yet wired.  Consumers
         * relying on live updates should poll NSCMD_NVME_GETSTATS. */
        ioreq->io_Error = IOERR_NOCMD;
        inline_reply(IExec, ioreq);
        return;

    default:
        DPRINTF(IExec, "[nvme.device:BeginIO] UNKNOWN COMMAND: %lu. Returning IOERR_NOCMD.\n",
                (ULONG)ioreq->io_Command);
        ioreq->io_Error = IOERR_NOCMD;
        inline_reply(IExec, ioreq);
        return;
    }
}

LONG _manager_AbortIO(struct DeviceManagerInterface *Self, struct IOStdReq *ioreq)
{
    struct NVMeBase  *libBase = (struct NVMeBase *)Self->Data.LibBase;
    struct ExecIFace *IExec   = libBase->IExec;
    struct NVMeUnit  *unit    = (struct NVMeUnit *)ioreq->io_Unit;

    if (!unit || unit == (struct NVMeUnit *)-1)
        return IOERR_NOCMD;

    if (unhold_request(IExec, unit, ioreq)) {
        ioreq->io_Error = IOERR_ABORTED;
        IExec->ReplyMsg((struct Message *)ioreq);
        return 0;
    }

    if (!unit->io_port)
        return IOERR_NOCMD;

    IExec->Forbid();

    struct Message *msg   = (struct Message *)unit->io_port->mp_MsgList.lh_Head;
    struct Message *found = NULL;
    while (msg->mn_Node.ln_Succ) {
        if (msg == (struct Message *)ioreq) { found = msg; break; }
        msg = (struct Message *)msg->mn_Node.ln_Succ;
    }
    if (found)
        IExec->Remove((struct Node *)found);

    IExec->Permit();

    if (found) {
        ioreq->io_Error = IOERR_ABORTED;
        IExec->ReplyMsg((struct Message *)ioreq);
        return 0;
    }
    return IOERR_NOCMD;
}

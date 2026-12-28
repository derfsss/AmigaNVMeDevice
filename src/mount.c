/*
 * mount.c — hands the units to mounter.library during boot.
 *
 * nvme.device initialises at resident priority 0, with the other disk
 * drivers.  mounter.library initialises much later (priority -45 in
 * Kickstart 54.57), so the driver's own Init cannot announce anything:
 * OpenLibrary("mounter.library") fails there.  This file is the init
 * function of a second Resident in the same module ("nvme.device mount",
 * see device.c) whose priority puts it after mounter.library and before
 * the boot menu and strap choose a boot volume.
 *
 * What the mounter autodoc asks of a driver that is there before DOS
 * (mounter.doc, AnnounceDevice):
 *
 *   - AnnounceDevice() does not block.  The mounter opens the unit from
 *     its own task, reads the partition table and adds the partitions as
 *     boot nodes while dos.library is not there yet.
 *   - A driver that wants its partitions to be boot candidates passes
 *     MNTA_AnnounceCompletedHook and holds the boot until the hook has
 *     been called, with a time-out of its own.
 *   - The device name must stay valid until DenounceDevice() (ours is a
 *     constant in the module), and the hook may be called at any later
 *     time, also after the time-out: hooks and what they touch are static.
 *
 * Expunge denounces the units (Expunge.c).
 *
 * A unit listed in Kickstart/diskboot.config is mounted by diskboot.kmod
 * as before and is not announced (see the loop below).  The announce is
 * what makes a unit work without that line: the whole driver, or the
 * namespaces beyond the unit count the line gives.
 *
 * Seen on QEMU Sam460ex, Kickstart 54.57 (debug log of the boot):
 * diskboot at -45 opens the listed units from exec.task; mounter.library
 * initialises at -45 after it and its "mediaboot" module at -46; this
 * Resident at -47; "Mounter Task" opens the unit, reads the partition
 * table and adds the boot node; the hook is called; then usbsys (-48),
 * the boot menu (-50) and strap (-60).
 */

#include <exec/exec.h>
#include <exec/execbase.h>
#include <exec/interfaces.h>
#include <devices/timer.h>
#include <utility/hooks.h>
#include <proto/exec.h>
#include <interfaces/mounter.h>
#include <libraries/mounter.h>

#include "nvme_device.h"
#include "nvme_debug.h"
#include "version.h"

/* How long the boot waits for the mounter to finish with our units. */
#define NVME_MOUNT_WAIT_SECS  10

/* Set by Init once the device is complete, cleared by Expunge. */
struct NVMeBase *nvme_mount_base = NULL;

#ifndef NVME_NO_AUTOMOUNT

/* Static: the mounter may call a hook long after the wait has ended. */
static struct Hook       mount_hooks[NVME_MAX_GLOBAL_UNITS];
static struct Task      *mount_waiter;      /* changed under Forbid */
static ULONG             mount_sigmask;
static volatile ULONG    mount_pending;

/* DOS device names for partitions that bring no name of their own (MBR,
 * GPT): "NVME0:" and so on.  Without the hint the mounter calls them
 * "USB0:".  An RDB partition keeps the name in its partition block. */
static const char mount_prefix[] = "NVME";

static ULONG mount_done(struct Hook *hook, APTR object, APTR message)
{
    struct ExecIFace *IExec =
        (struct ExecIFace *)((struct ExecBase *)*((ULONG *)4))->MainInterface;
    (void)hook; (void)object; (void)message;

    IExec->Forbid();
    if (mount_pending > 0)
        mount_pending--;
    if (mount_waiter)
        IExec->Signal(mount_waiter, mount_sigmask);
    IExec->Permit();
    return 0;
}

/* Wait until every announced unit has been looked at, or the time is up. */
static void wait_for_mounter(struct ExecIFace *IExec)
{
    struct MsgPort     *port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    struct TimeRequest *tr   = port ? IExec->AllocSysObjectTags(ASOT_IOREQUEST,
        ASOIOR_Size,      sizeof(struct TimeRequest),
        ASOIOR_ReplyPort, port,
        TAG_DONE) : NULL;
    BOOL timer_open = tr &&
        IExec->OpenDevice("timer.device", UNIT_VBLANK, (struct IORequest *)tr, 0) == 0;

    if (timer_open) {
        ULONG tmask = 1UL << port->mp_SigBit;

        tr->Request.io_Command = TR_ADDREQUEST;
        tr->Time.Seconds       = NVME_MOUNT_WAIT_SECS;
        tr->Time.Microseconds  = 0;
        IExec->SendIO((struct IORequest *)tr);

        while (mount_pending > 0) {
            ULONG got = IExec->Wait(mount_sigmask | tmask);
            if ((got & tmask) && IExec->CheckIO((struct IORequest *)tr))
                break;
        }
        if (mount_pending > 0)
            IExec->DebugPrintF("[%s] mounter.library has not finished after %lu s"
                               " - boot goes on\n", DEVNAME,
                               (ULONG)NVME_MOUNT_WAIT_SECS);

        if (!IExec->CheckIO((struct IORequest *)tr))
            IExec->AbortIO((struct IORequest *)tr);
        IExec->WaitIO((struct IORequest *)tr);
        IExec->CloseDevice((struct IORequest *)tr);
    }
    /* Without a timer there is no safe way to wait: go on at once. */

    if (tr)   IExec->FreeSysObject(ASOT_IOREQUEST, tr);
    if (port) IExec->FreeSysObject(ASOT_PORT, port);
}

/* Announce every unit that nobody has taken yet.  hold: wait for the
 * mounter's hooks (the boot must not go on before the boot nodes exist). */
static void announce_units(struct ExecIFace *IExec, struct NVMeBase *devBase,
                           BOOL hold)
{
    if (!devBase || devBase->num_global_units == 0)
        return;                      /* no controller: Init gave up */

    struct Library      *MounterBase = IExec->OpenLibrary("mounter.library", 0);
    struct MounterIFace *IMounter    = MounterBase ?
        (struct MounterIFace *)IExec->GetInterface(MounterBase, "main", 1, NULL)
                                                  : NULL;
    if (!IMounter) {
        if (hold)
            DPRINTF(IExec, "[nvme.device:mount] no mounter.library:"
                           " partitions need Kickstart/diskboot.config\n");
        if (MounterBase)
            IExec->CloseLibrary(MounterBase);
        return;
    }

    LONG sigbit = hold ? IExec->AllocSignal(-1) : -1;

    IExec->Forbid();
    mount_pending = 0;
    mount_sigmask = (sigbit >= 0) ? (1UL << sigbit) : 0;
    mount_waiter  = (sigbit >= 0) ? IExec->FindTask(NULL) : NULL;
    IExec->Permit();

    for (ULONG i = 0; i < devBase->num_global_units; i++) {
        struct NVMeUnit *unit = devBase->global_units[i];
        if (!unit || unit->announced)
            continue;

        /* A unit that has been opened before the mounter existed is listed
         * in Kickstart/diskboot.config: diskboot.kmod (priority -45) has
         * read its partition table and made the boot nodes.  Announcing it
         * as well gives every partition a second DOS device ("NV0.0")
         * with a second filesystem on the same blocks. */
        if (unit->task != NULL) {
            DPRINTF(IExec, "[nvme.device:mount] unit %lu already opened"
                           " (diskboot.config): not announced\n", unit->unit_num);
            continue;
        }

        struct Hook *hook = &mount_hooks[i];
        hook->h_Entry    = (HOOKFUNC)mount_done;
        hook->h_SubEntry = NULL;
        hook->h_Data     = NULL;

        /* Counted first: the hook can run before the call returns. */
        IExec->Forbid();
        mount_pending++;
        IExec->Permit();

        unit->announced = IMounter->AnnounceDeviceTags(DEVNAME, unit->unit_num,
            MNTA_AnnounceCompletedHook, (ULONG)hook,
            MNTA_DosNamePrefixHint,     (ULONG)mount_prefix,
            TAG_END) ? TRUE : FALSE;

        if (!unit->announced) {
            IExec->Forbid();
            if (mount_pending > 0)
                mount_pending--;
            IExec->Permit();
        }
        DPRINTF(IExec, "[nvme.device:mount] unit %lu %s\n", unit->unit_num,
                unit->announced ? "announced" : "NOT announced");
    }

    if (mount_waiter)
        wait_for_mounter(IExec);

    IExec->Forbid();
    mount_waiter = NULL;             /* late hooks signal nobody */
    IExec->Permit();
    if (sigbit >= 0)
        IExec->FreeSignal(sigbit);

    DPRINTF(IExec, "[nvme.device:mount] done, %lu unit(s) still with the mounter\n",
            (ULONG)mount_pending);

    IExec->DropInterface((struct Interface *)IMounter);
    IExec->CloseLibrary(MounterBase);
}

#else  /* NVME_NO_AUTOMOUNT */

/* The "noautomount" binary (make builds it next to the normal one):
 * partitions are mounted only by a Kickstart/diskboot.config line or a
 * MountList, as before v1.72. */
static void announce_units(struct ExecIFace *IExec, struct NVMeBase *devBase,
                           BOOL hold)
{
    (void)IExec; (void)devBase; (void)hold;
}

#endif /* NVME_NO_AUTOMOUNT */

/* rt_Init of the "nvme.device mount" Resident (RTF_NATIVE, no AUTOINIT):
 * APTR RT_INIT(void *base, ULONG segList, struct Library *ExecBase). */
APTR NVMe_MountInit(APTR dummy, BPTR seglist, struct ExecBase *sysbase)
{
    (void)dummy; (void)seglist;
    announce_units((struct ExecIFace *)sysbase->MainInterface,
                   nvme_mount_base, TRUE);
    return NULL;
}

/* Called at the end of Init.  In a Kickstart the mounter does not exist
 * yet and this does nothing.  When the driver is loaded from DEVS: after
 * the boot, the mount Resident never runs (a disk loader initialises one
 * Resident only), the mounter is there, and this is the announce.  It
 * does not wait: the mounter opens the device, which cannot finish
 * before Init has returned. */
void NVMe_AnnounceAtInit(struct ExecIFace *IExec, struct NVMeBase *devBase)
{
    announce_units(IExec, devBase, FALSE);
}

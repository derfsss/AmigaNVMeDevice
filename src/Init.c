/*
 * Init.c — driver-manager Init vector (_manager_Init).
 *
 * Invoked once by exec at RTF_AUTOINIT time.  Responsibilities, in order:
 *
 *   1. Emit the always-on startup banner (release + debug builds both).
 *   2. Open expansion.library + IPCI; open utility.library + IUtility.
 *   3. DiscoverNVMe — enumerate all NVMe controllers into
 *      devBase->controllers[] (at most NVME_MAX_CONTROLLERS).
 *   4. For each controller: InitNVMe → DiscoverUnits.  Failure of one
 *      controller does not abort the others; the driver publishes
 *      whatever it successfully brings up.
 *   5. Populate library node identity.
 *   6. Register an exec reset callback so ColdReboot() gives every
 *      controller a normal NVMe shutdown.
 *
 * What deliberately does NOT happen here: no AddIntServer and no PCI
 * INTx enable.  Both wait for the first Open of a unit (Open.c), which
 * is after every other resident driver on a possibly shared interrupt
 * line has initialised.  Interrupt vector 0 stays masked in the
 * controller until a unit task unmasks it.
 *
 * On complete failure (no controllers or no units), unwinds everything
 * and returns NULL — exec treats that as "driver did not load".
 */

#include "nvme_device.h"
#include "pci/pci_discovery.h"
#include "nvme_init.h"
#include "nvme_irq.h"
#include "unit_discovery.h"
#include "version.h"
#include <exec/exec.h>
#include <exec/execbase.h>
#include <exec/exectags.h>
#include <exec/interrupts.h>

extern APTR devInterfaces[];

/* Runs on ColdReboot(), in user mode, under Forbid().  Registers only:
 * CC.SHN normal shutdown + bounded CSTS.SHST poll per controller, so the
 * SSD commits its write cache instead of logging an unsafe shutdown. */
static ULONG nvme_reset_callback(struct ExceptionContext *ctx,
                                 struct ExecBase *SysBase, APTR data)
{
    (void)ctx; (void)SysBase;
    struct NVMeBase *devBase = (struct NVMeBase *)data;
    for (ULONG i = 0; i < devBase->num_controllers; i++)
        NVMe_ShutdownController(&devBase->controllers[i]);
    return 0;
}

/* Time base ticks per second (nvme_stats.h). */
uint32 nvme_tb_hz = 0;
/* 1: read the time base with mfspr 268/269, 0: with mftb (nvme_stats.h). */
uint32 nvme_tb_spr = 0;

static void read_timebase_speed(struct ExecIFace *IExec)
{
    uint32 eclock = (*(struct ExecBase **)4)->ex_EClockFrequency;
    uint64 hz     = 0;
    uint32 family = CPUFAMILY_UNKNOWN;

    /* Which instruction reads the time base (nvme_stats.h).  Must be
     * decided before the first nvme_read_tbr(). */
    IExec->GetCPUInfoTags(GCIT_Family, &family, GCIT_TimeBaseSpeed, &hz, TAG_DONE);
    nvme_tb_spr = (family == CPUFAMILY_4XX || family == CPUFAMILY_E500) ? 1 : 0;
    nvme_tb_hz = (hz >= 1000000u && hz <= 0xFFFFFFFFu) ? (uint32)hz : eclock;
    DLOG(IExec, "[nvme.device:Init] time base %lu Hz (ex_EClockFrequency %lu), "
         "CPU family %lu, read with %s\n",
         nvme_tb_hz, eclock, family, nvme_tb_spr ? "mfspr 268/269" : "mftb");
}

static void release_pci(struct NVMeBase *devBase)
{
    for (ULONG i = 0; i < devBase->num_controllers; i++) {
        struct NVMeController *ctrl = &devBase->controllers[i];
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
    }
}

struct Library *_manager_Init(struct Library *library, BPTR seglist, struct Interface *exec)
{
    struct NVMeBase  *devBase = (struct NVMeBase *)library;
    struct ExecIFace *iexec   = (struct ExecIFace *)exec;

    /* Always-on identification banner. */
    iexec->DebugPrintF("[%s] v%lu.%lu build %s %s\n",
                       DEVNAME, (ULONG)DEVVER, (ULONG)DEVREV,
                       BUILD_DATE, BUILD_TIME);
#ifdef DEBUG
    iexec->DebugPrintF("[%s] DEBUG build - verbose logging enabled\n", DEVNAME);
#endif

    devBase->IExec            = iexec;
    devBase->dev_SegList      = seglist;
    devBase->num_controllers  = 0;
    devBase->num_global_units = 0;
    devBase->reset_cb_installed = FALSE;
    iexec->InitSemaphore(&devBase->open_lock);
    read_timebase_speed(iexec);

    for (int i = 0; i < NVME_MAX_GLOBAL_UNITS; i++)
        devBase->global_units[i] = NULL;

    BOOL have_expansion = FALSE;
    BOOL have_ipci      = FALSE;
    BOOL have_discovery = FALSE;
    BOOL have_utility   = FALSE;
    BOOL have_iutility  = FALSE;

    /* (1) expansion.library + IPCI.  Version 53: the Sam460ex kernel
     * bundles expansion.library 53.x with no separate .kmod, and the
     * "pci" interface we use (FindDeviceTags with FDT_Class, Lock,
     * GetCapabilities, GetResourceRange, MapInterrupt) is all V53 API.
     * virtioscsi.device opens 53 as well.  Asking for 54 made the
     * driver refuse to load on the Sam460ex under QEMU. */
    devBase->ExpansionBase = iexec->OpenLibrary("expansion.library", 53);
    if (!devBase->ExpansionBase) {
        iexec->DebugPrintF("[%s] expansion.library 53+ not available"
                           " - driver not installed\n", DEVNAME);
        goto err;
    }
    NVME_LEAK_INC(nvme_leak_library);
    have_expansion = TRUE;

    devBase->IPCI = (struct PCIIFace *)iexec->GetInterface(
        devBase->ExpansionBase, "pci", 1, NULL);
    if (!devBase->IPCI) {
        DLOG(iexec, "[nvme.device:Init] GetInterface(expansion, pci) failed\n");
        goto err;
    }
    NVME_LEAK_INC(nvme_leak_interface);
    have_ipci = TRUE;

    /* (2) Enumerate every NVMe controller on the PCI bus. */
    if (!DiscoverNVMe(devBase)) {
        /* Always-on (like the banner) so real-hardware users get a reason
         * without a debug build: no NVMe controller present, its BAR0
         * MMIO not reachable (see NVMe_MMIOProbe), the device already
         * locked by another driver, or the slot not bus-master capable. */
        iexec->DebugPrintF("[%s] no usable NVMe controller (none present,"
                           " BAR0 MMIO not reachable, locked by another driver,"
                           " or no bus-master) - driver not installed\n",
                           DEVNAME);
        goto err;
    }
    have_discovery = TRUE;

    /* (3) utility.library. */
    devBase->UtilityBase = iexec->OpenLibrary("utility.library", 50);
    if (!devBase->UtilityBase) {
        DLOG(iexec, "[nvme.device:Init] OpenLibrary(utility.library, 50) failed\n");
        goto err;
    }
    NVME_LEAK_INC(nvme_leak_library);
    have_utility = TRUE;

    devBase->IUtility = (struct UtilityIFace *)iexec->GetInterface(
        devBase->UtilityBase, "main", 1, NULL);
    if (!devBase->IUtility) {
        DLOG(iexec, "[nvme.device:Init] GetInterface(utility, main) failed\n");
        goto err;
    }
    NVME_LEAK_INC(nvme_leak_interface);
    have_iutility = TRUE;

    /* Populate library node identity before unit discovery so that
     * mounter.library sees a well-formed device node. */
    devBase->dev_Base.dd_Library.lib_Node.ln_Type = NT_DEVICE;
    devBase->dev_Base.dd_Library.lib_Node.ln_Pri  = 0;
    devBase->dev_Base.dd_Library.lib_Node.ln_Name = DEVNAME;
    devBase->dev_Base.dd_Library.lib_Flags        = LIBF_SUMUSED | LIBF_CHANGED;
    devBase->dev_Base.dd_Library.lib_Version      = DEVVER;
    devBase->dev_Base.dd_Library.lib_Revision     = DEVREV;
    devBase->dev_Base.dd_Library.lib_IdString     = DEVVERSIONSTRING;

    /* (4) Per-controller bring-up.  Keep going past any individual
     * failure so a broken controller doesn't hide working ones. */
    ULONG ctrls_up = 0;
    for (ULONG i = 0; i < devBase->num_controllers; i++) {
        struct NVMeController *ctrl = &devBase->controllers[i];

        if (!InitNVMe(ctrl)) {
            DLOG(iexec, "[nvme.device:Init] ctrl %lu: InitNVMe failed — skipping\n", i);
            continue;
        }

        DiscoverUnits(ctrl);
        ctrls_up++;
    }

    if (ctrls_up == 0 || devBase->num_global_units == 0) {
        iexec->DebugPrintF("[%s] NVMe controller found but no usable"
                           " namespaces - driver not installed\n", DEVNAME);
        DLOG(iexec, "[nvme.device:Init] No usable controllers/units —"
                    " aborting load\n");
        for (ULONG i = 0; i < devBase->num_controllers; i++)
            CleanupNVMe(&devBase->controllers[i]);
        goto err;
    }

    /* (5) Reset callback — normal NVMe shutdown on ColdReboot(). */
    devBase->reset_cb.is_Node.ln_Type = NT_INTERRUPT;
    devBase->reset_cb.is_Node.ln_Pri  = 0;
    devBase->reset_cb.is_Node.ln_Name = "nvme.device reset";
    devBase->reset_cb.is_Code         = (VOID (*)())nvme_reset_callback;
    devBase->reset_cb.is_Data         = devBase;
    devBase->reset_cb_installed = iexec->AddResetCallback(&devBase->reset_cb);
    if (!devBase->reset_cb_installed)
        DLOG(iexec, "[nvme.device:Init] AddResetCallback failed — no CC.SHN"
                    " on reboot\n");

    DLOG(iexec, "[nvme.device:Init] Initialised — %lu controller(s),"
                " %lu unit(s) online; interrupts armed at first Open\n",
         devBase->num_controllers, devBase->num_global_units);
    nvme_mount_base = devBase;       /* for the mount Resident (mount.c) */
    NVMe_AnnounceAtInit(iexec, devBase);   /* only when loaded from disk */
    return (struct Library *)devBase;

err:
    if (have_iutility) {
        iexec->DropInterface((struct Interface *)devBase->IUtility);
        NVME_LEAK_DEC(nvme_leak_interface);
    }
    if (have_utility) {
        iexec->CloseLibrary(devBase->UtilityBase);
        NVME_LEAK_DEC(nvme_leak_library);
    }
    if (have_discovery)
        release_pci(devBase);
    if (have_ipci) {
        iexec->DropInterface((struct Interface *)devBase->IPCI);
        NVME_LEAK_DEC(nvme_leak_interface);
    }
    if (have_expansion) {
        iexec->CloseLibrary(devBase->ExpansionBase);
        NVME_LEAK_DEC(nvme_leak_library);
    }
    return NULL;
}

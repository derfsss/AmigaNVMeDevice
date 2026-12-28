/*
 * pci_discovery.c — enumerate every NVMe controller on the PCI bus,
 * map BAR0 for each, identify the host platform, and verify that each
 * bridge forwards MMIO to the device.
 *
 * Flow:
 *   1. One-time host-platform identification (informational).
 *   2. Loop FindDeviceTags(FDT_Class=0x010802, FDT_Index=n) with
 *      increasing n until no more match.  For each hit:
 *        a. Lock(PCI_LOCK_EXCLUSIVE) — the autodoc says a driver must,
 *           and it keeps two NVMe drivers from initialising the same
 *           controller
 *        b. GetCapabilities() must report PCI_CAP_BUSMASTER
 *        c. Enable PCI memory + bus-master, keep INTx-disable SET
 *        d. GetResourceRange(0) → BAR0
 *        e. Apply MEMATTRF_CACHEINHIBIT|GUARDED
 *        f. Run NVMe_MMIOProbe on CAP_LO
 *      On success, populate devBase->controllers[n]; on failure clean
 *      up that slot and continue enumerating.
 *
 * Returns TRUE if at least one working controller was found.
 */

#include "pci/pci_discovery.h"
#include "nvme_platform.h"
#include "nvme_mmu.h"
#include <expansion/pci.h>
#include <exec/exec.h>

/* NVMe controllers are matched by PCI class code, not vendor/device ID:
 * base class 0x01 (mass storage), subclass 0x08 (NVM), progif 0x02
 * (NVM Express I/O command set).  Every real-silicon NVMe SSD and
 * QEMU's `-device nvme` advertise exactly this triple, so one scan
 * covers them all.  FDT_Class carries the full 24-bit code; the mask
 * selects all three bytes (same pattern usb2's HCD scan uses). */
#define NVME_PCI_CLASS       0x010802u
#define NVME_PCI_CLASS_MASK  0x00FFFFFFu

/* Smallest BAR0 a spec-conformant controller can expose: 4 KiB of
 * registers + at least one page of doorbells. */
#define NVME_BAR0_MIN_SIZE   0x2000u

/* Give back everything acquired for one candidate controller. */
static void drop_candidate(struct NVMeBase *devBase, struct NVMeController *ctrl)
{
    struct PCIDevice *dev = ctrl->pciDevice;
    if (!dev) return;
    if (ctrl->bar0) {
        dev->FreeResourceRange(ctrl->bar0);
        NVME_LEAK_DEC(nvme_leak_resource);
        ctrl->bar0 = NULL;
    }
    /* A device we are not going to drive is left as it was found, not
     * decoding memory and mastering the bus on our say-so. */
    if (ctrl->pci_cmd_changed) {
        dev->WriteConfigWord(PCI_COMMAND, ctrl->pci_cmd_orig);
        ctrl->pci_cmd_changed = FALSE;
    }
    if (ctrl->pci_locked) {
        dev->Unlock();
        ctrl->pci_locked = FALSE;
    }
    devBase->IPCI->FreeDevice(dev);
    NVME_LEAK_DEC(nvme_leak_pcidev);
    ctrl->pciDevice = NULL;
}

BOOL DiscoverNVMe(struct NVMeBase *devBase)
{
    struct ExecIFace *IExec = devBase->IExec;
    struct PCIIFace  *IPCI  = devBase->IPCI;

    /* One-time platform identification. */
    devBase->platform = NVMe_PlatformDetect(IExec, IPCI);
    if (devBase->platform == NVME_PLATFORM_AMIGAONE_XE) {
        DLOG(IExec, "[nvme.device:pci] NOTE: real AmigaOne XE Articia S"
                    " silicon does not forward PCI MMIO reliably — init is"
                    " expected to fail on real boards (emulators are fine;"
                    " the MMIO probe decides).\n");
    }

    devBase->num_controllers = 0;

    /* idx counts candidates, not controllers: a skipped one must not use up
     * a slot.  The bound only guards against a FindDeviceTags that never
     * runs out. */
    for (ULONG idx = 0;
         idx < 32 && devBase->num_controllers < NVME_MAX_CONTROLLERS; idx++) {
        struct PCIDevice *dev = IPCI->FindDeviceTags(
            FDT_Class,     NVME_PCI_CLASS,
            FDT_ClassMask, NVME_PCI_CLASS_MASK,
            FDT_Index,     idx,
            TAG_DONE);
        if (!dev) break;   /* ran out of controllers */
        NVME_LEAK_INC(nvme_leak_pcidev);

        struct NVMeController *ctrl = &devBase->controllers[devBase->num_controllers];

        /* Initialise per-controller bookkeeping. */
        ctrl->dev_base = devBase;
        ctrl->ctrl_idx = devBase->num_controllers;
        IExec->InitSemaphore(&ctrl->io_lock);

        ctrl->pciDevice  = dev;
        ctrl->pci_locked = FALSE;
        ctrl->pci_cmd_changed = FALSE;
        ctrl->bar0       = NULL;

        UWORD vid = dev->ReadConfigWord(PCI_VENDOR_ID);
        UWORD did = dev->ReadConfigWord(PCI_DEVICE_ID);

        /* Claim the device.  "Any driver must do this before using a
         * device" (expansion.library/pci_device/Lock).  A failed lock
         * means another driver already owns this controller. */
        if (!dev->Lock(PCI_LOCK_EXCLUSIVE)) {
            DLOG(IExec, "[nvme.device:pci] ctrl %lu (%04x:%04x): exclusive"
                        " lock refused — another driver owns it; skipping\n",
                 ctrl->ctrl_idx, vid, did);
            drop_candidate(devBase, ctrl);
            continue;
        }
        ctrl->pci_locked = TRUE;

        /* The controller is a bus master by definition; if the slot
         * cannot do that there is nothing to drive. */
        ULONG caps = dev->GetCapabilities();
        DLOG(IExec, "[nvme.device:pci] ctrl %lu (%04x:%04x): capabilities"
                    " 0x%08lx\n", ctrl->ctrl_idx, vid, did, caps);
        if (!(caps & PCI_CAP_BUSMASTER)) {
            DLOG(IExec, "[nvme.device:pci] ctrl %lu: slot reports no"
                        " bus-master capability; skipping\n", ctrl->ctrl_idx);
            drop_candidate(devBase, ctrl);
            continue;
        }

        /* Enable PCI Memory + Bus Master.  Keep the PCI 2.3 INTx-disable
         * bit SET for now: during the resident/boot phase our function
         * must not be able to drive a level-triggered INTx that no
         * harvester yet exists to service.  On a shared line — notably
         * the X1000's OpenPIC + SB600 i8259 cascade, which also carries
         * the RadeonHD GPU — an unclaimed level INTx makes exec re-enter
         * the interrupt chain forever and hard-freezes the boot.  The
         * bit is cleared in _manager_Open() once a unit task is up
         * (per-controller, see intx_enabled). */
        UWORD cmd = dev->ReadConfigWord(PCI_COMMAND);
        ctrl->pci_cmd_orig    = cmd;
        ctrl->pci_cmd_changed = TRUE;
        cmd |= PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
        cmd |= PCI_COMMAND_INT_DISABLE;
        dev->WriteConfigWord(PCI_COMMAND, cmd);

        /* AmigaOne PCI probe bug — same workaround virtioscsi.device
         * ships.  The AmigaOne's PCI enumeration does not understand
         * 64-bit BARs: it sizes the high dword as if it were an
         * independent 32-bit BAR (writes 0xFFFFFFFF, reads all-ones
         * back) and never assigns it, while the chosen address is
         * written to the LOW dword only.  Zero the leftover sizing
         * pattern so the device decodes at the address the OS assigned. */
        ULONG bar0_lo = dev->ReadConfigLong(PCI_BASE_ADDRESS_0);
        if ((bar0_lo & 0x7u) == 0x4u) {   /* memory BAR, 64-bit type */
            ULONG bar0_hi = dev->ReadConfigLong(PCI_BASE_ADDRESS_1);
            if (bar0_hi == 0xFFFFFFFFu) {
                DLOG(IExec, "[nvme.device:pci] ctrl %lu (%04x:%04x): BAR0"
                            " high dword is 0xFFFFFFFF (AmigaOne PCI probe"
                            " bug), zeroing\n",
                     ctrl->ctrl_idx, vid, did);
                dev->WriteConfigLong(PCI_BASE_ADDRESS_1, 0);
            }
        }

        ctrl->bar0 = dev->GetResourceRange(0);
        if (!ctrl->bar0) {
            DLOG(IExec, "[nvme.device:pci] ctrl %lu (%04x:%04x):"
                        " GetResourceRange(0) failed; skipping\n",
                 ctrl->ctrl_idx, vid, did);
            drop_candidate(devBase, ctrl);
            continue;
        }
        NVME_LEAK_INC(nvme_leak_resource);

        if (ctrl->bar0->Size != 0 && ctrl->bar0->Size < NVME_BAR0_MIN_SIZE) {
            DLOG(IExec, "[nvme.device:pci] ctrl %lu (%04x:%04x): BAR0 size"
                        " 0x%lx below NVMe minimum; skipping\n",
                 ctrl->ctrl_idx, vid, did, ctrl->bar0->Size);
            drop_candidate(devBase, ctrl);
            continue;
        }

        DLOG(IExec, "[nvme.device:pci] ctrl %lu: BAR0 Base=0x%08lx"
                    " Phys=0x%08lx Size=%lu\n",
             ctrl->ctrl_idx, ctrl->bar0->BaseAddress, ctrl->bar0->Physical,
             ctrl->bar0->Size);

        if (ctrl->bar0->BaseAddress != 0)
            ctrl->iobase = ctrl->bar0->BaseAddress;
        else
            ctrl->iobase = ctrl->bar0->Physical;

        NVMe_MMU_SetupBAR(IExec, ctrl->bar0);

        ULONG cap_lo = 0;
        if (!NVMe_MMIOProbe(IExec, ctrl->iobase, &cap_lo)) {
            DLOG(IExec, "[nvme.device:pci] ctrl %lu: MMIO probe failed on %s;"
                        " skipping\n",
                 ctrl->ctrl_idx, NVMe_PlatformName(devBase->platform));
            drop_candidate(devBase, ctrl);
            continue;
        }

        DLOG(IExec, "[nvme.device:pci] ctrl %lu: %04x:%04x iobase=0x%08lx"
                    " CAP_LO=0x%08lx\n",
             ctrl->ctrl_idx, vid, did, ctrl->iobase, cap_lo);

        devBase->num_controllers++;
    }

    if (devBase->num_controllers == 0) {
        DLOG(IExec, "[nvme.device:pci] No working NVMe controllers found"
                    " (platform: %s)\n",
             NVMe_PlatformName(devBase->platform));
        return FALSE;
    }

    DLOG(IExec, "[nvme.device:pci] %lu controller(s) enumerated on %s\n",
         devBase->num_controllers, NVMe_PlatformName(devBase->platform));
    return TRUE;
}

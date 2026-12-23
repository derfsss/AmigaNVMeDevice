/*
 * nvme_mmu.c — MMU attribute helpers for the NVMe BAR and, optionally,
 * for the device-shared rings.  See include/nvme_mmu.h.
 */

#include "nvme_mmu.h"
#include "nvme_dma.h"
#include "nvme_device.h"
#include "nvme_debug.h"

#include <exec/exec.h>
#include <exec/memory.h>
#include <expansion/pci.h>
#include <proto/exec.h>

/* Fetch the MMU interface off ExecBase.  Ref-counted; drop after use. */
static struct MMUIFace *get_immu(struct ExecIFace *IExec)
{
    struct ExecBase *SysBase = *(struct ExecBase **)4;
    return (struct MMUIFace *)
        IExec->GetInterface((struct Library *)SysBase, "mmu", 1, NULL);
}

void NVMe_MMU_SetupBAR(struct ExecIFace *IExec, struct PCIResourceRange *bar)
{
    /* No CPU mapping reported (iobase then falls back to the physical
     * address): there is no page here whose attributes are ours to set. */
    if (bar && bar->BaseAddress == 0)
        return;

    if (!bar || !(bar->Flags & PCI_RANGE_MEMORY))
        return;

    struct MMUIFace *IMMU = get_immu(IExec);
    if (!IMMU) {
        DLOG(IExec, "[nvme.device:mmu] MMU interface unavailable — BAR may be"
                    " unreliable on real hardware\n");
        return;
    }

    /* The MMU table is shared global state; serialise the read-modify-
     * write under Forbid/Permit, and enter supervisor state as the
     * SetMemoryAttrs autodoc requires. */
    IExec->Forbid();
    APTR ss = IExec->SuperState();

    ULONG existing = IMMU->GetMemoryAttrs((APTR)bar->BaseAddress, 0);
    ULONG newattrs = existing | MEMATTRF_CACHEINHIBIT | MEMATTRF_GUARDED;
    IMMU->SetMemoryAttrs((APTR)bar->BaseAddress, bar->Size, newattrs);
    ULONG after = IMMU->GetMemoryAttrs((APTR)bar->BaseAddress, 0);

    if (ss) IExec->UserState(ss);
    IExec->Permit();

    DPRINTF(IExec, "[nvme.device:mmu] BAR @ 0x%08lx size=0x%lx attrs"
                   " 0x%lx -> 0x%lx (asked 0x%lx, CI+G)\n",
            bar->BaseAddress, bar->Size, existing, after, newattrs);

    IExec->DropInterface((struct Interface *)IMMU);
}

void NVMe_MMU_TryCacheInhibit(struct NVMeBase *devBase, struct NVMeDmaBuf *b)
{
#ifdef NVME_RING_CI
    struct ExecIFace *IExec = devBase->IExec;

    /* Per-page PTE machines only — see nvme_mmu.h. */
    switch (devBase->platform) {
    case NVME_PLATFORM_PEGASOS2:
    case NVME_PLATFORM_X1000:
    case NVME_PLATFORM_AMIGAONE_XE:
        break;
    default:
        return;
    }

    struct MMUIFace *IMMU = get_immu(IExec);
    if (!IMMU) {
        DLOG(IExec, "[nvme.device:mmu] no MMU interface — rings stay"
                    " cacheable (flush path)\n");
        return;
    }

    /* No line may be dirty when the attribute flips, or a later
     * write-back would land on top of device-written data. */
    nvme_cache_flush(b->virt, b->size);

    IExec->Forbid();
    APTR ss = IExec->SuperState();
    ULONG existing = IMMU->GetMemoryAttrs(b->virt, 0);
    IMMU->SetMemoryAttrs(b->virt, b->size, existing | MEMATTRF_CACHEINHIBIT);
    ULONG after = IMMU->GetMemoryAttrs(b->virt, 0);
    if (ss) IExec->UserState(ss);
    IExec->Permit();

    if (after & MEMATTRF_CACHEINHIBIT) {
        b->cache_inhibited = TRUE;
        b->saved_attrs     = existing;
    }
    DPRINTF(IExec, "[nvme.device:mmu] ring @ %p size=%lu attrs 0x%lx -> 0x%lx"
                   " CI=%s\n", b->virt, b->size, existing, after,
            b->cache_inhibited ? "yes" : "NO (flush path)");

    IExec->DropInterface((struct Interface *)IMMU);
#else
    (void)devBase; (void)b;
#endif
}

void NVMe_MMU_RestoreAttrs(struct NVMeBase *devBase, struct NVMeDmaBuf *b)
{
#ifdef NVME_RING_CI
    if (!b->cache_inhibited)
        return;

    struct ExecIFace *IExec = devBase->IExec;
    struct MMUIFace  *IMMU  = get_immu(IExec);
    if (IMMU) {
        IExec->Forbid();
        APTR ss = IExec->SuperState();
        IMMU->SetMemoryAttrs(b->virt, b->size, b->saved_attrs);
        if (ss) IExec->UserState(ss);
        IExec->Permit();
        IExec->DropInterface((struct Interface *)IMMU);
    }
    b->cache_inhibited = FALSE;
#else
    (void)devBase; (void)b;
#endif
}

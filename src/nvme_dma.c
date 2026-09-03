/*
 * nvme_dma.c — allocation / pinning / release of device-shared buffers.
 *
 * See include/nvme_dma.h for the coherency model.  This file only owns
 * the lifecycle: one contiguous, locked, page-rounded MEMF_SHARED
 * allocation per buffer, pinned once with StartDMA, its physical
 * address captured from a one-entry GetDMAList, and (optionally) the
 * cache-inhibit attempt through nvme_mmu.c.
 */

#include "nvme_dma.h"
#include "nvme_device.h"
#include "nvme_mmu.h"

#include <exec/exec.h>
#include <exec/memory.h>
#include <string.h>

BOOL NVMe_DmaBufAlloc(struct NVMeBase *devBase, struct NVMeDmaBuf *b,
                      ULONG size, ULONG dma_flags, ULONG page_size,
                      BOOL want_ci)
{
    struct ExecIFace *IExec = devBase->IExec;

    memset(b, 0, sizeof(*b));

    ULONG rounded = (size + page_size - 1) & ~(page_size - 1);
    b->size      = rounded;
    b->dma_flags = dma_flags;

    /* AVT_Contiguous: a single physical run (the autodoc default is
     * FALSE, and the PRP maths below relies on it).  AVT_Lock: the
     * pages may never be paged out from under the controller (already
     * the MEMF_SHARED default, stated explicitly). */
    b->virt = IExec->AllocVecTags(rounded,
        AVT_Type,           MEMF_SHARED,
        AVT_Contiguous,     TRUE,
        AVT_Lock,           TRUE,
        AVT_Alignment,      page_size,
        AVT_ClearWithValue, 0,
        TAG_DONE);
    if (!b->virt) {
        DLOG(IExec, "[nvme.device:dma] AllocVecTags(%lu) failed\n", rounded);
        memset(b, 0, sizeof(*b));
        return FALSE;
    }
    NVME_LEAK_INC(nvme_leak_vec);

    /* Push the zero-fill out to RAM BEFORE pinning.  StartDMA's own
     * cache operation is an invalidate when the device will write the
     * buffer (dma_flags == 0): it would discard the clearing store's
     * dirty lines and leave whatever was in RAM — for a CQ ring that
     * means phase bits that are not zero and phantom completions on any
     * machine whose cache is real. */
    nvme_cache_flush(b->virt, rounded);

    ULONG entries = IExec->StartDMA(b->virt, rounded, dma_flags);
    if (entries == 0) {
        DLOG(IExec, "[nvme.device:dma] StartDMA refused %lu bytes\n", rounded);
        goto fail_vec;
    }
    NVME_LEAK_INC(nvme_leak_dma);
    b->pinned = TRUE;

    if (entries != 1) {
        /* AVT_Contiguous should make this impossible; refuse rather than
         * hand the controller a physically fragmented ring. */
        DLOG(IExec, "[nvme.device:dma] %lu-byte buffer is %lu physical"
                    " fragments — refusing\n", rounded, entries);
        goto fail_dma;
    }

    struct DMAEntry *dl = IExec->AllocSysObjectTags(ASOT_DMAENTRY,
        ASODMAE_NumEntries, 1, TAG_DONE);
    if (!dl)
        goto fail_dma;
    NVME_LEAK_INC(nvme_leak_dmaentry);

    IExec->GetDMAList(b->virt, rounded, dma_flags, dl);
    b->phys = (ULONG)dl[0].PhysicalAddress;
    ULONG run = (ULONG)dl[0].BlockLength;
    IExec->FreeSysObject(ASOT_DMAENTRY, dl);
    NVME_LEAK_DEC(nvme_leak_dmaentry);

    if (run < rounded || b->phys == 0) {
        DLOG(IExec, "[nvme.device:dma] physical run %lu < %lu bytes\n",
             run, rounded);
        goto fail_dma;
    }

    /* Nothing dirty can remain now; flush once more so the buffer starts
     * life with no lines at all before an optional attribute change. */
    nvme_cache_flush(b->virt, rounded);

    if (want_ci)
        NVMe_MMU_TryCacheInhibit(devBase, b);

    return TRUE;

fail_dma:
    IExec->EndDMA(b->virt, rounded, dma_flags);
    NVME_LEAK_DEC(nvme_leak_dma);
fail_vec:
    IExec->FreeVec(b->virt);
    NVME_LEAK_DEC(nvme_leak_vec);
    memset(b, 0, sizeof(*b));
    return FALSE;
}

void NVMe_DmaBufFree(struct NVMeBase *devBase, struct NVMeDmaBuf *b)
{
    struct ExecIFace *IExec = devBase->IExec;

    if (!b->virt)
        return;

    NVMe_MMU_RestoreAttrs(devBase, b);

    if (b->pinned) {
        IExec->EndDMA(b->virt, b->size, b->dma_flags);
        NVME_LEAK_DEC(nvme_leak_dma);
    }
    IExec->FreeVec(b->virt);
    NVME_LEAK_DEC(nvme_leak_vec);

    memset(b, 0, sizeof(*b));
}

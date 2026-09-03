#ifndef NVME_MMU_H
#define NVME_MMU_H

/*
 * nvme_mmu.h — MMU attribute helpers.
 *
 * Two jobs:
 *
 * 1. The PCI BAR.  PowerPC CPUs speculatively execute and reorder memory
 *    accesses.  For an MMIO region this can produce stale register
 *    reads, coalesced or deferred writes, and re-ordered reads of
 *    side-effectful registers (CSTS after CC).  Marking the BAR
 *    CACHE-INHIBITED and GUARDED makes MMIO behave the way a register
 *    programmer expects on every PPC platform.  The helper reads the
 *    existing attributes and ORs the two bits in, so platform-specific
 *    bits are preserved.  SetMemoryAttrs only changes an EXISTING
 *    mapping (autodoc); a BAR the HAL never mapped cannot be fixed
 *    here — the MMIO probe in platform_detect.c is the gate for that.
 *
 * 2. Device-shared RAM (optional, NVME_RING_CI).  The rings and
 *    metadata pages can be made cache-inhibited so no per-access flush
 *    is needed.  This is what pa6t_eth does for its descriptor rings on
 *    the X1000 and what Linux's dma_alloc_coherent gives on a
 *    non-coherent machine.  It is opt-in and gated three ways:
 *      - compile-time NVME_RING_CI (Makefile RING_CI=1), default off;
 *      - hash-MMU platforms only (Pegasos2, X1000, AmigaOne): those have
 *        per-page PTEs.  The Book-E machines (Sam440/460, X5000, A1222)
 *        manage TLB slots directly and a single-page attribute flip may
 *        silently not take, or worse, so they always use the flush path;
 *      - a GetMemoryAttrs readback must show the CI bit before the
 *        buffer's flush helpers are disabled.
 *    The original attributes are saved and restored before FreeVec so
 *    a recycled page does not stay uncached for its next owner.
 *
 * Every IMMU call is bracketed by SuperState()/UserState() — the
 * SetMemoryAttrs autodoc requires supervisor mode.
 */

#include <exec/types.h>
#include <proto/exec.h>

struct NVMeBase;
struct NVMeDmaBuf;
struct PCIResourceRange;

/* Apply MEMATTRF_CACHEINHIBIT | MEMATTRF_GUARDED to a PCI memory BAR.
 * No-op for I/O-port BARs.  Safe to call with a NULL range. */
void NVMe_MMU_SetupBAR(struct ExecIFace *IExec, struct PCIResourceRange *bar);

/* Try to mark a page-rounded device-shared buffer cache-inhibited.
 * Sets b->cache_inhibited only when the readback confirms it. */
void NVMe_MMU_TryCacheInhibit(struct NVMeBase *devBase, struct NVMeDmaBuf *b);

/* Undo TryCacheInhibit (no-op unless it succeeded). */
void NVMe_MMU_RestoreAttrs(struct NVMeBase *devBase, struct NVMeDmaBuf *b);

#endif /* NVME_MMU_H */

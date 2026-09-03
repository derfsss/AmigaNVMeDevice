#ifndef NVME_DMA_H
#define NVME_DMA_H

/*
 * nvme_dma.h — device-shared memory: allocation, pinning, and cache
 * maintenance for every buffer the controller reads or writes on its
 * own (admin + I/O rings, PRP list pages, DSM range pages, the
 * Identify/SMART scratch page, and the per-slot bounce buffers).
 *
 * What the OS actually provides (AmigaOS 4.1 SDK, exec.library/StartDMA
 * autodoc, cross-checked against the ExecSG kernel):
 *
 *   - StartDMA pins the pages and performs ONE data-cache operation at
 *     call time (a flush for DMA_ReadFromRAM, an invalidate otherwise).
 *     EndDMA performs one more and unpins.  Between the two calls the
 *     pages remain ordinary cacheable RAM; nothing keeps them coherent
 *     with a bus master.  A buffer that stays pinned for the life of
 *     the unit is therefore NOT "hence cache-inhibited" — earlier
 *     revisions of this driver assumed it was.
 *   - AVT_Contiguous is the only thing that guarantees a single physical
 *     run; it defaults to FALSE.
 *
 * On machines whose bus snoops DMA (X5000, X1000, Pegasos2) hardware
 * hides all of this.  On the non-coherent PowerPC 44x cores (Sam440ep,
 * Sam460ex) the CPU polls a stale cache line instead of the CQE the
 * controller wrote, and the controller reads stale RAM instead of the
 * SQE the CPU wrote.
 *
 * Two rules make every shared buffer correct without any privileged
 * instruction:
 *
 *   1. After the CPU writes data the device will read, FLUSH the range
 *      before ringing the doorbell (SQE, PRP list, DSM ranges, the
 *      bounce buffer on a write, the Identify page after memset).
 *   2. Before the CPU reads data the device wrote, FLUSH the range.
 *      `dcbf` writes back a dirty line and invalidates it; on a clean
 *      line it is a pure invalidate, which is exactly what a device-
 *      written buffer needs — and its lines are never dirty, because
 *      rule 1 flushed every CPU write.
 *
 * The primitive is an inline `dcbf` loop at 32-byte stride plus `sync`.
 * 32 bytes covers every data-cache line size in the fleet (32 B on
 * 750/74xx/44x, 64 B on e5500/PA6T — a 64-byte line is simply hit
 * twice).  The cost is proportional to the range: one or two
 * instructions per SQE or CQE.  exec's CacheClearE is deliberately not
 * used on the hot path — its autodoc allows the implementation to clear
 * the ENTIRE cache regardless of the length given.
 *
 * Optionally (NVME_RING_CI build flag, hash-MMU platforms only) a ring
 * is additionally marked cache-inhibited through IMMU->SetMemoryAttrs;
 * when the attribute readback confirms it, the flush helpers become
 * no-ops for that buffer.  See nvme_mmu.c for why this is opt-in.
 */

#include <exec/types.h>

struct NVMeBase;

struct NVMeDmaBuf {
    APTR   virt;             /* page-aligned CPU address, NULL = unallocated */
    ULONG  phys;             /* device address of the single physical run */
    ULONG  size;             /* bytes allocated (rounded up to page_size) */
    ULONG  dma_flags;        /* flags given to StartDMA; EndDMA needs them */
    BOOL   pinned;           /* StartDMA succeeded */
    BOOL   cache_inhibited;  /* IMMU readback confirmed CI: flushes are no-ops */
    ULONG  saved_attrs;      /* MMU attrs before CI was set; restored on free */
};

/* Flush (write back + invalidate) a cacheable range.  User-mode safe on
 * every PowerPC in the fleet; a no-op under QEMU and on CI pages. */
static inline void nvme_cache_flush(const void *addr, ULONG len)
{
    ULONG start = (ULONG)addr & ~31UL;
    ULONG end   = ((ULONG)addr + len + 31UL) & ~31UL;
    for (ULONG p = start; p < end; p += 32)
        __asm__ volatile ("dcbf 0, %0" : : "r"(p) : "memory");
    __asm__ volatile ("sync" : : : "memory");
}

/* Per-buffer wrapper: skips the loop once the buffer is known to be CI. */
static inline void NVMe_DmaFlush(const struct NVMeDmaBuf *b, ULONG off, ULONG len)
{
    if (!b->cache_inhibited)
        nvme_cache_flush((const UBYTE *)b->virt + off, len);
}

/*
 * Allocate, pin, and optionally cache-inhibit a device-shared buffer.
 *
 *   size       - bytes wanted; rounded up to page_size so an attribute
 *                change can never spill onto a neighbouring allocation.
 *   dma_flags  - DMA_ReadFromRAM when the device only reads the buffer,
 *                0 when it writes it.  Rings the device writes (CQs) and
 *                buffers used in both directions (bounce) use 0.
 *   want_ci    - ask for the IMMU cache-inhibit optimisation.  Honoured
 *                only when NVME_RING_CI is built in AND the platform is
 *                a hash-MMU machine AND the attribute readback confirms
 *                it; otherwise the buffer stays cacheable and the flush
 *                helpers do the work.
 *
 * Fails (FALSE, *b zeroed) if the allocation is not a single physical
 * run, so callers can rely on `phys + k*page_size` addressing.
 */
BOOL NVMe_DmaBufAlloc(struct NVMeBase *devBase, struct NVMeDmaBuf *b,
                      ULONG size, ULONG dma_flags, ULONG page_size,
                      BOOL want_ci);

/* Reverse of alloc: restore the MMU attributes, EndDMA, FreeVec.  Safe
 * to call on a zeroed or already-freed struct. */
void NVMe_DmaBufFree(struct NVMeBase *devBase, struct NVMeDmaBuf *b);

#endif /* NVME_DMA_H */

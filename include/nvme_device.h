#ifndef NVME_DEVICE_H
#define NVME_DEVICE_H

#include <devices/scsidisk.h>
#include <devices/timer.h>
#include <devices/trackdisk.h>
#include <exec/devices.h>
#include <exec/interrupts.h>
#include <exec/io.h>
#include <exec/memory.h>
#include <exec/ports.h>
#include <exec/semaphores.h>
#include <exec/libraries.h>
#include <exec/types.h>

#include <proto/exec.h>

#include <expansion/pci.h>
#include <interfaces/expansion.h>
#include <interfaces/utility.h>
#include <utility/utility.h>

#include "version.h"
#include "nvme.h"
#include "nvme_debug.h"
#include "nvme_dma.h"
#include "nvme_leak.h"
#include "nvme_platform.h"
#include "nvme_stats.h"

/* ------------------------------------------------------------------ */
/* Inflight I/O slot — one per in-flight NVMe I/O command              */
/* ------------------------------------------------------------------ */

struct NVMeInflight {
    struct IOStdReq *ioreq;         /* waiting IORequest, NULL = slot free */
    UWORD            cmd_id;        /* NVMe command ID assigned to this slot */
    BOOL             is_write;      /* TRUE = write (for bounce copy-back) */

    /* A command that exceeded NVME_IO_TIMEOUT_SECS has had an Admin
     * Abort issued for it, but the controller still owns it: neither the
     * IORequest nor its DMA pin is released until the CQE arrives or the
     * controller has been reset (NVMeIO_Watchdog). */
    BOOL             abort_sent;
    uint64           abort_ticks;

    /* Direct-DMA path state.  `dma_list` points at the slot's
     * pre-allocated DMAEntry pool (NVMeUnit.dma_entry_pool[slot]) once
     * GetDMAList has populated it — never to a per-I/O allocation.
     * EndDMA in Harvest uses `dma_buf`, `dma_size`, and `dma_flags`. */
    APTR             dma_buf;       /* virtual address of user buffer */
    ULONG            dma_phys;      /* physical address from StartDMA */
    ULONG            dma_size;
    struct DMAEntry *dma_list;      /* alias of dma_entry_pool[slot] */
    ULONG            dma_entries;
    ULONG            dma_flags;     /* DMA direction flags for EndDMA */

    /* Bounce-path state — `use_bounce` gates the copy-back in Harvest. */
    BOOL             use_bounce;
    APTR             user_buf;      /* caller's buffer for this command */
    ULONG            length;        /* bytes this command transfers */

    /* TRUE: a caller inside the unit task waits for this slot itself.
     * Harvest then leaves the IORequest alone and stores the translated
     * status in `result`, valid until the task submits again. */
    BOOL             sync;
    LONG             result;

    /* For latency tracking — time-base snapshot taken at Submit time,
     * consumed at Harvest. */
    uint32           submit_ticks_hi;
    uint32           submit_ticks_lo;
};

/* Forward decls — NVMeBase/NVMeUnit/NVMeController form a mutually
 * referential cluster; each struct carries a back-pointer to the ones
 * that logically contain it. */
struct NVMeBase;
struct NVMeController;

/* ------------------------------------------------------------------ */
/* NVMeUnit — one per NVMe namespace (AmigaOS device unit)             */
/*                                                                      */
/* Allocated MEMF_SHARED: it is read by the ISR, by the unit task, and  */
/* by every task that calls BeginIO.                                    */
/* ------------------------------------------------------------------ */

struct NVMeUnit {
    struct Unit      unit_Base;
    ULONG            unit_num;      /* 0-based FLAT AmigaOS unit number */
    ULONG            nsid;          /* NVMe namespace ID (1-based) */
    ULONG            open_count;

    /* Geometry (populated from Identify Namespace) */
    ULONG            block_size;    /* bytes per LBA */
    uint64           total_blocks;  /* total LBAs */
    ULONG            block_shift;   /* log2(block_size) */

    /* Per-unit I/O queues (queue ID = local_idx + 1 within controller).
     * Device-shared memory: see nvme_dma.h for the coherency rules. */
    struct NVMeDmaBuf io_sq;        /* controller reads (DMA_ReadFromRAM) */
    struct NVMeDmaBuf io_cq;        /* controller writes (flags 0) */
    UWORD            io_sq_tail;    /* next slot to write */
    UWORD            io_sq_rung;    /* tail value last written to the doorbell */
    UWORD            io_cq_head;    /* next slot to read */
    UBYTE            io_cq_phase;   /* expected phase bit */
    UWORD            queue_depth;   /* number of entries (NVME_IO_QUEUE_DEPTH) */
    UWORD            queue_id;      /* NVMe queue ID (1..NVME_MAX_UNITS_PER_CTRL) */

    /* Single-word snapshot of (phase << 16 | head) for the ISR.  Head and
     * phase are two fields updated one after the other by Harvest; an
     * ISR that read them torn could judge a pending CQE "not ours" on a
     * level-triggered line, which is the unclaimed-interrupt storm.  One
     * aligned 32-bit store is atomic, so the ISR reads only this. */
    volatile ULONG   io_cq_isr_pos;

    /* The controller-reset generation these queues were created in.  When
     * it differs from ctrl->reset_epoch the queues no longer exist on the
     * controller; only the unit task rebuilds them (NVMeIO_Watchdog). */
    ULONG            epoch;
    uint64           last_check;     /* time base of the last watchdog look */

    /* Unit task, started at the first open and never stopped: it is what
     * guarantees that memory the controller may write to stays ours. */
    struct Task     *volatile task;
    struct MsgPort  *io_port;
    ULONG            io_port_mask;
    ULONG            io_signal_mask; /* ISR signals this bit to wake task */
    struct Task     *io_wait_task;   /* = task once started; ISR checks this */
    char             task_name[32];  /* CreateTask keeps the pointer; must outlive Start */

    /* timer.device, opened by the unit task.  One TR_ADDREQUEST is ever
     * outstanding (timer_pending); it serves as the polling-mode CQ tick
     * when no IRQ is installed and as the deadline for every bounded
     * wait.  timer_ok FALSE (OpenDevice failed) selects the legacy
     * yield-poll instead. */
    struct MsgPort     *timer_port;
    struct TimeRequest *timer_req;
    ULONG               timer_mask;
    BOOL                timer_pending;
    BOOL             tick_harvest;    /* harvest although the ISR has not masked */
    BOOL                timer_ok;

    /* I/O pipeline (NVME_MAX_INFLIGHT inflight slots) */
    struct NVMeInflight inflight[NVME_MAX_INFLIGHT];

    /* Pre-allocated bounce buffers (one per inflight slot, NVME_BOUNCE_SIZE
     * each).  Cacheable: the write side flushes after CopyMem-in, the
     * read side flushes before CopyMem-out (nvme_dma.h rules 1 and 2). */
    struct NVMeDmaBuf bounce[NVME_MAX_INFLIGHT];

    /* Pre-allocated PRP list pages (one per inflight slot, one page each). */
    struct NVMeDmaBuf prp_list[NVME_MAX_INFLIGHT];

    /* Pre-allocated DMAEntry pool, one array per inflight slot.  The
     * direct-DMA path in NVMeIO_Submit reuses these instead of issuing
     * AllocSysObjectTags(ASOT_DMAENTRY) / FreeSysObject per I/O.
     *
     * Capacity is sized in UnitTask_Start to cover the worst-case
     * number of physical fragments a single NVMe command can span,
     * which is max_transfer_bytes / page_size + 1 (the +1 covers
     * unaligned starts).  Any I/O whose StartDMA reports more entries
     * than the pool can hold falls back to a per-I/O AllocSysObject as
     * a safety net. */
    struct DMAEntry *dma_entry_pool[NVME_MAX_INFLIGHT];
    ULONG            dma_entry_pool_capacity; /* entries per slot */

    /* Per-unit DSM (Dataset Management / TRIM) range descriptor page.
     * Holds up to NVME_DSM_MAX_RANGES 16-byte descriptors; the SCSI
     * UNMAP handler fills it on demand and issues one DSM command per
     * UNMAP request.  Only one DSM can be in flight at a time per unit
     * (the unit task is single-threaded against this buffer). */
    struct NVMeDmaBuf dsm;

    /* Held TD_ADDCHANGEINT / TD_REMOVE requests, linked through their
     * message nodes; any number of clients.  Changed under Forbid. */
    struct MinList   held;

#ifdef DEBUG
    volatile BOOL    fault_lose;     /* NSCMD_NVME_TESTFAULT: drop one CQE */
    volatile BOOL    fault_disable;  /* same: clear CC.EN after the next doorbell */
#endif

    /* Per-unit live statistics — updated in the hot paths. */
    struct NVMeUnitStats stats;

    BOOL             announced;      /* mounter AnnounceDevice succeeded */

    /* Back-pointers.  `ctrl` is the fast way to reach admin queues,
     * BAR0, and IRQ state; `dev_base` is kept for codepaths that need
     * the driver library base (mounter.library handle, utility, etc.). */
    struct NVMeController *ctrl;
    struct NVMeBase       *dev_base;
};

/* ------------------------------------------------------------------ */
/* NVMeController — per-physical-controller state                      */
/*                                                                      */
/* One PCI NVMe controller.  Holds its own BAR0, admin queues, IRQ     */
/* vector, and up to NVME_MAX_UNITS_PER_CTRL namespace units.  A       */
/* typical system has exactly one of these; the array on NVMeBase      */
/* supports configurations with multiple controllers (RAID, ZFS L2ARC, */
/* etc.) without re-plumbing the I/O paths.                            */
/* ------------------------------------------------------------------ */

struct NVMeController {
    /* PCI identity */
    struct PCIDevice        *pciDevice;
    struct PCIResourceRange *bar0;          /* NVMe register region */
    ULONG                    iobase;        /* CPU-mapped MMIO base */
    BOOL                     pci_locked;    /* Lock(PCI_LOCK_EXCLUSIVE) held */
    UWORD                    pci_cmd_orig;  /* PCI_COMMAND as found, for a rejected candidate */
    BOOL                     pci_cmd_changed;

    /* Admin-command serialisation. */
    struct SignalSemaphore   io_lock;

    /* CAP-derived parameters. */
    ULONG                    cap_mqes;      /* max queue entries */
    ULONG                    cap_dstrd;     /* doorbell stride exponent */
    ULONG                    page_size;     /* host page size */
    ULONG                    max_transfer_bytes;  /* MDTS-derived cap */
    UWORD                    io_queue_depth; /* min(NVME_IO_QUEUE_DEPTH, MQES+1) */
    ULONG                    mpsmin;        /* CAP.MPSMIN, programmed into CC.MPS */
    uint64                   ready_ticks;   /* CSTS.RDY wait budget, from CAP.TO */
    ULONG                    io_queues_avail; /* I/O queue pairs granted by Set Features 0x07 */

    /* Admin SQ/CQ pair (one per controller). */
    struct NVMeDmaBuf        admin_sq;      /* controller reads */
    struct NVMeDmaBuf        admin_cq;      /* controller writes */
    UWORD                    admin_sq_tail;
    UWORD                    admin_cq_head;
    UBYTE                    admin_cq_phase;
    UWORD                    next_cmd_id;
    volatile ULONG           admin_cq_isr_pos;  /* (phase << 16 | head) for the ISR */
    /* Vector state, see nvme_irq.h. */
    volatile BOOL    irq_masked;
    BOOL             irq_unmask_due;  /* unmask when the last holder is done */
    ULONG            irq_holds;
    volatile BOOL            admin_dead;    /* an admin command timed out: issue no more
                                             * until its CQE turns up or a reset */

    /* Recovery (NVMe_ResetController), changed under io_lock. */
    volatile ULONG           reset_epoch;   /* +1 per reset; see NVMeUnit.epoch */
    volatile BOOL            dead;          /* given up: every transfer fails */
    volatile BOOL            dma_running;   /* neither CC.EN=0 nor bus-master-off took:
                                             * the controller may still write memory */
    ULONG                    resets_in_row; /* since the last good completion */

    /* Shared 4 KiB Identify / Get Log Page scratch buffer. */
    struct NVMeDmaBuf        identify;

    /* Units belonging to this controller, local indexing. */
    struct NVMeUnit         *units[NVME_MAX_UNITS_PER_CTRL];
    ULONG                    num_units;

    /* Interrupt state.  The server is installed at the first Open of a
     * unit on this controller (not at resident init) so the boot phase
     * never enables a shared interrupt chain before every other driver
     * on it has initialised. */
    struct Interrupt         irq_handler;
    BOOL                     irq_attempted; /* InstallNVMeInterrupt ran once */
    BOOL                     irq_installed;
    ULONG                    irq_vector;
    BOOL                     polling_mode;
    BOOL                     intx_enabled;  /* PCI INTx-disable cleared (deferred to first Open) */

    /* Identify-derived static info (captured in NVMe_IdentifyController).
     * Kept as fixed-length strings so the stats snapshot can copy them
     * out without re-running Identify. */
    char                     model[41];     /* MN, NUL-padded  */
    char                     serial[21];    /* SN, NUL-padded  */
    char                     fw_rev[9];     /* FR, NUL-padded  */

    /* Optional NVM Command Support (ONCS) and Volatile Write Cache (VWC)
     * bits from Identify Controller (bytes 520-521 and 525).  Used by
     * the SCSI translation layer to reject UNMAP (TRIM) on controllers
     * that don't support Dataset Management, and to report/toggle the
     * write-cache state through SCSI Mode Page 0x08.  `vwc_enabled`
     * tracks the most recent Set Features value we issued; it starts
     * TRUE because NVMe defaults a present VWC to enabled on reset. */
    BOOL                     onc_dsm;          /* ONCS bit 2 — DSM supported */
    BOOL                     vwc_present;      /* VWC byte 525 bit 0 */
    BOOL                     vwc_enabled;      /* last-known VWC state */

#ifdef ENABLE_SMART
    /* SMART / Health Information Log cache.  Populated lazily on the
     * first NSCMD_NVME_GETSTATS after NVME_SMART_REFRESH_SECS elapse. */
    struct NVMeSMARTCache    smart_cache;
#endif

    /* Identity / location. */
    ULONG                    ctrl_idx;      /* index within NVMeBase.controllers[] */
    struct NVMeBase         *dev_base;      /* back-pointer */
};

/* ------------------------------------------------------------------ */
/* NVMeBase — the device library base                                  */
/* ------------------------------------------------------------------ */

struct NVMeBase {
    struct Device            dev_Base;
    struct ExecIFace        *IExec;
    struct Library          *ExpansionBase;
    struct PCIIFace         *IPCI;
    struct Library          *UtilityBase;
    struct UtilityIFace     *IUtility;
    BPTR                     dev_SegList;

    /* Serialises Open and Close: starting a unit task Waits. */
    struct SignalSemaphore   open_lock;

    /* Per-physical-controller state. */
    struct NVMeController    controllers[NVME_MAX_CONTROLLERS];
    ULONG                    num_controllers;

    /* Flat unit table — unit_num is the index.  Allows Open/BeginIO
     * to resolve a unit without knowing which controller owns it.
     * Each pointer also appears in exactly one ctrl->units[] slot. */
    struct NVMeUnit         *global_units[NVME_MAX_GLOBAL_UNITS];
    ULONG                    num_global_units;

    /* Host platform identification (shared by all controllers). */
    NVMePlatform             platform;

    /* exec reset callback: CC.SHN normal shutdown on ColdReboot so the
     * SSD commits its volatile write cache and does not count an
     * unsafe shutdown. */
    struct Interrupt         reset_cb;
    BOOL                     reset_cb_installed;
};

/* ------------------------------------------------------------------ */
/* Function prototypes for device manager interface                    */
/* ------------------------------------------------------------------ */

/* mount.c: the second Resident, which announces the units to
 * mounter.library once that exists. */
extern struct NVMeBase *nvme_mount_base;
APTR NVMe_MountInit(APTR dummy, BPTR seglist, struct ExecBase *sysbase);
void NVMe_AnnounceAtInit(struct ExecIFace *IExec, struct NVMeBase *devBase);

struct Library      *_manager_Init(struct Library *library, BPTR seglist, struct Interface *exec);
LONG                 _manager_Open(struct DeviceManagerInterface *Self, struct IOStdReq *ioreq,
                                   ULONG unitNum, ULONG flags);
BPTR                 _manager_Expunge(struct DeviceManagerInterface *Self);
BPTR                 _manager_Close(struct DeviceManagerInterface *Self, struct IOStdReq *ioreq);
void                 _manager_BeginIO(struct DeviceManagerInterface *Self, struct IOStdReq *ioreq);
LONG                 _manager_AbortIO(struct DeviceManagerInterface *Self, struct IOStdReq *ioreq);
/* Reply every held change-notification request (BeginIO.c). */
void                 NVMe_ReleaseHeld(struct NVMeBase *devBase, struct NVMeUnit *unit);
ULONG                _manager_Obtain(struct DeviceManagerInterface *Self);
ULONG                _manager_Release(struct DeviceManagerInterface *Self);

/* ------------------------------------------------------------------ */
/* NVMe register access — cache-inhibited memory-mapped BAR0           */
/*                                                                      */
/* NVMe registers live in a memory BAR that any working PCIe bridge    */
/* maps into the CPU address space.  The bridge does NOT byte-swap the */
/* register data — NVMe registers are defined by the spec as little-   */
/* endian, so on PowerPC (big-endian) we swap in software via the      */
/* byte-reversed load/store instructions:                              */
/*     lwbrx rT, 0, rA   — load word byte-reversed (LE load)           */
/*     stwbrx rS, 0, rA  — store word byte-reversed (LE store)         */
/*                                                                      */
/* Ordering: the barrier goes BEFORE the store.  What has to be         */
/* ordered is the earlier SQE / PRP-list / bounce store relative to the */
/* doorbell write; PowerPC does not order stores to different addresses */
/* without a barrier, so a `sync` ahead of every MMIO store is the      */
/* Linux out_le32 idiom.  Stores to a guarded, cache-inhibited BAR are  */
/* then performed in program order among themselves.                    */
/*                                                                      */
/* Loads: `lwbrx; twi 0,r,0; isync` (Linux in_le32) makes the value    */
/* architecturally available before any later instruction can be       */
/* issued, so a CSTS poll cannot be satisfied by a stale speculative    */
/* load.                                                                */
/*                                                                      */
/* DMA buffers (SQE/CQE and PRP data in RAM) are NOT routed through    */
/* the bridge's endian swap — they travel as raw bytes.  The CPU must  */
/* therefore write SQEs in LE form (see dma_w32/dma_r32 helpers in     */
/* nvme_admin.c / nvme_io.c) and keep them cache-coherent (nvme_dma.h). */
/* ------------------------------------------------------------------ */

/* Read a 32-bit little-endian register via lwbrx. */
static inline ULONG nvme_r32(ULONG addr)
{
    ULONG val;
    __asm__ volatile ("lwbrx %0, 0, %1\n\ttwi 0, %0, 0\n\tisync"
                      : "=r"(val) : "r"(addr) : "memory");
    return val;
}

/* Write a 32-bit little-endian register: sync, then stwbrx. */
static inline void nvme_w32(ULONG addr, ULONG val)
{
    __asm__ volatile ("sync\n\tstwbrx %0, 0, %1"
                      : : "r"(val), "r"(addr) : "memory");
}

#define NVME_R32(base, dev, off)     nvme_r32((base) + (off))
#define NVME_W32(base, dev, off, v)  nvme_w32((base) + (off), (v))
#define NVME_W32_DB(pciDev, base, off, v) \
    nvme_w32((base) + (off), (v))

/* A completion entry is read in two steps (phase, then the rest, then the
 * data it announces); loads are not ordered without a barrier.  `sync`
 * rather than lwsync, which the e500v2 (A1222) does not implement. */
static inline void nvme_rmb(void)
{
    __asm__ volatile ("sync" : : : "memory");
}

/* A CQ position the ISR never matches: the ring is being rebuilt. */
#define NVME_ISR_POS_NONE  0xFFFFFFFFu

/* Deadline helper: ticks for `secs` seconds of the time base. */
static inline uint64 nvme_secs_to_ticks(ULONG secs)
{
    return (uint64)nvme_eclock_freq() * (uint64)secs;
}

#endif /* NVME_DEVICE_H */

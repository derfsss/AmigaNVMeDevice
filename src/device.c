/*
 * device.c — Resident tag, manager interface vector, and exec entry stub.
 *
 * The Resident struct is scanned by exec at boot.  RTF_AUTOINIT tells
 * exec to follow CLT_InitFunc (== _manager_Init) and treat the library
 * as ready to use after that returns non-NULL.  RTF_COLDSTART + priority
 * 0 matches the system disk drivers (e.g. disk.device), which lets diskboot.kmod
 * consider nvme.device as a boot-drive candidate.
 *
 * The _manager_Vectors table is the v1 "__device" interface: Obtain /
 * Release / [reserved] / [reserved] / Open / Close / Expunge /
 * [reserved] / BeginIO / AbortIO.  Entries we do not implement stay
 * NULL; the table is terminated with (APTR)-1.
 *
 * As in the shipping disk drivers, the Resident and its tables are in
 * writable .data, and there is a 68k jump table: without one a 68k
 * filesystem's jsr -30(a6) (BeginIO) goes through an entry nobody filled.
 *
 * _start exists only so the binary can survive being double-clicked —
 * it prints a line and fails rather than jumping into random driver code.
 */

#include "version.h"
#include "nvme_device.h"
#include <exec/emulation.h>
#include <exec/exectags.h>
#include <exec/interfaces.h>
#include <exec/resident.h>

/* Obtain/Release refcount management for the device interface */
ULONG _manager_Obtain(struct DeviceManagerInterface *Self)
{
    Self->Data.RefCount++;
    return Self->Data.RefCount;
}

ULONG _manager_Release(struct DeviceManagerInterface *Self)
{
    Self->Data.RefCount--;
    return Self->Data.RefCount;
}

/* Interface vector table */
static APTR _manager_Vectors[] = {
    (APTR)_manager_Obtain,
    (APTR)_manager_Release,
    (APTR)NULL,
    (APTR)NULL,
    (APTR)_manager_Open,
    (APTR)_manager_Close,
    (APTR)_manager_Expunge,
    (APTR)NULL,
    (APTR)_manager_BeginIO,
    (APTR)_manager_AbortIO,
    (APTR)-1
};

static struct TagItem _manager_Tags[] = {
    {MIT_Name,        (ULONG)"__device"},
    {MIT_VectorTable, (ULONG)_manager_Vectors},
    {MIT_Version,     1},
    {TAG_END,         0}
};

APTR devInterfaces[] = {(APTR)_manager_Tags, (APTR)NULL};

static const char verstag[] __attribute__((used)) = "\0$VER: " DEVVERSIONSTRING;

extern struct Library *_manager_Init(struct Library *library, BPTR seglist, struct Interface *exec);

/*
 * The 68k jump table, offsets -6 .. -36 (exec/MakeFunctions; -1 ends it).
 *
 * A 68k caller arrives with its arguments in 68k registers, so an entry
 * cannot be the native function itself: up to v1.71 it was, and a
 * jsr -30(a6) crashed inside _manager_BeginIO.  Each entry is a
 * struct EmuTrap, which makes the emulator call a native function with
 * the 68k register array; that function takes the arguments out and calls
 * the interface.  Same as SDK/Documentation/Tools/FDTrans/devStdVec.c and
 * the shipping disk drivers.  tests/m68k_nvme.c exercises all of it.
 */
static struct DeviceManagerInterface *stub_iface(ULONG *regs)
{
    struct Library *base = (struct Library *)regs[REG68K_A6 / 4];
    struct ExtendedLibrary *ext =
        (struct ExtendedLibrary *)((ULONG)base + base->lib_PosSize);

    return ext->IDevice ? ext->IDevice
                        : (struct DeviceManagerInterface *)ext->ILibrary;
}

static ULONG stub_Open(ULONG *regs)
{
    return (ULONG)_manager_Open(stub_iface(regs),
                                (struct IOStdReq *)regs[REG68K_A1 / 4],
                                regs[REG68K_D0 / 4], regs[REG68K_D1 / 4]);
}

static ULONG stub_Close(ULONG *regs)
{
    return (ULONG)_manager_Close(stub_iface(regs),
                                 (struct IOStdReq *)regs[REG68K_A1 / 4]);
}

/* 68k code has no business unloading a native driver. */
static ULONG stub_Null(ULONG *regs)
{
    (void)regs;
    return 0;
}

static ULONG stub_BeginIO(ULONG *regs)
{
    _manager_BeginIO(stub_iface(regs), (struct IOStdReq *)regs[REG68K_A1 / 4]);
    return 0;
}

static ULONG stub_AbortIO(ULONG *regs)
{
    return (ULONG)_manager_AbortIO(stub_iface(regs),
                                   (struct IOStdReq *)regs[REG68K_A1 / 4]);
}

static struct EmuTrap trap_Open    = {TRAPINST, TRAPTYPE, stub_Open};
static struct EmuTrap trap_Close   = {TRAPINST, TRAPTYPE, stub_Close};
static struct EmuTrap trap_Null    = {TRAPINST, TRAPTYPE, stub_Null};
static struct EmuTrap trap_BeginIO = {TRAPINST, TRAPTYPE, stub_BeginIO};
static struct EmuTrap trap_AbortIO = {TRAPINST, TRAPTYPE, stub_AbortIO};

static APTR dev_vectors_68k[] = {
    (APTR)&trap_Open,     /* -6  */
    (APTR)&trap_Close,    /* -12 */
    (APTR)&trap_Null,     /* -18 Expunge */
    (APTR)&trap_Null,     /* -24 reserved */
    (APTR)&trap_BeginIO,  /* -30 */
    (APTR)&trap_AbortIO,  /* -36 */
    (APTR)-1
};

static struct TagItem dev_init_tags[] = {
    {CLT_DataSize,     sizeof(struct NVMeBase)},
    {CLT_Interfaces,   (ULONG)devInterfaces},
    {CLT_InitFunc,     (ULONG)_manager_Init},
    {CLT_Vector68K,    (ULONG)dev_vectors_68k},
    {CLT_NoLegacyIFace, FALSE},
    {TAG_END,          0}
};

/* After mounter.library (-45) and the modules that start with it (-46),
 * before the USB stack (-48), the boot menu (-50) and strap (-60). */
#define NVME_MOUNT_PRI  (-47)

/* Both Residents in one object, the device first: a loader that takes
 * the first Resident of a file (DEVS:nvme.device opened after the boot)
 * must find the device.  As two separate statics the compiler put the
 * mount Resident first, and the device was never initialised. */
static struct {
    struct Resident dev;
    struct Resident mount;
} nvme_res __attribute__((used, aligned(4))) = {
  {
    RTC_MATCHWORD,
    (struct Resident *)&nvme_res.dev,
    (struct Resident *)(&nvme_res.dev + 1),
    RTF_NATIVE | RTF_COLDSTART | RTF_AUTOINIT,
    DEVVER,
    NT_DEVICE,
    /* Resident priority 0 matches the system disk drivers (e.g.
     * disk.device): it lets diskboot.kmod evaluate us as a boot-drive
     * candidate.  mounter.library comes up later (priority -45 in
     * Kickstart 54.57); the Resident below waits for it. */
    0,
    DEVNAME,
    DEVVERSIONSTRING,
    (APTR)dev_init_tags
  },
  /* The second Resident: runs NVMe_MountInit (mount.c) once
   * mounter.library exists and before the boot menu and strap pick a
   * boot volume (priorities -50 and below).  Not a library: rt_Init is a
   * plain function and nothing is added to a system list. */
  {
    RTC_MATCHWORD,
    (struct Resident *)&nvme_res.mount,
    (struct Resident *)(&nvme_res.mount + 1),
    RTF_NATIVE | RTF_COLDSTART,
    DEVVER,
    NT_UNKNOWN,
    NVME_MOUNT_PRI,
    DEVNAME " mount",
    DEVVERSIONSTRING,
    (APTR)NVMe_MountInit
  }
};

/* Prevent execution as a shell command */
int _start(char *argstring, int arglen, struct ExecBase *sysbase)
{
    (void)argstring; (void)arglen;
    struct ExecIFace *IExec = (struct ExecIFace *)sysbase->MainInterface;
    IExec->DebugPrintF("%s cannot be executed from a shell — install in "
                       "SYS:Kickstart/ and reboot.\n", DEVNAME);
    return 20; /* RETURN_FAIL */
}

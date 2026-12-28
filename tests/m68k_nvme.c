/*
 * m68k_nvme.c — calls nvme.device the way 68k code does.
 *
 * Usage:   m68k_nvme [unit] [exec|beginio|abortio|open]
 *
 * A native caller reaches the driver through its "__device" interface.
 * 68k code cannot: it does jsr -30(a6) on the device base, which runs the
 * entry exec built from the driver's CLT_Vector68K table.  This test runs
 * real 68k instructions through exec's emulator (IExec->Emulate) and
 * compares what they read with a native DoIO of the same blocks.
 *
 *   exec     68k OpenDevice / DoIO / CloseDevice through exec's own LVOs
 *   beginio  jsr -30(a6), then WaitIO; also with IOF_QUICK
 *   abortio  jsr -30(a6), jsr -36(a6), then WaitIO
 *   open     jsr -6(a6) with a second request, then jsr -12(a6)
 *
 * With no step named all four run, in that order.  Nothing is written to
 * the disk.  The 68k code is hand-assembled; there is no 68k compiler in
 * the build image.
 */

#include <exec/exec.h>
#include <exec/io.h>
#include <exec/memory.h>
#include <exec/errors.h>
#include <exec/emulation.h>
#include <devices/trackdisk.h>
#include <proto/exec.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEVNAME   "nvme.device"
#define TEST_LEN  4096u

/* jsr d16(a6) ; rts */
static UWORD m68k_open[]    = { 0x4EAE, 0xFFFA, 0x4E75 };   /* -6  */
static UWORD m68k_close[]   = { 0x4EAE, 0xFFF4, 0x4E75 };   /* -12 */
static UWORD m68k_beginio[] = { 0x4EAE, 0xFFE2, 0x4E75 };   /* -30 */
static UWORD m68k_abortio[] = { 0x4EAE, 0xFFDC, 0x4E75 };   /* -36 */

/* exec.library LVOs */
#define LVO_OPENDEVICE   (-444)
#define LVO_CLOSEDEVICE  (-450)
#define LVO_DOIO         (-456)

static struct MsgPort *port;
static UBYTE *ref, *got;
static int passed, failed;

static void result(const char *name, BOOL ok, const char *why)
{
    if (ok) { passed++; printf("PASS  %s\n", name); }
    else    { failed++; printf("FAIL  %s: %s\n", name, why); }
    fflush(stdout);
}

static void say(const char *s) { printf("%s\n", s); fflush(stdout); }

static struct IOStdReq *new_req(void)
{
    return (struct IOStdReq *)IExec->AllocSysObjectTags(ASOT_IOREQUEST,
        ASOIOR_Size, sizeof(struct IOStdReq),
        ASOIOR_ReplyPort, port, TAG_DONE);
}

static void set_read(struct IOStdReq *r, UBYTE flags)
{
    memset(got, 0xA5, TEST_LEN);
    r->io_Command = CMD_READ;
    r->io_Flags   = flags;
    r->io_Data    = got;
    r->io_Length  = TEST_LEN;
    r->io_Offset  = 0;
    r->io_Actual  = 0;
    r->io_Error   = 0;
    r->io_Message.mn_Node.ln_Type = NT_MESSAGE;
}

static void step_exec(ULONG unit)
{
    struct ExecBase *sys = (struct ExecBase *)IExec->Data.LibBase;
    struct IOStdReq *r = new_req();
    if (!r) { result("exec: request", FALSE, "no memory"); return; }

    say("exec: 68k OpenDevice");
    LONG err = (LONG)(BYTE)IExec->EmulateTags(sys, ET_Offset, LVO_OPENDEVICE,
        ET_RegisterA0, (ULONG)DEVNAME, ET_RegisterD0, unit,
        ET_RegisterA1, (ULONG)r, ET_RegisterD1, 0,
        ET_RegisterA6, (ULONG)sys, ET_SaveRegs, TRUE, TAG_DONE);
    result("exec: OpenDevice from 68k", err == 0 && r->io_Error == 0, "error returned");
    if (err != 0) { IExec->FreeSysObject(ASOT_IOREQUEST, r); return; }

    say("exec: 68k DoIO");
    set_read(r, 0);
    err = (LONG)(BYTE)IExec->EmulateTags(sys, ET_Offset, LVO_DOIO,
        ET_RegisterA1, (ULONG)r, ET_RegisterA6, (ULONG)sys,
        ET_SaveRegs, TRUE, TAG_DONE);
    result("exec: DoIO CMD_READ from 68k",
           err == 0 && r->io_Actual == TEST_LEN && memcmp(ref, got, TEST_LEN) == 0,
           "error or data differs");

    say("exec: 68k CloseDevice");
    IExec->EmulateTags(sys, ET_Offset, LVO_CLOSEDEVICE,
        ET_RegisterA1, (ULONG)r, ET_RegisterA6, (ULONG)sys,
        ET_SaveRegs, TRUE, TAG_DONE);
    result("exec: CloseDevice from 68k", TRUE, "");
    IExec->FreeSysObject(ASOT_IOREQUEST, r);
}

static void step_beginio(struct IOStdReq *r)
{
    struct Device *dev = r->io_Device;

    say("beginio: jsr -30(a6), CMD_READ");
    set_read(r, 0);
    IExec->EmulateTags(m68k_beginio, ET_RegisterA1, (ULONG)r,
        ET_RegisterA6, (ULONG)dev, ET_SaveRegs, TRUE, TAG_DONE);
    IExec->WaitIO((struct IORequest *)r);
    result("beginio: CMD_READ through the 68k vector",
           r->io_Error == 0 && r->io_Actual == TEST_LEN &&
           memcmp(ref, got, TEST_LEN) == 0, "error or data differs");

    say("beginio: jsr -30(a6), TD_CHANGENUM with IOF_QUICK");
    r->io_Command = TD_CHANGENUM;
    r->io_Flags   = IOF_QUICK;
    r->io_Error   = 0;
    r->io_Actual  = 0xFFFFFFFF;
    r->io_Message.mn_Node.ln_Type = NT_MESSAGE;
    IExec->EmulateTags(m68k_beginio, ET_RegisterA1, (ULONG)r,
        ET_RegisterA6, (ULONG)dev, ET_SaveRegs, TRUE, TAG_DONE);
    if (!(r->io_Flags & IOF_QUICK))
        IExec->WaitIO((struct IORequest *)r);
    result("beginio: quick command through the 68k vector",
           r->io_Error == 0 && r->io_Actual != 0xFFFFFFFF, "error or no result");
}

static void step_abortio(struct IOStdReq *r)
{
    struct Device *dev = r->io_Device;

    say("abortio: jsr -30(a6) then jsr -36(a6)");
    set_read(r, 0);
    IExec->EmulateTags(m68k_beginio, ET_RegisterA1, (ULONG)r,
        ET_RegisterA6, (ULONG)dev, ET_SaveRegs, TRUE, TAG_DONE);
    IExec->EmulateTags(m68k_abortio, ET_RegisterA1, (ULONG)r,
        ET_RegisterA6, (ULONG)dev, ET_SaveRegs, TRUE, TAG_DONE);
    IExec->WaitIO((struct IORequest *)r);
    printf("      io_Error after abort: %d\n", (int)r->io_Error);
    result("abortio: request came back",
           r->io_Error == 0 || r->io_Error == IOERR_ABORTED, "unexpected error");

    /* A read is usually done before the abort gets there.  A held
     * TD_ADDCHANGEINT never completes by itself, so here the 68k AbortIO
     * has to be what brings it back. */
    struct IOStdReq *h = new_req();
    struct Interrupt *irq = IExec->AllocVecTags(sizeof(*irq),
        AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
    if (h && irq) {
        say("abortio: jsr -36(a6) on a held TD_ADDCHANGEINT");
        h->io_Device  = r->io_Device;
        h->io_Unit    = r->io_Unit;
        h->io_Command = TD_ADDCHANGEINT;
        h->io_Flags   = 0;
        h->io_Data    = irq;
        h->io_Length  = sizeof(*irq);
        IExec->SendIO((struct IORequest *)h);
        BOOL pending = IExec->CheckIO((struct IORequest *)h) == NULL;
        LONG rc = (LONG)IExec->EmulateTags(m68k_abortio, ET_RegisterA1, (ULONG)h,
            ET_RegisterA6, (ULONG)dev, ET_SaveRegs, TRUE, TAG_DONE);
        IExec->WaitIO((struct IORequest *)h);
        printf("      pending before: %d, AbortIO returned %ld, io_Error %d\n",
               (int)pending, rc, (int)h->io_Error);
        result("abortio: 68k AbortIO ends a held request",
               pending && rc == 0 && h->io_Error == IOERR_ABORTED,
               "not pending, wrong result or wrong error");
    } else {
        result("abortio: held request", FALSE, "no memory");
    }
    if (h)   IExec->FreeSysObject(ASOT_IOREQUEST, h);
    if (irq) IExec->FreeVec(irq);

    /* The device must still work afterwards. */
    set_read(r, 0);
    LONG err = IExec->DoIO((struct IORequest *)r);
    result("abortio: native read afterwards",
           err == 0 && memcmp(ref, got, TEST_LEN) == 0, "error or data differs");
}

static void step_open(struct IOStdReq *r, ULONG unit)
{
    struct Device *dev = r->io_Device;
    struct IOStdReq *r2 = new_req();
    if (!r2) { result("open: request", FALSE, "no memory"); return; }
    UWORD before = dev->dd_Library.lib_OpenCnt;

    say("open: jsr -6(a6)");
    r2->io_Device = dev;
    LONG err = (LONG)(BYTE)IExec->EmulateTags(m68k_open, ET_RegisterA1, (ULONG)r2,
        ET_RegisterD0, unit, ET_RegisterD1, 0,
        ET_RegisterA6, (ULONG)dev, ET_SaveRegs, TRUE, TAG_DONE);
    result("open: Open through the 68k vector",
           err == 0 && r2->io_Error == 0 && r2->io_Unit == r->io_Unit &&
           dev->dd_Library.lib_OpenCnt == (UWORD)(before + 1),
           "error, wrong unit or open count");

    if (r2->io_Error == 0 && r2->io_Unit == r->io_Unit) {
        say("open: jsr -12(a6)");
        IExec->EmulateTags(m68k_close, ET_RegisterA1, (ULONG)r2,
            ET_RegisterA6, (ULONG)dev, ET_SaveRegs, TRUE, TAG_DONE);
        result("open: Close through the 68k vector",
               dev->dd_Library.lib_OpenCnt == before, "open count not restored");
    }
    IExec->FreeSysObject(ASOT_IOREQUEST, r2);
}

int main(int argc, char *argv[])
{
    ULONG unit = (argc > 1) ? (ULONG)strtol(argv[1], NULL, 10) : 0;
    const char *only = (argc > 2) ? argv[2] : NULL;

    port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    struct IOStdReq *r = port ? new_req() : NULL;
    ref = IExec->AllocVecTags(TEST_LEN, AVT_Type, MEMF_SHARED,
                              AVT_Alignment, 4096, TAG_DONE);
    got = IExec->AllocVecTags(TEST_LEN, AVT_Type, MEMF_SHARED,
                              AVT_Alignment, 4096, TAG_DONE);
    if (!r || !ref || !got) { printf("FAIL: no memory\n"); return 20; }

    if (IExec->OpenDevice(DEVNAME, unit, (struct IORequest *)r, 0) != 0) {
        printf("FAIL: OpenDevice %s unit %lu\n", DEVNAME, unit);
        return 20;
    }

    /* The reference: the same blocks through the native interface. */
    set_read(r, 0);
    if (IExec->DoIO((struct IORequest *)r) != 0) {
        printf("FAIL: native CMD_READ, error %d\n", (int)r->io_Error);
        IExec->CloseDevice((struct IORequest *)r);
        return 20;
    }
    memcpy(ref, got, TEST_LEN);
    say("native reference read done");

    if (!only || !strcmp(only, "exec"))    step_exec(unit);
    if (!only || !strcmp(only, "beginio")) step_beginio(r);
    if (!only || !strcmp(only, "abortio")) step_abortio(r);
    if (!only || !strcmp(only, "open"))    step_open(r, unit);

    IExec->CloseDevice((struct IORequest *)r);
    IExec->FreeVec(ref);
    IExec->FreeVec(got);
    IExec->FreeSysObject(ASOT_IOREQUEST, r);
    IExec->FreeSysObject(ASOT_PORT, port);

    printf("%d passed, %d failed\n", passed, failed);
    return failed ? 10 : 0;
}

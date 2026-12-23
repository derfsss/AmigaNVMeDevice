/*
 * regress_nvme.c — one check per defect fixed in v1.71 and later.
 *
 * Usage from AmigaOS shell:   regress_nvme [unit] [reset|lost|burst|dead|admin]
 *   unit   unit number to open (default 0)
 *   reset  (debug driver only) disable the controller behind the
 *          driver's back, then prove that I/O recovers
 *   lost   (debug driver only) lose one command on its way to the
 *          controller; it must fail after the timeout and the unit must
 *          work again afterwards.  Takes about 35 seconds.
 *
 *   burst  (debug driver only) disable the controller 8 times with requests
 *          in flight on this unit and the next one, which must be on the
 *          same controller
 *   dead   (debug driver only) break the controller until the driver gives
 *          up; transfers must then fail at once.  Reboot afterwards.
 *   admin  switch the write cache off and on 200 times, each time with
 *          reads pending on the next unit (same controller)
 *
 * WRITES to the unit: 32-33 MiB, and when the namespace is large enough
 * the same offset above 4 GiB and 2 MiB either side of 4 GiB.
 *
 * Exit code 0 if every check passed.
 */

#include <exec/exec.h>
#include <exec/io.h>
#include <exec/memory.h>
#include <exec/errors.h>
#include <exec/interrupts.h>
#include <devices/trackdisk.h>
#include <devices/newstyle.h>
#include <devices/scsidisk.h>
#include <libraries/mounter.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEVNAME  "nvme.device"
#define LOW_OFF  (32u * 1024u * 1024u)
#define BIG_LEN  (256u * 1024u)

/* Must match include/nvme_cmds.h. */
#define NSCMD_NVME_TESTFAULT  0xA1FF
#define NVME_FAULT_DISABLE    0
#define NVME_FAULT_LOSE       1
#define NVME_FAULT_BUSY    2

static int g_pass, g_fail;

static void report(BOOL ok, const char *fmt, ...)
{
    va_list ap;
    if (ok) g_pass++; else g_fail++;
    printf("%s: ", ok ? "PASS" : "FAIL");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

static struct MsgPort  *port;
static struct IOStdReq *master;

static struct IOStdReq *clone_req(void)
{
    return (struct IOStdReq *)IExec->AllocSysObjectTags(ASOT_IOREQUEST,
        ASOIOR_Size,      sizeof(struct IOStdReq),
        ASOIOR_ReplyPort, port,
        ASOIOR_Duplicate, master,
        TAG_DONE);
}

static LONG rw(ULONG cmd, APTR buf, ULONG len, uint64 off)
{
    master->io_Command = cmd;
    master->io_Data    = buf;
    master->io_Length  = len;
    master->io_Offset  = (ULONG)off;
    master->io_Actual  = (ULONG)(off >> 32);
    return IExec->DoIO((struct IORequest *)master);
}

static BOOL all_bytes(const UBYTE *p, ULONG len, UBYTE v)
{
    for (ULONG i = 0; i < len; i++)
        if (p[i] != v) return FALSE;
    return TRUE;
}

static void test_changeint(void)
{
    static struct Interrupt ia, ib;
    struct IOStdReq *a = clone_req(), *b = clone_req();

    a->io_Command = TD_ADDCHANGEINT;
    a->io_Data    = &ia;
    a->io_Length  = sizeof(ia);
    IExec->SendIO((struct IORequest *)a);
    b->io_Command = TD_ADDCHANGEINT;
    b->io_Data    = &ib;
    b->io_Length  = sizeof(ib);
    IExec->SendIO((struct IORequest *)b);

    BOOL a_held = IExec->GetMsg(port) == NULL;
    report(a_held, "Second TD_ADDCHANGEINT leaves the first client's request held");

    /* The documented way: the same IORequest, here through DoIO. */
    b->io_Command = TD_REMCHANGEINT;
    LONG rc = IExec->DoIO((struct IORequest *)b);
    ULONG stray = 0;
    while (IExec->GetMsg(port) != NULL)
        stray++;
    report(rc == 0 && stray == 0,
           "TD_REMCHANGEINT with the same request completes once (rc=%ld, stray replies=%lu)",
           rc, stray);

    if (a_held && stray == 0) {
        IExec->AbortIO((struct IORequest *)a);
        BOOL replied = IExec->GetMsg(port) == (struct Message *)a;
        report(replied && a->io_Error == IOERR_ABORTED,
               "AbortIO completes a held TD_ADDCHANGEINT");
        if (!replied) return;    /* still owned by the driver */
    } else {
        report(FALSE, "AbortIO on a held TD_ADDCHANGEINT (not reached)");
    }
    IExec->FreeSysObject(ASOT_IOREQUEST, a);
    IExec->FreeSysObject(ASOT_IOREQUEST, b);
}

static void test_format64(UBYTE *buf, ULONG bs, uint64 total)
{
    static const struct { ULONG cmd; const char *name; } c[] = {
        { TD_FORMAT64,        "TD_FORMAT64" },
        { NSCMD_TD_FORMAT64,  "NSCMD_TD_FORMAT64" },
        { NSCMD_ETD_FORMAT64, "NSCMD_ETD_FORMAT64" },
    };
    uint64 high = ((uint64)1 << 32) + LOW_OFF;
    if (high + bs > total) {
        printf("SKIP: FORMAT64 above 4 GiB (namespace too small)\n");
        return;
    }
    for (int i = 0; i < 3; i++) {
        UBYTE lo = 0x11 + i, hi = 0x71 + i;
        memset(buf, lo, bs);
        LONG e1 = rw(CMD_WRITE, buf, bs, LOW_OFF);
        memset(buf, hi, bs);
        LONG e2 = rw(c[i].cmd, buf, bs, high);
        LONG e3 = rw(CMD_READ, buf, bs, LOW_OFF);
        BOOL low_ok = all_bytes(buf, bs, lo);
        LONG e4 = rw(NSCMD_TD_READ64, buf, bs, high);
        BOOL high_ok = all_bytes(buf, bs, hi);
        report(!e1 && !e2 && !e3 && !e4 && low_ok && high_ok,
               "%s above 4 GiB (low block %s, high block %s)", c[i].name,
               low_ok ? "intact" : "OVERWRITTEN", high_ok ? "written" : "NOT written");
    }
}

static void test_range(UBYTE *buf, ULONG bs, uint64 total)
{
    LONG a = rw(NSCMD_TD_READ64, buf, bs, total);
    LONG b = rw(NSCMD_TD_READ64, buf, 2 * bs, total - bs);
    LONG c = rw(NSCMD_TD_READ64, buf, bs, total - bs);
    report(a != 0 && b != 0 && c == 0,
           "Range check: past end=%ld, straddling end=%ld, last block=%ld", a, b, c);
}

/* A 32-bit transfer that crosses 4 GiB, with a stale io_Actual. */
static void test_cross(uint64 total)
{
    ULONG  len = 4u * 1024u * 1024u;
    uint64 off = ((uint64)1 << 32) - 2u * 1024u * 1024u;
    if (off + len > total) {
        printf("SKIP: transfer crossing 4 GiB (namespace too small)\n");
        return;
    }
    UBYTE *w = IExec->AllocVecTags(len, AVT_Type, MEMF_SHARED, AVT_Alignment, 4096, TAG_DONE);
    UBYTE *r = IExec->AllocVecTags(len, AVT_Type, MEMF_SHARED, AVT_Alignment, 4096, TAG_DONE);
    if (!w || !r) { report(FALSE, "AllocVecTags for the 4 GiB test"); goto out; }
    for (ULONG i = 0; i < len; i++)
        w[i] = (UBYTE)(i * 7u + (i >> 12) + 5u);
    memset(r, 0xEE, len);
    LONG e1 = rw(NSCMD_TD_WRITE64, w, len, off);
    master->io_Command = CMD_READ;
    master->io_Data    = r;
    master->io_Length  = len;
    master->io_Offset  = (ULONG)off;
    master->io_Actual  = 0x1234;
    LONG e2 = IExec->DoIO((struct IORequest *)master);
    report(!e1 && !e2 && memcmp(w, r, len) == 0,
           "4 MiB CMD_READ across 4 GiB, stale io_Actual (errors %ld/%ld)", e1, e2);
out:
    if (w) IExec->FreeVec(w);
    if (r) IExec->FreeVec(r);
}

static void test_misaligned(void)
{
    UBYTE *w = IExec->AllocVecTags(BIG_LEN + 64, AVT_Type, MEMF_SHARED,
                                   AVT_Alignment, 4096, TAG_DONE);
    UBYTE *r = IExec->AllocVecTags(BIG_LEN + 64, AVT_Type, MEMF_SHARED,
                                   AVT_Alignment, 4096, TAG_DONE);
    if (!w || !r) { report(FALSE, "AllocVecTags for the misaligned test"); goto out; }
    for (ULONG skew = 1; skew <= 3; skew++) {
        memset(r, 0xEE, BIG_LEN + 64);
        for (ULONG i = 0; i < BIG_LEN; i++)
            w[skew + i] = (UBYTE)(i * 13u + (i >> 9) + skew);
        LONG e1 = rw(CMD_WRITE, w + skew, BIG_LEN, LOW_OFF);
        LONG e2 = rw(CMD_READ, r + skew, BIG_LEN, LOW_OFF);
        BOOL same  = memcmp(w + skew, r + skew, BIG_LEN) == 0;
        BOOL guard = all_bytes(r, skew, 0xEE) && all_bytes(r + skew + BIG_LEN, 16, 0xEE);
        report(!e1 && !e2 && same && guard && master->io_Actual == BIG_LEN,
               "256 KiB round trip, buffer at +%lu (errors %ld/%ld, data %s, guard %s)",
               skew, e1, e2, same ? "ok" : "BAD", guard ? "ok" : "BAD");
    }
out:
    if (w) IExec->FreeVec(w);
    if (r) IExec->FreeVec(r);
}

static void test_autosense(void)
{
    UBYTE cdb[6] = { 0xFF, 0, 0, 0, 0, 0 };   /* an unsupported opcode */
    UBYTE sense[32];
    struct SCSICmd sc;

    for (int on = 0; on < 2; on++) {
        memset(&sc, 0, sizeof(sc));
        memset(sense, 0xCC, sizeof(sense));
        sc.scsi_Command     = cdb;
        sc.scsi_CmdLength   = sizeof(cdb);
        sc.scsi_Flags       = on ? (SCSIF_READ | SCSIF_AUTOSENSE) : SCSIF_READ;
        sc.scsi_SenseData   = sense;
        sc.scsi_SenseLength = 18;
        LONG rc = rw(HD_SCSICMD, &sc, sizeof(sc), 0);
        if (on)
            report(rc != 0 && sc.scsi_SenseActual == 18 && sense[0] == 0x70,
                   "Sense data returned with SCSIF_AUTOSENSE");
        else
            report(rc != 0 && all_bytes(sense, sizeof(sense), 0xCC),
                   "Sense buffer untouched without SCSIF_AUTOSENSE");
    }
}

static void test_fault(ULONG kind, UBYTE *buf, ULONG bs)
{
    memset(buf, 0x3C, bs);
    LONG w = rw(CMD_WRITE, buf, bs, LOW_OFF);
    LONG f = rw(NSCMD_NVME_TESTFAULT, NULL, 0, kind);
    if (f != 0) {
        report(FALSE, "Fault command refused (io_Error=%ld): not a debug driver?", f);
        return;
    }
    struct DateStamp t0, t1;
    IDOS->DateStamp(&t0);
    LONG hit = rw(CMD_READ, buf, bs, LOW_OFF);
    IDOS->DateStamp(&t1);
    LONG secs = ((t1.ds_Minute - t0.ds_Minute) * 3000 + t1.ds_Tick - t0.ds_Tick) / 50;
    report(hit != 0, "Interrupted read is failed, not lost (io_Error=%ld after %ld s)", hit, secs);

    BOOL ok = w == 0;
    for (int i = 0; i < 20; i++) {
        memset(buf, 0, bs);
        if (rw(CMD_READ, buf, bs, LOW_OFF) != 0 || !all_bytes(buf, bs, 0x3C)) ok = FALSE;
    }
    report(ok, "20 reads after the recovery return the right data");
    memset(buf, 0x3D, bs);
    LONG e1 = rw(CMD_WRITE, buf, bs, LOW_OFF);
    LONG e2 = rw(CMD_UPDATE, NULL, 0, 0);
    LONG e3 = rw(CMD_READ, buf, bs, LOW_OFF);
    report(!e1 && !e2 && !e3 && all_bytes(buf, bs, 0x3D), "Write, flush, read after the recovery");
}

#define BURST_N    24
#define BURST_LEN  65536u

/* Every request must come back, with an error or with the right data. */
static void test_burst(ULONG unit)
{
    struct IOStdReq *second = (struct IOStdReq *)IExec->AllocSysObjectTags(
        ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct IOStdReq),
        ASOIOR_ReplyPort, master->io_Message.mn_ReplyPort, TAG_DONE);
    struct IOStdReq *req[2 * BURST_N];
    UBYTE *mem = IExec->AllocVecTags(2 * BURST_N * BURST_LEN, AVT_Type, MEMF_SHARED,
                                     AVT_Alignment, 4096, TAG_DONE);
    ULONG failed[2] = { 0, 0 }, wrong = 0, clean = 0, runs = 0;

    memset(req, 0, sizeof(req));
    if (!second || !mem ||
        IExec->OpenDevice("nvme.device", unit + 1, (struct IORequest *)second, 0) != 0) {
        report(FALSE, "Setup for the burst test");
        return;
    }
    for (int i = 0; i < 2 * BURST_N; i++) {
        req[i] = (struct IOStdReq *)IExec->AllocSysObjectTags(ASOT_IOREQUEST,
            ASOIOR_Size, sizeof(struct IOStdReq),
            ASOIOR_ReplyPort, master->io_Message.mn_ReplyPort,
            ASOIOR_Duplicate, i < BURST_N ? master : second, TAG_DONE);
        if (!req[i]) { report(FALSE, "Requests for the burst test"); return; }
    }
    /* pass 0 writes the data; then fault and clean passes alternate */
    for (int pass = 0; pass <= 16; pass++) {
        BOOL fault = pass & 1;
        /* Takes effect behind the first doorbell of this unit. */
        if (fault && rw(NSCMD_NVME_TESTFAULT, NULL, 0, NVME_FAULT_BUSY) == 0)
            runs++;
        for (int k = 0; k < 2 * BURST_N; k++) {
            int i = k / 2 + (k & 1) * BURST_N;      /* the units in turn */
            UBYTE *b = mem + i * BURST_LEN;
            memset(b, pass ? 0xEE : i + 1, BURST_LEN);
            req[i]->io_Command = pass ? CMD_READ : CMD_WRITE;
            req[i]->io_Data    = b;
            req[i]->io_Length  = BURST_LEN;
            req[i]->io_Offset  = LOW_OFF + (i % BURST_N) * BURST_LEN;
            IExec->SendIO((struct IORequest *)req[i]);
        }
        for (int i = 0; i < 2 * BURST_N; i++) {
            if (IExec->WaitIO((struct IORequest *)req[i]) != 0) {
                if (fault) failed[i / BURST_N]++; else clean++;
            } else if (!all_bytes(mem + i * BURST_LEN, BURST_LEN, i + 1)) {
                wrong++;
            }
        }
    }
    report(runs == 8 && failed[0] && failed[1],
           "Burst hit by %lu resets: %lu + %lu requests failed", runs, failed[0], failed[1]);
    report(wrong == 0, "No request succeeded with wrong data (%lu)", wrong);
    report(clean == 0, "No errors between the resets (%lu)", clean);
    for (int i = 0; i < 2 * BURST_N; i++)
        IExec->FreeSysObject(ASOT_IOREQUEST, req[i]);
    IExec->CloseDevice((struct IORequest *)second);
    IExec->FreeSysObject(ASOT_IOREQUEST, second);
    IExec->FreeVec(mem);
}

static LONG now_ticks(void)
{
    struct DateStamp t;
    IDOS->DateStamp(&t);
    return t.ds_Minute * 3000 + t.ds_Tick;
}

static void test_dead(UBYTE *buf, ULONG bs)
{
    /* NVME_MAX_RESETS fruitless resets are allowed; the next one is not. */
    for (int i = 0; i < 4; i++) {
        if (rw(NSCMD_NVME_TESTFAULT, NULL, 0, NVME_FAULT_DISABLE) != 0) {
            report(FALSE, "Fault command refused: not a debug driver?");
            return;
        }
        if (rw(CMD_READ, buf, bs, LOW_OFF) == 0)
            report(FALSE, "Read %d succeeded on a disabled controller", i);
    }
    LONG t0 = now_ticks();
    LONG r = rw(CMD_READ, buf, bs, LOW_OFF);
    LONG w = rw(CMD_WRITE, buf, bs, LOW_OFF);
    LONG u = rw(CMD_UPDATE, NULL, 0, 0);
    LONG t = now_ticks() - t0;
    report(r != 0 && w != 0 && u != 0 && t < 50,
           "Given up: read=%ld write=%ld flush=%ld, in %ld/50 s", r, w, u, t);
}

#define LOAD_N    8
#define LOAD_LEN  (1024u * 1024u)

static void test_admin(ULONG unit)
{
    struct IOStdReq *second = (struct IOStdReq *)IExec->AllocSysObjectTags(
        ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct IOStdReq),
        ASOIOR_ReplyPort, master->io_Message.mn_ReplyPort, TAG_DONE);
    struct IOStdReq *req[LOAD_N];
    UBYTE *mem = IExec->AllocVecTags(LOAD_N * LOAD_LEN, AVT_Type, MEMF_SHARED,
                                     AVT_Alignment, 4096, TAG_DONE);
    ULONG loaded = 0, io_errors = 0;
    if (!second || !mem ||
        IExec->OpenDevice("nvme.device", unit + 1, (struct IORequest *)second, 0) != 0) {
        report(FALSE, "Setup for the admin test");
        return;
    }
    for (int i = 0; i < LOAD_N; i++) {
        req[i] = (struct IOStdReq *)IExec->AllocSysObjectTags(ASOT_IOREQUEST,
            ASOIOR_Size, sizeof(struct IOStdReq),
            ASOIOR_ReplyPort, master->io_Message.mn_ReplyPort,
            ASOIOR_Duplicate, second, TAG_DONE);
        if (!req[i]) { report(FALSE, "Requests for the admin test"); return; }
    }
    UBYTE cdb[6] = { 0x15, 0x10, 0, 0, 24, 0 };   /* MODE SELECT(6) */
    UBYTE data[24];
    struct SCSICmd sc;
    LONG errors = 0, t0 = now_ticks();

    for (int i = 0; i < 200; i++) {
        memset(data, 0, sizeof(data));
        data[4] = 0x08; data[5] = 0x12;
        data[6] = (i & 1) ? 0x04 : 0;             /* WCE; ends enabled */
        memset(&sc, 0, sizeof(sc));
        sc.scsi_Command   = cdb;
        sc.scsi_CmdLength = sizeof(cdb);
        sc.scsi_Data      = (UWORD *)data;
        sc.scsi_Length    = sizeof(data);
        for (int k = 0; k < LOAD_N; k++) {
            req[k]->io_Command = CMD_READ;
            req[k]->io_Data    = mem + k * LOAD_LEN;
            req[k]->io_Length  = LOAD_LEN;
            req[k]->io_Offset  = LOW_OFF + k * LOAD_LEN;
            IExec->SendIO((struct IORequest *)req[k]);
        }
        if (rw(HD_SCSICMD, &sc, sizeof(sc), 0) != 0) errors++;
        /* Still pending after the command, so pending all through it. */
        if (!IExec->CheckIO((struct IORequest *)req[LOAD_N - 1])) loaded++;
        for (int k = 0; k < LOAD_N; k++)
            if (IExec->WaitIO((struct IORequest *)req[k]) != 0) io_errors++;
    }
    report(errors == 0 && io_errors == 0 && loaded > 0,
           "200 Set Features commands, %lu with reads pending throughout"
           " (errors=%ld, read errors=%lu) in %ld/50 s",
           loaded, errors, io_errors, now_ticks() - t0);
    for (int k = 0; k < LOAD_N; k++)
        IExec->FreeSysObject(ASOT_IOREQUEST, req[k]);
    IExec->CloseDevice((struct IORequest *)second);
    IExec->FreeSysObject(ASOT_IOREQUEST, second);
    IExec->FreeVec(mem);
}

int main(int argc, char *argv[])
{
    ULONG unit = argc > 1 ? (ULONG)strtol(argv[1], NULL, 10) : 0;
    const char *mode = argc > 2 ? argv[2] : "";
    UBYTE *buf = NULL;

    port   = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    master = IExec->AllocSysObjectTags(ASOT_IOREQUEST,
        ASOIOR_Size, sizeof(struct IOStdReq), ASOIOR_ReplyPort, port, TAG_DONE);
    if (!port || !master) { printf("FAIL: no port or request\n"); return 20; }
    if (IExec->OpenDevice(DEVNAME, unit, (struct IORequest *)master, 0) != 0) {
        printf("FAIL: cannot open %s unit %lu\n", DEVNAME, unit);
        return 20;
    }

    struct DriveGeometry64 g;
    memset(&g, 0, sizeof(g));
    if (rw(NSCMD_TD_GETGEOMETRY64, &g, sizeof(g), 0) != 0 || g.dg_SectorSize == 0) {
        report(FALSE, "Geometry");
        goto out;
    }
    ULONG  bs    = g.dg_SectorSize;
    uint64 total = g.dg_TotalSectors * bs;
    buf = IExec->AllocVecTags(2 * bs, AVT_Type, MEMF_SHARED, AVT_Alignment, 4096, TAG_DONE);
    if (!buf) { report(FALSE, "AllocVecTags"); goto out; }

    if (strcmp(mode, "reset") == 0) {
        test_fault(NVME_FAULT_DISABLE, buf, bs);
    } else if (strcmp(mode, "lost") == 0) {
        test_fault(NVME_FAULT_LOSE, buf, bs);
    } else if (strcmp(mode, "burst") == 0) {
        test_burst(unit);
    } else if (strcmp(mode, "dead") == 0) {
        test_dead(buf, bs);
    } else if (strcmp(mode, "admin") == 0) {
        test_admin(unit);
    } else {
        test_format64(buf, bs, total);
        test_range(buf, bs, total);
        test_cross(total);
        test_misaligned();
        test_autosense();
        test_changeint();      /* last: v1.70 corrupts the reply port here */
    }

out:
    if (buf) IExec->FreeVec(buf);
    IExec->CloseDevice((struct IORequest *)master);
    IExec->FreeSysObject(ASOT_IOREQUEST, master);
    IExec->FreeSysObject(ASOT_PORT, port);
    printf("----- regress_nvme: %d passed, %d failed -----\n", g_pass, g_fail);
    return g_fail ? 10 : 0;
}

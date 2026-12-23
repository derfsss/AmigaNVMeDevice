#ifndef NVME_CMDS_H
#define NVME_CMDS_H

/*
 * nvme_cmds.h — AmigaOS trackdisk / NSD command set supported by nvme.device
 *
 * This header documents the commands dispatched in BeginIO.c.
 * NSCMD_NVME_GETSTATS lives in nvme_stats.h.
 */

#include <devices/trackdisk.h>
#include <devices/newstyle.h>

/* NSD commands not present in all SDK versions */
#ifndef NSCMD_TD_GETGEOMETRY64
#define NSCMD_TD_GETGEOMETRY64 0xA004
#endif

#ifndef NSCMD_ETD_READ64
#define NSCMD_ETD_READ64   0xE000
#define NSCMD_ETD_WRITE64  0xE001
#define NSCMD_ETD_SEEK64   0xE002
#define NSCMD_ETD_FORMAT64 0xE003
#endif

/* Debug builds only: provoke a failure, chosen by io_Offset.  Used by
 * tests/regress_nvme.c; a release build answers IOERR_NOCMD. */
#define NSCMD_NVME_TESTFAULT   0xA1FF
#define NVME_FAULT_DISABLE     0   /* clear CC.EN behind the driver's back */
#define NVME_FAULT_LOSE        1   /* lose this unit's next completion */
#define NVME_FAULT_BUSY        2   /* clear CC.EN right after the next doorbell */

/* Commands replied inline (no unit task needed):
 *   CMD_START, CMD_STOP, TD_MOTOR        — fixed media, motor always on
 *   TD_SEEK, TD_EJECT, CMD_CLEAR         — no-ops for fixed media
 *   TD_CHANGENUM                         — always 0 (NVMe has no media change)
 *   TD_CHANGESTATE                       — always 0 (disk present)
 *   TD_PROTSTATUS                        — always 0 (not write-protected)
 *   TD_GETDRIVETYPE                      — DRIVE_NEWSTYLE (0x44)
 *   TD_GETNUMTRACKS                      — 0 (not applicable)
 *   NSCMD_DEVICEQUERY                    — NSD capabilities query
 *
 * Commands held (until TD_REMCHANGEINT, AbortIO or the last close):
 *   TD_ADDCHANGEINT                      — NVMe has no disk change; nothing to report
 *   TD_REMOVE                            — likewise
 *   TD_REMCHANGEINT                      — ends the held ADDCHANGEINT (same request)
 *
 * Commands queued to unit task:
 *   CMD_READ, CMD_WRITE, CMD_UPDATE      — standard block I/O + flush
 *   ETD_READ, ETD_WRITE, ETD_UPDATE      — extended trackdisk variants
 *   TD_FORMAT, ETD_FORMAT                — write (no low-level format needed)
 *   TD_FORMAT64, NSCMD_TD_FORMAT64       — 64-bit format variants
 *   TD_READ64, TD_WRITE64                — 64-bit offset variants
 *   NSCMD_TD_READ64, NSCMD_TD_WRITE64   — NSD 64-bit variants
 *   TD_GETGEOMETRY                       — returns DriveGeometry with synthetic CHS
 *   HD_SCSICMD                           — synthesizes INQUIRY, READ CAPACITY(10)
 */

#endif /* NVME_CMDS_H */

#ifndef NVME_VERSION_H
#define NVME_VERSION_H

/*
 * version.h — identification strings for nvme.device.
 *
 * BUILD_DATE and BUILD_TIME are injected by the Makefile on every build
 * so they always reflect the actual compile wall-clock time, never the
 * stale __DATE__ / __TIME__ of a cached translation unit.  If compiled
 * outside the Makefile, they fall back to literal "unknown".
 */

#define DEVNAME            "nvme.device"
#define DEVVER             1
#define DEVREV             73
/* A test variant names itself after the date (make: nvme.device.bounce). */
#ifdef NVME_ALL_BOUNCE
#define DEVVARIANT         " bounce-only test build"
#else
#define DEVVARIANT         ""
#endif
#define DEVVERSIONSTRING   "nvme.device 1.73 (28.12.2026)" DEVVARIANT
#define VERSION_LOG_STRING "1.73"

#ifndef BUILD_DATE
#define BUILD_DATE "unknown"
#endif

#ifndef BUILD_TIME
#define BUILD_TIME "unknown"
#endif

#endif /* NVME_VERSION_H */

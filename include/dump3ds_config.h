// SPDX-License-Identifier: Apache-2.0
/* Project-local build/runtime constants.
 * Sizes here are chosen for this dumper's buffers and diagnostic output. They
 * are not 3DS file-format constants unless a nearby source file says so.
 */
#ifndef DUMP3DS_CONFIG_H
#define DUMP3DS_CONFIG_H

#define DUMP3DS_BUF_ALIGN               32u
#define DUMP3DS_CHUNK_SIZE              0x00080000u
#define DUMP3DS_ROMFS_LEVEL3_PROBE_SIZE 0x00018000u
#define DUMP3DS_ROMFS_LIST_MAX_DIRS     2048u
#define DUMP3DS_ROMFS_LIST_MAX_FILES    8192u
#define DUMP3DS_ROMFS_LIST_MAX_DEPTH    64u

/* Diagnostic report output is intentionally disabled in normal builds because
 * writing the probe-heavy diagnostic section can be very slow on SD media.
 * Build with DEBUG=1, or define this macro as 1, when collecting diagnostics.
 */
#ifndef DUMP3DS_ENABLE_DIAGNOSTIC_REPORT
#define DUMP3DS_ENABLE_DIAGNOSTIC_REPORT 0
#endif

/* SDMMC/TMIO diagnostic collection is tied to the report switch by default.
 * Define this separately when the in-memory SDMMC records are needed without
 * writing the full diagnostic report.
 */
#ifndef DUMP3DS_ENABLE_SDMMC_DIAG
#define DUMP3DS_ENABLE_SDMMC_DIAG DUMP3DS_ENABLE_DIAGNOSTIC_REPORT
#endif

/* Card/FatFs I/O timing record collection is also debug-only by default.
 * Normal builds keep only total elapsed counters; DEBUG=1 restores per-call
 * read/write records for later inspection.
 */
#ifndef DUMP3DS_ENABLE_IO_TIMING_DIAG
#define DUMP3DS_ENABLE_IO_TIMING_DIAG DUMP3DS_ENABLE_DIAGNOSTIC_REPORT
#endif

#endif

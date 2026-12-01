// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file process_scanner.h
 * @brief Coalescing background process-snapshot worker.
 *
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#ifndef SYSTEM_MONITOR_PROCESS_SCANNER_H
#define SYSTEM_MONITOR_PROCESS_SCANNER_H

#include "monitor_types.h"
#include "process_backend.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct LsmProcessScanner LsmProcessScanner;
typedef void (*LsmProcessScannerReadyCallback)(void *user_data);

/**
 * Native scan provider invoked exclusively by the scanner thread.
 * @param [in] backend Worker-owned native process backend.
 * @param [out] rows Complete allocated snapshot, or NULL for failure.
 * @param [in] flags Requested enrichment flags.
 * @param [in] context Caller-provided context.
 * @return Number of records in the snapshot.
 */
typedef size_t (*LsmProcessScannerProvider)(LsmProcessBackend *backend,
    LsmProcessInfo **rows, unsigned flags, void *context);

/**
 * Final provider-context cleanup callback.
 * @param [in,out] context Provider context whose ownership is ending.
 */
typedef void (*LsmProcessScannerContextDestroy)(void *context);

/**
 * Create a detached scanner that exclusively owns its process backend.
 *
 * @return New scanner, or NULL when allocation/backend/thread creation fails.
 */
LsmProcessScanner *lsm_process_scanner_create(void);

/**
 * Create a scanner with an explicitly supplied provider and context.
 * Context ownership transfers on success; its finalizer runs only after
 * the detached worker and queued deliveries release all references.
 * On failure the caller retains ownership of the context.
 * @param [in] provider Provider function, or NULL for the native default.
 * @param [in] context Optional provider context.
 * @param [in] destroy Optional final context cleanup function.
 * @return Owned scanner, or NULL on failure.
 */
LsmProcessScanner *lsm_process_scanner_create_with_provider(
    LsmProcessScannerProvider provider, void *context,
    LsmProcessScannerContextDestroy destroy);

/**
 * Arrange main-context delivery when a completed snapshot becomes available.
 *
 * Delivery is coalesced: if several scans complete before GTK consumes the
 * result, only one callback is queued and the newest completed snapshot wins.
 * Passing NULL disables future callbacks.
 *
 * @param [in,out] scanner Scanner worker.
 * @param [in] callback Main-context notification callback, or NULL.
 * @param [in] user_data Opaque callback data.
 */
void lsm_process_scanner_set_ready_callback(
    LsmProcessScanner *scanner,
    LsmProcessScannerReadyCallback callback,
    void *user_data);

/**
 * Request a process scan, coalescing with any request already in progress.
 *
 * The most recent flags replace older pending flags. A scan already executing
 * is allowed to finish; matching new demand cancels obsolete queued work.
 * Otherwise, the newest flags run immediately after the in-flight scan.
 *
 * @param [in,out] scanner Scanner worker.
 * @param [in] scan_flags LSM_PROCESS_SCAN_* flags required by the active UI.
 * @return true when the request was accepted; false after shutdown.
 */
bool lsm_process_scanner_request(LsmProcessScanner *scanner,
                                 unsigned scan_flags);

/**
 * Transfer the newest completed snapshot to the caller without blocking.
 *
 * @param [in,out] scanner Scanner worker.
 * @param [out] processes Caller-owned process array on success.
 * @param [out] count Number of rows in @p processes.
 * @return true when a completed snapshot was transferred.
 */
bool lsm_process_scanner_take(LsmProcessScanner *scanner,
                              LsmProcessInfo **processes,
                              size_t *count);

/**
 * Begin non-blocking scanner shutdown and release the caller's ownership.
 *
 * The detached worker owns its backend until any in-flight native/NSS scan
 * returns, so a pathological lookup cannot prevent the GUI from exiting.
 *
 * @param [in,out] scanner Scanner to stop. NULL is accepted.
 */
void lsm_process_scanner_destroy(LsmProcessScanner *scanner);

#endif

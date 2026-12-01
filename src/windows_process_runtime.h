// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file windows_process_runtime.h
 * @brief Native process-worker lifetime contract for the Win32 shell.
 *
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#ifndef SYSTEM_MONITOR_WINDOWS_PROCESS_RUNTIME_H
#define SYSTEM_MONITOR_WINDOWS_PROCESS_RUNTIME_H

#include "process_backend.h"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdbool.h>
#include <stddef.h>

/**
 * Optional native scan provider invoked exclusively by the worker.
 * @param [in] backend Worker-owned native process backend.
 * @param [out] processes Complete allocated snapshot, or NULL on failure.
 * @param [in] flags Requested enrichment flags.
 * @param [in] context Caller-owned context valid until the worker stops.
 * @return Number of records in the returned snapshot.
 */
typedef size_t (*LsmWindowsProcessScanProvider)(LsmProcessBackend *backend,
    LsmProcessInfo **processes, unsigned flags, void *context);

/** Native process worker ownership, synchronization and completed-snapshot state. */
typedef struct {
    LsmProcessBackend *process_backend;
    HANDLE process_thread;
    HANDLE process_event;
    CRITICAL_SECTION process_lock;
    bool process_lock_initialised;
    bool process_worker_abandoned;
    bool process_stop_requested;
    bool process_request_pending;
    unsigned process_requested_flags;
    unsigned process_active_flags;
    bool process_scan_in_progress;
    LsmWindowsProcessScanProvider scan_provider;
    void *scan_context;
    LsmProcessInfo *process_completed;
    size_t process_completed_count;
    bool process_completed_ready;
} LsmWindowsProcessRuntime;

/**
 * Start the native process worker if it is not already running.
 * @param [in,out] runtime Process runtime to initialise.
 * @return true when a worker is available.
 */
bool lsm_windows_process_runtime_start(LsmWindowsProcessRuntime *runtime);
/**
 * Start a worker with an explicitly supplied scan provider.
 * The same scheduling, ownership, cancellation and result contracts apply
 * as for the native default. Context must survive an abandoned worker.
 * @param [in,out] runtime Process runtime to initialise.
 * @param [in] provider Scan provider, or NULL for the native default.
 * @param [in] context Optional caller-owned provider context.
 * @return True if the configured worker is running.
 */
bool lsm_windows_process_runtime_start_with_scan(LsmWindowsProcessRuntime *runtime,
    LsmWindowsProcessScanProvider provider, void *context);
/**
 * Queue a process snapshot request without blocking the UI thread.
 * @param [in,out] runtime Process runtime receiving the request.
 * @param [in] scan_flags Backend scan flags for the requested snapshot.
 */
void lsm_windows_process_runtime_request(LsmWindowsProcessRuntime *runtime,
                                         unsigned scan_flags);
/**
 * Transfer ownership of a completed process snapshot to the caller.
 * @param [in,out] runtime Process runtime containing a completed snapshot.
 * @param [out] processes Receives the owned process array.
 * @param [out] count Receives the process count.
 * @return true when a completed snapshot was transferred.
 */
bool lsm_windows_process_runtime_take(LsmWindowsProcessRuntime *runtime,
                                      LsmProcessInfo **processes,
                                      size_t *count);
/**
 * Stop the process worker and release normal-path synchronization state.
 * @param [in,out] runtime Process runtime to stop.
 * @return true when the worker stopped; false when a native query could not be cancelled.
 */
bool lsm_windows_process_runtime_stop(LsmWindowsProcessRuntime *runtime);
/**
 * Return whether the runtime currently owns a live worker thread.
 * @param [in] runtime Process runtime to inspect.
 * @return true while a usable worker is owned.
 */
bool lsm_windows_process_runtime_available(
    const LsmWindowsProcessRuntime *runtime);
/**
 * Return whether shutdown had to leave the worker storage alive until exit.
 * @param [in] runtime Process runtime to inspect.
 * @return true when cancellation failed and storage must survive until process exit.
 */
bool lsm_windows_process_runtime_abandoned(
    const LsmWindowsProcessRuntime *runtime);

#endif

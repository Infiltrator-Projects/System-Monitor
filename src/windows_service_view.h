// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file windows_service_view.h
 * @brief Native Windows service inventory and bounded presentation records.
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#ifndef SYSTEM_MONITOR_WINDOWS_SERVICE_VIEW_H
#define SYSTEM_MONITOR_WINDOWS_SERVICE_VIEW_H
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>
#include <stddef.h>

/** One complete Win32 service identity and sampled native status. */
typedef struct {
    wchar_t name[257]; /**< Service Control Manager key name. */
    wchar_t display_name[257]; /**< Human-readable service name. */
    DWORD state; /**< SERVICE_* current-state value. */
    DWORD pid; /**< Native process ID, zero when not running. */
    DWORD start_type; /**< Native startup policy, or MAXDWORD if inaccessible. */
} LsmWindowsServiceRow;

/**
 * Collect native services, including stopped services.
 * @param [out] rows Caller-owned array, released with free(); NULL on failure.
 * @param [out] count Number of rows, zero on failure.
 * @return true only when the inventory is complete.
 */
bool lsm_windows_services_collect(LsmWindowsServiceRow **rows, size_t *count);

/**
 * Translate a native service state for presentation.
 * @param [in] state Native SERVICE_* state.
 * @return Static wide-character label.
 */
const wchar_t *lsm_windows_service_state(DWORD state);

/**
 * Translate a native service start type for presentation.
 * @param [in] start_type Native start policy or MAXDWORD when unavailable.
 * @return Static wide-character label.
 */
const wchar_t *lsm_windows_service_start_type(DWORD start_type);

/** Native service operations; no shell commands or privilege elevation. */
typedef enum {
    LSM_WINDOWS_SERVICE_START,
    LSM_WINDOWS_SERVICE_STOP,
    LSM_WINDOWS_SERVICE_RESTART,
    LSM_WINDOWS_SERVICE_AUTOMATIC,
    LSM_WINDOWS_SERVICE_MANUAL,
    LSM_WINDOWS_SERVICE_DISABLE
} LsmWindowsServiceAction;

/**
 * Execute a native service action with minimal SCM access rights.
 * Start and stop wait for the requested stable state. Restart completes
 * both transitions or returns the native failure; it is not atomic.
 * @param [in] name Exact service key name, not display name.
 * @param [in] action Requested operation.
 * @param [in] timeout_ms Maximum time allowed for state transitions.
 * @return true only when the requested operation completed successfully.
 */
bool lsm_windows_service_action(const wchar_t *name,
                                LsmWindowsServiceAction action,
                                DWORD timeout_ms);
#endif

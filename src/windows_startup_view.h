// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file windows_startup_view.h
 * @brief Native Windows startup registration inventory.
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#ifndef SYSTEM_MONITOR_WINDOWS_STARTUP_VIEW_H
#define SYSTEM_MONITOR_WINDOWS_STARTUP_VIEW_H
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>
#include <stddef.h>

/** Native registration origin; registry views retain separate identity. */
typedef enum {
    LSM_WINDOWS_STARTUP_USER_RUN,
    LSM_WINDOWS_STARTUP_USER_RUN_ONCE,
    LSM_WINDOWS_STARTUP_MACHINE_RUN_64,
    LSM_WINDOWS_STARTUP_MACHINE_RUN_ONCE_64,
    LSM_WINDOWS_STARTUP_MACHINE_RUN_32,
    LSM_WINDOWS_STARTUP_MACHINE_RUN_ONCE_32,
    LSM_WINDOWS_STARTUP_USER_FOLDER,
    LSM_WINDOWS_STARTUP_MACHINE_FOLDER
} LsmWindowsStartupSource;

/** One registration with owned Unicode strings and explicit availability. */
typedef struct {
    wchar_t *name; /**< Exact registry value name or Startup file basename. */
    wchar_t *command; /**< Exact registered string or Startup file path. */
    LsmWindowsStartupSource source; /**< Native registration origin. */
    bool command_available; /**< A complete, nonempty string/path was observed. */
} LsmWindowsStartupRow;

/**
 * Collect current-user and machine Run/RunOnce registrations and Startup folders.
 * Registration presence alone does not establish Windows approval or execution.
 * @param [out] rows Caller-owned result array, NULL on failure.
 * @param [out] count Number of rows, zero on failure.
 * @return true when the complete supported registration inventory was collected.
 */
bool lsm_windows_startup_collect(LsmWindowsStartupRow **rows, size_t *count);

/**
 * Enumerate one registry key through the same production parser.
 * @param [in] root Native root or caller-owned registry key.
 * @param [in] key Relative registry subkey.
 * @param [in] view Native WOW64 registry-view flags, or zero.
 * @param [in] source Registration origin.
 * @param [out] rows Caller-owned result array, NULL on failure.
 * @param [out] count Number of rows, zero on failure.
 * @return true for a complete inventory, including an absent or empty key.
 */
bool lsm_windows_startup_collect_registry(HKEY root, const wchar_t *key,
    REGSAM view, LsmWindowsStartupSource source,
    LsmWindowsStartupRow **rows, size_t *count);

/**
 * Enumerate one Startup folder using native file discovery.
 * @param [in] directory Absolute folder path.
 * @param [in] source Registration origin.
 * @param [out] rows Caller-owned result array, NULL on failure.
 * @param [out] count Number of rows, zero on failure.
 * @return true for a complete inventory, including an absent or empty folder.
 */
bool lsm_windows_startup_collect_directory(const wchar_t *directory,
    LsmWindowsStartupSource source, LsmWindowsStartupRow **rows, size_t *count);

/**
 * Release owned startup registration strings and array.
 * @param [in,out] rows Caller-owned result array, or NULL.
 * @param [in] count Number of rows in the array.
 */
void lsm_windows_startup_free(LsmWindowsStartupRow *rows, size_t count);

/**
 * Return the presentation label for a registration origin.
 * @param [in] source Native registration origin.
 * @return Static wide-character label.
 */
const wchar_t *lsm_windows_startup_source(LsmWindowsStartupSource source);
#endif

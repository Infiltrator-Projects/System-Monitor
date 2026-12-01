// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file windows_user_view.h
 * @brief Native Windows session inventory for the Users page.
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#ifndef SYSTEM_MONITOR_WINDOWS_USER_VIEW_H
#define SYSTEM_MONITOR_WINDOWS_USER_VIEW_H
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wtsapi32.h>
#include <stdbool.h>
#include <stddef.h>

/** One WTS session with explicitly available account metadata. */
typedef struct {
    DWORD id; /**< Native terminal session identity. */
    WTS_CONNECTSTATE_CLASS state; /**< Native connection state. */
    wchar_t station[257]; /**< Native window-station name. */
    wchar_t username[257]; /**< Account name, if available. */
    wchar_t domain[257]; /**< Account domain, if available. */
    bool username_available; /**< Distinguishes absent user from failed query. */
    bool domain_available; /**< Distinguishes absent domain from failed query. */
} LsmWindowsSessionRow;

/**
 * Enumerate native terminal sessions without modifying any session.
 * Empty account names represent sessions with no logged-in user; unavailable
 * account metadata is explicitly flagged, rather than invented.
 * @param [out] rows Caller-owned array to free(), NULL on failure.
 * @param [out] count Number of sessions returned, zero on failure.
 * @return true when native session enumeration completed.
 */
bool lsm_windows_sessions_collect(LsmWindowsSessionRow **rows, size_t *count);

/**
 * Translate a native connection state.
 * @param [in] state WTS connection state.
 * @return Static wide-character label.
 */
const wchar_t *lsm_windows_session_state(WTS_CONNECTSTATE_CLASS state);
#endif

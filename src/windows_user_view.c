// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file windows_user_view.c
 * @brief Native terminal-services session inventory and account availability.
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "windows_user_view.h"
#include <stdlib.h>
#include <wchar.h>

const wchar_t *lsm_windows_session_state(WTS_CONNECTSTATE_CLASS state)
{
    switch (state) {
        case WTSActive: return L"Active";
        case WTSConnected: return L"Connected";
        case WTSConnectQuery: return L"Connect query";
        case WTSShadow: return L"Shadow";
        case WTSDisconnected: return L"Disconnected";
        case WTSIdle: return L"Idle";
        case WTSListen: return L"Listening";
        case WTSReset: return L"Reset";
        case WTSDown: return L"Down";
        case WTSInit: return L"Initialising";
        default: return L"Unknown";
    }
}

static bool query_session_string(DWORD session, WTS_INFO_CLASS field,
                                 wchar_t *out, size_t capacity)
{
    LPWSTR native = NULL;
    DWORD bytes = 0U;
    out[0] = L'\0';
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session,
                                    field, &native, &bytes))
        return false;
    bool okay = bytes == 0U;
    if (native && bytes && bytes % sizeof(wchar_t) == 0U) {
        const size_t units = bytes / sizeof(wchar_t);
        const wchar_t *end = wmemchr(native, L'\0', units);
        if (end && (size_t)(end - native) < capacity) {
            const size_t length = (size_t)(end - native);
            wmemcpy(out, native, length + 1U);
            okay = true;
        }
    }
    if (native) WTSFreeMemory(native);
    return okay;
}

static int compare_session_ids(const void *left, const void *right)
{
    const LsmWindowsSessionRow *a = left, *b = right;
    return a->id < b->id ? -1 : a->id > b->id ? 1 : 0;
}

bool lsm_windows_sessions_collect(LsmWindowsSessionRow **rows, size_t *count)
{
    if (!rows || !count) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    *rows = NULL;
    *count = 0U;
    PWTS_SESSION_INFOW native = NULL;
    DWORD entries = 0U;
    if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0U, 1U,
                               &native, &entries)) return false;
    DWORD failure = ERROR_SUCCESS;
    LsmWindowsSessionRow *result = NULL;
    if (entries > 32768U || (entries && !native)) failure = ERROR_INVALID_DATA;
    else if (entries) {
        result = calloc(entries, sizeof(*result));
        if (!result) failure = ERROR_NOT_ENOUGH_MEMORY;
    }
    for (DWORD i = 0U; !failure && i < entries; ++i) {
        LsmWindowsSessionRow *row = &result[i];
        row->id = native[i].SessionId;
        row->state = native[i].State;
        if (native[i].pWinStationName) {
            const size_t length = wcslen(native[i].pWinStationName);
            if (length >= sizeof(row->station) / sizeof(row->station[0])) {
                failure = ERROR_INVALID_DATA;
                break;
            }
            wmemcpy(row->station, native[i].pWinStationName, length + 1U);
        }
        row->username_available = query_session_string(row->id, WTSUserName,
            row->username, sizeof(row->username) / sizeof(row->username[0]));
        row->domain_available = query_session_string(row->id, WTSDomainName,
            row->domain, sizeof(row->domain) / sizeof(row->domain[0]));
    }
    if (native) WTSFreeMemory(native);
    if (!failure && entries > 1U) {
        qsort(result, entries, sizeof(*result), compare_session_ids);
        for (DWORD i = 1U; i < entries; ++i)
            if (result[i - 1U].id == result[i].id) {
                failure = ERROR_INVALID_DATA;
                break;
            }
    }
    if (failure) {
        free(result);
        SetLastError(failure);
        return false;
    }
    *rows = result;
    *count = entries;
    return true;
}

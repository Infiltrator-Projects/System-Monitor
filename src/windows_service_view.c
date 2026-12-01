// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file windows_service_view.c
 * @brief Direct SCM inventory with bounded allocation and failure-atomic output.
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "windows_service_view.h"
#include <winsvc.h>
#include <stdlib.h>
#include <wchar.h>

const wchar_t *lsm_windows_service_state(DWORD state)
{
    switch (state) {
        case SERVICE_STOPPED: return L"Stopped";
        case SERVICE_START_PENDING: return L"Starting";
        case SERVICE_STOP_PENDING: return L"Stopping";
        case SERVICE_RUNNING: return L"Running";
        case SERVICE_CONTINUE_PENDING: return L"Continuing";
        case SERVICE_PAUSE_PENDING: return L"Pausing";
        case SERVICE_PAUSED: return L"Paused";
        default: return L"Unknown";
    }
}

const wchar_t *lsm_windows_service_start_type(DWORD start_type)
{
    switch (start_type) {
        case SERVICE_BOOT_START: return L"Boot";
        case SERVICE_SYSTEM_START: return L"System";
        case SERVICE_AUTO_START: return L"Automatic";
        case SERVICE_DEMAND_START: return L"Manual";
        case SERVICE_DISABLED: return L"Disabled";
        default: return L"N/A";
    }
}

static DWORD query_start_type(SC_HANDLE manager, const wchar_t *name)
{
    SC_HANDLE service = OpenServiceW(manager, name, SERVICE_QUERY_CONFIG);
    if (!service) return MAXDWORD;
    DWORD needed = 0U, result = MAXDWORD;
    (void)QueryServiceConfigW(service, NULL, 0U, &needed);
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER &&
        needed >= sizeof(QUERY_SERVICE_CONFIGW) && needed <= 8192U) {
        QUERY_SERVICE_CONFIGW *config = malloc(needed);
        if (config) {
            if (QueryServiceConfigW(service, config, needed, &needed))
                result = config->dwStartType;
            free(config);
        }
    }
    CloseServiceHandle(service);
    return result;
}

static int compare_services(const void *left, const void *right)
{
    const LsmWindowsServiceRow *a = left, *b = right;
    return wcscmp(a->name, b->name);
}

bool lsm_windows_services_collect(LsmWindowsServiceRow **rows, size_t *count)
{
    if (!rows || !count) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    *rows = NULL;
    *count = 0U;
    SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_ENUMERATE_SERVICE |
                                                    SC_MANAGER_CONNECT);
    if (!manager) return false;
    /* SCM enumeration supports a maximum 262144-byte page. Continue with the
     * native resume handle; never publish a silently truncated inventory. */
    const DWORD capacity = 256U * 1024U;
    BYTE *page = malloc(capacity);
    LsmWindowsServiceRow *result = NULL;
    size_t used = 0U;
    DWORD failure = page ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY;
    DWORD resume = 0U;
    for (unsigned iteration = 0U; !failure; ++iteration) {
        if (iteration >= 128U) { failure = ERROR_BUFFER_OVERFLOW; break; }
        DWORD needed = 0U, returned = 0U;
        const DWORD previous = resume;
        const BOOL complete = EnumServicesStatusExW(manager, SC_ENUM_PROCESS_INFO,
            SERVICE_WIN32, SERVICE_STATE_ALL, page, capacity, &needed, &returned,
            &resume, NULL);
        const DWORD status = complete ? ERROR_SUCCESS : GetLastError();
        if (!complete && status != ERROR_MORE_DATA) { failure = status; break; }
        if (returned > capacity / sizeof(ENUM_SERVICE_STATUS_PROCESSW) ||
            used + (size_t)returned > 32768U ||
            (!complete && (returned == 0U || resume == previous))) {
            failure = ERROR_INVALID_DATA;
            break;
        }
        if (returned) {
            LsmWindowsServiceRow *grown = realloc(result,
                (used + (size_t)returned) * sizeof(*result));
            if (!grown) { failure = ERROR_NOT_ENOUGH_MEMORY; break; }
            result = grown;
            const ENUM_SERVICE_STATUS_PROCESSW *native =
                (const ENUM_SERVICE_STATUS_PROCESSW *)page;
            for (DWORD i = 0U; i < returned; ++i) {
                LsmWindowsServiceRow *row = &result[used++];
                const size_t name_length = wcslen(native[i].lpServiceName);
                const size_t display_length = wcslen(native[i].lpDisplayName);
                if (name_length == 0U || name_length >= 257U ||
                    display_length >= 257U) { failure = ERROR_INVALID_DATA; break; }
                wcscpy(row->name, native[i].lpServiceName);
                wcscpy(row->display_name, native[i].lpDisplayName);
                row->state = native[i].ServiceStatusProcess.dwCurrentState;
                row->pid = native[i].ServiceStatusProcess.dwProcessId;
                row->start_type = query_start_type(manager, row->name);
            }
        }
        if (complete || failure) break;
    }
    free(page);
    CloseServiceHandle(manager);
    if (!failure && used > 1U) {
        qsort(result, used, sizeof(*result), compare_services);
        for (size_t i = 1U; i < used; ++i)
            if (wcscmp(result[i-1U].name, result[i].name) == 0) {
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
    *count = used;
    return true;
}

/* A pending SCM request is not evidence of a completed transition. Query
 * the same open service object until the target or a terminal failure. */
static bool wait_service_state(SC_HANDLE service, DWORD desired,
                               ULONGLONG deadline)
{
    for (;;) {
        SERVICE_STATUS_PROCESS status = {0};
        DWORD needed = 0U;
        if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                (BYTE *)&status, (DWORD)sizeof(status), &needed)) return false;
        if (status.dwCurrentState == desired) return true;
        if (desired == SERVICE_RUNNING && status.dwCurrentState == SERVICE_STOPPED) {
            SetLastError(status.dwWin32ExitCode ? status.dwWin32ExitCode :
                         ERROR_SERVICE_NOT_ACTIVE);
            return false;
        }
        if (GetTickCount64() >= deadline) {
            SetLastError(ERROR_TIMEOUT);
            return false;
        }
        Sleep(50U);
    }
}

static bool start_service(SC_HANDLE service, ULONGLONG deadline)
{
    if (!StartServiceW(service, 0U, NULL) &&
        GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) return false;
    return wait_service_state(service, SERVICE_RUNNING, deadline);
}

static bool stop_service(SC_HANDLE service, ULONGLONG deadline)
{
    SERVICE_STATUS status = {0};
    if (!ControlService(service, SERVICE_CONTROL_STOP, &status) &&
        GetLastError() != ERROR_SERVICE_NOT_ACTIVE) return false;
    return wait_service_state(service, SERVICE_STOPPED, deadline);
}

bool lsm_windows_service_action(const wchar_t *name,
                                LsmWindowsServiceAction action,
                                DWORD timeout_ms)
{
    if (!name || !*name || wcslen(name) > 256U || !timeout_ms ||
        wcschr(name, L'/') || wcschr(name, L'\\')) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    DWORD access = SERVICE_QUERY_STATUS;
    DWORD startup = SERVICE_NO_CHANGE;
    switch (action) {
        case LSM_WINDOWS_SERVICE_START: access |= SERVICE_START; break;
        case LSM_WINDOWS_SERVICE_STOP: access |= SERVICE_STOP; break;
        case LSM_WINDOWS_SERVICE_RESTART: access |= SERVICE_START | SERVICE_STOP; break;
        case LSM_WINDOWS_SERVICE_AUTOMATIC: startup = SERVICE_AUTO_START; break;
        case LSM_WINDOWS_SERVICE_MANUAL: startup = SERVICE_DEMAND_START; break;
        case LSM_WINDOWS_SERVICE_DISABLE: startup = SERVICE_DISABLED; break;
        default: SetLastError(ERROR_INVALID_PARAMETER); return false;
    }
    if (startup != SERVICE_NO_CHANGE) access = SERVICE_CHANGE_CONFIG;
    SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!manager) return false;
    SC_HANDLE service = OpenServiceW(manager, name, access);
    DWORD error = service ? ERROR_SUCCESS : GetLastError();
    bool okay = false;
    if (service) {
        const ULONGLONG deadline = GetTickCount64() + timeout_ms;
        if (startup != SERVICE_NO_CHANGE)
            okay = ChangeServiceConfigW(service, SERVICE_NO_CHANGE, startup,
                SERVICE_NO_CHANGE, NULL, NULL, NULL, NULL, NULL, NULL, NULL) != FALSE;
        else if (action == LSM_WINDOWS_SERVICE_START)
            okay = start_service(service, deadline);
        else if (action == LSM_WINDOWS_SERVICE_STOP)
            okay = stop_service(service, deadline);
        else if (stop_service(service, deadline)) {
            if (GetTickCount64() >= deadline) SetLastError(ERROR_TIMEOUT);
            else okay = start_service(service, deadline);
        }
        error = okay ? ERROR_SUCCESS : GetLastError();
        CloseServiceHandle(service);
    }
    CloseServiceHandle(manager);
    SetLastError(error);
    return okay;
}

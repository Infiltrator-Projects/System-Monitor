// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file windows_startup_view.c
 * @brief Unicode registry and Startup folder discovery without shell commands.
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "windows_startup_view.h"
#include <shlobj.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

enum { LSM_STARTUP_MAX_ROWS = 8192, LSM_STARTUP_MAX_DATA = 1048576 };

const wchar_t *lsm_windows_startup_source(LsmWindowsStartupSource source)
{
    switch (source) {
        case LSM_WINDOWS_STARTUP_USER_RUN: return L"User Run";
        case LSM_WINDOWS_STARTUP_USER_RUN_ONCE: return L"User RunOnce";
        case LSM_WINDOWS_STARTUP_MACHINE_RUN_64: return L"Machine Run (native)";
        case LSM_WINDOWS_STARTUP_MACHINE_RUN_ONCE_64: return L"Machine RunOnce (native)";
        case LSM_WINDOWS_STARTUP_MACHINE_RUN_32: return L"Machine Run (32-bit)";
        case LSM_WINDOWS_STARTUP_MACHINE_RUN_ONCE_32: return L"Machine RunOnce (32-bit)";
        case LSM_WINDOWS_STARTUP_USER_FOLDER: return L"User Startup folder";
        case LSM_WINDOWS_STARTUP_MACHINE_FOLDER: return L"Common Startup folder";
        default: return L"Unknown";
    }
}

void lsm_windows_startup_free(LsmWindowsStartupRow *rows, size_t count)
{
    if (!rows) return;
    for (size_t i = 0U; i < count; ++i) {
        free(rows[i].name);
        free(rows[i].command);
    }
    free(rows);
}

static wchar_t *copy_wide(const wchar_t *value)
{
    const size_t units = wcslen(value) + 1U;
    wchar_t *copy = malloc(units * sizeof(*copy));
    if (copy) wmemcpy(copy, value, units);
    return copy;
}

static bool append_row(LsmWindowsStartupRow **rows, size_t *count,
                       LsmWindowsStartupSource source, const wchar_t *name,
                       const wchar_t *command, bool available)
{
    if (*count >= LSM_STARTUP_MAX_ROWS) {
        SetLastError(ERROR_BUFFER_OVERFLOW);
        return false;
    }
    LsmWindowsStartupRow next = {0};
    next.name = copy_wide(name);
    next.command = copy_wide(available ? command : L"");
    next.source = source;
    next.command_available = available;
    if (!next.name || !next.command) {
        free(next.name);
        free(next.command);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    LsmWindowsStartupRow *grown = realloc(*rows, (*count + 1U) * sizeof(**rows));
    if (!grown) {
        free(next.name);
        free(next.command);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    *rows = grown;
    grown[(*count)++] = next;
    return true;
}

/* Windows registry strings are not guaranteed to include a NUL. Never pass
 * a malformed registry byte array into the presentation as a C string. */
static bool valid_command(const BYTE *data, DWORD bytes)
{
    if (bytes < sizeof(wchar_t) * 2U || bytes % sizeof(wchar_t)) return false;
    const wchar_t *value = (const wchar_t *)data;
    const size_t units = bytes / sizeof(wchar_t);
    const wchar_t *end = wmemchr(value, L'\0', units);
    if (!end || end == value) return false;
    for (const wchar_t *cursor = end; cursor < value + units; ++cursor)
        if (*cursor) return false;
    return true;
}

bool lsm_windows_startup_collect_registry(HKEY root, const wchar_t *key,
    REGSAM view, LsmWindowsStartupSource source,
    LsmWindowsStartupRow **rows, size_t *count)
{
    if (!rows || !count || !root || !key) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    *rows = NULL;
    *count = 0U;
    HKEY handle = NULL;
    LSTATUS status = RegOpenKeyExW(root, key, 0U, KEY_QUERY_VALUE | view, &handle);
    if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) return true;
    if (status != ERROR_SUCCESS) {
        SetLastError((DWORD)status);
        return false;
    }
    DWORD values = 0U, longest_name = 0U, longest_data = 0U;
    FILETIME before = {0}, after = {0};
    status = RegQueryInfoKeyW(handle, NULL, NULL, NULL, NULL, NULL, NULL,
        &values, &longest_name, &longest_data, NULL, &before);
    DWORD failure = (DWORD)status;
    if (!failure && (values > LSM_STARTUP_MAX_ROWS || longest_name > 16383U ||
                     longest_data > LSM_STARTUP_MAX_DATA))
        failure = ERROR_BUFFER_OVERFLOW;
    wchar_t *name = NULL;
    BYTE *data = NULL;
    if (!failure) {
        name = malloc(((size_t)longest_name + 1U) * sizeof(*name));
        data = malloc(longest_data ? longest_data : sizeof(wchar_t));
        if (!name || !data) failure = ERROR_NOT_ENOUGH_MEMORY;
    }
    for (DWORD i = 0U; !failure && i < values; ++i) {
        DWORD name_units = longest_name + 1U;
        DWORD bytes = longest_data ? longest_data : (DWORD)sizeof(wchar_t);
        DWORD type = 0U;
        status = RegEnumValueW(handle, i, name, &name_units, NULL, &type, data, &bytes);
        if (status != ERROR_SUCCESS || name_units > longest_name) {
            failure = status == ERROR_SUCCESS ? ERROR_INVALID_DATA : (DWORD)status;
            break;
        }
        name[name_units] = L'\0';
        if (type != REG_SZ && type != REG_EXPAND_SZ) continue;
        const bool available = valid_command(data, bytes);
        if (!append_row(rows, count, source, name, (const wchar_t *)data, available))
            failure = GetLastError();
    }
    if (!failure) {
        DWORD final_count = 0U;
        status = RegQueryInfoKeyW(handle, NULL, NULL, NULL, NULL, NULL, NULL,
            &final_count, NULL, NULL, NULL, &after);
        if (status != ERROR_SUCCESS) failure = (DWORD)status;
        else if (final_count != values || CompareFileTime(&before, &after) != 0)
            failure = ERROR_RETRY;
    }
    free(name);
    free(data);
    RegCloseKey(handle);
    if (failure) {
        lsm_windows_startup_free(*rows, *count);
        *rows = NULL;
        *count = 0U;
        SetLastError(failure);
        return false;
    }
    return true;
}

bool lsm_windows_startup_collect_directory(const wchar_t *directory,
    LsmWindowsStartupSource source, LsmWindowsStartupRow **rows, size_t *count)
{
    if (!rows || !count || !directory || !*directory) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    *rows = NULL;
    *count = 0U;
    wchar_t pattern[32768];
    const int written = swprintf(pattern, 32768U, L"%ls\\*", directory);
    if (written < 0 || written >= 32768) {
        SetLastError(ERROR_BUFFER_OVERFLOW);
        return false;
    }
    WIN32_FIND_DATAW entry;
    HANDLE search = FindFirstFileW(pattern, &entry);
    if (search == INVALID_HANDLE_VALUE) {
        const DWORD failure = GetLastError();
        return failure == ERROR_FILE_NOT_FOUND || failure == ERROR_PATH_NOT_FOUND;
    }
    DWORD failure = ERROR_SUCCESS;
    do {
        if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            lstrcmpiW(entry.cFileName, L"desktop.ini") == 0) continue;
        wchar_t path[32768];
        const int length = swprintf(path, 32768U, L"%ls\\%ls", directory, entry.cFileName);
        if (length < 0 || length >= 32768) {
            failure = ERROR_BUFFER_OVERFLOW;
            break;
        }
        if (!append_row(rows, count, source, entry.cFileName, path, true)) {
            failure = GetLastError();
            break;
        }
    } while (FindNextFileW(search, &entry));
    if (!failure && GetLastError() != ERROR_NO_MORE_FILES) failure = GetLastError();
    FindClose(search);
    if (failure) {
        lsm_windows_startup_free(*rows, *count);
        *rows = NULL;
        *count = 0U;
        SetLastError(failure);
        return false;
    }
    return true;
}

static bool merge_rows(LsmWindowsStartupRow **rows, size_t *count,
                       LsmWindowsStartupRow *part, size_t part_count)
{
    if (!part_count) { free(part); return true; }
    if (part_count > LSM_STARTUP_MAX_ROWS - *count) {
        lsm_windows_startup_free(part, part_count);
        SetLastError(ERROR_BUFFER_OVERFLOW);
        return false;
    }
    LsmWindowsStartupRow *grown = realloc(*rows, (*count + part_count) * sizeof(**rows));
    if (!grown) {
        lsm_windows_startup_free(part, part_count);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    memcpy(grown + *count, part, part_count * sizeof(*part));
    free(part);
    *rows = grown;
    *count += part_count;
    return true;
}

static int compare_rows(const void *left, const void *right)
{
    const LsmWindowsStartupRow *a = left, *b = right;
    if (a->source != b->source) return a->source < b->source ? -1 : 1;
    return wcscmp(a->name, b->name);
}

bool lsm_windows_startup_collect(LsmWindowsStartupRow **rows, size_t *count)
{
    if (!rows || !count) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    *rows = NULL;
    *count = 0U;
    static const wchar_t run[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    static const wchar_t run_once[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\RunOnce";
    SYSTEM_INFO system;
    GetNativeSystemInfo(&system);
    const bool wide = system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ||
                      system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ||
                      system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_IA64;
    const struct {
        HKEY root;
        const wchar_t *key;
        REGSAM view;
        LsmWindowsStartupSource source;
    } keys[] = {
        {HKEY_CURRENT_USER, run, 0U, LSM_WINDOWS_STARTUP_USER_RUN},
        {HKEY_CURRENT_USER, run_once, 0U, LSM_WINDOWS_STARTUP_USER_RUN_ONCE},
        {HKEY_LOCAL_MACHINE, run, wide ? KEY_WOW64_64KEY : 0U, LSM_WINDOWS_STARTUP_MACHINE_RUN_64},
        {HKEY_LOCAL_MACHINE, run_once, wide ? KEY_WOW64_64KEY : 0U, LSM_WINDOWS_STARTUP_MACHINE_RUN_ONCE_64},
        {HKEY_LOCAL_MACHINE, run, KEY_WOW64_32KEY, LSM_WINDOWS_STARTUP_MACHINE_RUN_32},
        {HKEY_LOCAL_MACHINE, run_once, KEY_WOW64_32KEY, LSM_WINDOWS_STARTUP_MACHINE_RUN_ONCE_32}
    };
    for (size_t i = 0U; i < (wide ? 6U : 4U); ++i) {
        LsmWindowsStartupRow *part = NULL;
        size_t n = 0U;
        if (!lsm_windows_startup_collect_registry(keys[i].root, keys[i].key,
                keys[i].view, keys[i].source, &part, &n) ||
            !merge_rows(rows, count, part, n)) goto failed;
    }
    const int folders[] = {CSIDL_STARTUP, CSIDL_COMMON_STARTUP};
    for (size_t i = 0U; i < 2U; ++i) {
        wchar_t folder[MAX_PATH];
        const HRESULT status = SHGetFolderPathW(NULL, folders[i], NULL,
                                                SHGFP_TYPE_CURRENT, folder);
        if (FAILED(status)) {
            if (status == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
                status == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) continue;
            SetLastError(ERROR_PATH_NOT_FOUND);
            goto failed;
        }
        LsmWindowsStartupRow *part = NULL;
        size_t n = 0U;
        if (!lsm_windows_startup_collect_directory(folder,
                i ? LSM_WINDOWS_STARTUP_MACHINE_FOLDER : LSM_WINDOWS_STARTUP_USER_FOLDER,
                &part, &n) || !merge_rows(rows, count, part, n)) goto failed;
    }
    if (*count > 1U) qsort(*rows, *count, sizeof(**rows), compare_rows);
    return true;

failed: {
        const DWORD failure = GetLastError();
        lsm_windows_startup_free(*rows, *count);
        *rows = NULL;
        *count = 0U;
        SetLastError(failure);
        return false;
    }
}

// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file process_backend_windows.c
 * @brief Native Windows process collection and identity-checked control.
 *
 * The first Windows process slice deliberately favours trustworthy native data
 * over breadth. Tool Help supplies process identity and parent/thread counts;
 * process handles supply creation identity, CPU time, working set, I/O totals,
 * priority, executable path and handle count when permissions allow. Retained
 * samples calculate CPU and I/O rates without confusing PID reuse.
 *
 * Process ownership and account identity come from native access-token SIDs.
 * Native handle-based priority, single-group affinity and termination
 * operations validate process creation time on the same handle used to act.
 * Unsupported platform-specific operations return explicit native errors.
 *
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "process_backend.h"

#include <infiltratr/arithmetic.h>
#include <infiltratr/core.h>

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 1
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <sddl.h>
#include <tlhelp32.h>

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char account_identity[128];
    char user[64];
} LsmWindowsAccountCacheEntry;

typedef struct {
    DWORD pid;
    LsmProcessInstanceId instance_id;
    uint64_t cpu_time_100ns;
    uint64_t read_bytes;
    uint64_t write_bytes;
    bool io_available;
    uint64_t sampled_at_ms;
    unsigned generation;
    char account_identity[128];
    char user[64];
    bool owned_by_current_user;
    bool account_available;
} LsmWindowsProcessSample;

struct LsmProcessBackend {
    LsmWindowsProcessSample *samples;
    size_t sample_count;
    size_t sample_capacity;
    LsmWindowsProcessSample *sample_backup;
    size_t sample_backup_capacity;
    LsmWindowsAccountCacheEntry *accounts;
    size_t account_count;
    size_t account_capacity;
    unsigned generation;
    uint64_t previous_system_cpu_100ns;
    uint64_t total_memory_bytes;
    PSID current_user_sid;
};

static uint64_t filetime_value(FILETIME value)
{
    return ((uint64_t)value.dwHighDateTime << 32U) |
           (uint64_t)value.dwLowDateTime;
}

static uint64_t process_cpu_time_100ns(HANDLE process,
                                       LsmProcessInstanceId *instance_id,
                                       int64_t *start_time_epoch)
{
    FILETIME creation;
    FILETIME exit_time;
    FILETIME kernel;
    FILETIME user;
    if (!GetProcessTimes(process, &creation, &exit_time, &kernel, &user))
        return 0U;

    const uint64_t creation_value = filetime_value(creation);
    if (instance_id) *instance_id = creation_value;

    if (start_time_epoch) {
        const uint64_t seconds = creation_value / 10000000ULL;
        const uint64_t windows_to_unix = 11644473600ULL;
        *start_time_epoch = seconds >= windows_to_unix
            ? (int64_t)(seconds - windows_to_unix) : 0;
    }

    const uint64_t kernel_value = filetime_value(kernel);
    const uint64_t user_value = filetime_value(user);
    return infiltratr_u64_add_saturating(kernel_value, user_value);
}

static uint64_t system_cpu_time_100ns(void)
{
    FILETIME idle;
    FILETIME kernel;
    FILETIME user;
    if (!GetSystemTimes(&idle, &kernel, &user))
        return 0U;
    const uint64_t kernel_value = filetime_value(kernel);
    const uint64_t user_value = filetime_value(user);
    return infiltratr_u64_add_saturating(kernel_value, user_value);
}

double lsm_process_cpu_total_percent(uint64_t process_delta,
                                     uint64_t system_delta)
{
    return infiltratr_percent_u64(process_delta, system_delta);
}

static LsmProcessPriority priority_from_class(DWORD priority_class)
{
    switch (priority_class) {
        case REALTIME_PRIORITY_CLASS:
        case HIGH_PRIORITY_CLASS:
            return LSM_PROCESS_PRIORITY_HIGH;
        case ABOVE_NORMAL_PRIORITY_CLASS:
            return LSM_PROCESS_PRIORITY_ABOVE_NORMAL;
        case BELOW_NORMAL_PRIORITY_CLASS:
            return LSM_PROCESS_PRIORITY_BELOW_NORMAL;
        case IDLE_PRIORITY_CLASS:
            return LSM_PROCESS_PRIORITY_LOW;
        case NORMAL_PRIORITY_CLASS:
        default:
            return LSM_PROCESS_PRIORITY_NORMAL;
    }
}

static bool native_pid(LsmProcessId id, DWORD *pid)
{
    if (!pid || id == 0U || id > UINT32_MAX) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    *pid = (DWORD)id;
    return true;
}

static PSID copy_process_user_sid(HANDLE process)
{
    if (!process) return NULL;

    HANDLE token = NULL;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token))
        return NULL;

    DWORD required = 0U;
    (void)GetTokenInformation(token, TokenUser, NULL, 0U, &required);
    if (required == 0U || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        CloseHandle(token);
        return NULL;
    }

    TOKEN_USER *token_user = malloc((size_t)required);
    if (!token_user) {
        CloseHandle(token);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }

    if (!GetTokenInformation(token, TokenUser, token_user, required, &required) ||
        !IsValidSid(token_user->User.Sid)) {
        free(token_user);
        CloseHandle(token);
        return NULL;
    }

    const DWORD sid_size = GetLengthSid(token_user->User.Sid);
    PSID sid = malloc((size_t)sid_size);
    if (!sid) {
        free(token_user);
        CloseHandle(token);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    if (!CopySid(sid_size, sid, token_user->User.Sid)) {
        free(sid);
        sid = NULL;
    }

    free(token_user);
    CloseHandle(token);
    return sid;
}

static const char *cached_account_name(
    const LsmProcessBackend *backend, const char *account_identity)
{
    if (!backend || !account_identity || !*account_identity) return NULL;
    for (size_t index = 0U; index < backend->account_count; index++) {
        if (strcmp(
                backend->accounts[index].account_identity,
                account_identity) == 0)
            return backend->accounts[index].user;
    }
    return NULL;
}

static void cache_account_name(LsmProcessBackend *backend,
                               const char *account_identity,
                               const char *user)
{
    if (!backend || !account_identity || !*account_identity ||
        !user || !*user)
        return;
    if (!infiltratr_array_reserve(
            (void **)&backend->accounts, &backend->account_capacity,
            sizeof(*backend->accounts), backend->account_count + 1U, 16U))
        return;
    LsmWindowsAccountCacheEntry *entry =
        &backend->accounts[backend->account_count++];
    memset(entry, 0, sizeof(*entry));
    infiltratr_copy_string(
        entry->account_identity, sizeof(entry->account_identity),
        account_identity);
    infiltratr_copy_string(entry->user, sizeof(entry->user), user);
}

static bool populate_process_account(LsmProcessBackend *backend,
                                     HANDLE process,
                                     LsmProcessInfo *info)
{
    if (!backend || !process || !info || !backend->current_user_sid)
        return false;

    PSID sid = copy_process_user_sid(process);
    if (!sid) return false;

    info->owned_by_current_user =
        EqualSid(sid, backend->current_user_sid) != FALSE;

    bool identity_available = false;
    LPSTR sid_text = NULL;
    if (ConvertSidToStringSidA(sid, &sid_text) && sid_text) {
        static const char prefix[] = "sid:";
        const size_t prefix_length = sizeof(prefix) - 1U;
        const size_t sid_length = strlen(sid_text);
        if (prefix_length + sid_length < sizeof(info->account_identity)) {
            memcpy(info->account_identity, prefix, prefix_length);
            memcpy(info->account_identity + prefix_length, sid_text,
                   sid_length + 1U);
            identity_available = true;
        }
        LocalFree(sid_text);
    }

    if (identity_available) {
        const char *cached =
            cached_account_name(backend, info->account_identity);
        if (cached) {
            infiltratr_copy_string(info->user, sizeof(info->user), cached);
        } else {
            char account[256];
            char domain[256];
            DWORD account_length = (DWORD)sizeof(account);
            DWORD domain_length = (DWORD)sizeof(domain);
            SID_NAME_USE use = SidTypeUnknown;
            if (LookupAccountSidA(NULL, sid, account, &account_length,
                                  domain, &domain_length, &use)) {
                infiltratr_copy_string(
                    info->user, sizeof(info->user), account);
                cache_account_name(
                    backend, info->account_identity, info->user);
            }
        }
    }

    free(sid);
    return identity_available;
}

static void wide_to_utf8(const WCHAR *source, char *destination,
                         size_t capacity)
{
    if (!destination || capacity == 0U) return;
    destination[0] = '\0';
    if (!source || !source[0] || capacity > (size_t)INT_MAX) return;

    const int result = WideCharToMultiByte(
        CP_UTF8, 0, source, -1, destination, (int)capacity, NULL, NULL);
    if (result <= 0)
        destination[0] = '\0';
}

static size_t process_sample_lower_bound(
    const LsmProcessBackend *backend, DWORD pid)
{
    size_t left = 0U;
    size_t right = backend ? backend->sample_count : 0U;
    while (left < right) {
        const size_t middle = left + (right - left) / 2U;
        if (backend->samples[middle].pid < pid)
            left = middle + 1U;
        else
            right = middle;
    }
    return left;
}

static LsmWindowsProcessSample *find_or_create_sample(
    LsmProcessBackend *backend, DWORD pid)
{
    if (!backend) return NULL;
    const size_t position = process_sample_lower_bound(backend, pid);
    if (position < backend->sample_count &&
        backend->samples[position].pid == pid)
        return &backend->samples[position];

    if (!infiltratr_array_reserve((void **)&backend->samples,
                           &backend->sample_capacity,
                           sizeof(*backend->samples),
                           backend->sample_count + 1U,
                           256U))
        return NULL;

    if (position < backend->sample_count) {
        memmove(
            &backend->samples[position + 1U],
            &backend->samples[position],
            (backend->sample_count - position) *
                sizeof(*backend->samples));
    }
    backend->sample_count++;
    LsmWindowsProcessSample *sample = &backend->samples[position];
    memset(sample, 0, sizeof(*sample));
    sample->pid = pid;
    return sample;
}

static int compare_process_identity(const void *left, const void *right)
{
    const LsmProcessInfo *a = left;
    const LsmProcessInfo *b = right;
    if (a->pid != b->pid) return a->pid < b->pid ? -1 : 1;
    if (a->instance_id != b->instance_id)
        return a->instance_id < b->instance_id ? -1 : 1;
    return 0;
}

static void prune_process_samples(LsmProcessBackend *backend)
{
    if (!backend) return;
    size_t write_index = 0U;
    for (size_t read_index = 0U;
         read_index < backend->sample_count; read_index++) {
        if (backend->samples[read_index].generation != backend->generation)
            continue;
        if (write_index != read_index)
            backend->samples[write_index] = backend->samples[read_index];
        write_index++;
    }
    backend->sample_count = write_index;
}

static HANDLE open_process_for_query(DWORD pid)
{
    HANDLE process = OpenProcess(
        PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!process)
        process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    return process;
}

static void populate_optional_process_fields(HANDLE process,
                                             LsmProcessInfo *info,
                                             unsigned scan_flags)
{
    if (!process || !info) return;

    if ((scan_flags & LSM_PROCESS_SCAN_EXECUTABLE) != 0U) {
        WCHAR path[LSM_PATH_LEN];
        DWORD length = (DWORD)(sizeof(path) / sizeof(path[0]));
        info->executable[0] = '\0';
        if (QueryFullProcessImageNameW(process, 0U, path, &length) &&
            length < sizeof(path) / sizeof(path[0])) {
            path[length] = L'\0';
            wide_to_utf8(path, info->executable, sizeof(info->executable));
        }
    }

    if ((scan_flags & LSM_PROCESS_SCAN_HANDLE_COUNT) != 0U) {
        DWORD handle_count = 0U;
        info->handle_count_available =
            GetProcessHandleCount(process, &handle_count) != FALSE;
        if (info->handle_count_available)
            info->handle_count = (unsigned)handle_count;
    }
}

static bool populate_process_metrics(LsmProcessBackend *backend,
                                     HANDLE process,
                                     LsmProcessInfo *info,
                                     uint64_t system_delta,
                                     uint64_t now_ms,
                                     uint64_t now_epoch,
                                     unsigned scan_flags)
{
    if (!backend || !process || !info) return false;

    int64_t start_epoch = 0;
    const uint64_t cpu_time = process_cpu_time_100ns(
        process, &info->instance_id, &start_epoch);
    info->start_time_epoch = start_epoch;
    info->cpu_time_seconds = cpu_time / 10000000ULL;
    info->cpu_time_nanoseconds =
        infiltratr_u64_multiply_saturating(cpu_time, 100ULL);

    if (start_epoch > 0)
        info->elapsed_seconds = now_epoch >= (uint64_t)start_epoch
            ? now_epoch - (uint64_t)start_epoch : 0U;

    LsmWindowsProcessSample *sample =
        find_or_create_sample(backend, (DWORD)info->pid);
    if (!sample) return false;
    const bool same_instance =
        sample->instance_id != 0U &&
        sample->instance_id == info->instance_id;

    PROCESS_MEMORY_COUNTERS_EX memory;
    memset(&memory, 0, sizeof(memory));
    if (GetProcessMemoryInfo(
            process, (PROCESS_MEMORY_COUNTERS *)&memory,
            (DWORD)sizeof(memory))) {
        info->rss_bytes = (uint64_t)memory.WorkingSetSize;
        info->memory_percent = infiltratr_percent_u64(
            info->rss_bytes, backend->total_memory_bytes);
        info->page_faults = (uint64_t)memory.PageFaultCount;
    }

    IO_COUNTERS io;
    memset(&io, 0, sizeof(io));
    if (GetProcessIoCounters(process, &io)) {
        info->read_bytes = (uint64_t)io.ReadTransferCount;
        info->write_bytes = (uint64_t)io.WriteTransferCount;
        info->io_totals_available = true;
    }
    info->io_rate_available = false;

    const DWORD priority_class = GetPriorityClass(process);
    if (priority_class != 0U)
        info->priority = priority_from_class(priority_class);

    if (same_instance && sample->account_available) {
        infiltratr_copy_string(
            info->account_identity, sizeof(info->account_identity),
            sample->account_identity);
        infiltratr_copy_string(
            info->user, sizeof(info->user), sample->user);
        info->owned_by_current_user = sample->owned_by_current_user;
        if (!info->user[0] &&
            populate_process_account(backend, process, info) &&
            info->user[0])
            infiltratr_copy_string(
                sample->user, sizeof(sample->user), info->user);
    } else {
        sample->account_available = false;
        sample->account_identity[0] = '\0';
        sample->user[0] = '\0';
        sample->owned_by_current_user = false;
        if (populate_process_account(backend, process, info)) {
            infiltratr_copy_string(
                sample->account_identity, sizeof(sample->account_identity),
                info->account_identity);
            infiltratr_copy_string(
                sample->user, sizeof(sample->user), info->user);
            sample->owned_by_current_user = info->owned_by_current_user;
            sample->account_available = info->account_identity[0] != '\0';
        }
    }
    populate_optional_process_fields(process, info, scan_flags);

    if (same_instance) {
        if (cpu_time >= sample->cpu_time_100ns)
            info->cpu_percent = lsm_process_cpu_total_percent(
                cpu_time - sample->cpu_time_100ns, system_delta);

        if (info->io_totals_available && sample->io_available &&
            now_ms > sample->sampled_at_ms) {
            const double elapsed =
                (double)(now_ms - sample->sampled_at_ms) / 1000.0;
            if (elapsed > 0.0) {
                const bool read_ok = infiltratr_u64_counter_rate(
                    info->read_bytes, sample->read_bytes, 1.0L, elapsed,
                    &info->read_bytes_per_sec);
                const bool write_ok = infiltratr_u64_counter_rate(
                    info->write_bytes, sample->write_bytes, 1.0L, elapsed,
                    &info->write_bytes_per_sec);
                info->io_rate_available = read_ok && write_ok;
            }
        }
    }

    sample->instance_id = info->instance_id;
    sample->cpu_time_100ns = cpu_time;
    if (info->io_totals_available) {
        sample->read_bytes = info->read_bytes;
        sample->write_bytes = info->write_bytes;
    }
    sample->io_available = info->io_totals_available;
    sample->sampled_at_ms = now_ms;
    sample->generation = backend->generation;
    return true;
}

LsmProcessBackend *lsm_process_backend_create(void)
{
    LsmProcessBackend *backend = calloc(1U, sizeof(*backend));
    if (!backend) return NULL;

    backend->current_user_sid = copy_process_user_sid(GetCurrentProcess());
    if (!backend->current_user_sid) {
        free(backend);
        return NULL;
    }

    MEMORYSTATUSEX memory;
    memset(&memory, 0, sizeof(memory));
    memory.dwLength = (DWORD)sizeof(memory);
    if (GlobalMemoryStatusEx(&memory))
        backend->total_memory_bytes = (uint64_t)memory.ullTotalPhys;

    backend->previous_system_cpu_100ns = system_cpu_time_100ns();
    return backend;
}

void lsm_process_backend_destroy(LsmProcessBackend *backend)
{
    if (!backend) return;
    free(backend->accounts);
    free(backend->sample_backup);
    free(backend->samples);
    free(backend->current_user_sid);
    free(backend);
}

size_t lsm_process_scan(LsmProcessBackend *backend,
                        LsmProcessInfo **out_processes,
                        unsigned scan_flags)
{
    if (!backend || !out_processes) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0U;
    }
    *out_processes = NULL;

    const uint64_t system_cpu = system_cpu_time_100ns();
    uint64_t system_delta = 0U;
    (void)infiltratr_u64_counter_delta(
        system_cpu, backend->previous_system_cpu_100ns, &system_delta);
    const uint64_t now_ms = (uint64_t)GetTickCount64();
    FILETIME now_filetime;
    GetSystemTimeAsFileTime(&now_filetime);
    const uint64_t now_seconds =
        filetime_value(now_filetime) / 10000000ULL;
    const uint64_t windows_to_unix = 11644473600ULL;
    const uint64_t now_epoch =
        now_seconds >= windows_to_unix
            ? now_seconds - windows_to_unix : 0U;

    const size_t original_sample_count = backend->sample_count;
    const unsigned original_generation = backend->generation;
    if (original_sample_count > backend->sample_backup_capacity &&
        !infiltratr_array_reserve(
            (void **)&backend->sample_backup,
            &backend->sample_backup_capacity,
            sizeof(*backend->sample_backup), original_sample_count, 256U)) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return 0U;
    }
    LsmWindowsProcessSample *sample_backup = backend->sample_backup;
    if (original_sample_count > 0U)
        memcpy(sample_backup, backend->samples,
               original_sample_count * sizeof(*sample_backup));

    backend->generation++;
    if (backend->generation == 0U) {
        for (size_t index = 0U; index < backend->sample_count; index++)
            backend->samples[index].generation = 0U;
        backend->generation = 1U;
    }

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0U);
    if (snapshot == INVALID_HANDLE_VALUE) {
        if (sample_backup)
            memcpy(backend->samples, sample_backup,
                   original_sample_count * sizeof(*sample_backup));
        backend->sample_count = original_sample_count;
        backend->generation = original_generation;
        return 0U;
    }

    LsmProcessInfo *processes = NULL;
    size_t count = 0U;
    size_t capacity = 0U;
    bool scan_failed = false;
    DWORD scan_error = ERROR_SUCCESS;

    PROCESSENTRY32W entry;
    memset(&entry, 0, sizeof(entry));
    entry.dwSize = (DWORD)sizeof(entry);
    SetLastError(ERROR_SUCCESS);
    BOOL have_entry = Process32FirstW(snapshot, &entry);
    while (have_entry) {
        if (!infiltratr_array_reserve((void **)&processes, &capacity,
                                      sizeof(*processes), count + 1U, 256U)) {
            scan_failed = true;
            scan_error = ERROR_NOT_ENOUGH_MEMORY;
            break;
        }

        LsmProcessInfo *info = &processes[count];
        memset(info, 0, sizeof(*info));
        info->pid = (LsmProcessId)entry.th32ProcessID;
        info->ppid = (LsmProcessId)entry.th32ParentProcessID;
        info->threads = (unsigned)entry.cntThreads;
        info->priority = LSM_PROCESS_PRIORITY_NORMAL;
        wide_to_utf8(entry.szExeFile, info->name, sizeof(info->name));
        infiltratr_copy_string(info->state, sizeof(info->state), "Unknown");

        HANDLE process = open_process_for_query(entry.th32ProcessID);
        if (process) {
            if (!populate_process_metrics(
                    backend, process, info, system_delta, now_ms,
                    now_epoch, scan_flags)) {
                CloseHandle(process);
                scan_failed = true;
                scan_error = ERROR_NOT_ENOUGH_MEMORY;
                break;
            }
            CloseHandle(process);
        }

        count++;
        SetLastError(ERROR_SUCCESS);
        have_entry = Process32NextW(snapshot, &entry);
    }

    if (!scan_failed) {
        const DWORD enumeration_error = GetLastError();
        if (!have_entry && enumeration_error != ERROR_SUCCESS &&
            enumeration_error != ERROR_NO_MORE_FILES) {
            scan_failed = true;
            scan_error = enumeration_error;
        }
    }
    CloseHandle(snapshot);

    if (scan_failed) {
        free(processes);
        if (sample_backup)
            memcpy(backend->samples, sample_backup,
                   original_sample_count * sizeof(*sample_backup));
        backend->sample_count = original_sample_count;
        backend->generation = original_generation;
        SetLastError(scan_error);
        return 0U;
    }

    backend->previous_system_cpu_100ns = system_cpu;
    prune_process_samples(backend);
    if (count > 1U)
        qsort(processes, count, sizeof(*processes),
              compare_process_identity);

    if (count == 0U) {
        free(processes);
        processes = calloc(1U, sizeof(*processes));
        if (!processes) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return 0U;
        }
    }
    *out_processes = processes;
    return count;
}

bool lsm_process_identity_matches(LsmProcessId pid,
                                  LsmProcessInstanceId instance_id)
{
    DWORD native = 0U;
    if (!native_pid(pid, &native) || instance_id == 0U)
        return false;

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, native);
    if (!process) return false;

    LsmProcessInstanceId current_instance = 0U;
    const uint64_t cpu_time = process_cpu_time_100ns(
        process, &current_instance, NULL);
    (void)cpu_time;
    CloseHandle(process);
    return current_instance != 0U && current_instance == instance_id;
}

bool lsm_process_enrich(LsmProcessId pid, LsmProcessInfo *process,
                        unsigned scan_flags)
{
    DWORD native = 0U;
    if (!process || !native_pid(pid, &native) ||
        process->instance_id == 0U ||
        process->pid != pid ||
        !lsm_process_identity_matches(pid, process->instance_id))
        return false;

    HANDLE handle = open_process_for_query(native);
    if (!handle) return false;
    populate_optional_process_fields(handle, process, scan_flags);
    CloseHandle(handle);
    return lsm_process_identity_matches(pid, process->instance_id);
}

static bool unsupported_process_operation(void)
{
    SetLastError(ERROR_NOT_SUPPORTED);
    return false;
}

/* Acquire the actual process object, not just a checked numeric PID. */
static HANDLE open_control_process(LsmProcessId pid,
                                   LsmProcessInstanceId instance_id,
                                   DWORD access)
{
    DWORD native = 0U;
    if (!native_pid(pid, &native) || instance_id == 0U) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    HANDLE process = OpenProcess(
        access | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, native);
    if (!process) return NULL;
    LsmProcessInstanceId observed = 0U;
    (void)process_cpu_time_100ns(process, &observed, NULL);
    if (observed != instance_id ||
        WaitForSingleObject(process, 0U) != WAIT_TIMEOUT) {
        CloseHandle(process);
        SetLastError(ERROR_NOT_FOUND);
        return NULL;
    }
    return process;
}

static bool finish_control(HANDLE process, bool success)
{
    const DWORD error = success ? ERROR_SUCCESS : GetLastError();
    CloseHandle(process);
    SetLastError(error);
    return success;
}

bool lsm_process_set_priority(LsmProcessId pid,
                              LsmProcessInstanceId instance_id,
                              LsmProcessPriority priority)
{
    DWORD native = 0U;
    switch (priority) {
        case LSM_PROCESS_PRIORITY_HIGH: native = HIGH_PRIORITY_CLASS; break;
        case LSM_PROCESS_PRIORITY_ABOVE_NORMAL: native = ABOVE_NORMAL_PRIORITY_CLASS; break;
        case LSM_PROCESS_PRIORITY_NORMAL: native = NORMAL_PRIORITY_CLASS; break;
        case LSM_PROCESS_PRIORITY_BELOW_NORMAL: native = BELOW_NORMAL_PRIORITY_CLASS; break;
        case LSM_PROCESS_PRIORITY_LOW: native = IDLE_PRIORITY_CLASS; break;
        default:
            SetLastError(ERROR_INVALID_PARAMETER);
            return false;
    }
    HANDLE process = open_control_process(pid, instance_id, PROCESS_SET_INFORMATION);
    if (!process) return false;
    return finish_control(process, SetPriorityClass(process, native) != FALSE);
}

bool lsm_process_set_nice(LsmProcessId pid,
                          LsmProcessInstanceId instance_id,
                          int nice_value)
{
    (void)pid;
    (void)instance_id;
    (void)nice_value;
    return unsupported_process_operation();
}

/* The Win7-compatible build resolves the documented Windows 10+ power
 * policy ABI at runtime. ProcessPowerThrottling is information class 4;
 * version 1 contains three ULONGs. No IO-priority change is implied. */
typedef struct {
    ULONG version;
    ULONG control_mask;
    ULONG state_mask;
} LsmWindowsPowerPolicy;
typedef BOOL (WINAPI *LsmWindowsProcessInformation)(HANDLE, int, LPVOID, DWORD);

enum { LSM_POWER_THROTTLING_CLASS = 4, LSM_POWER_EXECUTION_SPEED = 1,
       LSM_WINDOWS_EFFICIENCY_CAPACITY = 256 };

typedef struct {
    HANDLE process;
    DWORD pid;
    LsmProcessInstanceId instance;
    DWORD priority;
    LsmWindowsPowerPolicy power;
    bool priority_changed;
    bool power_changed;
    bool active;
} LsmWindowsEfficiencyRestore;

static SRWLOCK efficiency_lock = SRWLOCK_INIT;
static LsmWindowsEfficiencyRestore efficiency_states[LSM_WINDOWS_EFFICIENCY_CAPACITY];

static LsmWindowsProcessInformation power_policy_function(const char *name)
{
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    FARPROC raw = kernel ? GetProcAddress(kernel, name) : NULL;
    LsmWindowsProcessInformation function = NULL;
    _Static_assert(sizeof(function) == sizeof(raw), "Win32 function pointer ABI");
    if (raw) memcpy(&function, &raw, sizeof(function));
    return function;
}

static void release_efficiency_state(LsmWindowsEfficiencyRestore *state)
{
    if (state->process) CloseHandle(state->process);
    memset(state, 0, sizeof(*state));
}

static bool restore_efficiency_state(LsmWindowsEfficiencyRestore *state,
                                     LsmWindowsProcessInformation set_policy)
{
    /* Keep outstanding restoration records on partial failure so a retry
     * can restore the actual original policy, never a guessed default. */
    if (state->power_changed) {
        LsmWindowsPowerPolicy original = state->power;
        if (!set_policy(state->process, LSM_POWER_THROTTLING_CLASS,
                        &original, (DWORD)sizeof(original))) return false;
        state->power_changed = false;
    }
    if (state->priority_changed) {
        if (!SetPriorityClass(state->process, state->priority)) return false;
        state->priority_changed = false;
    }
    release_efficiency_state(state);
    return true;
}

bool lsm_process_set_efficiency(LsmProcessId pid,
                                LsmProcessInstanceId instance_id,
                                bool enabled)
{
    HANDLE process = open_control_process(pid, instance_id, PROCESS_SET_INFORMATION);
    if (!process) return false;
    const LsmWindowsProcessInformation get_policy =
        power_policy_function("GetProcessInformation");
    const LsmWindowsProcessInformation set_policy =
        power_policy_function("SetProcessInformation");
    if (!get_policy || !set_policy) {
        SetLastError(ERROR_NOT_SUPPORTED);
        return finish_control(process, false);
    }

    AcquireSRWLockExclusive(&efficiency_lock);
    LsmWindowsEfficiencyRestore *state = NULL, *vacant = NULL;
    for (size_t i = 0U; i < LSM_WINDOWS_EFFICIENCY_CAPACITY; ++i) {
        LsmWindowsEfficiencyRestore *entry = &efficiency_states[i];
        if (entry->process && WaitForSingleObject(entry->process, 0U) == WAIT_OBJECT_0)
            release_efficiency_state(entry);
        if (entry->process && entry->pid == (DWORD)pid &&
            entry->instance == instance_id) state = entry;
        if (!entry->process && !vacant) vacant = entry;
    }

    DWORD failure = ERROR_SUCCESS;
    if (!enabled) {
        if (!state) failure = ERROR_NOT_FOUND;
        else {
            state->active = false;
            if (!restore_efficiency_state(state, set_policy)) failure = GetLastError();
        }
        goto done;
    }
    if (state) {
        /* A repeated enable must not replace the original restore record. */
        LsmWindowsPowerPolicy current = {1U, 0U, 0U};
        if (!state->active) failure = ERROR_RETRY;
        else if (!get_policy(process, LSM_POWER_THROTTLING_CLASS,
                             &current, (DWORD)sizeof(current))) failure = GetLastError();
        else if (GetPriorityClass(process) != IDLE_PRIORITY_CLASS ||
                 !(current.control_mask & LSM_POWER_EXECUTION_SPEED) ||
                 !(current.state_mask & LSM_POWER_EXECUTION_SPEED)) failure = ERROR_RETRY;
        goto done;
    }
    if (!vacant) {
        failure = ERROR_NOT_ENOUGH_MEMORY;
        goto done;
    }
    const DWORD priority = GetPriorityClass(process);
    if (!priority) {
        failure = GetLastError();
        goto done;
    }
    /* Restoring realtime priority can require an additional privilege. */
    if (priority == REALTIME_PRIORITY_CLASS) {
        failure = ERROR_ACCESS_DENIED;
        goto done;
    }
    LsmWindowsPowerPolicy original = {1U, 0U, 0U};
    if (!get_policy(process, LSM_POWER_THROTTLING_CLASS,
                    &original, (DWORD)sizeof(original))) {
        failure = GetLastError();
        goto done;
    }
    state = vacant;
    state->pid = (DWORD)pid;
    state->instance = instance_id;
    state->priority = priority;
    state->power = original;
    /* Transfer the verified handle to the restore record. */
    state->process = process;
    process = NULL;
    if (priority != IDLE_PRIORITY_CLASS) {
        if (!SetPriorityClass(state->process, IDLE_PRIORITY_CLASS)) {
            failure = GetLastError();
            release_efficiency_state(state);
            goto done;
        }
        state->priority_changed = true;
    }
    LsmWindowsPowerPolicy target = original;
    target.control_mask |= LSM_POWER_EXECUTION_SPEED;
    target.state_mask = (original.state_mask & original.control_mask) |
                         LSM_POWER_EXECUTION_SPEED;
    if (!set_policy(state->process, LSM_POWER_THROTTLING_CLASS,
                    &target, (DWORD)sizeof(target))) {
        failure = GetLastError();
        (void)restore_efficiency_state(state, set_policy);
        goto done;
    }
    state->power_changed = true;
    state->active = true;

done:
    ReleaseSRWLockExclusive(&efficiency_lock);
    if (process) CloseHandle(process);
    SetLastError(failure);
    return failure == ERROR_SUCCESS;
}

/* The portable bool array has no processor-group coordinate. Fail closed
 * rather than interpreting a group-relative bit as a global CPU number. */
static bool single_group_affinity(HANDLE process, DWORD_PTR *mask,
                                  DWORD_PTR *system_mask)
{
    if (GetActiveProcessorGroupCount() != 1U)
        return unsupported_process_operation();
    return GetProcessAffinityMask(process, mask, system_mask) != FALSE;
}

size_t lsm_process_affinity_get(LsmProcessId pid,
                                LsmProcessInstanceId instance_id,
                                bool *enabled, size_t capacity)
{
    if (!enabled || capacity == 0U) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0U;
    }
    HANDLE process = open_control_process(pid, instance_id, PROCESS_QUERY_INFORMATION);
    if (!process) return 0U;
    DWORD_PTR mask = 0U, system_mask = 0U;
    if (!single_group_affinity(process, &mask, &system_mask)) {
        (void)finish_control(process, false);
        return 0U;
    }
    size_t count = 0U;
    for (size_t i = 0U; i < sizeof(system_mask) * CHAR_BIT; i++)
        if ((system_mask & ((DWORD_PTR)1U << i)) != 0U) count = i + 1U;
    if (count == 0U || count > capacity) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        (void)finish_control(process, false);
        return 0U;
    }
    for (size_t i = 0U; i < count; i++)
        enabled[i] = (mask & ((DWORD_PTR)1U << i)) != 0U;
    (void)finish_control(process, true);
    return count;
}

bool lsm_process_affinity_set(LsmProcessId pid,
                              LsmProcessInstanceId instance_id,
                              const bool *enabled, size_t count)
{
    if (!enabled || count == 0U || count > sizeof(DWORD_PTR) * CHAR_BIT) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    HANDLE process = open_control_process(pid, instance_id,
        PROCESS_QUERY_INFORMATION | PROCESS_SET_INFORMATION);
    if (!process) return false;
    DWORD_PTR current = 0U, system_mask = 0U, requested = 0U;
    if (!single_group_affinity(process, &current, &system_mask))
        return finish_control(process, false);
    for (size_t i = 0U; i < count; i++)
        if (enabled[i]) requested |= (DWORD_PTR)1U << i;
    if (requested == 0U || (requested & ~system_mask) != 0U) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return finish_control(process, false);
    }
    return finish_control(process,
        SetProcessAffinityMask(process, requested) != FALSE);
}

typedef struct {
    HANDLE process;
    DWORD pid;
    unsigned posted;
    DWORD error;
} LsmGracefulCloseRequest;

/* Post only to windows owned by the verified, still-live process. A normal
 * close request is asynchronous and may be declined by the application. */
static BOOL CALLBACK request_window_close(HWND window, LPARAM argument)
{
    LsmGracefulCloseRequest *request = (LsmGracefulCloseRequest *)argument;
    DWORD owner = 0U;
    if (!GetWindowThreadProcessId(window, &owner) || owner != request->pid ||
        !IsWindowVisible(window)) return TRUE;
    if (WaitForSingleObject(request->process, 0U) != WAIT_TIMEOUT) {
        request->error = ERROR_NOT_FOUND;
        return FALSE;
    }
    if (!PostMessageW(window, WM_CLOSE, 0U, 0)) {
        request->error = GetLastError();
        return FALSE;
    }
    request->posted++;
    return TRUE;
}

static bool graceful_close_process(HANDLE process, DWORD pid)
{
    LsmGracefulCloseRequest request = {.process = process, .pid = pid};
    SetLastError(ERROR_SUCCESS);
    if (!EnumWindows(request_window_close, (LPARAM)&request)) {
        const DWORD error = request.error ? request.error : GetLastError();
        SetLastError(error ? error : ERROR_GEN_FAILURE);
        return false;
    }
    if (request.posted == 0U) {
        SetLastError(ERROR_NOT_SUPPORTED);
        return false;
    }
    return true;
}

/* The Win32 thread APIs do not provide a process-wide transaction. Use
 * the native process suspension operation against the already verified
 * process object, never a sequence of numeric thread IDs that can be reused.
 * Resolve the NT entry points at runtime and report unsupported platforms. */
typedef LONG (NTAPI *LsmNativeSuspendResume)(HANDLE);
typedef ULONG (NTAPI *LsmNativeStatusError)(LONG);

static bool native_suspend_resume(HANDLE process, bool suspend)
{
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return false;
    FARPROC raw_operation = GetProcAddress(ntdll,
        suspend ? "NtSuspendProcess" : "NtResumeProcess");
    FARPROC raw_error = GetProcAddress(ntdll, "RtlNtStatusToDosError");
    if (!raw_operation || !raw_error) return unsupported_process_operation();
    LsmNativeSuspendResume operation;
    LsmNativeStatusError translate_error;
    _Static_assert(sizeof(operation) == sizeof(raw_operation),
                   "Windows native function pointer representation");
    _Static_assert(sizeof(translate_error) == sizeof(raw_error),
                   "Windows native error function pointer representation");
    memcpy(&operation, &raw_operation, sizeof(operation));
    memcpy(&translate_error, &raw_error, sizeof(translate_error));
    const LONG status = operation(process);
    if (status < 0) {
        SetLastError((DWORD)translate_error(status));
        return false;
    }
    return true;
}

static bool control_access(LsmProcessControl action, DWORD *access)
{
    switch (action) {
        case LSM_PROCESS_CONTROL_TERMINATE: *access = 0U; return true;
        case LSM_PROCESS_CONTROL_FORCE_TERMINATE: *access = PROCESS_TERMINATE; return true;
        case LSM_PROCESS_CONTROL_SUSPEND:
        case LSM_PROCESS_CONTROL_RESUME: *access = PROCESS_SUSPEND_RESUME; return true;
        default: SetLastError(ERROR_INVALID_PARAMETER); return false;
    }
}

static bool control_open_process(HANDLE process, DWORD pid, LsmProcessControl action)
{
    switch (action) {
        case LSM_PROCESS_CONTROL_TERMINATE:
            return graceful_close_process(process, pid);
        case LSM_PROCESS_CONTROL_FORCE_TERMINATE:
            return TerminateProcess(process, 1U) != FALSE;
        case LSM_PROCESS_CONTROL_SUSPEND:
        case LSM_PROCESS_CONTROL_RESUME:
            return native_suspend_resume(process, action == LSM_PROCESS_CONTROL_SUSPEND);
        default: SetLastError(ERROR_INVALID_PARAMETER); return false;
    }
}

typedef struct {
    DWORD pid;
    DWORD parent;
    HANDLE process;
    LsmProcessInstanceId identity;
    size_t depth;
    bool excluded;
} LsmWindowsTreeMember;

static int compare_tree_depth(const void *left, const void *right)
{
    const LsmWindowsTreeMember *a = left, *b = right;
    return a->depth < b->depth ? 1 : a->depth > b->depth ? -1 : 0;
}

/* Capture membership before taking any action. Hold the verified native
 * process objects throughout execution so a numeric PID cannot be recycled
 * between discovery and control. A child predating its alleged parent is
 * not that parent's descendant: Tool Help retains historical parent PIDs.
 * If access or identity cannot be established, fail before modifying any
 * target. Like a POSIX process-tree snapshot, this is not a job-object
 * containment guarantee against processes spawned after the snapshot. */
static bool control_tree_attempt(LsmProcessId root_pid,
                                 LsmProcessInstanceId root_instance_id,
                                 LsmProcessControl action,
                                 bool *retry_discovery)
{
    *retry_discovery = false;
    DWORD access = 0U, native = 0U;
    if (!control_access(action, &access) || !native_pid(root_pid, &native))
        return false;
    if (native == GetCurrentProcessId()) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    HANDLE root = open_control_process(root_pid, root_instance_id, access);
    if (!root) return false;
    /* Process creation timestamps have finer resolution than the legacy
     * wall clock. Resolve the precise clock dynamically for compatibility
     * with older Windows versions. A coarse-clock mismatch must not allow
     * a recycled PID to be controlled; retry only before any action. */
    FILETIME before;
    typedef VOID (WINAPI *LsmPreciseFileTime)(LPFILETIME);
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    FARPROC raw_clock = kernel32
        ? GetProcAddress(kernel32, "GetSystemTimePreciseAsFileTime") : NULL;
    if (raw_clock) {
        LsmPreciseFileTime precise_clock;
        _Static_assert(sizeof(precise_clock) == sizeof(raw_clock),
                       "Windows native clock pointer representation");
        memcpy(&precise_clock, &raw_clock, sizeof(precise_clock));
        precise_clock(&before);
    } else {
        GetSystemTimeAsFileTime(&before);
    }
    const uint64_t cutoff = filetime_value(before);
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0U);
    if (snapshot == INVALID_HANDLE_VALUE) return finish_control(root, false);
    LsmWindowsTreeMember *items = NULL;
    size_t count = 0U, capacity = 0U;
    DWORD error = ERROR_SUCCESS;
    PROCESSENTRY32W entry = {0};
    entry.dwSize = (DWORD)sizeof(entry);
    BOOL have = Process32FirstW(snapshot, &entry);
    while (have) {
        if (!infiltratr_array_reserve((void **)&items, &capacity,
                                      sizeof(*items), count + 1U, 256U)) {
            error = ERROR_NOT_ENOUGH_MEMORY;
            break;
        }
        items[count++] = (LsmWindowsTreeMember){
            .pid = entry.th32ProcessID, .parent = entry.th32ParentProcessID};
        have = Process32NextW(snapshot, &entry);
    }
    if (error == ERROR_SUCCESS && GetLastError() != ERROR_NO_MORE_FILES)
        error = GetLastError() ? GetLastError() : ERROR_GEN_FAILURE;
    CloseHandle(snapshot);

    size_t root_index = count;
    for (size_t i = 0U; i < count; i++)
        if (items[i].pid == native) { root_index = i; break; }
    if (error == ERROR_SUCCESS && root_index == count) error = ERROR_NOT_FOUND;
    if (error == ERROR_SUCCESS) {
        items[root_index].process = root;
        items[root_index].identity = root_instance_id;
        items[root_index].depth = 1U;
        root = NULL; /* Ownership transferred into the captured tree. */
    }
    bool progress = true;
    while (error == ERROR_SUCCESS && progress) {
        progress = false;
        for (size_t i = 0U; i < count && error == ERROR_SUCCESS; i++) {
            LsmWindowsTreeMember *item = &items[i];
            if (item->depth || item->excluded || item->pid == 0U) continue;
            for (size_t j = 0U; j < count; j++) {
                const LsmWindowsTreeMember *parent = &items[j];
                if (!parent->depth || item->parent != parent->pid) continue;
                if (item->pid == GetCurrentProcessId()) {
                    error = ERROR_INVALID_PARAMETER;
                    break;
                }
                HANDLE process = OpenProcess(access | PROCESS_QUERY_LIMITED_INFORMATION |
                                             SYNCHRONIZE, FALSE, item->pid);
                if (!process) { error = GetLastError(); break; }
                LsmProcessInstanceId identity = 0U;
                (void)process_cpu_time_100ns(process, &identity, NULL);
                if (identity == 0U || identity > cutoff ||
                    WaitForSingleObject(process, 0U) != WAIT_TIMEOUT) {
                    CloseHandle(process);
                    error = ERROR_RETRY;
                    *retry_discovery = true;
                    break;
                }
                if (identity < parent->identity) {
                    CloseHandle(process);
                    item->excluded = true;
                    break;
                }
                item->process = process;
                item->identity = identity;
                item->depth = parent->depth + 1U;
                progress = true;
                break;
            }
        }
    }
    if (error == ERROR_SUCCESS) {
        qsort(items, count, sizeof(*items), compare_tree_depth);
        for (size_t i = 0U; i < count && items[i].depth; i++) {
            if (WaitForSingleObject(items[i].process, 0U) != WAIT_TIMEOUT) continue;
            if (!control_open_process(items[i].process, items[i].pid, action) &&
                error == ERROR_SUCCESS) {
                error = GetLastError();
                if (!error) error = ERROR_GEN_FAILURE;
            }
        }
    }
    for (size_t i = 0U; i < count; i++)
        if (items[i].process) CloseHandle(items[i].process);
    free(items);
    if (root) CloseHandle(root);
    SetLastError(error);
    return error == ERROR_SUCCESS;
}

bool lsm_process_control_tree(LsmProcessId root_pid,
                              LsmProcessInstanceId root_instance_id,
                              LsmProcessControl action)
{
    /* An unstable snapshot or coarse clock can cause transient discovery
     * failure. Never repeat execution: a previous suspend or resume may
     * already have changed a native suspend count. */
    for (unsigned attempt = 0U; attempt < 4U; attempt++) {
        bool retry = false;
        if (control_tree_attempt(root_pid, root_instance_id, action, &retry))
            return true;
        if (!retry || attempt == 3U) return false;
        Sleep(20U);
    }
    SetLastError(ERROR_RETRY);
    return false;
}

bool lsm_process_control(LsmProcessId pid,
                         LsmProcessInstanceId instance_id,
                         LsmProcessControl action)
{
    DWORD access = 0U;
    if (!control_access(action, &access)) return false;
    if (pid == (LsmProcessId)GetCurrentProcessId()) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    HANDLE process = open_control_process(pid, instance_id, access);
    if (!process) return false;
    return finish_control(process, control_open_process(process, (DWORD)pid, action));
}

void lsm_process_error_message(char *buffer, size_t size)
{
    if (!buffer || size == 0U) return;
    buffer[0] = '\0';

    const DWORD error = GetLastError();
    if (error == ERROR_SUCCESS) {
        (void)snprintf(buffer, size, "%s", "No Windows process error");
        return;
    }

    const DWORD length = FormatMessageA(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        NULL, error, 0U, buffer,
        size > (size_t)UINT32_MAX ? UINT32_MAX : (DWORD)size,
        NULL);
    if (length == 0U) {
        (void)snprintf(
            buffer, size, "Windows error %lu", (unsigned long)error);
        return;
    }

    size_t used = strlen(buffer);
    while (used > 0U &&
           (buffer[used - 1U] == '\r' || buffer[used - 1U] == '\n' ||
            buffer[used - 1U] == ' ')) {
        buffer[--used] = '\0';
    }
}

void lsm_process_list_free(LsmProcessInfo *processes)
{
    free(processes);
}

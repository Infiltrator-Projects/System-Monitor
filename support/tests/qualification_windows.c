// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file qualification_windows.c
 * @brief Production-contract qualification against independent Win32 oracles.
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "monitor_platform.h"
#include "process_backend.h"
#include "windows_process_runtime.h"
#include "windows_volume_view.h"
#include "windows_service_view.h"
#include "windows_user_view.h"
#include "windows_startup_view.h"
#include "windows_history_view.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <tlhelp32.h>
#include <psapi.h>

#define REQUIRE(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "%s:%d: %s failed (Win32 %lu)\n", \
                __func__, __LINE__, #expression, (unsigned long)GetLastError()); \
        return false; \
    } \
} while (0)

static PROCESS_INFORMATION child;

/* Synthetic extent topology tests exercise the actual projection used by
 * the product. The exact artifact separately checks the real system volume. */
static bool volume_projection_contract(void)
{
    LsmMonitor *monitor = calloc(1U, sizeof(*monitor));
    REQUIRE(monitor != NULL);
    const LsmPartitionInfo *rows[4] = {0};
    size_t count = 99U;
    REQUIRE(lsm_windows_volume_view(monitor, rows, 4U, &count));
    REQUIRE(count == 0U);
    monitor->disk_count = 2U;
    monitor->disks[0].partition_count = 2U;
    monitor->disks[1].partition_count = 2U;
    LsmPartitionInfo *first = &monitor->disks[0].partitions[0];
    LsmPartitionInfo *second = &monitor->disks[0].partitions[1];
    LsmPartitionInfo *duplicate = &monitor->disks[1].partitions[0];
    LsmPartitionInfo *third = &monitor->disks[1].partitions[1];
    *first = (LsmPartitionInfo){.device = "Volume-A", .mount_point = "C:\\",
        .filesystem = "NTFS", .usage_known = false};
    *second = (LsmPartitionInfo){.device = "Volume-B", .mount_point = "D:\\",
        .filesystem = "FAT32", .usage_known = true, .total_bytes = 0U};
    *duplicate = (LsmPartitionInfo){.device = "volume-a", .mount_point = "C:\\",
        .filesystem = "NTFS", .usage_known = true,
        .total_bytes = 1000U, .used_bytes = 375U};
    *third = (LsmPartitionInfo){.device = "Volume-C", .filesystem = "N/A"};
    REQUIRE(lsm_windows_volume_view(monitor, rows, 4U, &count));
    REQUIRE(count == 3U && rows[0] == duplicate && rows[1] == second &&
            rows[2] == third && !rows[2]->usage_known);
    REQUIRE(!lsm_windows_volume_view(monitor, rows, 2U, &count) && count == 0U);
    first->usage_known = true;
    first->total_bytes = 1000U;
    first->used_bytes = 374U;
    REQUIRE(!lsm_windows_volume_view(monitor, rows, 4U, &count) && count == 0U);
    first->used_bytes = 375U;
    REQUIRE(lsm_windows_volume_view(monitor, rows, 4U, &count) && count == 3U);
    first->used_bytes = 1001U;
    REQUIRE(!lsm_windows_volume_view(monitor, rows, 4U, &count) && count == 0U);
    first->used_bytes = 375U;
    memset(third->device, 'x', sizeof(third->device));
    REQUIRE(!lsm_windows_volume_view(monitor, rows, 4U, &count) && count == 0U);
    free(monitor);
    return true;
}

static bool telemetry_contract(void)
{
    LsmMonitor *monitor = calloc(1U, sizeof(*monitor));
    REQUIRE(monitor != NULL);
    REQUIRE(lsm_monitor_platform_init(monitor));
    const ULONGLONG deadline = GetTickCount64() + 15000ULL;
    while (monitor->sample_generation < 2U && GetTickCount64() < deadline) {
        REQUIRE(lsm_monitor_platform_update(monitor));
        Sleep(150U);
    }
    REQUIRE(monitor->sample_generation >= 2U);
    MEMORYSTATUSEX memory = {0};
    memory.dwLength = sizeof(memory);
    REQUIRE(GlobalMemoryStatusEx(&memory));
    REQUIRE(monitor->memory.total_bytes == memory.ullTotalPhys);
    REQUIRE(monitor->memory.available_bytes <= monitor->memory.total_bytes);
    REQUIRE(monitor->memory.used_bytes ==
            monitor->memory.total_bytes - monitor->memory.available_bytes);
    REQUIRE(isfinite(monitor->memory.usage_percent) &&
            monitor->memory.usage_percent >= 0.0 && monitor->memory.usage_percent <= 100.0);
    REQUIRE(monitor->cpu.logical_cores > 0U);
    REQUIRE(!monitor->cpu.usage_available ||
        (isfinite(monitor->cpu.usage_percent) &&
         monitor->cpu.usage_percent >= 0.0 && monitor->cpu.usage_percent <= 100.0));
    REQUIRE(monitor->disk_count <= LSM_MAX_DISKS && monitor->net_count <= LSM_MAX_NETS);
    REQUIRE(monitor->gpu_count <= LSM_MAX_GPUS && monitor->npu_count <= LSM_MAX_NPUS);
    lsm_monitor_platform_request_topology_refresh(monitor);
    REQUIRE(lsm_monitor_platform_update(monitor));
    lsm_monitor_platform_destroy(monitor);
    REQUIRE(monitor->backend_state == NULL);
    free(monitor);
    return true;
}

/* Independent Win32 oracle: inspect the disposable child's actual native
 * priority and power policy, not the backend's restoration bookkeeping. */
typedef struct {
    ULONG version;
    ULONG control_mask;
    ULONG state_mask;
} NativePowerState;
typedef BOOL (WINAPI *NativeProcessInformation)(HANDLE, int, LPVOID, DWORD);

static bool efficiency_contract(LsmProcessId pid, LsmProcessInstanceId instance)
{
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    REQUIRE(kernel != NULL);
    FARPROC raw_get = GetProcAddress(kernel, "GetProcessInformation");
    FARPROC raw_set = GetProcAddress(kernel, "SetProcessInformation");
    REQUIRE(raw_get && raw_set);
    NativeProcessInformation query, apply;
    _Static_assert(sizeof(query) == sizeof(raw_get), "Win32 function pointer ABI");
    _Static_assert(sizeof(apply) == sizeof(raw_set), "Win32 function pointer ABI");
    memcpy(&query, &raw_get, sizeof(query));
    memcpy(&apply, &raw_set, sizeof(apply));
    REQUIRE(SetPriorityClass(child.hProcess, ABOVE_NORMAL_PRIORITY_CLASS));
    /* Exercise both an explicitly disabled execution-speed policy and
     * system-managed policy; neither may be restored as an invented default. */
    for (unsigned pass = 0U; pass < 2U; ++pass) {
        NativePowerState seed = {1U, pass == 0U ? 1U : 0U, 0U};
        REQUIRE(apply(child.hProcess, 4, &seed, (DWORD)sizeof(seed)));
        NativePowerState before = {1U, 0U, 0U};
        REQUIRE(query(child.hProcess, 4, &before, (DWORD)sizeof(before)));
        REQUIRE(!lsm_process_set_efficiency(pid, instance, false));
        REQUIRE(!lsm_process_set_efficiency(pid, instance + 1U, true));
        REQUIRE(GetPriorityClass(child.hProcess) == ABOVE_NORMAL_PRIORITY_CLASS);
        NativePowerState observed = {1U, 0U, 0U};
        REQUIRE(query(child.hProcess, 4, &observed, (DWORD)sizeof(observed)));
        REQUIRE(observed.control_mask == before.control_mask &&
                observed.state_mask == before.state_mask);
        REQUIRE(lsm_process_set_efficiency(pid, instance, true));
        REQUIRE(lsm_process_set_efficiency(pid, instance, true));
        REQUIRE(GetPriorityClass(child.hProcess) == IDLE_PRIORITY_CLASS);
        REQUIRE(query(child.hProcess, 4, &observed, (DWORD)sizeof(observed)));
        REQUIRE((observed.control_mask & 1U) && (observed.state_mask & 1U));
        REQUIRE(!lsm_process_set_efficiency(pid, instance + 1U, false));
        REQUIRE(GetPriorityClass(child.hProcess) == IDLE_PRIORITY_CLASS);
        REQUIRE(lsm_process_set_efficiency(pid, instance, false));
        REQUIRE(GetPriorityClass(child.hProcess) == ABOVE_NORMAL_PRIORITY_CLASS);
        REQUIRE(query(child.hProcess, 4, &observed, (DWORD)sizeof(observed)));
        REQUIRE(observed.control_mask == before.control_mask &&
                observed.state_mask == before.state_mask);
        REQUIRE(!lsm_process_set_efficiency(pid, instance, false));
    }
    REQUIRE(SetPriorityClass(child.hProcess, NORMAL_PRIORITY_CLASS));
    puts("PASS: native reversible Windows priority and EcoQoS, stale identity and repeated activation");
    return true;
}

static bool process_contract(void)
{
    char executable[MAX_PATH], command[MAX_PATH + 50];
    DWORD length = GetModuleFileNameA(NULL, executable, MAX_PATH);
    REQUIRE(length > 0U && length < MAX_PATH);
    const int written = snprintf(command, sizeof(command), "\"%s\" --disposable-child", executable);
    REQUIRE(written > 0 && (size_t)written < sizeof(command));
    STARTUPINFOA startup = {0};
    startup.cb = sizeof(startup);
    REQUIRE(CreateProcessA(executable, command, NULL, NULL, FALSE,
                           CREATE_NO_WINDOW, NULL, NULL, &startup, &child));
    FILETIME creation, exit_time, kernel, user;
    REQUIRE(GetProcessTimes(child.hProcess, &creation, &exit_time, &kernel, &user));
    const LsmProcessInstanceId instance = ((uint64_t)creation.dwHighDateTime << 32U) |
        creation.dwLowDateTime;
    const LsmProcessId pid = child.dwProcessId;
    LsmProcessBackend *backend = lsm_process_backend_create();
    REQUIRE(backend != NULL);
    LsmProcessInfo *rows = NULL;
    const size_t count = lsm_process_scan(backend, &rows,
        LSM_PROCESS_SCAN_HANDLE_COUNT | LSM_PROCESS_SCAN_EXECUTABLE);
    bool found = false;
    WCHAR expected_path[LSM_PATH_LEN];
    DWORD path_length = (DWORD)(sizeof(expected_path) / sizeof(expected_path[0]));
    const bool path_available = QueryFullProcessImageNameW(
        child.hProcess, 0U, expected_path, &path_length) != FALSE;
    for (size_t i = 0U; i < count; i++) {
        if (rows[i].pid != pid) continue;
        WCHAR actual_path[LSM_PATH_LEN];
        const int converted = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            rows[i].executable, -1, actual_path,
            (int)(sizeof(actual_path) / sizeof(actual_path[0])));
        found = rows[i].instance_id == instance &&
            rows[i].ppid == (LsmProcessId)GetCurrentProcessId() &&
            rows[i].handle_count_available && rows[i].handle_count > 0U &&
            path_available && converted > 0 &&
            lstrcmpiW(actual_path, expected_path) == 0;
    }
    lsm_process_list_free(rows);
    lsm_process_backend_destroy(backend);
    REQUIRE(found);
    DWORD original = GetPriorityClass(child.hProcess);
    REQUIRE(original != 0U);
    REQUIRE(!lsm_process_set_priority(pid, instance + 1U, LSM_PROCESS_PRIORITY_LOW));
    REQUIRE(GetPriorityClass(child.hProcess) == original);
    REQUIRE(lsm_process_set_priority(pid, instance, LSM_PROCESS_PRIORITY_LOW));
    REQUIRE(GetPriorityClass(child.hProcess) == IDLE_PRIORITY_CLASS);
    REQUIRE(lsm_process_set_priority(pid, instance, LSM_PROCESS_PRIORITY_NORMAL));
    REQUIRE(GetPriorityClass(child.hProcess) == NORMAL_PRIORITY_CLASS);
    if (GetActiveProcessorGroupCount() == 1U) {
        bool enabled[LSM_PROCESS_MAX_CPUS] = {0};
        DWORD_PTR native = 0U, system = 0U;
        REQUIRE(GetProcessAffinityMask(child.hProcess, &native, &system));
        const size_t cpus = lsm_process_affinity_get(pid, instance, enabled, LSM_PROCESS_MAX_CPUS);
        REQUIRE(cpus > 0U && cpus <= sizeof(native) * 8U);
        DWORD_PTR observed = 0U;
        for (size_t i = 0U; i < cpus; i++)
            if (enabled[i]) observed |= (DWORD_PTR)1U << i;
        REQUIRE(observed == native);
        REQUIRE(lsm_process_affinity_set(pid, instance, enabled, cpus));
        memset(enabled, 0, sizeof(enabled));
        REQUIRE(!lsm_process_affinity_set(pid, instance, enabled, cpus));
        REQUIRE(GetProcessAffinityMask(child.hProcess, &observed, &system));
        REQUIRE(observed == native);
    } else {
        puts("NOT QUALIFIED: multi-group affinity requires a group-aware contract.");
    }
    REQUIRE(efficiency_contract(pid, instance));
    /* SuspendThread returns the previous native thread suspend count.
     * Immediately undo our observation's increment; the net state is intact. */
    REQUIRE(!lsm_process_control(pid, instance + 1U, LSM_PROCESS_CONTROL_SUSPEND));
    DWORD prior = SuspendThread(child.hThread);
    REQUIRE(prior != (DWORD)-1);
    REQUIRE(ResumeThread(child.hThread) == prior + 1U);
    REQUIRE(prior == 0U);
    REQUIRE(lsm_process_control(pid, instance, LSM_PROCESS_CONTROL_SUSPEND));
    prior = SuspendThread(child.hThread);
    REQUIRE(prior != (DWORD)-1);
    REQUIRE(ResumeThread(child.hThread) == prior + 1U);
    REQUIRE(prior == 1U);
    REQUIRE(!lsm_process_control(pid, instance + 1U, LSM_PROCESS_CONTROL_RESUME));
    prior = SuspendThread(child.hThread);
    REQUIRE(prior != (DWORD)-1);
    REQUIRE(ResumeThread(child.hThread) == prior + 1U);
    REQUIRE(prior == 1U);
    REQUIRE(lsm_process_control(pid, instance, LSM_PROCESS_CONTROL_RESUME));
    prior = SuspendThread(child.hThread);
    REQUIRE(prior != (DWORD)-1);
    REQUIRE(ResumeThread(child.hThread) == prior + 1U);
    REQUIRE(prior == 0U);
    REQUIRE(!lsm_process_control(pid, instance, LSM_PROCESS_CONTROL_TERMINATE));
    REQUIRE(GetLastError() == ERROR_NOT_SUPPORTED);
    REQUIRE(WaitForSingleObject(child.hProcess, 0U) == WAIT_TIMEOUT);
    REQUIRE(!lsm_process_control(pid, instance + 1U, LSM_PROCESS_CONTROL_FORCE_TERMINATE));
    REQUIRE(WaitForSingleObject(child.hProcess, 0U) == WAIT_TIMEOUT);
    REQUIRE(lsm_process_control(pid, instance, LSM_PROCESS_CONTROL_FORCE_TERMINATE));
    REQUIRE(WaitForSingleObject(child.hProcess, 5000U) == WAIT_OBJECT_0);
    return true;
}

static LRESULT CALLBACK disposable_window_proc(HWND window, UINT message,
                                                WPARAM wparam, LPARAM lparam)
{
    if (message == WM_CLOSE) {
        DestroyWindow(window);
        return 0;
    }
    if (message == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

static int disposable_window_main(void)
{
    HINSTANCE instance = GetModuleHandleW(NULL);
    WNDCLASSW wc = {0};
    wc.hInstance = instance;
    wc.lpfnWndProc = disposable_window_proc;
    wc.lpszClassName = L"SystemMonitorQualificationWindow";
    if (!RegisterClassW(&wc)) return EXIT_FAILURE;
    wchar_t title[80];
    (void)swprintf(title, sizeof(title) / sizeof(title[0]),
                   L"Qualification PID %lu", (unsigned long)GetCurrentProcessId());
    HWND window = CreateWindowExW(0U, wc.lpszClassName, title,
        WS_OVERLAPPEDWINDOW, 0, 0, 240, 160, NULL, NULL, instance, NULL);
    if (!window) return EXIT_FAILURE;
    ShowWindow(window, SW_SHOWNOACTIVATE);
    MSG message;
    BOOL status;
    while ((status = GetMessageW(&message, NULL, 0U, 0U)) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return status == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

static bool graceful_close_contract(void)
{
    char executable[MAX_PATH], command[MAX_PATH + 50];
    DWORD length = GetModuleFileNameA(NULL, executable, MAX_PATH);
    REQUIRE(length > 0U && length < MAX_PATH);
    const int written = snprintf(command, sizeof(command),
        "\"%s\" --disposable-window", executable);
    REQUIRE(written > 0 && (size_t)written < sizeof(command));
    STARTUPINFOA startup = {0};
    startup.cb = sizeof(startup);
    REQUIRE(CreateProcessA(executable, command, NULL, NULL, FALSE,
                           CREATE_NO_WINDOW, NULL, NULL, &startup, &child));
    wchar_t title[80];
    (void)swprintf(title, sizeof(title) / sizeof(title[0]),
                   L"Qualification PID %lu", (unsigned long)child.dwProcessId);
    HWND window = NULL;
    const ULONGLONG deadline = GetTickCount64() + 10000ULL;
    while (GetTickCount64() < deadline) {
        window = FindWindowW(L"SystemMonitorQualificationWindow", title);
        if (window && IsWindowVisible(window)) break;
        Sleep(20U);
    }
    REQUIRE(window != NULL && IsWindowVisible(window));
    DWORD owner = 0U;
    REQUIRE(GetWindowThreadProcessId(window, &owner) != 0U);
    REQUIRE(owner == child.dwProcessId);
    FILETIME creation, exit_time, kernel, user;
    REQUIRE(GetProcessTimes(child.hProcess, &creation, &exit_time, &kernel, &user));
    const LsmProcessInstanceId identity =
        ((uint64_t)creation.dwHighDateTime << 32U) | creation.dwLowDateTime;
    REQUIRE(!lsm_process_control(owner, identity + 1U, LSM_PROCESS_CONTROL_TERMINATE));
    REQUIRE(WaitForSingleObject(child.hProcess, 100U) == WAIT_TIMEOUT);
    REQUIRE(lsm_process_control(owner, identity, LSM_PROCESS_CONTROL_TERMINATE));
    REQUIRE(WaitForSingleObject(child.hProcess, 5000U) == WAIT_OBJECT_0);
    DWORD exit_code = 1U;
    REQUIRE(GetExitCodeProcess(child.hProcess, &exit_code));
    REQUIRE(exit_code == 0U);
    return true;
}

static HANDLE tree_job;
static PROCESS_INFORMATION tree_root;
static HANDLE tree_leaf;
static HANDLE tree_leaf_thread;

static DWORD find_native_child(DWORD parent)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0U);
    if (snapshot == INVALID_HANDLE_VALUE) return 0U;
    PROCESSENTRY32W entry = {0};
    entry.dwSize = (DWORD)sizeof(entry);
    DWORD found = 0U;
    for (BOOL have = Process32FirstW(snapshot, &entry); have;
         have = Process32NextW(snapshot, &entry)) {
        if (entry.th32ParentProcessID == parent) {
            found = entry.th32ProcessID;
            break;
        }
    }
    CloseHandle(snapshot);
    return found;
}

static HANDLE open_native_thread(DWORD pid)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0U);
    if (snapshot == INVALID_HANDLE_VALUE) return NULL;
    THREADENTRY32 entry = {0};
    entry.dwSize = (DWORD)sizeof(entry);
    HANDLE thread = NULL;
    for (BOOL have = Thread32First(snapshot, &entry); have;
         have = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != pid) continue;
        thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_QUERY_LIMITED_INFORMATION,
                            FALSE, entry.th32ThreadID);
        if (thread && GetProcessIdOfThread(thread) == pid) break;
        if (thread) CloseHandle(thread);
        thread = NULL;
    }
    CloseHandle(snapshot);
    return thread;
}

static bool tree_contract(void)
{
    /* A kill-on-close job guarantees cleanup even on an assertion failure. */
    tree_job = CreateJobObjectW(NULL, NULL);
    REQUIRE(tree_job != NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    REQUIRE(SetInformationJobObject(tree_job, JobObjectExtendedLimitInformation,
                                    &limits, sizeof(limits)));
    char executable[MAX_PATH], command[MAX_PATH + 50];
    DWORD length = GetModuleFileNameA(NULL, executable, MAX_PATH);
    REQUIRE(length > 0U && length < MAX_PATH);
    const int written = snprintf(command, sizeof(command),
        "\"%s\" --disposable-tree", executable);
    REQUIRE(written > 0 && (size_t)written < sizeof(command));
    STARTUPINFOA startup = {0};
    startup.cb = sizeof(startup);
    REQUIRE(CreateProcessA(executable, command, NULL, NULL, FALSE,
                           CREATE_SUSPENDED | CREATE_NO_WINDOW,
                           NULL, NULL, &startup, &tree_root));
    REQUIRE(AssignProcessToJobObject(tree_job, tree_root.hProcess));
    REQUIRE(ResumeThread(tree_root.hThread) == 1U);
    DWORD leaf_pid = 0U;
    const ULONGLONG deadline = GetTickCount64() + 10000ULL;
    while (!leaf_pid && GetTickCount64() < deadline) {
        leaf_pid = find_native_child(tree_root.dwProcessId);
        if (!leaf_pid) Sleep(20U);
    }
    REQUIRE(leaf_pid != 0U);
    tree_leaf = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                            FALSE, leaf_pid);
    REQUIRE(tree_leaf != NULL);
    const ULONGLONG thread_deadline = GetTickCount64() + 5000ULL;
    while (!tree_leaf_thread && GetTickCount64() < thread_deadline) {
        tree_leaf_thread = open_native_thread(leaf_pid);
        if (!tree_leaf_thread) Sleep(10U);
    }
    REQUIRE(tree_leaf_thread != NULL);
    FILETIME creation, exit_time, kernel, user;
    REQUIRE(GetProcessTimes(tree_root.hProcess, &creation, &exit_time, &kernel, &user));
    const LsmProcessInstanceId identity =
        ((uint64_t)creation.dwHighDateTime << 32U) | creation.dwLowDateTime;
    REQUIRE(!lsm_process_control_tree(tree_root.dwProcessId, identity + 1U,
                                      LSM_PROCESS_CONTROL_FORCE_TERMINATE));
    REQUIRE(WaitForSingleObject(tree_root.hProcess, 0U) == WAIT_TIMEOUT);
    REQUIRE(WaitForSingleObject(tree_leaf, 0U) == WAIT_TIMEOUT);
    REQUIRE(lsm_process_control_tree(tree_root.dwProcessId, identity,
                                     LSM_PROCESS_CONTROL_SUSPEND));
    DWORD prior = SuspendThread(tree_root.hThread);
    REQUIRE(prior == 1U);
    REQUIRE(ResumeThread(tree_root.hThread) == 2U);
    prior = SuspendThread(tree_leaf_thread);
    REQUIRE(prior == 1U);
    REQUIRE(ResumeThread(tree_leaf_thread) == 2U);
    REQUIRE(lsm_process_control_tree(tree_root.dwProcessId, identity,
                                     LSM_PROCESS_CONTROL_RESUME));
    prior = SuspendThread(tree_root.hThread);
    REQUIRE(prior == 0U);
    REQUIRE(ResumeThread(tree_root.hThread) == 1U);
    prior = SuspendThread(tree_leaf_thread);
    REQUIRE(prior == 0U);
    REQUIRE(ResumeThread(tree_leaf_thread) == 1U);
    REQUIRE(lsm_process_control_tree(tree_root.dwProcessId, identity,
                                     LSM_PROCESS_CONTROL_FORCE_TERMINATE));
    REQUIRE(WaitForSingleObject(tree_root.hProcess, 5000U) == WAIT_OBJECT_0);
    REQUIRE(WaitForSingleObject(tree_leaf, 5000U) == WAIT_OBJECT_0);
    return true;
}

static int disposable_tree_main(void)
{
    char executable[MAX_PATH], command[MAX_PATH + 50];
    DWORD length = GetModuleFileNameA(NULL, executable, MAX_PATH);
    if (length == 0U || length >= MAX_PATH) return EXIT_FAILURE;
    const int written = snprintf(command, sizeof(command),
        "\"%s\" --disposable-child", executable);
    if (written <= 0 || (size_t)written >= sizeof(command)) return EXIT_FAILURE;
    STARTUPINFOA startup = {0};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION leaf = {0};
    if (!CreateProcessA(executable, command, NULL, NULL, FALSE,
                        CREATE_NO_WINDOW, NULL, NULL, &startup, &leaf))
        return EXIT_FAILURE;
    CloseHandle(leaf.hThread);
    (void)WaitForSingleObject(leaf.hProcess, 30000U);
    CloseHandle(leaf.hProcess);
    return EXIT_SUCCESS;
}

static bool worker_contract(void)
{
    LsmWindowsProcessRuntime *runtime = calloc(1U, sizeof(*runtime));
    REQUIRE(runtime != NULL);
    for (unsigned cycle = 0U; cycle < 4U; cycle++) {
        REQUIRE(lsm_windows_process_runtime_start(runtime));
        for (unsigned burst = 0U; burst < 100U; burst++)
            lsm_windows_process_runtime_request(runtime, LSM_PROCESS_SCAN_NONE);
        LsmProcessInfo *rows = NULL;
        size_t count = 0U;
        const ULONGLONG deadline = GetTickCount64() + 8000ULL;
        while (!lsm_windows_process_runtime_take(runtime, &rows, &count) &&
               GetTickCount64() < deadline)
            Sleep(20U);
        REQUIRE(rows != NULL && count > 0U);
        lsm_process_list_free(rows);
        REQUIRE(lsm_windows_process_runtime_stop(runtime));
        REQUIRE(!lsm_windows_process_runtime_available(runtime));
    }
    free(runtime);
    return true;
}

/* The explicit provider holds the real worker inside an uncancellable
 * native event wait. Stop must return within its deadline, retain ownership,
 * refuse restart, and release all resources once the original thread exits. */
typedef struct {
    HANDLE entered, release;
    volatile LONG calls;
} WorkerFixture;

static size_t blocked_worker_scan(LsmProcessBackend *backend,
    LsmProcessInfo **processes, unsigned flags, void *context)
{
    WorkerFixture *fixture = context;
    InterlockedIncrement(&fixture->calls);
    SetEvent(fixture->entered);
    if (WaitForSingleObject(fixture->release, 10000U) != WAIT_OBJECT_0) {
        *processes = NULL;
        return 0U;
    }
    (void)backend;
    (void)flags;
    *processes = calloc(1U, sizeof(**processes));
    return 0U;
}

static bool worker_cancellation_contract(void)
{
    WorkerFixture fixture = {0};
    fixture.entered = CreateEventW(NULL, TRUE, FALSE, NULL);
    fixture.release = CreateEventW(NULL, TRUE, FALSE, NULL);
    REQUIRE(fixture.entered && fixture.release);
    LsmWindowsProcessRuntime runtime = {0};
    DWORD handles_before = 0U, handles_after = 0U;
    REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &handles_before));
    bool okay = lsm_windows_process_runtime_start_with_scan(
        &runtime, blocked_worker_scan, &fixture) &&
        WaitForSingleObject(fixture.entered, 8000U) == WAIT_OBJECT_0;
    if (okay) {
        lsm_windows_process_runtime_request(&runtime, LSM_PROCESS_SCAN_EXECUTABLE);
        lsm_windows_process_runtime_request(&runtime, LSM_PROCESS_SCAN_NONE);
        const ULONGLONG start = GetTickCount64();
        const bool stopped = lsm_windows_process_runtime_stop(&runtime);
        const ULONGLONG duration = GetTickCount64() - start;
        okay = !stopped && duration < 2000U &&
            lsm_windows_process_runtime_abandoned(&runtime) &&
            !lsm_windows_process_runtime_start(&runtime) &&
            InterlockedCompareExchange(&fixture.calls, 0, 0) == 1;
    }
    /* Request shutdown even if initial entry failed, before releasing the
     * provider; otherwise the worker could return to an infinite idle wait. */
    if (runtime.process_thread && !runtime.process_stop_requested)
        (void)lsm_windows_process_runtime_stop(&runtime);
    SetEvent(fixture.release);
    /* The provider has a bounded wait; always reap before returning while
     * its context and synchronization storage are still valid. */
    if (runtime.process_thread)
        (void)WaitForSingleObject(runtime.process_thread, INFINITE);
    okay = lsm_windows_process_runtime_stop(&runtime) && okay;
    okay = !lsm_windows_process_runtime_abandoned(&runtime) &&
           !lsm_windows_process_runtime_available(&runtime) &&
           GetProcessHandleCount(GetCurrentProcess(), &handles_after) &&
           handles_before == handles_after && okay;
    CloseHandle(fixture.entered);
    CloseHandle(fixture.release);
    REQUIRE(okay);
    return true;
}

typedef struct {
    SIZE_T private_bytes;
    DWORD handles, threads;
    uint64_t cpu_100ns;
} WindowsWorkerResources;

static bool windows_worker_resources(WindowsWorkerResources *out)
{
    memset(out, 0, sizeof(*out));
    PROCESS_MEMORY_COUNTERS_EX memory = {0};
    memory.cb = sizeof(memory);
    FILETIME creation, exit_time, kernel, user;
    if (!GetProcessMemoryInfo(GetCurrentProcess(),
            (PROCESS_MEMORY_COUNTERS *)&memory, sizeof(memory)) ||
        !GetProcessHandleCount(GetCurrentProcess(), &out->handles) ||
        !GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user))
        return false;
    out->private_bytes = memory.PrivateUsage;
    out->cpu_100ns = (((uint64_t)kernel.dwHighDateTime << 32U) | kernel.dwLowDateTime) +
                     (((uint64_t)user.dwHighDateTime << 32U) | user.dwLowDateTime);
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0U);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    THREADENTRY32 entry = {0};
    entry.dwSize = sizeof(entry);
    bool okay = Thread32First(snapshot, &entry) != FALSE;
    if (okay) {
        do {
            if (entry.th32OwnerProcessID == GetCurrentProcessId()) ++out->threads;
            entry.dwSize = sizeof(entry);
        } while (Thread32Next(snapshot, &entry));
        okay = GetLastError() == ERROR_NO_MORE_FILES;
    }
    CloseHandle(snapshot);
    return okay && out->threads > 0U;
}

static bool sustained_windows_sample(LsmWindowsProcessRuntime *runtime, unsigned index)
{
    const unsigned flags = index % 4U == 0U ? LSM_PROCESS_SCAN_EXECUTABLE :
                           LSM_PROCESS_SCAN_NONE;
    for (unsigned burst = 0U; burst < 50U; ++burst)
        lsm_windows_process_runtime_request(runtime, flags);
    LsmProcessInfo *rows = NULL;
    size_t count = 0U;
    const ULONGLONG deadline = GetTickCount64() + 4000ULL;
    while (!lsm_windows_process_runtime_take(runtime, &rows, &count) &&
           GetTickCount64() < deadline) Sleep(5U);
    const bool okay = rows && count > 0U;
    lsm_process_list_free(rows);
    Sleep(50U);
    return okay;
}

static bool sustained_windows_worker_contract(void)
{
    WindowsWorkerResources initial = {0}, baseline = {0}, peak = {0},
        end = {0}, final = {0};
    REQUIRE(windows_worker_resources(&initial));
    LsmWindowsProcessRuntime *runtime = calloc(1U, sizeof(*runtime));
    REQUIRE(runtime != NULL);
    bool okay = lsm_windows_process_runtime_start(runtime);
    for (unsigned i = 0U; okay && i < 12U; ++i)
        okay = sustained_windows_sample(runtime, i);
    okay = windows_worker_resources(&baseline) && okay;
    peak = baseline;
    const ULONGLONG start = GetTickCount64();
    for (unsigned i = 0U; okay && i < 120U; ++i) {
        WindowsWorkerResources current;
        okay = sustained_windows_sample(runtime, i) &&
               windows_worker_resources(&current);
        if (okay) {
            if (current.private_bytes > peak.private_bytes) peak.private_bytes = current.private_bytes;
            if (current.handles > peak.handles) peak.handles = current.handles;
            if (current.threads > peak.threads) peak.threads = current.threads;
        }
    }
    const ULONGLONG wall = GetTickCount64() - start;
    okay = windows_worker_resources(&end) && okay;
    const bool stopped = lsm_windows_process_runtime_stop(runtime);
    if (stopped) free(runtime);
    okay = stopped && windows_worker_resources(&final) && okay;
    printf("Windows worker resources: wall=%llu ms CPU=%llu ms private peak delta=%llu bytes handles peak=%lu threads peak=%lu final=%lu\n",
        (unsigned long long)wall,
        (unsigned long long)((end.cpu_100ns - baseline.cpu_100ns) / 10000U),
        (unsigned long long)(peak.private_bytes - baseline.private_bytes),
        (unsigned long)peak.handles, (unsigned long)peak.threads,
        (unsigned long)final.threads);
    REQUIRE(okay && wall >= 6000U && wall < 60000U &&
            end.cpu_100ns >= baseline.cpu_100ns &&
            end.cpu_100ns - baseline.cpu_100ns <= wall * 8000U &&
            peak.private_bytes - baseline.private_bytes <= 64U * 1024U * 1024U &&
            peak.handles <= baseline.handles + 8U &&
            peak.threads <= baseline.threads + 1U &&
            final.handles <= initial.handles + 2U &&
            final.threads <= initial.threads);
    return true;
}

static bool service_inventory_contract(void)
{
    LsmWindowsServiceRow *rows = NULL;
    size_t count = 0U;
    REQUIRE(lsm_windows_services_collect(&rows, &count));
    REQUIRE(rows != NULL && count > 0U);
    SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    REQUIRE(manager != NULL);
    SC_HANDLE eventlog = OpenServiceW(manager, L"EventLog", SERVICE_QUERY_STATUS |
                                                          SERVICE_QUERY_CONFIG);
    REQUIRE(eventlog != NULL);
    SERVICE_STATUS_PROCESS native = {0};
    DWORD needed = 0U;
    REQUIRE(QueryServiceStatusEx(eventlog, SC_STATUS_PROCESS_INFO,
        (BYTE *)&native, (DWORD)sizeof(native), &needed));
    REQUIRE(!QueryServiceConfigW(eventlog, NULL, 0U, &needed));
    REQUIRE(GetLastError() == ERROR_INSUFFICIENT_BUFFER && needed > 0U);
    QUERY_SERVICE_CONFIGW *config = malloc(needed);
    REQUIRE(config != NULL && QueryServiceConfigW(eventlog, config, needed, &needed));
    size_t matches = 0U;
    for (size_t i = 0U; i < count; ++i) {
        REQUIRE(rows[i].name[0] != L'\0');
        if (i > 0U) REQUIRE(wcscmp(rows[i-1U].name, rows[i].name) < 0);
        if (lstrcmpiW(rows[i].name, L"EventLog") == 0) {
            ++matches;
            REQUIRE(rows[i].state == native.dwCurrentState);
            REQUIRE(rows[i].pid == native.dwProcessId);
            REQUIRE(rows[i].start_type == config->dwStartType);
        }
    }
    free(config);
    CloseServiceHandle(eventlog);
    CloseServiceHandle(manager);
    free(rows);
    REQUIRE(matches == 1U);
    REQUIRE(wcscmp(lsm_windows_service_state(SERVICE_RUNNING), L"Running") == 0);
    REQUIRE(wcscmp(lsm_windows_service_start_type(MAXDWORD), L"N/A") == 0);
    return true;
}


/* Register a uniquely named disposable service implemented by this native
 * test executable. No installed host service is started, stopped or changed. */
static SERVICE_STATUS_HANDLE fixture_status_handle;
static HANDLE fixture_stop_event;
static SERVICE_STATUS fixture_status;

static DWORD WINAPI fixture_service_control(DWORD control, DWORD event_type,
                                            LPVOID event_data, LPVOID context)
{
    (void)event_type;
    (void)event_data;
    (void)context;
    if (control == SERVICE_CONTROL_STOP) {
        SetEvent(fixture_stop_event);
        return NO_ERROR;
    }
    return ERROR_CALL_NOT_IMPLEMENTED;
}

static void WINAPI fixture_service_main(DWORD argc, LPWSTR *argv)
{
    if (!argc || !argv || !argv[0]) return;
    fixture_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!fixture_stop_event) return;
    fixture_status_handle = RegisterServiceCtrlHandlerExW(argv[0],
        fixture_service_control, NULL);
    if (fixture_status_handle) {
        fixture_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
        fixture_status.dwCurrentState = SERVICE_RUNNING;
        fixture_status.dwControlsAccepted = SERVICE_ACCEPT_STOP;
        SetServiceStatus(fixture_status_handle, &fixture_status);
        (void)WaitForSingleObject(fixture_stop_event, 60000U);
        fixture_status.dwCurrentState = SERVICE_STOPPED;
        fixture_status.dwControlsAccepted = 0U;
        SetServiceStatus(fixture_status_handle, &fixture_status);
    }
    CloseHandle(fixture_stop_event);
}

static int fixture_service_dispatch(void)
{
    SERVICE_TABLE_ENTRYW table[] = {
        {L"SystemMonitorQualification", fixture_service_main}, {NULL, NULL}
    };
    return StartServiceCtrlDispatcherW(table) ? EXIT_SUCCESS : EXIT_FAILURE;
}

static bool fixture_service_state(SC_HANDLE service, DWORD expected,
                                  DWORD *pid)
{
    SERVICE_STATUS_PROCESS status = {0};
    DWORD needed = 0U;
    if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
            (BYTE *)&status, (DWORD)sizeof(status), &needed)) return false;
    if (pid) *pid = status.dwProcessId;
    return status.dwCurrentState == expected;
}

static bool fixture_service_start_type(SC_HANDLE service, DWORD expected)
{
    DWORD needed = 0U;
    (void)QueryServiceConfigW(service, NULL, 0U, &needed);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || !needed) return false;
    QUERY_SERVICE_CONFIGW *config = malloc(needed);
    if (!config) return false;
    const bool okay = QueryServiceConfigW(service, config, needed, &needed) &&
                      config->dwStartType == expected;
    free(config);
    return okay;
}

static bool service_action_checks(SC_HANDLE service, const wchar_t *name)
{
    DWORD pid = 0U;
    REQUIRE(fixture_service_state(service, SERVICE_STOPPED, NULL));
    REQUIRE(fixture_service_start_type(service, SERVICE_DEMAND_START));
    REQUIRE(lsm_windows_service_action(name, LSM_WINDOWS_SERVICE_START, 15000U));
    REQUIRE(fixture_service_state(service, SERVICE_RUNNING, &pid) && pid != 0U);
    REQUIRE(lsm_windows_service_action(name, LSM_WINDOWS_SERVICE_RESTART, 15000U));
    REQUIRE(fixture_service_state(service, SERVICE_RUNNING, &pid) && pid != 0U);
    REQUIRE(lsm_windows_service_action(name, LSM_WINDOWS_SERVICE_STOP, 15000U));
    REQUIRE(fixture_service_state(service, SERVICE_STOPPED, NULL));
    REQUIRE(lsm_windows_service_action(name, LSM_WINDOWS_SERVICE_AUTOMATIC, 15000U));
    REQUIRE(fixture_service_start_type(service, SERVICE_AUTO_START));
    REQUIRE(lsm_windows_service_action(name, LSM_WINDOWS_SERVICE_DISABLE, 15000U));
    REQUIRE(fixture_service_start_type(service, SERVICE_DISABLED));
    REQUIRE(!lsm_windows_service_action(name, LSM_WINDOWS_SERVICE_START, 15000U));
    REQUIRE(GetLastError() == ERROR_SERVICE_DISABLED);
    REQUIRE(fixture_service_state(service, SERVICE_STOPPED, NULL));
    REQUIRE(lsm_windows_service_action(name, LSM_WINDOWS_SERVICE_MANUAL, 15000U));
    REQUIRE(fixture_service_start_type(service, SERVICE_DEMAND_START));
    REQUIRE(!lsm_windows_service_action(name, (LsmWindowsServiceAction)99, 15000U));
    REQUIRE(GetLastError() == ERROR_INVALID_PARAMETER);
    REQUIRE(fixture_service_start_type(service, SERVICE_DEMAND_START));
    return true;
}

static bool service_action_contract(void)
{
    wchar_t name[128], executable[MAX_PATH], command[MAX_PATH + 80];
    const DWORD length = GetModuleFileNameW(NULL, executable, MAX_PATH);
    REQUIRE(length > 0U && length < MAX_PATH);
    REQUIRE(swprintf(name, 128U, L"SystemMonitorQualification_%lu_%llu",
        (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64()) > 0);
    /* SCM accepts a quoted executable followed by arguments, not escaped
     * literal quote characters. Verify the exact image command before
     * exercising the real start operation. */
    const int command_length = swprintf(command, MAX_PATH + 80U,
        L"\"%ls\" --disposable-service", executable);
    REQUIRE(command_length > 0 && (size_t)command_length < MAX_PATH + 80U);
    REQUIRE(command[0] == L'"' && command[length + 1U] == L'"' &&
            wcscmp(command + length + 2U, L" --disposable-service") == 0);
    REQUIRE(GetFileAttributesW(executable) != INVALID_FILE_ATTRIBUTES);
    SC_HANDLE manager = OpenSCManagerW(NULL, NULL,
        SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
    REQUIRE(manager != NULL);
    SC_HANDLE service = CreateServiceW(manager, name, name,
        SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG | SERVICE_STOP | DELETE,
        SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
        command, NULL, NULL, NULL, NULL, NULL);
    bool okay = false;
    if (service) {
        okay = service_action_checks(service, name);
        if (!fixture_service_state(service, SERVICE_STOPPED, NULL))
            okay = lsm_windows_service_action(name, LSM_WINDOWS_SERVICE_STOP, 15000U) && okay;
        const bool deleted = DeleteService(service) != FALSE;
        CloseServiceHandle(service);
        okay = deleted && okay;
        if (deleted) {
            /* DeleteService marks the object; SCM may keep it visible
             * temporarily (including a disabled state) while handles and
             * the stopped process are being retired. Reject every start
             * after marking, then require independently observed removal
             * and the exact final native error from the production path. */
            const bool rejected = !lsm_windows_service_action(
                name, LSM_WINDOWS_SERVICE_START, 1000U);
            bool removed = false;
            const ULONGLONG deadline = GetTickCount64() + 10000ULL;
            do {
                SC_HANDLE probe = OpenServiceW(manager, name, SERVICE_QUERY_STATUS);
                if (!probe) {
                    const DWORD failure = GetLastError();
                    if (failure == ERROR_SERVICE_DOES_NOT_EXIST) {
                        removed = true;
                        break;
                    }
                    if (failure != ERROR_SERVICE_MARKED_FOR_DELETE) break;
                } else {
                    const bool stopped = fixture_service_state(probe, SERVICE_STOPPED, NULL);
                    CloseServiceHandle(probe);
                    if (!stopped) break;
                }
                Sleep(50U);
            } while (GetTickCount64() < deadline);
            const bool final_rejected = removed && !lsm_windows_service_action(
                name, LSM_WINDOWS_SERVICE_START, 1000U) &&
                GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST;
            okay = rejected && removed && final_rejected && okay;
            if (!okay) fprintf(stderr, "SCM deletion: rejected=%d removed=%d final_rejected=%d\n",
                               rejected, removed, final_rejected);
        }
    }
    CloseServiceHandle(manager);
    REQUIRE(okay);
    return true;
}

/* Native WTS enumeration is an independent oracle for the product rows.
 * Compare a fresh account query for each stable matching native identity;
 * service/listener sessions are not treated as logged-in accounts. */
static bool session_inventory_contract(void)
{
    LsmWindowsSessionRow *rows = NULL;
    size_t count = 0U;
    REQUIRE(lsm_windows_sessions_collect(&rows, &count));
    REQUIRE(rows != NULL && count > 0U);
    PWTS_SESSION_INFOW native = NULL;
    DWORD entries = 0U;
    REQUIRE(WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0U, 1U,
                                 &native, &entries));
    REQUIRE(native != NULL && entries > 0U);
    size_t matches = 0U, checked_accounts = 0U;
    bool okay = true;
    for (size_t i = 0U; i < count; ++i) {
        if (i > 0U && rows[i - 1U].id >= rows[i].id) okay = false;
        for (DWORD j = 0U; j < entries; ++j) {
            if (native[j].SessionId != rows[i].id) continue;
            const wchar_t *station = native[j].pWinStationName
                ? native[j].pWinStationName : L"";
            if (wcscmp(rows[i].station, station) != 0) { okay = false; break; }
            ++matches;
            LPWSTR user = NULL;
            DWORD bytes = 0U;
            if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, rows[i].id,
                                            WTSUserName, &user, &bytes)) {
                if (!rows[i].username_available ||
                    wcscmp(rows[i].username, user && bytes ? user : L"") != 0)
                    okay = false;
                ++checked_accounts;
            }
            if (user) WTSFreeMemory(user);
            break;
        }
    }
    WTSFreeMemory(native);
    free(rows);
    REQUIRE(okay && matches > 0U && checked_accounts > 0U);
    REQUIRE(wcscmp(lsm_windows_session_state(WTSActive), L"Active") == 0);
    REQUIRE(wcscmp(lsm_windows_session_state(WTSDisconnected), L"Disconnected") == 0);
    return true;
}

/* The registry fixture deliberately lives outside every real autostart
 * location. Native Windows registry APIs write the evidence consumed by
 * the production discovery path, including nonterminated values. */
static bool startup_registry_checks(const wchar_t *key, bool unterminated_normalized)
{
    LsmWindowsStartupRow *rows = NULL;
    size_t count = 0U;
    REQUIRE(lsm_windows_startup_collect_registry(HKEY_CURRENT_USER, key, 0U,
        LSM_WINDOWS_STARTUP_USER_RUN, &rows, &count));
    REQUIRE(rows != NULL && count == 4U);
    bool exact = false, expanded = false, invalid = false, unterminated = false;
    for (size_t i = 0U; i < count; ++i) {
        REQUIRE(rows[i].source == LSM_WINDOWS_STARTUP_USER_RUN);
        if (wcscmp(rows[i].name, L"Unicode \x00e9") == 0)
            exact = rows[i].command_available &&
                    wcscmp(rows[i].command, L"\"C:\\Program Files\\fixture.exe\" --test") == 0;
        else if (wcscmp(rows[i].name, L"Expandable") == 0)
            expanded = rows[i].command_available &&
                       wcscmp(rows[i].command, L"%SystemRoot%\\fixture.exe") == 0;
        else if (wcscmp(rows[i].name, L"Malformed") == 0)
            invalid = !rows[i].command_available && !rows[i].command[0];
        else if (wcscmp(rows[i].name, L"Unterminated") == 0)
            unterminated = unterminated_normalized ?
                rows[i].command_available && wcscmp(rows[i].command, L"xy") == 0 :
                !rows[i].command_available && !rows[i].command[0];
    }
    lsm_windows_startup_free(rows, count);
    if (!(exact && expanded && invalid && unterminated))
        fprintf(stderr, "Startup registry oracle: exact=%d expandable=%d malformed=%d unterminated=%d normalized=%d\n",
            exact, expanded, invalid, unterminated, unterminated_normalized);
    REQUIRE(exact && expanded && invalid && unterminated);
    return true;
}

static bool startup_registry_contract(void)
{
    wchar_t key[160];
    REQUIRE(swprintf(key, 160U, L"Software\\SystemMonitorQualification_%lu_%llu",
        (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64()) > 0);
    HKEY fixture = NULL;
    REQUIRE(RegCreateKeyExW(HKEY_CURRENT_USER, key, 0U, NULL, REG_OPTION_NON_VOLATILE,
        KEY_SET_VALUE | KEY_QUERY_VALUE, NULL, &fixture, NULL) == ERROR_SUCCESS);
    static const wchar_t exact[] = L"\"C:\\Program Files\\fixture.exe\" --test";
    static const wchar_t expanded[] = L"%SystemRoot%\\fixture.exe";
    static const wchar_t malformed[] = {L'x', L'\0', L'y', L'\0'};
    static const wchar_t unterminated[] = {L'x', L'y'};
    const DWORD other = 9U;
    const bool prepared =
        RegSetValueExW(fixture, L"Unicode \x00e9", 0U, REG_SZ,
            (const BYTE *)exact, (DWORD)sizeof(exact)) == ERROR_SUCCESS &&
        RegSetValueExW(fixture, L"Expandable", 0U, REG_EXPAND_SZ,
            (const BYTE *)expanded, (DWORD)sizeof(expanded)) == ERROR_SUCCESS &&
        RegSetValueExW(fixture, L"Malformed", 0U, REG_SZ,
            (const BYTE *)malformed, (DWORD)sizeof(malformed)) == ERROR_SUCCESS &&
        RegSetValueExW(fixture, L"Unterminated", 0U, REG_SZ,
            (const BYTE *)unterminated, (DWORD)sizeof(unterminated)) == ERROR_SUCCESS &&
        RegSetValueExW(fixture, L"Not a command", 0U, REG_DWORD,
            (const BYTE *)&other, (DWORD)sizeof(other)) == ERROR_SUCCESS;
    /* The native registry may canonicalize a missing final NUL on write.
     * Inspect actual stored bytes independently; an embedded nonzero suffix
     * is malformed regardless of that behavior. */
    wchar_t raw[16] = {0};
    DWORD bytes = (DWORD)sizeof(raw), type = 0U;
    const bool malformed_stored =
        RegQueryValueExW(fixture, L"Malformed", NULL, &type, (BYTE *)raw, &bytes) == ERROR_SUCCESS &&
        type == REG_SZ && bytes == sizeof(malformed) && memcmp(raw, malformed, sizeof(malformed)) == 0;
    memset(raw, 0, sizeof(raw));
    bytes = (DWORD)sizeof(raw);
    const bool unterminated_stored =
        RegQueryValueExW(fixture, L"Unterminated", NULL, &type, (BYTE *)raw, &bytes) == ERROR_SUCCESS &&
        type == REG_SZ && (bytes == sizeof(unterminated) || bytes == sizeof(unterminated) + sizeof(wchar_t)) &&
        memcmp(raw, unterminated, sizeof(unterminated)) == 0 && raw[2] == L'\0';
    const bool normalized = bytes == sizeof(unterminated) + sizeof(wchar_t);
    RegCloseKey(fixture);
    const bool okay = prepared && malformed_stored && unterminated_stored &&
        startup_registry_checks(key, normalized);
    const bool removed = RegDeleteTreeW(HKEY_CURRENT_USER, key) == ERROR_SUCCESS;
    REQUIRE(okay && removed);
    LsmWindowsStartupRow *rows = NULL;
    size_t count = 99U;
    REQUIRE(lsm_windows_startup_collect_registry(HKEY_CURRENT_USER, key, 0U,
        LSM_WINDOWS_STARTUP_USER_RUN, &rows, &count));
    REQUIRE(!rows && count == 0U);
    return true;
}

static bool startup_folder_contract(void)
{
    wchar_t root[MAX_PATH], directory[MAX_PATH], link[MAX_PATH], ini[MAX_PATH];
    const DWORD length = GetTempPathW(MAX_PATH, root);
    REQUIRE(length > 0U && length < MAX_PATH);
    REQUIRE(GetTempFileNameW(root, L"lsm", 0U, directory) != 0U);
    REQUIRE(DeleteFileW(directory) && CreateDirectoryW(directory, NULL));
    bool okay = false;
    const int a = swprintf(link, MAX_PATH, L"%ls\\fixture.lnk", directory);
    const int b = swprintf(ini, MAX_PATH, L"%ls\\desktop.ini", directory);
    if (a > 0 && a < MAX_PATH && b > 0 && b < MAX_PATH) {
        HANDLE first = CreateFileW(link, GENERIC_WRITE, 0U, NULL, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL, NULL);
        HANDLE second = CreateFileW(ini, GENERIC_WRITE, 0U, NULL, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL, NULL);
        if (first != INVALID_HANDLE_VALUE) CloseHandle(first);
        if (second != INVALID_HANDLE_VALUE) CloseHandle(second);
        if (first != INVALID_HANDLE_VALUE && second != INVALID_HANDLE_VALUE) {
            LsmWindowsStartupRow *rows = NULL;
            size_t count = 0U;
            if (lsm_windows_startup_collect_directory(directory,
                LSM_WINDOWS_STARTUP_USER_FOLDER, &rows, &count)) {
                okay = count == 1U && rows[0].command_available &&
                    wcscmp(rows[0].name, L"fixture.lnk") == 0 &&
                    wcscmp(rows[0].command, link) == 0;
                lsm_windows_startup_free(rows, count);
            }
        }
        (void)DeleteFileW(link);
        (void)DeleteFileW(ini);
    }
    REQUIRE(RemoveDirectoryW(directory) && okay);
    return true;
}

static bool app_history_contract(void)
{
    wchar_t root[MAX_PATH], path[MAX_PATH], lock[MAX_PATH + 8];
    const DWORD length = GetTempPathW(MAX_PATH, root);
    REQUIRE(length > 0 && length < MAX_PATH);
    REQUIRE(GetTempFileNameW(root, L"hsm", 0, path) && DeleteFileW(path));
    REQUIRE(swprintf(lock, MAX_PATH + 8, L"%ls.lock", path) > 0);
    LsmWindowsHistory *history = lsm_windows_history_open(path);
    REQUIRE(history && !lsm_windows_history_open(path));
    LsmProcessInfo sample[2] = {0};
    for (size_t i = 0; i < 2; ++i) {
        sample[i].pid = 100 + i;
        sample[i].instance_id = 50 + i;
        strcpy(sample[i].account_identity, "S-1-5-21-fixture");
        strcpy(sample[i].executable, "C:\\Fixture\\app.exe");
        strcpy(sample[i].name, "app.exe");
        strcpy(sample[i].user, "fixture");
        sample[i].cpu_time_nanoseconds = 100;
        sample[i].read_bytes = 200;
        sample[i].write_bytes = 300;
        sample[i].io_totals_available = true;
        sample[i].rss_bytes = 4096;
    }
    REQUIRE(lsm_windows_history_ingest(history, sample, 2, 1000, 100));
    size_t count = 0;
    const LsmWindowsHistoryRow *rows = lsm_windows_history_rows(history, &count);
    REQUIRE(rows && count == 1 && rows[0].cpu_ns == 0 && rows[0].peak_rss == 8192);
    sample[0].cpu_time_nanoseconds += 700;
    sample[1].cpu_time_nanoseconds += 300;
    sample[0].read_bytes += 100;
    sample[1].write_bytes += 50;
    REQUIRE(lsm_windows_history_ingest(history, sample, 2, 2000, 101));
    REQUIRE(rows[0].cpu_ns == 1000 && rows[0].read_bytes == 100 &&
        rows[0].write_bytes == 50 && rows[0].active_ms == 1000);
    sample[0].instance_id++;
    sample[0].cpu_time_nanoseconds = 90000;
    sample[1].io_totals_available = false;
    sample[1].read_bytes = 0;
    REQUIRE(lsm_windows_history_ingest(history, sample, 2, 3000, 102));
    sample[1].io_totals_available = true;
    sample[1].read_bytes = 90000;
    REQUIRE(lsm_windows_history_ingest(history, sample, 2, 4000, 103));
    REQUIRE(rows[0].cpu_ns == 1000 && rows[0].read_bytes == 100);
    REQUIRE(lsm_windows_history_save(history));
    wchar_t temporary[MAX_PATH + 8];
    REQUIRE(swprintf(temporary, MAX_PATH + 8, L"%ls.tmp", path) > 0);
    REQUIRE(CreateDirectoryW(temporary, NULL));
    sample[0].cpu_time_nanoseconds += 7;
    REQUIRE(lsm_windows_history_ingest(history, sample, 2, 4500, 104));
    REQUIRE(!lsm_windows_history_save(history));
    REQUIRE(RemoveDirectoryW(temporary));
    lsm_windows_history_close(history);
    history = lsm_windows_history_open(path);
    REQUIRE(history);
    rows = lsm_windows_history_rows(history, &count);
    REQUIRE(rows && count == 1 && rows[0].cpu_ns == 1000 &&
        rows[0].read_bytes == 100 && rows[0].write_bytes == 50 && rows[0].peak_rss == 8192);
    REQUIRE(lsm_windows_history_ingest(history, sample, 2, 5000, 104));
    REQUIRE(rows[0].cpu_ns == 1000 && rows[0].read_bytes == 100);
    lsm_windows_history_close(history);
    /* Corrupt the persisted payload independently and require rejection. */
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    REQUIRE(file != INVALID_HANDLE_VALUE);
    REQUIRE(SetFilePointer(file, 24, NULL, FILE_BEGIN) == 24);
    const unsigned char bad = 0xff;
    DWORD wrote = 0;
    REQUIRE(WriteFile(file, &bad, 1, &wrote, NULL) && wrote == 1 && CloseHandle(file));
    REQUIRE(!lsm_windows_history_open(path));
    REQUIRE(DeleteFileW(path) && DeleteFileW(lock));
    return true;
}

static bool native_history_counters(uint64_t *cpu, IO_COUNTERS *io)
{
    FILETIME creation, exit_time, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user) ||
        !GetProcessIoCounters(GetCurrentProcess(), io)) return false;
    *cpu = ((((uint64_t)kernel.dwHighDateTime << 32U) | kernel.dwLowDateTime) +
        (((uint64_t)user.dwHighDateTime << 32U) | user.dwLowDateTime)) * 100U;
    return true;
}

static bool native_history_sample(LsmProcessBackend *backend, LsmProcessInfo *sample)
{
    LsmProcessInfo *rows = NULL;
    const size_t count = lsm_process_scan(backend, &rows, LSM_PROCESS_SCAN_EXECUTABLE);
    bool found = false;
    for (size_t i = 0; i < count; ++i) {
        if (rows[i].pid != GetCurrentProcessId()) continue;
        *sample = rows[i];
        found = sample->instance_id && sample->account_identity[0] &&
            sample->executable[0] && sample->io_totals_available;
        break;
    }
    lsm_process_list_free(rows);
    return found;
}

static bool native_app_history_contract(void)
{
    LsmWindowsHistory *history = lsm_windows_history_open(NULL);
    LsmProcessBackend *backend = lsm_process_backend_create();
    REQUIRE(history && backend);
    uint64_t first_low = 0, first_high = 0, second_low = 0, second_high = 0;
    IO_COUNTERS first_io_low, first_io_high, second_io_low, second_io_high;
    LsmProcessInfo sample = {0};
    REQUIRE(native_history_counters(&first_low, &first_io_low));
    REQUIRE(native_history_sample(backend, &sample));
    REQUIRE(native_history_counters(&first_high, &first_io_high));
    REQUIRE(lsm_windows_history_ingest(history, &sample, 1, 1000, 100));
    wchar_t directory[MAX_PATH], path[MAX_PATH];
    const DWORD length = GetTempPathW(MAX_PATH, directory);
    REQUIRE(length && length < MAX_PATH && GetTempFileNameW(directory, L"ioh", 0, path));
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    REQUIRE(file != INVALID_HANDLE_VALUE);
    unsigned char data[65536];
    memset(data, 0x5a, sizeof(data));
    bool written = true;
    for (unsigned i = 0; i < 16 && written; ++i) {
        DWORD bytes = 0;
        written = WriteFile(file, data, sizeof(data), &bytes, NULL) &&
            bytes == sizeof(data);
    }
    written = FlushFileBuffers(file) && written;
    written = CloseHandle(file) && written;
    REQUIRE(DeleteFileW(path) && written);
    const ULONGLONG until = GetTickCount64() + 250;
    volatile uint64_t arithmetic = 1;
    while (GetTickCount64() < until)
        for (unsigned i = 0; i < 10000; ++i) arithmetic = arithmetic * 3U + i;
    (void)arithmetic;
    REQUIRE(native_history_counters(&second_low, &second_io_low));
    REQUIRE(native_history_sample(backend, &sample));
    REQUIRE(native_history_counters(&second_high, &second_io_high));
    REQUIRE(lsm_windows_history_ingest(history, &sample, 1, 2000, 101));
    size_t count = 0;
    const LsmWindowsHistoryRow *rows = lsm_windows_history_rows(history, &count);
    REQUIRE(rows && count == 1 && second_low > first_high);
    REQUIRE(rows[0].cpu_ns >= second_low - first_high &&
            rows[0].cpu_ns <= second_high - first_low);
    REQUIRE(second_io_low.WriteTransferCount >= first_io_high.WriteTransferCount + 1048576U);
    REQUIRE(rows[0].write_bytes >= second_io_low.WriteTransferCount - first_io_high.WriteTransferCount &&
            rows[0].write_bytes <= second_io_high.WriteTransferCount - first_io_low.WriteTransferCount);
    lsm_process_backend_destroy(backend);
    lsm_windows_history_close(history);
    return true;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--disposable-service") == 0)
        return fixture_service_dispatch();
    if (argc == 2 && strcmp(argv[1], "--disposable-child") == 0) {
        Sleep(30000U);
        return EXIT_SUCCESS;
    }
    if (argc == 2 && strcmp(argv[1], "--disposable-window") == 0)
        return disposable_window_main();
    if (argc == 2 && strcmp(argv[1], "--disposable-tree") == 0)
        return disposable_tree_main();
    if (argc != 1) return EXIT_FAILURE;
    const bool native_history = native_app_history_contract();
    printf("%s: Windows history CPU and I/O workload against native counter brackets\n", native_history ? "PASS" : "FAIL");
    const bool app_history = app_history_contract();
    printf("%s: Windows observed application deltas, PID reuse, missing I/O and durable corruption rejection\n", app_history ? "PASS" : "FAIL");
    const bool startup_registry = startup_registry_contract();
    const bool startup_folder = startup_folder_contract();
    printf("%s: native startup registry string and Startup folder discovery\n",
           startup_registry && startup_folder ? "PASS" : "FAIL");
    const bool sessions = session_inventory_contract();
    printf("%s: native WTS session identities and account availability\n", sessions ? "PASS" : "FAIL");
    const bool services = service_inventory_contract();
    printf("%s: native SCM inventory, service identity, state, PID and startup policy\n",
           services ? "PASS" : "FAIL");
    const bool service_actions = service_action_contract();
    printf("%s: native disposable SCM service start, stop, restart and startup configuration\n",
           service_actions ? "PASS" : "FAIL");
    const bool volumes = volume_projection_contract();
    printf("%s: unique physical-volume projection and invalid snapshot rejection\n",
           volumes ? "PASS" : "FAIL");
    const bool telemetry = telemetry_contract();
    printf("%s: native system telemetry\n", telemetry ? "PASS" : "FAIL");
    const bool processes = process_contract();
    printf("%s: real process control and stale identity protection\n",
           processes ? "PASS" : "FAIL");
    if (child.hProcess) {
        if (WaitForSingleObject(child.hProcess, 0U) == WAIT_TIMEOUT) {
            (void)TerminateProcess(child.hProcess, 1U);
            (void)WaitForSingleObject(child.hProcess, 5000U);
        }
        CloseHandle(child.hProcess);
        CloseHandle(child.hThread);
    }
    memset(&child, 0, sizeof(child));
    const bool graceful = graceful_close_contract();
    printf("%s: native graceful application close and no force fallback\n",
           graceful ? "PASS" : "FAIL");
    if (child.hProcess) {
        if (WaitForSingleObject(child.hProcess, 0U) == WAIT_TIMEOUT) {
            (void)TerminateProcess(child.hProcess, 1U);
            (void)WaitForSingleObject(child.hProcess, 5000U);
        }
        CloseHandle(child.hProcess);
        CloseHandle(child.hThread);
    }
    const bool tree = tree_contract();
    printf("%s: native process tree identity and descendant control\n",
           tree ? "PASS" : "FAIL");
    if (tree_job) CloseHandle(tree_job);
    if (tree_root.hProcess) {
        if (WaitForSingleObject(tree_root.hProcess, 0U) == WAIT_TIMEOUT) {
            (void)TerminateProcess(tree_root.hProcess, 1U);
            (void)WaitForSingleObject(tree_root.hProcess, 5000U);
        }
        CloseHandle(tree_root.hProcess);
        CloseHandle(tree_root.hThread);
    }
    if (tree_leaf_thread) CloseHandle(tree_leaf_thread);
    if (tree_leaf) CloseHandle(tree_leaf);
    const bool sustained = sustained_windows_worker_contract();
    printf("%s: sustained native Windows worker CPU, memory, handles and threads\n", sustained ? "PASS" : "FAIL");
    const bool cancellation = worker_cancellation_contract();
    printf("%s: bounded uncancellable worker stop, retained ownership and native handle recovery\n", cancellation ? "PASS" : "FAIL");
    const bool workers = worker_contract();
    printf("%s: repeated worker lifetime\n", workers ? "PASS" : "FAIL");
    puts("NOT QUALIFIED: Windows App History retention/recording and presentation parity; Startup Apps approval and reversible controls; Users live-session termination and lifetime; Services permission and transition-failure recovery; Details full column/sort/filter parity; File Systems full mount parity and recovery.");
    puts("NOT QUALIFIED: Windows efficiency failure recovery, I/O policy and full tree edge cases.");
    return app_history && native_history && startup_registry && startup_folder && sessions && services && service_actions && volumes && telemetry && processes && graceful && tree && sustained && cancellation && workers ? EXIT_SUCCESS : EXIT_FAILURE;
}

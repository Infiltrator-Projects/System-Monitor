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

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "%s:%d: %s failed (Win32 %lu)\n", \
                __func__, __LINE__, #expression, (unsigned long)GetLastError()); \
        return false; \
    } \
} while (0)

static PROCESS_INFORMATION child;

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
    const size_t count = lsm_process_scan(backend, &rows, LSM_PROCESS_SCAN_HANDLE_COUNT);
    bool found = false;
    for (size_t i = 0U; i < count; i++)
        if (rows[i].pid == pid)
            found = rows[i].instance_id == instance &&
                rows[i].ppid == (LsmProcessId)GetCurrentProcessId();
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
    REQUIRE(!lsm_process_control(pid, instance + 1U, LSM_PROCESS_CONTROL_FORCE_TERMINATE));
    REQUIRE(WaitForSingleObject(child.hProcess, 0U) == WAIT_TIMEOUT);
    REQUIRE(lsm_process_control(pid, instance, LSM_PROCESS_CONTROL_FORCE_TERMINATE));
    REQUIRE(WaitForSingleObject(child.hProcess, 5000U) == WAIT_OBJECT_0);
    return true;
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

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--disposable-child") == 0) {
        Sleep(30000U);
        return EXIT_SUCCESS;
    }
    if (argc != 1) return EXIT_FAILURE;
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
    const bool workers = worker_contract();
    printf("%s: repeated worker lifetime\n", workers ? "PASS" : "FAIL");
    puts("NOT QUALIFIED: Windows App History, Startup Apps, Users, Details, Services, File Systems.");
    puts("NOT QUALIFIED: Windows reversible efficiency, suspend/resume, graceful termination and tree operations.");
    return telemetry && processes && workers ? EXIT_SUCCESS : EXIT_FAILURE;
}

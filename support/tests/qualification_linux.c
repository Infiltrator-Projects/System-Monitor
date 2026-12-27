// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file qualification_linux.c
 * @brief Independent production-contract qualification against native Linux.
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "app.h"
#include "app_internal.h"
#include "history.h"
#include "application_catalog.h"
#include "app_presentation_context.h"
#include "cpu_accounting.h"
#include "disk_accounting.h"
#include "filesystem_inventory.h"
#include "memory_accounting.h"
#include "smbios_memory.h"
#include "npu_telemetry.h"
#include "logitech_hidpp_protocol.h"
#include "history_persistence.h"
#include "process_recorder.h"
#include "sample_history.h"
#include "thermal_policy.h"
#include "gpu_metrics.h"
#include "monitor_platform.h"
#include "pressure.h"
#include "process_backend.h"
#include "process_export.h"
#include "process_scanner.h"
#include "startup_backend.h"
#include "system_snapshot.h"
#include "system_sources.h"
#include "service_backend.h"
#include "user_backend.h"
#include "temporal_presentation.h"
#include <infiltratr/temporal_posix.h>

#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/sysmacros.h>
#include <arpa/inet.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <math.h>
#include <locale.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define REQUIRE(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "%s:%d: %s failed\n", __func__, __LINE__, #expression); \
        return false; \
    } \
} while (0)

static char fixture_root[512];
static pid_t disposable_child = -1;
static atomic_bool hold_remote;
static atomic_uint remote_calls;

static bool path_for(char *out, size_t capacity, const char *name)
{
    const int length = snprintf(out, capacity, "%s/%s", fixture_root, name);
    return length > 0 && (size_t)length < capacity;
}

static bool write_fixture(const char *name, const char *body)
{
    char path[1024];
    if (!path_for(path, sizeof(path), name)) return false;
    return g_file_set_contents(path, body, -1, NULL) != FALSE;
}

static double monotonic_seconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return NAN;
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

static void settle(unsigned milliseconds)
{
    const struct timespec wait = {
        (time_t)(milliseconds / 1000U),
        (long)(milliseconds % 1000U) * 1000000L
    };
    (void)nanosleep(&wait, NULL);
}

static bool approximately(double value, double expected)
{
    return isfinite(value) && fabs(value - expected) < 0.001;
}

static bool percent(double value)
{
    return isfinite(value) && value >= 0.0 && value <= 100.0;
}

static bool accounting_contract(void)
{
    LsmCpuAccountingSample sample = {0};
    LsmCpuAccountingState state = {0};
    LsmCpuInfo cpu = {.logical_cores = 1U};
    REQUIRE(lsm_cpu_accounting_parse(
        "cpu 100 0 20 880 0 0 0 0 50 0\ncpu0 100 0 20 880 0 0 0 0\n", &sample));
    REQUIRE(sample.cpus[0].total == 1000U);
    lsm_cpu_accounting_apply(&cpu, &state, &sample, true, 1.0);
    REQUIRE(!cpu.usage_available);
    REQUIRE(lsm_cpu_accounting_parse(
        "cpu 130 0 30 940 0 0 0 0 60 0\ncpu0 130 0 30 940 0 0 0 0\n", &sample));
    lsm_cpu_accounting_apply(&cpu, &state, &sample, false, 1.0);
    REQUIRE(cpu.usage_available && approximately(cpu.usage_percent, 40.0));
    REQUIRE(approximately(cpu.user_percent, 30.0));
    REQUIRE(approximately(cpu.kernel_percent, 10.0));
    REQUIRE(approximately(cpu.core_usage[0], 40.0));
    REQUIRE(lsm_cpu_accounting_parse("cpu 130 0 30 1040\n", &sample));
    lsm_cpu_accounting_apply(&cpu, &state, &sample, false, 1.0);
    REQUIRE(cpu.usage_available && approximately(cpu.usage_percent, 0.0));
    REQUIRE(lsm_cpu_accounting_parse("cpu 1 0 1 8\n", &sample));
    lsm_cpu_accounting_apply(&cpu, &state, &sample, false, 1.0);
    REQUIRE(!cpu.usage_available);
    REQUIRE(!lsm_cpu_accounting_parse("cpu invalid\n", &sample));

    LsmDiskInfo *disk = calloc(1U, sizeof(*disk));
    REQUIRE(disk != NULL);
    LsmDiskAccountingState disk_state = {0};
    LsmDiskCounters counters = {.read_sectors = 100U, .write_sectors = 200U};
    lsm_disk_accounting_update(disk, &disk_state, &counters, 1.0);
    REQUIRE(isnan(disk->read_bytes_per_sec));
    counters.read_sectors += 4096U;
    counters.write_sectors += 1024U;
    counters.read_operations += 4U;
    counters.read_ms += 20U;
    counters.io_ms += 1000U;
    lsm_disk_accounting_update(disk, &disk_state, &counters, 2.0);
    REQUIRE(approximately(disk->read_bytes_per_sec, 1048576.0));
    REQUIRE(approximately(disk->write_bytes_per_sec, 262144.0));
    REQUIRE(approximately(disk->read_response_ms, 5.0));
    REQUIRE(approximately(disk->active_percent, 50.0));
    counters.read_sectors = 1U;
    lsm_disk_accounting_update(disk, &disk_state, &counters, 2.0);
    REQUIRE(isnan(disk->read_bytes_per_sec));
    free(disk);

    REQUIRE(write_fixture("meminfo",
        "MemTotal: 8192 kB\nMemAvailable: 3072 kB\nMemFree: 1024 kB\n"
        "Cached: 100 kB\nSReclaimable: 20 kB\nSwapTotal: 2048 kB\nSwapFree: 1024 kB\n"));
    char mempath[1024];
    REQUIRE(path_for(mempath, sizeof(mempath), "meminfo"));
    LsmMemoryInfo memory = {.total_bytes = 8192U * 1024U};
    REQUIRE(lsm_memory_accounting_read(mempath, &memory, true));
    REQUIRE(memory.available_bytes == 3072U * 1024U);
    REQUIRE(write_fixture("meminfo", "MemTotal: 8192 kB\n"));
    REQUIRE(!lsm_memory_accounting_read(mempath, &memory, true));

    LsmPressureInfo pressure = {0};
    REQUIRE(lsm_pressure_parse("some avg10=0.00 avg60=2.00 avg300=4.00 total=123\n",
                               &pressure));
    REQUIRE(pressure.available && !pressure.full_available);
    REQUIRE(approximately(pressure.some_avg10, 0.0) && pressure.some_total_us == 123U);
    REQUIRE(!lsm_pressure_parse("some avg10=NaN avg60=2 avg300=4 total=123\n",
                                &pressure));
    return true;
}

static bool memory_fields_contract(void)
{
    char path[1024];
    REQUIRE(path_for(path, sizeof(path), "meminfo-fields"));
    REQUIRE(write_fixture("meminfo-fields",
        "MemAvailable: 2048 kB\nCached: 512 kB\nSReclaimable: 128 kB\n"
        "Shmem: 64 kB\nCommitted_AS: 8192 kB\nCommitLimit: 4096 kB\n"
        "SUnreclaim: 32 kB\nPageTables: 16 kB\nHardwareCorrupted: 4 kB\n"));
    LsmMemoryInfo memory = {0};
    REQUIRE(lsm_memory_accounting_read(path, &memory, true));
    REQUIRE(memory.available_bytes == 2097152U);
    REQUIRE(memory.cached_bytes == 589824U);
    REQUIRE(memory.committed_bytes == 8388608U && memory.commit_limit_bytes == 4194304U);
    REQUIRE(memory.kernel_reclaimable_bytes == 131072U);
    REQUIRE(memory.kernel_nonreclaimable_bytes == 32768U);
    REQUIRE(memory.page_tables_bytes == 16384U && memory.hardware_corrupted_bytes == 4096U);
    REQUIRE(write_fixture("meminfo-fields", "MemAvailable: 0 kB\n"));
    REQUIRE(lsm_memory_accounting_read(path, &memory, false));
    REQUIRE(memory.available_bytes == 0U && memory.cached_bytes == 589824U);
    REQUIRE(memory.committed_bytes == 0U && memory.commit_limit_bytes == 0U);
    REQUIRE(lsm_memory_accounting_read(path, &memory, true));
    REQUIRE(memory.cached_bytes == 0U && memory.kernel_reclaimable_bytes == 0U);
    REQUIRE(memory.kernel_nonreclaimable_bytes == 0U && memory.page_tables_bytes == 0U);
    REQUIRE(memory.hardware_corrupted_bytes == 0U);
    /* Subtract shared bytes before summing, including the case in which
     * the unadjusted sum would exceed UINT64_MAX. */
    REQUIRE(write_fixture("meminfo-fields",
        "MemAvailable: 1 kB\nCached: 18014398509481983 kB\n"
        "SReclaimable: 2 kB\nShmem: 3 kB\n"));
    REQUIRE(lsm_memory_accounting_read(path, &memory, true));
    REQUIRE(memory.cached_bytes == UINT64_MAX - UINT64_C(2047));
    REQUIRE(memory.kernel_reclaimable_bytes == 2048U);
    REQUIRE(write_fixture("meminfo-fields",
        "MemAvailable: 2 kB\nCached: 18014398509481983 kB\nSReclaimable: 2 kB\n"));
    REQUIRE(!lsm_memory_accounting_read(path, &memory, true));
    REQUIRE(memory.available_bytes == 1024U && memory.cached_bytes == UINT64_MAX - UINT64_C(2047));
    REQUIRE(write_fixture("meminfo-fields", "MemAvailable: 18014398509481984 kB\n"));
    REQUIRE(!lsm_memory_accounting_read(path, &memory, true));
    REQUIRE(write_fixture("meminfo-fields",
        "MemAvailable: 1 kB\nCached: 1 kB\nSReclaimable: 2 kB\nShmem: 5 kB\n"));
    REQUIRE(lsm_memory_accounting_read(path, &memory, true));
    REQUIRE(memory.cached_bytes == 0U && memory.kernel_reclaimable_bytes == 2048U);
    return true;
}

static bool peripheral_protocol_contract(void)
{
    LsmHidppBatteryReading reading;
    const uint8_t legacy[] = {73U, 20U, 0U};
    REQUIRE(lsm_logitech_hidpp_parse_1000(legacy, sizeof(legacy), &reading));
    REQUIRE(reading.exact_percent && approximately(reading.percent, 73.0));
    REQUIRE(reading.next_percent_available && reading.next_percent == 20);
    REQUIRE(strcmp(reading.status, "Discharging") == 0);
    REQUIRE(!lsm_logitech_hidpp_parse_1000(legacy, 2U, &reading));
    const uint8_t unified[] = {0U, 0x02U, 2U, 0U};
    REQUIRE(lsm_logitech_hidpp_parse_1004(unified, sizeof(unified), &reading));
    REQUIRE(!reading.exact_percent && isnan(reading.percent));
    REQUIRE(strcmp(reading.level, "Low") == 0);
    REQUIRE(strcmp(reading.status, "Discharging") == 0);
    REQUIRE(!lsm_logitech_hidpp_parse_1004(unified, 3U, &reading));
    const uint8_t full[] = {100U, 0x08U, 1U, 0U};
    REQUIRE(lsm_logitech_hidpp_parse_1004(full, sizeof(full), &reading));
    REQUIRE(reading.exact_percent && approximately(reading.percent, 100.0));
    REQUIRE(strcmp(reading.status, "Full") == 0);
    uint8_t report[20];
    const uint8_t parameters[] = {0xabU, 0xcdU};
    const uint8_t expected[20] = {0x11U, 0xffU, 0x07U, 0x2cU, 0xabU, 0xcdU};
    REQUIRE(lsm_logitech_hidpp_format_request(7U, 0x20U, parameters,
        sizeof(parameters), report, sizeof(report)) == sizeof(report));
    REQUIRE(memcmp(report, expected, sizeof(expected)) == 0);
    REQUIRE(lsm_logitech_hidpp_format_request(7U, 0x20U, parameters,
        sizeof(parameters), report, sizeof(report) - 1U) == 0U);
    return true;
}

static bool accelerator_contract(void)
{
    char directory[1024];
    REQUIRE(path_for(directory, sizeof(directory), "accelerator"));
    REQUIRE(mkdir(directory, 0700) == 0);
    REQUIRE(write_fixture("accelerator/utilization_percent", "0\n"));
    REQUIRE(write_fixture("accelerator/memory_used_bytes", "256\n"));
    REQUIRE(write_fixture("accelerator/memory_total_bytes", "1024\n"));
    REQUIRE(write_fixture("accelerator/temperature_millicelsius", "42500\n"));
    REQUIRE(write_fixture("accelerator/power_uw", "2500000\n"));
    REQUIRE(write_fixture("accelerator/clock_mhz", "800\n"));
    LsmNpuInfo npu = {0};
    REQUIRE(strlen(directory) < sizeof(npu.platform_identity));
    memcpy(npu.platform_identity, directory, strlen(directory) + 1U);
    LsmNpuTelemetry *source = lsm_npu_telemetry_create(&npu);
    REQUIRE(source != NULL);
    REQUIRE(lsm_npu_telemetry_refresh(source, &npu, 1.0));
    REQUIRE(npu.utilization_available && approximately(npu.utilization_percent, 0.0));
    REQUIRE(npu.memory_used_available && npu.memory_total_available);
    REQUIRE(approximately(npu.memory_percent, 25.0));
    REQUIRE(npu.temperature_available && approximately(npu.temperature_c, 42.5));
    REQUIRE(npu.power_available && approximately(npu.power_watts, 2.5));
    REQUIRE(npu.clock_available && approximately(npu.clock_mhz, 800.0));
    REQUIRE(write_fixture("accelerator/utilization_percent", "invalid\n"));
    REQUIRE(write_fixture("accelerator/memory_total_bytes", "0\n"));
    REQUIRE(write_fixture("accelerator/temperature_millicelsius", "invalid\n"));
    REQUIRE(lsm_npu_telemetry_refresh(source, &npu, 1.0));
    REQUIRE(!npu.utilization_available && !npu.memory_total_available);
    REQUIRE(!npu.temperature_available && isnan(npu.temperature_c));
    REQUIRE(npu.memory_used_available && npu.clock_available && npu.power_available);
    lsm_npu_telemetry_destroy(source);
    REQUIRE(path_for(directory, sizeof(directory), "ivpu"));
    REQUIRE(mkdir(directory, 0700) == 0);
    REQUIRE(write_fixture("ivpu/npu_busy_time_us", "100000\n"));
    memset(&npu, 0, sizeof(npu));
    REQUIRE(strlen(directory) < sizeof(npu.platform_identity));
    memcpy(npu.platform_identity, directory, strlen(directory) + 1U);
    memcpy(npu.driver, "ivpu", sizeof("ivpu"));
    source = lsm_npu_telemetry_create(&npu);
    REQUIRE(source != NULL);
    REQUIRE(!lsm_npu_telemetry_refresh(source, &npu, 1.0));
    REQUIRE(write_fixture("ivpu/npu_busy_time_us", "600000\n"));
    REQUIRE(lsm_npu_telemetry_refresh(source, &npu, 1.0));
    REQUIRE(npu.utilization_available && approximately(npu.utilization_percent, 50.0));
    REQUIRE(write_fixture("ivpu/npu_busy_time_us", "1\n"));
    REQUIRE(!lsm_npu_telemetry_refresh(source, &npu, 1.0));
    REQUIRE(!npu.utilization_available);
    REQUIRE(write_fixture("ivpu/npu_busy_time_us", "250001\n"));
    REQUIRE(lsm_npu_telemetry_refresh(source, &npu, 1.0));
    REQUIRE(npu.utilization_available && approximately(npu.utilization_percent, 25.0));
    lsm_npu_telemetry_destroy(source);
    return true;
}

static bool cpu_topology_contract(void)
{
    LsmCpuInfo cpu = {.logical_cores = 3U};
    LsmCpuAccountingState state = {0};
    LsmCpuAccountingSample sample;
    REQUIRE(lsm_cpu_accounting_parse(
        "cpu 100 0 0 100\ncpu0 50 0 0 50\ncpu2 50 0 0 50\nintr 100\nctxt 10\n",
        &sample));
    lsm_cpu_accounting_apply(&cpu, &state, &sample, true, 1.0);
    REQUIRE(!cpu.usage_available && isnan(cpu.core_usage[1]));
    REQUIRE(lsm_cpu_accounting_parse(
        "cpu 150 0 0 150\ncpu0 75 0 0 75\ncpu1 900 0 0 100\ncpu2 75 0 0 75\nctxt 20\n",
        &sample));
    lsm_cpu_accounting_apply(&cpu, &state, &sample, false, 2.0);
    REQUIRE(cpu.usage_available && approximately(cpu.usage_percent, 50.0));
    REQUIRE(approximately(cpu.core_usage[0], 50.0));
    REQUIRE(isnan(cpu.core_usage[1]));
    REQUIRE(approximately(cpu.core_usage[2], 50.0));
    REQUIRE(!cpu.interrupts_per_sec_available);
    REQUIRE(cpu.context_switches_per_sec_available &&
            approximately(cpu.context_switches_per_sec, 5.0));
    REQUIRE(lsm_cpu_accounting_parse(
        "cpu 200 0 0 200\ncpu0 100 0 0 100\ncpu1 925 0 0 125\nintr 300\n",
        &sample));
    lsm_cpu_accounting_apply(&cpu, &state, &sample, false, 1.0);
    REQUIRE(approximately(cpu.core_usage[1], 50.0));
    REQUIRE(isnan(cpu.core_usage[2]));
    REQUIRE(!cpu.interrupts_per_sec_available && !cpu.context_switches_per_sec_available);
    REQUIRE(lsm_cpu_accounting_parse(
        "cpu 250 0 0 250\ncpu0 125 0 0 125\ncpu2 5000 0 0 6000\nintr 320\nctxt 40\n",
        &sample));
    lsm_cpu_accounting_apply(&cpu, &state, &sample, false, 2.0);
    REQUIRE(isnan(cpu.core_usage[1]) && isnan(cpu.core_usage[2]));
    REQUIRE(cpu.interrupts_per_sec_available &&
            approximately(cpu.interrupts_per_sec, 10.0));
    REQUIRE(!cpu.context_switches_per_sec_available);
    REQUIRE(!lsm_cpu_accounting_parse("cpu 18446744073709551615 1 0 1\n", &sample));
    REQUIRE(!lsm_cpu_accounting_parse("cpu 1 0 1 4 malformed\n", &sample));
    REQUIRE(!lsm_cpu_accounting_parse("cpu 1 0 1 4\ncpu 2 0 2 8\n", &sample));
    return true;
}

/* Independent /proc/stat oracle: take the eight Linux scheduler fields
 * directly from one native snapshot, without the production parser. */
static bool native_cpu_oracle(const char *text, const char *label,
                              uint64_t *total, uint64_t *idle)
{
    const size_t label_size = strlen(label);
    for (const char *line = text; line && *line;) {
        if (strncmp(line, label, label_size) == 0 &&
            line[label_size] == ' ') {
            unsigned long long fields[8] = {0};
            if (sscanf(line + label_size,
                "%llu %llu %llu %llu %llu %llu %llu %llu",
                &fields[0], &fields[1], &fields[2], &fields[3],
                &fields[4], &fields[5], &fields[6], &fields[7]) != 8)
                return false;
            *total = 0U;
            for (size_t i = 0U; i < 8U; i++) {
                if (UINT64_MAX - *total < fields[i]) return false;
                *total += (uint64_t)fields[i];
            }
            *idle = (uint64_t)fields[3] + (uint64_t)fields[4];
            return true;
        }
        const char *next = strchr(line, '\n');
        line = next ? next + 1U : NULL;
    }
    return false;
}

static double thread_cpu_seconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now) != 0) return NAN;
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

static bool native_cpu_workload_contract(void)
{
    cpu_set_t original, pinned;
    REQUIRE(sched_getaffinity(0, sizeof(original), &original) == 0);
    size_t selected = 0U;
    while (selected < (size_t)CPU_SETSIZE && selected < LSM_MAX_CPUS &&
           !CPU_ISSET(selected, &original))
        selected++;
    REQUIRE(selected < (size_t)CPU_SETSIZE && selected < LSM_MAX_CPUS);
    CPU_ZERO(&pinned);
    CPU_SET(selected, &pinned);

    char *before = NULL, *after = NULL;
    REQUIRE(g_file_get_contents("/proc/stat", &before, NULL, NULL));
    if (sched_setaffinity(0, sizeof(pinned), &pinned) != 0) {
        g_free(before);
        return false;
    }
    const double start_cpu = thread_cpu_seconds();
    const double start_wall = monotonic_seconds();
    double consumed = 0.0;
    double elapsed = 0.0;
    /* Measure actual scheduled CPU time, not the assumed wall-clock load.
     * The wall deadline bounds the test even on a heavily shared runner. */
    do {
        consumed = thread_cpu_seconds() - start_cpu;
        elapsed = monotonic_seconds() - start_wall;
    } while (isfinite(consumed) && isfinite(elapsed) &&
             consumed < 0.30 && elapsed < 5.0);
    const bool restored = sched_setaffinity(0, sizeof(original), &original) == 0;
    const bool read_after = g_file_get_contents("/proc/stat", &after, NULL, NULL);
    LsmCpuAccountingSample first, second;
    uint64_t totals[2][2] = {{0}}, idles[2][2] = {{0}};
    char label[32];
    const int length = snprintf(label, sizeof(label), "cpu%zu", selected);
    const bool parsed = restored && read_after && consumed >= 0.10 &&
        isfinite(elapsed) && elapsed > 0.0 &&
        length > 0 && (size_t)length < sizeof(label) &&
        native_cpu_oracle(before, "cpu", &totals[0][0], &idles[0][0]) &&
        native_cpu_oracle(after, "cpu", &totals[0][1], &idles[0][1]) &&
        native_cpu_oracle(before, label, &totals[1][0], &idles[1][0]) &&
        native_cpu_oracle(after, label, &totals[1][1], &idles[1][1]) &&
        lsm_cpu_accounting_parse(before, &first) &&
        lsm_cpu_accounting_parse(after, &second);
    g_free(before);
    g_free(after);
    REQUIRE(parsed);

    LsmCpuInfo cpu = {.logical_cores = (unsigned)(selected + 1U)};
    LsmCpuAccountingState state = {0};
    lsm_cpu_accounting_apply(&cpu, &state, &first, true, elapsed);
    lsm_cpu_accounting_apply(&cpu, &state, &second, false, elapsed);
    double expected[2] = {0};
    uint64_t busy_ticks = 0U;
    for (size_t i = 0U; i < 2U; i++) {
        REQUIRE(totals[i][1] > totals[i][0] && idles[i][1] >= idles[i][0]);
        const uint64_t total_delta = totals[i][1] - totals[i][0];
        const uint64_t idle_delta = idles[i][1] - idles[i][0];
        REQUIRE(total_delta >= idle_delta);
        const uint64_t busy = total_delta - idle_delta;
        expected[i] = 100.0 * (double)busy / (double)total_delta;
        if (i == 1U) busy_ticks = busy;
    }
    REQUIRE(cpu.usage_available && approximately(cpu.usage_percent, expected[0]));
    REQUIRE(approximately(cpu.core_usage[selected], expected[1]));
    const long ticks_per_second = sysconf(_SC_CLK_TCK);
    REQUIRE(ticks_per_second > 0);
    /* The measured workload must be visible in the pinned core's native
     * busy accounting, allowing scheduler-tick quantisation and boundary
     * accounting. Other activity may increase that core's total busy time. */
    REQUIRE((double)busy_ticks + 3.0 >=
        consumed * (double)ticks_per_second * 0.9);
    return true;
}

static bool memory_inventory_contract(void)
{
    /* SMBIOS type 17, independently encoded little-endian records. The first
     * describes an 8589934592-byte DDR4 DIMM at 2666 MHz; the second is empty. */
    unsigned char table[128] = {0};
    table[0] = 17U;
    table[1] = 0x22U;
    table[0x0d] = 0x20U;
    table[0x0e] = 9U;
    table[0x10] = 1U;
    table[0x12] = 0x1aU;
    table[0x15] = 0x80U;
    table[0x16] = 0x0cU;
    table[0x20] = 0x6aU;
    table[0x21] = 0x0aU;
    const char locator[] = "DIMM A1";
    memcpy(table + 0x22U, locator, sizeof(locator));
    const size_t second = 0x22U + sizeof(locator) + 1U;
    table[second] = 17U;
    table[second + 1U] = 0x22U;
    const size_t end = second + 0x22U + 2U;
    table[end] = 127U;
    table[end + 1U] = 4U;
    const size_t length = end + 6U;
    char path[1024], error[256];
    REQUIRE(path_for(path, sizeof(path), "smbios.bin"));
    REQUIRE(g_file_set_contents(path, (const char *)table, (gssize)length, NULL));
    LsmSmbiosMemoryInfo info;
    REQUIRE(lsm_smbios_memory_read(path, &info, error, sizeof(error)));
    REQUIRE(info.slots_total == 2U && info.slots_used == 1U);
    REQUIRE(info.module_count == 1U && info.modules[0].size_bytes == UINT64_C(8589934592));
    REQUIRE(info.modules[0].speed_mhz == 2666U);
    REQUIRE(strcmp(info.modules[0].locator, locator) == 0);
    REQUIRE(strcmp(info.modules[0].memory_type, "DDR4") == 0);
    REQUIRE(strcmp(info.modules[0].form_factor, "DIMM") == 0);
    /* Every truncated prefix must be rejected, not reported as a smaller
     * valid inventory. The complete fixture above is the positive control. */
    for (size_t prefix = 1U; prefix < length; prefix++) {
        REQUIRE(g_file_set_contents(path, (const char *)table, (gssize)prefix, NULL));
        REQUIRE(!lsm_smbios_memory_read(path, &info, error, sizeof(error)));
        REQUIRE(info.module_count == 0U && info.slots_total == 0U);
    }
    return true;
}

static bool live_monitor_contract(void)
{
    LsmMonitor *monitor = calloc(1U, sizeof(*monitor));
    REQUIRE(monitor != NULL);
    REQUIRE(lsm_monitor_platform_init(monitor));
    const double deadline = monotonic_seconds() + 12.0;
    while (monitor->sample_generation < 2U && monotonic_seconds() < deadline) {
        REQUIRE(lsm_monitor_platform_update(monitor));
        settle(100U);
    }
    REQUIRE(monitor->sample_generation >= 2U);
    REQUIRE(monitor->cpu.logical_cores > 0U);
    REQUIRE(monitor->memory.total_bytes > 0U);
    REQUIRE(monitor->memory.available_bytes <= monitor->memory.total_bytes);
    REQUIRE(monitor->memory.used_bytes ==
            monitor->memory.total_bytes - monitor->memory.available_bytes);
    REQUIRE(percent(monitor->memory.usage_percent));
    REQUIRE(!monitor->cpu.usage_available || percent(monitor->cpu.usage_percent));
    REQUIRE(monitor->disk_count <= LSM_MAX_DISKS);
    REQUIRE(monitor->net_count <= LSM_MAX_NETS);
    REQUIRE(monitor->gpu_count <= LSM_MAX_GPUS);
    REQUIRE(monitor->npu_count <= LSM_MAX_NPUS);
    REQUIRE(monitor->battery_count <= LSM_MAX_BATTERIES);
    FILE *stream = fopen("/proc/meminfo", "r");
    REQUIRE(stream != NULL);
    unsigned long long total_kib = 0U;
    const int read = fscanf(stream, "MemTotal: %llu kB", &total_kib);
    REQUIRE(fclose(stream) == 0);
    REQUIRE(read == 1 && monitor->memory.total_bytes == total_kib * 1024ULL);
    const uint64_t generation = monitor->sample_generation;
    lsm_monitor_platform_request_topology_refresh(monitor);
    REQUIRE(lsm_monitor_platform_update(monitor));
    REQUIRE(monitor->sample_generation >= generation);
    lsm_monitor_platform_destroy(monitor);
    REQUIRE(monitor->backend_state == NULL);
    free(monitor);
    return true;
}


/* Independent sysfs oracle: bracket the production counter snapshot so
 * traffic concurrent with collection cannot turn a valid sample into a
 * false equality failure. Neither oracle uses the production parser. */
static bool native_interface_value(const char *name, const char *field,
                                   uint64_t *value)
{
    char path[256];
    const int length = snprintf(path, sizeof(path), "/sys/class/net/%s/%s",
                                name, field);
    if (length <= 0 || (size_t)length >= sizeof(path)) return false;
    FILE *stream = fopen(path, "r");
    if (!stream) return false;
    unsigned long long parsed = 0ULL;
    const int read = fscanf(stream, "%llu", &parsed);
    const int closed = fclose(stream);
    if (read != 1 || closed != 0) return false;
    *value = (uint64_t)parsed;
    return true;
}

static bool native_network_counter_oracle(LsmSystemSources *sources)
{
    LsmNetworkRecord inventory[LSM_MAX_NETS] = {0};
    LsmNetworkCounterRecord counters[LSM_MAX_NETS] = {0};
    uint64_t rx_before[LSM_MAX_NETS] = {0}, tx_before[LSM_MAX_NETS] = {0};
    uint64_t index_before[LSM_MAX_NETS] = {0};
    size_t inventory_count = 0U, counter_count = 0U;
    REQUIRE(lsm_sources_list_networks_checked(sources, inventory, LSM_MAX_NETS,
                                             &inventory_count));
    REQUIRE(inventory_count > 0U && inventory_count <= LSM_MAX_NETS);
    for (size_t i = 0U; i < inventory_count; ++i) {
        const char *name = inventory[i].name;
        uint64_t type = 0U;
        REQUIRE(name[0] && inventory[i].instance_identity[0]);
        REQUIRE(native_interface_value(name, "type", &type));
        /* Linux ARPHRD_LOOPBACK; the product intentionally omits loopback. */
        REQUIRE(type != 772U);
        REQUIRE(native_interface_value(name, "ifindex", &index_before[i]));
        REQUIRE(index_before[i] > 0U);
        REQUIRE(native_interface_value(name, "statistics/rx_bytes", &rx_before[i]));
        REQUIRE(native_interface_value(name, "statistics/tx_bytes", &tx_before[i]));
        for (size_t j = 0U; j < i; ++j) {
            REQUIRE(strcmp(name, inventory[j].name) != 0);
            REQUIRE(index_before[i] != index_before[j]);
            REQUIRE(strcmp(inventory[i].instance_identity,
                           inventory[j].instance_identity) != 0);
        }
    }
    REQUIRE(lsm_sources_read_network_counters_checked(sources, counters,
                                                     LSM_MAX_NETS, &counter_count));
    REQUIRE(counter_count == inventory_count);
    for (size_t i = 0U; i < inventory_count; ++i) {
        const char *name = inventory[i].name;
        uint64_t rx_after = 0U, tx_after = 0U, index_after = 0U;
        REQUIRE(native_interface_value(name, "statistics/rx_bytes", &rx_after));
        REQUIRE(native_interface_value(name, "statistics/tx_bytes", &tx_after));
        REQUIRE(native_interface_value(name, "ifindex", &index_after));
        REQUIRE(index_after == index_before[i]);
        size_t matches = 0U;
        for (size_t j = 0U; j < counter_count; ++j) {
            if (strcmp(name, counters[j].name) != 0) continue;
            ++matches;
            REQUIRE(strcmp(inventory[i].instance_identity,
                           counters[j].instance_identity) == 0);
            REQUIRE(rx_before[i] <= counters[j].rx_bytes &&
                    counters[j].rx_bytes <= rx_after);
            REQUIRE(tx_before[i] <= counters[j].tx_bytes &&
                    counters[j].tx_bytes <= tx_after);
        }
        REQUIRE(matches == 1U);
    }
    return true;
}

static bool native_network_counter_contract(void)
{
    LsmSystemSources *sources = NULL;
    REQUIRE(lsm_sources_init(&sources));
    const bool okay = native_network_counter_oracle(sources);
    lsm_sources_destroy(sources);
    return okay;
}

static bool capture_child(LsmProcessInfo *out)
{
    LsmProcessBackend *backend = lsm_process_backend_create();
    REQUIRE(backend != NULL);
    LsmProcessInfo *rows = NULL;
    const size_t count = lsm_process_scan(backend, &rows, LSM_PROCESS_SCAN_NONE);
    bool found = false;
    for (size_t i = 0U; i < count; i++) {
        if (rows[i].pid == (LsmProcessId)disposable_child) {
            *out = rows[i];
            found = true;
            break;
        }
    }
    lsm_process_list_free(rows);
    lsm_process_backend_destroy(backend);
    return found;
}

static bool process_contract(void)
{
    disposable_child = fork();
    REQUIRE(disposable_child >= 0);
    if (disposable_child == 0) {
        for (;;) pause();
    }
    LsmProcessInfo row = {0};
    REQUIRE(capture_child(&row));
    REQUIRE(row.instance_id != 0U && row.ppid == (LsmProcessId)getpid());
    REQUIRE(lsm_process_identity_matches(row.pid, row.instance_id));
    REQUIRE(!lsm_process_identity_matches(row.pid, row.instance_id + 1U));
    REQUIRE(!lsm_process_control(row.pid, row.instance_id + 1U,
                                 LSM_PROCESS_CONTROL_FORCE_TERMINATE));
    REQUIRE(kill(disposable_child, 0) == 0);
    REQUIRE(lsm_process_control(row.pid, row.instance_id, LSM_PROCESS_CONTROL_SUSPEND));
    int status = 0;
    REQUIRE(waitpid(disposable_child, &status, WUNTRACED) == disposable_child);
    REQUIRE(WIFSTOPPED(status));
    REQUIRE(lsm_process_control(row.pid, row.instance_id, LSM_PROCESS_CONTROL_RESUME));
    REQUIRE(waitpid(disposable_child, &status, WCONTINUED) == disposable_child);
    REQUIRE(WIFCONTINUED(status));
    bool affinity[LSM_PROCESS_MAX_CPUS] = {0};
    const size_t cpus = lsm_process_affinity_get(row.pid, row.instance_id,
                                               affinity, LSM_PROCESS_MAX_CPUS);
    REQUIRE(cpus > 0U);
    REQUIRE(lsm_process_affinity_set(row.pid, row.instance_id, affinity, cpus));
    errno = 0;
    const int original = getpriority(PRIO_PROCESS, disposable_child);
    REQUIRE(errno == 0);
    REQUIRE(!lsm_process_set_efficiency(row.pid, row.instance_id, false));
    errno = 0;
    const bool enabled = lsm_process_set_efficiency(row.pid, row.instance_id, true);
    const int error = errno;
    if (enabled) {
        REQUIRE(lsm_process_set_efficiency(row.pid, row.instance_id, false));
    } else {
        REQUIRE(error == EPERM);
    }
    errno = 0;
    REQUIRE(getpriority(PRIO_PROCESS, disposable_child) == original && errno == 0);

    char destination[1024], error_text[256];
    REQUIRE(path_for(destination, sizeof(destination), "processes.csv"));
    LsmProcessExportView view = {.processes = &row, .process_count = 1U,
        .selected_pid = row.pid, .selected_instance_id = row.instance_id};
    REQUIRE(lsm_process_export_selection_count(&view) == 1U);
    REQUIRE(lsm_process_export_write_view(&view, destination, error_text, sizeof(error_text)));
    char *csv = NULL;
    gsize length = 0U;
    REQUIRE(g_file_get_contents(destination, &csv, &length, NULL));
    REQUIRE(length > 0U);
    char pid_text[32];
    (void)snprintf(pid_text, sizeof(pid_text), "%llu", (unsigned long long)row.pid);
    REQUIRE(strstr(csv, pid_text) != NULL);
    g_free(csv);
    view.selected_instance_id++;
    REQUIRE(lsm_process_export_selection_count(&view) == 0U);

    REQUIRE(lsm_process_control(row.pid, row.instance_id, LSM_PROCESS_CONTROL_FORCE_TERMINATE));
    REQUIRE(waitpid(disposable_child, &status, 0) == disposable_child);
    disposable_child = -1;
    REQUIRE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    REQUIRE(!lsm_process_identity_matches(row.pid, row.instance_id));
    return true;
}

static int capacity_oracle(const char *path, struct statvfs *info)
{
    if (strstr(path, "/remote") != NULL) {
        (void)atomic_fetch_add(&remote_calls, 1U);
        while (atomic_load(&hold_remote)) settle(5U);
    }
    return statvfs(path, info);
}

static bool filesystem_contract(void)
{
    char local[1024], remote[1024], self[1024], records[4096];
    REQUIRE(path_for(local, sizeof(local), "local"));
    REQUIRE(path_for(remote, sizeof(remote), "remote"));
    REQUIRE(path_for(self, sizeof(self), "self"));
    REQUIRE(mkdir(local, 0700) == 0 && mkdir(remote, 0700) == 0 && mkdir(self, 0700) == 0);
    int length = snprintf(records, sizeof(records),
        "10 1 8:1 / %s rw - ext4 /dev/example rw\n"
        "11 1 0:2 / %s rw - nfs host:/share rw\n", local, remote);
    REQUIRE(length > 0 && (size_t)length < sizeof(records));
    REQUIRE(write_fixture("self/mountinfo", records));
    REQUIRE(setenv("LSM_PROCFS_ROOT", fixture_root, 1) == 0);
    atomic_store(&hold_remote, true);
    for (unsigned i = 0U; i < 2U; i++) {
        LsmFilesystemInfo *rows = NULL;
        size_t count = 0U;
        const double before = monotonic_seconds();
        REQUIRE(lsm_filesystem_inventory_collect_with_reader(&rows, &count, capacity_oracle));
        REQUIRE(monotonic_seconds() - before < 2.0 && count == 2U);
        struct statvfs independent;
        REQUIRE(statvfs(local, &independent) == 0);
        bool local_ok = false, remote_ok = false;
        for (size_t j = 0U; j < count; j++) {
            if (strcmp(rows[j].target, local) == 0)
                local_ok = rows[j].capacity_available &&
                    rows[j].total_bytes == (uint64_t)independent.f_blocks *
                    (uint64_t)(independent.f_frsize ? independent.f_frsize : independent.f_bsize);
            if (strcmp(rows[j].target, remote) == 0)
                remote_ok = !rows[j].capacity_available;
        }
        lsm_filesystem_inventory_free(rows);
        REQUIRE(local_ok && remote_ok);
    }
    REQUIRE(atomic_load(&remote_calls) == 1U);
    atomic_store(&hold_remote, false);
    bool recovered = false;
    for (unsigned i = 0U; i < 100U && !recovered; i++) {
        LsmFilesystemInfo *rows = NULL;
        size_t count = 0U;
        REQUIRE(lsm_filesystem_inventory_collect_with_reader(&rows, &count, capacity_oracle));
        for (size_t j = 0U; j < count; j++)
            if (strcmp(rows[j].target, remote) == 0)
                recovered = rows[j].capacity_available;
        lsm_filesystem_inventory_free(rows);
        if (!recovered) settle(10U);
    }
    REQUIRE(recovered);
    REQUIRE(write_fixture("self/mountinfo", "corrupt mount record\n"));
    LsmFilesystemInfo *rows = NULL;
    size_t count = 10U;
    REQUIRE(!lsm_filesystem_inventory_collect(&rows, &count));
    REQUIRE(rows == NULL && count == 0U);
    REQUIRE(unsetenv("LSM_PROCFS_ROOT") == 0);
    return true;
}

/* The oracle is independent of statvfs, and remains deterministic even when
 * multiple collectors contend for the bounded production worker pools. */
static int namespace_capacity_oracle(const char *path, struct statvfs *info)
{
    (void)path;
    memset(info, 0, sizeof(*info));
    info->f_bsize = 4096U;
    info->f_frsize = 1024U;
    info->f_blocks = 1000U;
    info->f_bfree = 400U;
    info->f_bavail = 300U;
    return 0;
}

static gpointer namespace_collect(gpointer unused)
{
    (void)unused;
    LsmFilesystemInfo *rows = NULL;
    size_t count = 0U;
    bool valid = lsm_filesystem_inventory_collect_with_reader(
        &rows, &count, namespace_capacity_oracle) && count == 96U;
    size_t available = 0U;
    for (size_t i = 0U; valid && i < count; i++) {
        char expected[1024];
        const int written = snprintf(expected, sizeof(expected),
            "%s/namespace-%03zu", fixture_root, i);
        valid = written > 0 && (size_t)written < sizeof(expected) &&
                strcmp(rows[i].target, expected) == 0;
        if (valid && rows[i].capacity_available) {
            available++;
            valid = rows[i].total_bytes == 1024000U &&
                rows[i].free_bytes == 409600U &&
                rows[i].available_bytes == 307200U &&
                rows[i].used_bytes == 614400U &&
                rows[i].used_percent == 60U;
        }
    }
    lsm_filesystem_inventory_free(rows);
    if (!valid) return NULL;
    /* Include a success marker even when contention leaves zero capacity
     * observations. Membership and complete capacity have separate oracles. */
    return GSIZE_TO_POINTER(available + 1U);
}

static bool filesystem_namespace_contract(void)
{
    char path[1024];
    REQUIRE(path_for(path, sizeof(path), "self/mountinfo"));
    GString *records = g_string_new(NULL);
    REQUIRE(records != NULL);
    for (size_t i = 0U; i < 96U; i++)
        g_string_append_printf(records,
            "%zu 1 8:%zu / %s/namespace-%03zu rw - ext4 /dev/fixture%zu rw\n",
            i + 100U, i, fixture_root, i, i);
    REQUIRE(g_file_set_contents(path, records->str, (gssize)records->len, NULL));
    g_string_free(records, TRUE);
    REQUIRE(setenv("LSM_PROCFS_ROOT", fixture_root, 1) == 0);
    GThread *collectors[4];
    for (size_t i = 0U; i < 4U; i++)
        collectors[i] = g_thread_new("namespace-collector", namespace_collect, NULL);
    bool concurrent_ok = true;
    for (size_t i = 0U; i < 4U; i++)
        if (!g_thread_join(collectors[i])) concurrent_ok = false;
    REQUIRE(concurrent_ok);
    bool complete = false;
    for (unsigned retry = 0U; retry < 10U && !complete; retry++) {
        complete = GPOINTER_TO_SIZE(namespace_collect(NULL)) == 97U;
        if (!complete) settle(50U);
    }
    REQUIRE(complete);
    /* A valid textual prefix followed by an embedded NUL and extra bytes
     * must never be accepted as a complete kernel membership record. */
    const char corrupt[] = "10 1 8:1 / /fixture rw - ext4 /dev/fixture rw\0ignored\n";
    REQUIRE(g_file_set_contents(path, corrupt, (gssize)(sizeof(corrupt) - 1U), NULL));
    LsmFilesystemInfo *rows = NULL;
    size_t count = 1U;
    REQUIRE(!lsm_filesystem_inventory_collect_with_reader(
        &rows, &count, namespace_capacity_oracle));
    REQUIRE(rows == NULL && count == 0U);
    REQUIRE(unsetenv("LSM_PROCFS_ROOT") == 0);
    return true;
}

static bool persistence_contract(void)
{
    char history[1024], snapshot[1024], recording[1024];
    REQUIRE(path_for(history, sizeof(history), "history.tsv"));
    REQUIRE(path_for(snapshot, sizeof(snapshot), "system.txt"));
    REQUIRE(path_for(recording, sizeof(recording), "recording.csv"));
    struct LsmHistorySaveCoordinator *coordinator =
        lsm_history_persistence_coordinator_create();
    REQUIRE(coordinator != NULL);
    LsmHistoryPersistenceRecord record = {
        .key = "original", .name = "Original application", .user = "test",
        .identity = "identity", .cpu_seconds = 12.0, .active_seconds = 30.0,
        .first_seen = 100, .last_seen = 200
    };
    LsmHistorySaveRequest *old = lsm_history_persistence_request_create(
        coordinator, fixture_root, history, &record, 1U, 1U);
    record.name = "Replacement application";
    LsmHistorySaveRequest *latest = lsm_history_persistence_request_create(
        coordinator, fixture_root, history, &record, 1U, 2U);
    REQUIRE(old != NULL && latest != NULL);
    lsm_history_persistence_note_scheduled(coordinator, 2U);
    bool written = false;
    REQUIRE(lsm_history_persistence_request_write(latest, &written) == 0 && written);
    written = true;
    REQUIRE(lsm_history_persistence_request_write(old, &written) == 0 && !written);
    REQUIRE(lsm_history_persistence_latest_written(coordinator) == 2U);
    char *data = NULL;
    REQUIRE(g_file_get_contents(history, &data, NULL, NULL));
    REQUIRE(strstr(data, "Replacement application") != NULL);
    REQUIRE(strstr(data, "Original application") == NULL);
    g_free(data);
    lsm_history_persistence_request_free(old);
    lsm_history_persistence_request_free(latest);
    lsm_history_persistence_coordinator_release(coordinator);

    LsmSampleHistory samples;
    lsm_sample_history_init(&samples);
    for (size_t i = 0U; i < LSM_HISTORY_LENGTH + 10U; i++)
        lsm_sample_history_push(&samples, (double)i, true);
    REQUIRE(samples.count == LSM_HISTORY_LENGTH);
    REQUIRE(approximately(lsm_sample_history_get(&samples, 0U), 10.0));
    REQUIRE(approximately(lsm_sample_history_get(&samples, LSM_HISTORY_LENGTH - 1U),
                          (double)(LSM_HISTORY_LENGTH + 9U)));
    lsm_sample_history_push(&samples, NAN, true);
    REQUIRE(!lsm_sample_history_is_valid(&samples, LSM_HISTORY_LENGTH - 1U));

    LsmMonitor *monitor = calloc(1U, sizeof(*monitor));
    REQUIRE(monitor != NULL);
    monitor->memory.total_bytes = 1024U * 1024U;
    LsmSystemSnapshotView view = {.monitor = monitor};
    char error[256];
    REQUIRE(lsm_system_snapshot_write_view(&view, snapshot, error, sizeof(error)));
    REQUIRE(g_file_get_contents(snapshot, &data, NULL, NULL));
    REQUIRE(strstr(data, "System Monitor diagnostic snapshot") != NULL);
    REQUIRE(strstr(data, "Memory") != NULL);
    g_free(data);
    free(monitor);

    int error_code = 0;
    LsmProcessRecorder *recorder = lsm_process_recorder_create(recording, &error_code);
    REQUIRE(recorder != NULL);
    LsmProcessInfo row = {.pid = 42U, .instance_id = 123U,
        .cpu_percent = 25.0, .memory_percent = 2.0,
        .rss_bytes = 1048576U, .read_bytes = 8192U,
        .write_bytes = 4096U, .threads = 3U};
    REQUIRE(lsm_process_recorder_append(recorder, &row));
    lsm_process_recorder_stop(recorder);
    REQUIRE(g_file_get_contents(recording, &data, NULL, NULL));
    const char expected_header[] =
        "timestamp,pid,cpu_percent,memory_percent,rss_bytes,"
        "read_bytes,write_bytes,threads\n";
    REQUIRE(strncmp(data, expected_header, sizeof(expected_header) - 1U) == 0);
    const char *second_line = data + sizeof(expected_header) - 1U;
    REQUIRE(second_line[0] != '\0');
    const char *columns = strchr(second_line, ',');
    REQUIRE(columns != NULL && columns > second_line);
    REQUIRE(strcmp(columns, ",42,25.000,2.000,1048576,8192,4096,3\n") == 0);
    double cpu_value = 0.0, memory_value = 0.0;
    REQUIRE(lsm_process_recorder_parse_metrics(second_line,
                                                &cpu_value, &memory_value));
    REQUIRE(approximately(cpu_value, 25.0) && approximately(memory_value, 2.0));
    g_free(data);
    LsmProcessRecorder *duplicate = lsm_process_recorder_create(recording, &error_code);
    REQUIRE(duplicate == NULL);
    REQUIRE(error_code == EEXIST);
    return true;
}

static bool persistence_failure_contract(void)
{
    const char *valid = "2024-02-29T23:59:59+1245,42,150.250,0.000,1,2,3,4\n";
    double cpu = -1.0, memory = -1.0;
    REQUIRE(lsm_process_recorder_parse_metrics(valid, &cpu, &memory));
    REQUIRE(approximately(cpu, 150.25) && approximately(memory, 0.0));
    REQUIRE(lsm_process_recorder_parse_metrics(
        "1900-03-01T00:00:00-001932,42,0,100,0,0,0,1\r\n", &cpu, &memory));
    REQUIRE(approximately(cpu, 0.0) && approximately(memory, 100.0));
    const char *invalid[] = {
        "1900-02-29T00:00:00+0000,42,1,2,3,4,5,6\n",
        "2024-02-30T00:00:00+0000,42,1,2,3,4,5,6\n",
        "2024-02-29T24:00:00+0000,42,1,2,3,4,5,6\n",
        "2024-02-29T00:00:00+0060,42,1,2,3,4,5,6\n",
        "2024-02-29T00:00:00+0000,0,1,2,3,4,5,6\n",
        "2024-02-29T00:00:00+0000,42,nan,2,3,4,5,6\n",
        "2024-02-29T00:00:00+0000,42,-1,2,3,4,5,6\n",
        "2024-02-29T00:00:00+0000,42,1,101,3,4,5,6\n",
        "2024-02-29T00:00:00+0000,42,1,2,18446744073709551616,4,5,6\n",
        "2024-02-29T00:00:00+0000,42,1,2,3,4,5,4294967296\n",
        "2024-02-29T00:00:00+0000,42,1,2,3,4,5,6,7\n",
        "2024-02-29T00:00:00+0000,42,1,2,3,4,5,6"
    };
    for (size_t i = 0U; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        cpu = -1.0;
        memory = -2.0;
        REQUIRE(!lsm_process_recorder_parse_metrics(invalid[i], &cpu, &memory));
        REQUIRE(cpu == -1.0 && memory == -2.0);
    }
    char path[1024];
    REQUIRE(path_for(path, sizeof(path), "failure-history.tsv"));
    struct LsmHistorySaveCoordinator *coordinator =
        lsm_history_persistence_coordinator_create();
    REQUIRE(coordinator != NULL);
    LsmHistoryPersistenceRecord record = {
        .key = "stable", .name = "A\tB\nC\rD", .user = "user",
        .identity = "identity", .cpu_seconds = 12.5, .active_seconds = 30.25,
        .read_bytes = 123U, .write_bytes = 456U, .peak_rss_bytes = 789U,
        .first_seen = 100, .last_seen = 200
    };
    LsmHistorySaveRequest *request = lsm_history_persistence_request_create(
        coordinator, fixture_root, path, &record, 1U, 1U);
    REQUIRE(request != NULL);
    bool written = false;
    REQUIRE(lsm_history_persistence_request_write(request, &written) == 0 && written);
    lsm_history_persistence_request_free(request);
    const char expected[] = "# System-Monitor App History v1\n"
        "stable\tA B C D\tuser\tidentity\t12.500000\t30.250000\t123\t456\t789\t100\t200\n";
    char *contents = NULL;
    REQUIRE(g_file_get_contents(path, &contents, NULL, NULL));
    REQUIRE(strcmp(contents, expected) == 0);
    g_free(contents);
    record.cpu_seconds = NAN;
    request = lsm_history_persistence_request_create(
        coordinator, fixture_root, path, &record, 1U, 2U);
    REQUIRE(request != NULL);
    written = true;
    REQUIRE(lsm_history_persistence_request_write(request, &written) == ERANGE && !written);
    REQUIRE(lsm_history_persistence_latest_written(coordinator) == 1U);
    lsm_history_persistence_request_free(request);
    REQUIRE(g_file_get_contents(path, &contents, NULL, NULL));
    REQUIRE(strcmp(contents, expected) == 0);
    g_free(contents);
    char blocked[1024];
    REQUIRE(path_for(blocked, sizeof(blocked), "blocked-history"));
    REQUIRE(mkdir(blocked, 0700) == 0);
    record.cpu_seconds = 30.0;
    request = lsm_history_persistence_request_create(
        coordinator, fixture_root, blocked, &record, 1U, 3U);
    REQUIRE(request != NULL);
    written = true;
    REQUIRE(lsm_history_persistence_request_write(request, &written) != 0 && !written);
    REQUIRE(lsm_history_persistence_latest_written(coordinator) == 1U);
    lsm_history_persistence_request_free(request);
    lsm_history_persistence_coordinator_release(coordinator);
    REQUIRE(g_file_get_contents(path, &contents, NULL, NULL));
    REQUIRE(strcmp(contents, expected) == 0);
    g_free(contents);
    return true;
}

static bool startup_contract(void)
{
    char system[1024], directory[1024];
    REQUIRE(path_for(system, sizeof(system), "system"));
    REQUIRE(path_for(directory, sizeof(directory), "system/autostart"));
    REQUIRE(mkdir(system, 0700) == 0 && mkdir(directory, 0700) == 0);
    const char *original = "[Desktop Entry]\nType=Application\nName=Qualification\n"
        "Exec=/bin/true\nHidden=false\n";
    REQUIRE(write_fixture("system/autostart/qualification.desktop", original));
    REQUIRE(setenv("XDG_CONFIG_DIRS", system, 1) == 0);
    LsmStartupEntry *entries = NULL;
    size_t count = 0U;
    REQUIRE(lsm_startup_backend_collect(&entries, &count));
    REQUIRE(count == 1U && entries[0].enabled && !entries[0].user_entry);
    LsmStartupEntry entry = entries[0];
    lsm_startup_backend_free(entries);
    GError *error = NULL;
    REQUIRE(lsm_startup_backend_set_enabled(entry.id, entry.source_identity,
                                           entry.origin_identity, false, &error));
    REQUIRE(error == NULL);
    REQUIRE(lsm_startup_backend_collect(&entries, &count));
    REQUIRE(count == 1U && !entries[0].enabled && entries[0].user_entry);
    entry = entries[0];
    lsm_startup_backend_free(entries);
    REQUIRE(lsm_startup_backend_set_enabled(entry.id, entry.source_identity,
                                           entry.origin_identity, true, &error));
    REQUIRE(lsm_startup_backend_collect(&entries, &count));
    REQUIRE(count == 1U && entries[0].enabled);
    lsm_startup_backend_free(entries);
    char path[1024], *contents = NULL;
    REQUIRE(path_for(path, sizeof(path), "system/autostart/qualification.desktop"));
    REQUIRE(g_file_get_contents(path, &contents, NULL, NULL));
    REQUIRE(strcmp(original, contents) == 0);
    g_free(contents);
    REQUIRE(!lsm_startup_backend_set_enabled("../escape.desktop",
        entry.source_identity, entry.origin_identity, false, &error));
    if (error) g_error_free(error);
    REQUIRE(unsetenv("XDG_CONFIG_DIRS") == 0);
    return true;
}

static bool startup_policy_contract(void)
{
    char first[1024], second[1024], first_auto[1024], second_auto[1024];
    char home_auto[1024], dirs[2048];
    REQUIRE(path_for(first, sizeof(first), "startup-first"));
    REQUIRE(path_for(second, sizeof(second), "startup-second"));
    REQUIRE(path_for(first_auto, sizeof(first_auto), "startup-first/autostart"));
    REQUIRE(path_for(second_auto, sizeof(second_auto), "startup-second/autostart"));
    REQUIRE(path_for(home_auto, sizeof(home_auto), "home/autostart"));
    REQUIRE(mkdir(first, 0700) == 0 && mkdir(second, 0700) == 0 &&
            mkdir(first_auto, 0700) == 0 && mkdir(second_auto, 0700) == 0);
    REQUIRE(mkdir(home_auto, 0700) == 0 || errno == EEXIST);
    const int n = snprintf(dirs, sizeof(dirs), "%s:%s", first, second);
    REQUIRE(n > 0 && (size_t)n < sizeof(dirs));
    const struct { const char *path; const char *data; } fixtures[] = {
        {"startup-first/autostart/visibility.desktop", "[Desktop Entry]\nType=Application\nName=Visible\nExec=/bin/true\nOnlyShowIn=Other;Qualification;\nTryExec=/bin/true\n"},
        {"startup-first/autostart/excluded.desktop", "[Desktop Entry]\nType=Application\nName=Excluded\nExec=/bin/true\nNotShowIn=Qualification;\n"},
        {"startup-first/autostart/missing.desktop", "[Desktop Entry]\nType=Application\nName=Missing\nExec=/bin/true\nTryExec=/nonexistent-qualification-program\n"},
        {"startup-first/autostart/directory.desktop", "[Desktop Entry]\nType=Application\nName=Directory\nExec=/bin/true\nTryExec=/bin\n"},
        {"startup-first/autostart/gnome.desktop", "[Desktop Entry]\nType=Application\nName=Disabled\nExec=/bin/true\nX-GNOME-Autostart-enabled=false\n"},
        {"startup-first/autostart/precedence.desktop", "[Desktop Entry]\nType=Application\nName=First\nExec=/bin/true\n"},
        {"startup-second/autostart/precedence.desktop", "[Desktop Entry]\nType=Application\nName=Second\nExec=/bin/true\n"},
        {"startup-first/autostart/masked.desktop", "[Desktop Entry]\nType=Application\nName=Lower\nExec=/bin/true\n"},
        {"home/autostart/masked.desktop", "[Desktop Entry]\nType=Application\nHidden=true\n"},
        {"startup-first/autostart/broken.desktop", "[Desktop Entry]\nType=Application\nName=Lower\nExec=/bin/true\n"},
        {"home/autostart/broken.desktop", "invalid desktop file\n"}
    };
    for (size_t i = 0U; i < sizeof(fixtures) / sizeof(fixtures[0]); i++)
        REQUIRE(write_fixture(fixtures[i].path, fixtures[i].data));
    const char *previous_dirs = getenv("XDG_CONFIG_DIRS");
    const char *previous_desktop = getenv("XDG_CURRENT_DESKTOP");
    char *saved_dirs = previous_dirs ? strdup(previous_dirs) : NULL;
    char *saved_desktop = previous_desktop ? strdup(previous_desktop) : NULL;
    REQUIRE((!previous_dirs || saved_dirs) && (!previous_desktop || saved_desktop));
    REQUIRE(setenv("XDG_CONFIG_DIRS", dirs, 1) == 0 &&
            setenv("XDG_CURRENT_DESKTOP", "OtherDesktop:Qualification", 1) == 0);
    LsmStartupEntry *entries = NULL;
    size_t count = 0U;
    const bool collected = lsm_startup_backend_collect(&entries, &count);
    const bool restored_dirs = saved_dirs ? setenv("XDG_CONFIG_DIRS", saved_dirs, 1) == 0
        : unsetenv("XDG_CONFIG_DIRS") == 0;
    const bool restored_desktop = saved_desktop
        ? setenv("XDG_CURRENT_DESKTOP", saved_desktop, 1) == 0
        : unsetenv("XDG_CURRENT_DESKTOP") == 0;
    free(saved_dirs);
    free(saved_desktop);
    REQUIRE(collected && restored_dirs && restored_desktop);
    const struct { const char *id; bool enabled; bool user; const char *name; } expected[] = {
        {"visibility.desktop", true, false, "Visible"},
        {"excluded.desktop", false, false, "Excluded"},
        {"missing.desktop", false, false, "Missing"},
        {"directory.desktop", false, false, "Directory"},
        {"gnome.desktop", false, false, "Disabled"},
        {"precedence.desktop", true, false, "First"},
        {"masked.desktop", false, true, "masked.desktop"}
    };
    bool valid = true;
    for (size_t i = 0U; i < sizeof(expected) / sizeof(expected[0]); i++) {
        size_t matches = 0U;
        for (size_t j = 0U; j < count; j++) {
            if (strcmp(entries[j].id, expected[i].id) != 0) continue;
            matches++;
            valid = valid && entries[j].enabled == expected[i].enabled &&
                entries[j].user_entry == expected[i].user &&
                strcmp(entries[j].name, expected[i].name) == 0;
        }
        valid = valid && matches == 1U;
    }
    for (size_t j = 0U; j < count; j++)
        valid = valid && strcmp(entries[j].id, "broken.desktop") != 0;
    lsm_startup_backend_free(entries);
    REQUIRE(valid);
    return true;
}

static bool application_catalog_contract(void)
{
    char user[1024], system[1024], applications[1024];
    REQUIRE(path_for(user, sizeof(user), "home/applications"));
    REQUIRE(path_for(system, sizeof(system), "catalog-system"));
    REQUIRE(path_for(applications, sizeof(applications), "catalog-system/applications"));
    REQUIRE(mkdir(user, 0700) == 0 && mkdir(system, 0700) == 0 &&
            mkdir(applications, 0700) == 0);
    REQUIRE(write_fixture("catalog-system/applications/org.test.Hidden.desktop",
        "[Desktop Entry]\nType=Application\nName=Lower hidden\nExec=qualification-hidden\n"));
    REQUIRE(write_fixture("home/applications/org.test.Hidden.desktop",
        "[Desktop Entry]\nType=Application\nHidden=true\n"));
    REQUIRE(write_fixture("catalog-system/applications/org.test.Malformed.desktop",
        "[Desktop Entry]\nType=Application\nName=Lower malformed\nExec=qualification-masked\n"));
    REQUIRE(write_fixture("home/applications/org.test.Malformed.desktop",
        "this is not a desktop file\n"));
    REQUIRE(write_fixture("catalog-system/applications/org.test.Qualification.desktop",
        "[Desktop Entry]\nType=Application\nName=Lower priority\nExec=qualification-old\n"));
    REQUIRE(write_fixture("home/applications/org.test.Qualification.desktop",
        "[Desktop Entry]\nType=Application\nName=User application\n"
        "Exec=env QUALIFICATION=1 /opt/qualification-new %U\n"
        "Icon=qualification-icon\nStartupWMClass=QualificationWindow\n"));
    REQUIRE(write_fixture("catalog-system/applications/org.test.Utility.desktop",
        "[Desktop Entry]\nType=Application\nName=System utility\nExec=qualification-utility\n"
        "NoDisplay=true\n"));
    const char *old_dirs = getenv("XDG_DATA_DIRS");
    char *saved_dirs = old_dirs ? strdup(old_dirs) : NULL;
    REQUIRE(!old_dirs || saved_dirs != NULL);
    if (setenv("XDG_DATA_DIRS", system, 1) != 0) {
        free(saved_dirs);
        return false;
    }
    LsmApplicationCatalog *catalog = lsm_application_catalog_create();
    const bool restored = saved_dirs
        ? setenv("XDG_DATA_DIRS", saved_dirs, 1) == 0
        : unsetenv("XDG_DATA_DIRS") == 0;
    free(saved_dirs);
    REQUIRE(restored && catalog != NULL);
    const LsmApplicationEntry *entry = lsm_application_catalog_lookup(
        catalog, "qualification-new", "");
    bool valid = entry && strcmp(entry->id, "org.test.Qualification") == 0 &&
        strcmp(entry->name, "User application") == 0 &&
        strcmp(entry->icon, "qualification-icon") == 0;
    if (valid) {
        valid = lsm_application_catalog_lookup(catalog, "QualificationWindow", "") == entry &&
            lsm_application_catalog_lookup(catalog, "unknown",
                "/opt/qualification-new --flag") == entry &&
            lsm_application_catalog_lookup_cgroup(catalog,
                "/user.slice/app.slice/app-org.test.Qualification.service") == entry &&
            lsm_application_catalog_lookup(catalog, "qualification-old", "") == NULL &&
            lsm_application_catalog_lookup(catalog, "qualification-hidden", "") == NULL &&
            lsm_application_catalog_lookup(catalog, "qualification-masked", "") == NULL;
    }
    const LsmApplicationEntry *utility = lsm_application_catalog_lookup(
        catalog, "qualification-utility", "");
    valid = valid && utility && strcmp(utility->name, "System utility") == 0;
    lsm_application_catalog_destroy(catalog);
    REQUIRE(valid);
    return true;
}

static bool capability_contract(void)
{
    LsmCpuInfo cpu = {.temperature_critical_available = true,
        .temperature_critical_c = 50.0};
    LsmThermalPolicy policy;
    REQUIRE(lsm_cpu_thermal_policy(&cpu, &policy));
    REQUIRE(policy.warning_c < policy.fault_c);
    REQUIRE(approximately(policy.fault_c, 50.0));
    LsmGpuInfo gpu = {0};
    REQUIRE(!lsm_gpu_metric_available(&gpu, LSM_GPU_METRIC_OVERALL));
    gpu.utilization_available = true;
    gpu.utilization_percent = 0.0;
    REQUIRE(lsm_gpu_metric_available(&gpu, LSM_GPU_METRIC_OVERALL));
    REQUIRE(approximately(lsm_gpu_metric_value(&gpu, LSM_GPU_METRIC_OVERALL), 0.0));
    return true;
}

static bool scanner_contract(void)
{
    for (unsigned cycle = 0U; cycle < 8U; cycle++) {
        LsmProcessScanner *scanner = lsm_process_scanner_create();
        REQUIRE(scanner != NULL);
        for (unsigned burst = 0U; burst < 100U; burst++)
            REQUIRE(lsm_process_scanner_request(scanner, LSM_PROCESS_SCAN_NONE));
        LsmProcessInfo *rows = NULL;
        size_t count = 0U;
        const double deadline = monotonic_seconds() + 8.0;
        while (!lsm_process_scanner_take(scanner, &rows, &count) &&
               monotonic_seconds() < deadline)
            settle(20U);
        REQUIRE(rows != NULL && count > 0U);
        lsm_process_list_free(rows);
        REQUIRE(lsm_process_scanner_request(scanner, LSM_PROCESS_SCAN_EXECUTABLE));
        lsm_process_scanner_destroy(scanner);
    }
    settle(300U);
    return true;
}

typedef struct {
    atomic_uint calls;
    atomic_bool released, fail, destroyed;
    atomic_uint callbacks;
} ScannerFixture;

static size_t controlled_scanner_provider(LsmProcessBackend *backend,
    LsmProcessInfo **rows, unsigned flags, void *context)
{
    ScannerFixture *fixture = context;
    (void)atomic_fetch_add(&fixture->calls, 1U);
    const double deadline = monotonic_seconds() + 10.0;
    while (!atomic_load(&fixture->released) && monotonic_seconds() < deadline)
        settle(5U);
    if (!atomic_load(&fixture->released) || atomic_load(&fixture->fail)) {
        *rows = NULL;
        return 0U;
    }
    return lsm_process_scan(backend, rows, flags);
}

static void controlled_scanner_destroy(void *context)
{
    ScannerFixture *fixture = context;
    atomic_store(&fixture->destroyed, true);
}

static void controlled_scanner_callback(void *context)
{
    ScannerFixture *fixture = context;
    (void)atomic_fetch_add(&fixture->callbacks, 1U);
}

static bool wait_for_calls(ScannerFixture *fixture, unsigned calls)
{
    const double deadline = monotonic_seconds() + 8.0;
    while (atomic_load(&fixture->calls) < calls && monotonic_seconds() < deadline)
        settle(10U);
    return atomic_load(&fixture->calls) >= calls;
}

static bool wait_for_scanner_destroy(ScannerFixture *fixture)
{
    const double deadline = monotonic_seconds() + 12.0;
    while (!atomic_load(&fixture->destroyed) && monotonic_seconds() < deadline) {
        while (g_main_context_pending(NULL))
            (void)g_main_context_iteration(NULL, FALSE);
        settle(10U);
    }
    return atomic_load(&fixture->destroyed);
}

/* Exercise the actual detached worker and GLib delivery ownership with a
 * bounded provider fault. A static context remains valid even on failure. */
static bool scanner_cancellation_contract(void)
{
    static ScannerFixture blocked;
    LsmProcessScanner *scanner = lsm_process_scanner_create_with_provider(
        controlled_scanner_provider, &blocked, controlled_scanner_destroy);
    REQUIRE(scanner != NULL);
    lsm_process_scanner_set_ready_callback(scanner, controlled_scanner_callback, &blocked);
    const bool entered = wait_for_calls(&blocked, 1U);
    const double started = monotonic_seconds();
    lsm_process_scanner_destroy(scanner);
    const double elapsed = monotonic_seconds() - started;
    const bool owned = !atomic_load(&blocked.destroyed);
    atomic_store(&blocked.released, true);
    const bool released = wait_for_scanner_destroy(&blocked);
    REQUIRE(entered && elapsed < 0.5 && owned && released &&
            atomic_load(&blocked.callbacks) == 0U);

    static ScannerFixture failure;
    scanner = lsm_process_scanner_create_with_provider(
        controlled_scanner_provider, &failure, controlled_scanner_destroy);
    REQUIRE(scanner != NULL);
    bool okay = wait_for_calls(&failure, 1U);
    if (okay) {
        /* The default first scan requests EXECUTABLE. Matching demand
         * cancels a queued request for an obsolete enrichment mode. */
        okay = lsm_process_scanner_request(scanner, LSM_PROCESS_SCAN_NONE) &&
            lsm_process_scanner_request(scanner, LSM_PROCESS_SCAN_EXECUTABLE);
    }
    atomic_store(&failure.released, true);
    LsmProcessInfo *rows = NULL;
    size_t count = 0U;
    const double deadline = monotonic_seconds() + 8.0;
    while (okay && !lsm_process_scanner_take(scanner, &rows, &count) &&
           monotonic_seconds() < deadline) settle(10U);
    okay = okay && rows && count > 0U;
    lsm_process_list_free(rows);
    settle(100U);
    okay = okay && atomic_load(&failure.calls) == 1U;
    atomic_store(&failure.fail, true);
    okay = lsm_process_scanner_request(scanner, LSM_PROCESS_SCAN_NONE) && okay;
    okay = wait_for_calls(&failure, 2U) && okay;
    settle(100U);
    rows = NULL; count = 99U;
    okay = !lsm_process_scanner_take(scanner, &rows, &count) &&
        !rows && count == 0U && okay;
    atomic_store(&failure.fail, false);
    okay = lsm_process_scanner_request(scanner, LSM_PROCESS_SCAN_NONE) && okay;
    const double recovery = monotonic_seconds() + 8.0;
    while (okay && !lsm_process_scanner_take(scanner, &rows, &count) &&
           monotonic_seconds() < recovery) settle(10U);
    okay = okay && rows && count > 0U;
    lsm_process_list_free(rows);
    lsm_process_scanner_destroy(scanner);
    REQUIRE(wait_for_scanner_destroy(&failure) && okay);
    return true;
}

static void drain_gui(unsigned milliseconds)
{
    const double deadline = monotonic_seconds() + (double)milliseconds / 1000.0;
    do {
        /* Rendering and telemetry can enqueue another event before the
         * queue empties, especially on a software-rendered display. Bound
         * the inner loop as well so every page is actually inspected. */
        while (g_main_context_pending(NULL) && monotonic_seconds() < deadline)
            (void)g_main_context_iteration(NULL, FALSE);
        settle(5U);
    } while (monotonic_seconds() < deadline);
}

static bool gui_contract(void)
{
    REQUIRE(gtk_init_check(NULL, NULL));
    LsmApp *app = lsm_app_create();
    REQUIRE(app != NULL);
    GtkApplication *application = gtk_application_new(
        "org.infiltrator.Qualification", G_APPLICATION_NON_UNIQUE);
    REQUIRE(g_application_register(G_APPLICATION(application), NULL, NULL));
    lsm_app_activate(application, app);
    GtkWidget *window = lsm_app_presentation_window(app);
    GtkWidget *book = lsm_app_page_registry_notebook(app);
    REQUIRE(GTK_IS_WINDOW(window) && GTK_IS_NOTEBOOK(book));
    REQUIRE(gtk_notebook_get_n_pages(GTK_NOTEBOOK(book)) == LSM_TAB_COUNT);
    /* Select a different tab before the deferred restore callback can
     * run. The user's first navigation must win over the saved default. */
    gtk_notebook_set_current_page(GTK_NOTEBOOK(book), LSM_TAB_PROCESSES);
    drain_gui(400U);
    REQUIRE(gtk_notebook_get_current_page(GTK_NOTEBOOK(book)) == LSM_TAB_PROCESSES);
    for (unsigned round = 0U; round < 2U; round++) {
        for (int page = 0; page < LSM_TAB_COUNT; page++) {
            gtk_notebook_set_current_page(GTK_NOTEBOOK(book), page);
            drain_gui(150U);
            if (gtk_notebook_get_current_page(GTK_NOTEBOOK(book)) != page)
                fprintf(stderr, "Round %u expected page %d, observed %d\n",
                        round, page, gtk_notebook_get_current_page(GTK_NOTEBOOK(book)));
            REQUIRE(gtk_notebook_get_current_page(GTK_NOTEBOOK(book)) == page);
            REQUIRE(lsm_app_page_registry_page_built(app, (LsmTabIndex)page));
            GtkWidget *child = gtk_notebook_get_nth_page(GTK_NOTEBOOK(book), page);
            REQUIRE(child != NULL && gtk_widget_get_visible(child));
        }
    }
    gtk_window_resize(GTK_WINDOW(window), 900, 650);
    drain_gui(300U);
    REQUIRE(gtk_widget_get_allocated_width(window) > 0);
    REQUIRE(gtk_widget_get_allocated_height(window) > 0);
    REQUIRE(gtk_widget_get_allocated_width(window) <= 1024);
    REQUIRE(gtk_widget_get_allocated_height(window) <= 768);
    lsm_app_shutdown(app);
    g_object_unref(application);
    lsm_app_free(app);
    return true;
}


/* Independent D-Bus peer on a private bus. A message filter deliberately
 * produces raw malformed reply signatures without GDBus introspection
 * coercion. No calls can reach the host service manager. */
typedef struct {
    atomic_uint fault;
    atomic_uint reloads;
    atomic_uint actions;
    atomic_bool bad_arguments;
} ServiceFixture;

static GDBusMessage *service_fixture_filter(GDBusConnection *connection,
    GDBusMessage *message, gboolean incoming, gpointer user_data)
{
    if (!incoming || g_dbus_message_get_message_type(message) !=
            G_DBUS_MESSAGE_TYPE_METHOD_CALL ||
        g_strcmp0(g_dbus_message_get_interface(message),
                  "org.freedesktop.systemd1.Manager") != 0) return message;
    ServiceFixture *fixture = user_data;
    const char *method = g_dbus_message_get_member(message);
    const unsigned fault = atomic_load(&fixture->fault);
    GVariant *body = NULL;
    GDBusMessage *reply = NULL;
    if (g_strcmp0(method, "ListUnits") == 0) {
        if (fault == 1U) body = g_variant_new("(s)", "wrong signature");
        else {
            GVariantBuilder rows;
            g_variant_builder_init(&rows, G_VARIANT_TYPE("a(ssssssouso)"));
            g_variant_builder_add(&rows, "(ssssssouso)", "zeta.service",
                "Zeta fixture", "loaded", "active", "running", "",
                "/fixture/zeta", (guint32)0U, "", "/");
            g_variant_builder_add(&rows, "(ssssssouso)", "ignored.socket",
                "Socket", "loaded", "active", "listening", "",
                "/fixture/socket", (guint32)0U, "", "/");
            body = g_variant_new("(a(ssssssouso))", &rows);
        }
    } else if (g_strcmp0(method, "ListUnitFiles") == 0) {
        if (fault == 2U) body = g_variant_new("(s)", "wrong signature");
        else if (fault == 3U) reply = g_dbus_message_new_method_error_literal(
            message, "org.freedesktop.DBus.Error.AccessDenied", "fixture denial");
        else {
            GVariantBuilder rows;
            g_variant_builder_init(&rows, G_VARIANT_TYPE("a(ss)"));
            g_variant_builder_add(&rows, "(ss)", "/fixture/zeta.service", "enabled");
            g_variant_builder_add(&rows, "(ss)", "/fixture/alpha.service", "disabled");
            body = g_variant_new("(a(ss))", &rows);
        }
    } else if (g_strcmp0(method, "Reload") == 0) {
        atomic_fetch_add(&fixture->reloads, 1U);
        if (fault == 6U) reply = g_dbus_message_new_method_error_literal(
            message, "org.freedesktop.DBus.Error.AccessDenied", "reload denied");
        else body = g_variant_new("()");
    } else if (g_strcmp0(method, "StartUnit") == 0 ||
               g_strcmp0(method, "StopUnit") == 0 ||
               g_strcmp0(method, "RestartUnit") == 0) {
        atomic_fetch_add(&fixture->actions, 1U);
        GVariant *args = g_dbus_message_get_body(message);
        if (!args || !g_variant_is_of_type(args, G_VARIANT_TYPE("(ss)")))
            atomic_store(&fixture->bad_arguments, true);
        else {
            const char *name = NULL, *mode = NULL;
            g_variant_get(args, "(&s&s)", &name, &mode);
            if (strcmp(name, "zeta.service") || strcmp(mode, "replace"))
                atomic_store(&fixture->bad_arguments, true);
        }
        if (fault == 4U) body = g_variant_new("(s)", "not an object path");
        else if (fault == 5U) reply = g_dbus_message_new_method_error_literal(
            message, "org.freedesktop.DBus.Error.AccessDenied", "action denied");
        else body = g_variant_new("(o)", "/fixture/job");
    } else if (g_strcmp0(method, "EnableUnitFiles") == 0 ||
               g_strcmp0(method, "DisableUnitFiles") == 0) {
        const bool enabling = strcmp(method, "EnableUnitFiles") == 0;
        atomic_fetch_add(&fixture->actions, 1U);
        GVariant *args = g_dbus_message_get_body(message);
        GVariant *expected = g_variant_ref_sink(enabling
            ? g_variant_new("(^asbb)", (const char *[]){"zeta.service", NULL}, FALSE, TRUE)
            : g_variant_new("(^asb)", (const char *[]){"zeta.service", NULL}, FALSE));
        if (!args || !g_variant_equal(args, expected))
            atomic_store(&fixture->bad_arguments, true);
        g_variant_unref(expected);
        GVariantBuilder changes;
        g_variant_builder_init(&changes, G_VARIANT_TYPE("a(sss)"));
        body = enabling ? g_variant_new("(ba(sss))", TRUE, &changes)
                        : g_variant_new("(a(sss))", &changes);
    } else reply = g_dbus_message_new_method_error_literal(
        message, "org.freedesktop.DBus.Error.UnknownMethod", "unexpected method");

    if (!reply) {
        reply = g_dbus_message_new_method_reply(message);
        g_dbus_message_set_body(reply, body);
    }
    (void)g_dbus_connection_send_message(connection, reply,
        G_DBUS_SEND_MESSAGE_FLAGS_NONE, NULL, NULL);
    g_object_unref(reply);
    g_object_unref(message);
    return NULL;
}

static bool service_fixture_checks(GDBusConnection *client, ServiceFixture *fixture)
{
    LsmServiceEntry *entries = NULL;
    size_t count = 0U;
    GError *error = NULL;
    REQUIRE(lsm_service_backend_collect_on_bus(client, &entries, &count, NULL, &error));
    REQUIRE(error == NULL && entries != NULL && count == 2U);
    REQUIRE(strcmp(entries[0].name, "alpha.service") == 0 &&
            strcmp(entries[0].startup, "disabled") == 0);
    REQUIRE(strcmp(entries[1].name, "zeta.service") == 0 &&
            strcmp(entries[1].description, "Zeta fixture") == 0 &&
            strcmp(entries[1].active, "active") == 0 &&
            strcmp(entries[1].substate, "running") == 0 &&
            strcmp(entries[1].startup, "enabled") == 0);
    lsm_service_backend_free(entries);
    for (unsigned fault = 1U; fault <= 3U; ++fault) {
        atomic_store(&fixture->fault, fault);
        entries = NULL;
        count = 99U;
        REQUIRE(!lsm_service_backend_collect_on_bus(client, &entries, &count, NULL, &error));
        REQUIRE(error != NULL && entries == NULL && count == 0U);
        g_clear_error(&error);
    }
    atomic_store(&fixture->fault, 0U);
    const LsmServiceAction actions[] = {LSM_SERVICE_ACTION_START,
        LSM_SERVICE_ACTION_STOP, LSM_SERVICE_ACTION_RESTART,
        LSM_SERVICE_ACTION_ENABLE, LSM_SERVICE_ACTION_DISABLE};
    for (size_t i = 0U; i < sizeof(actions) / sizeof(actions[0]); ++i)
        REQUIRE(lsm_service_backend_action_on_bus(client, "zeta.service",
                                                 actions[i], NULL, &error));
    REQUIRE(error == NULL && atomic_load(&fixture->actions) == 5U &&
            atomic_load(&fixture->reloads) == 2U &&
            !atomic_load(&fixture->bad_arguments));
    for (unsigned fault = 4U; fault <= 6U; ++fault) {
        atomic_store(&fixture->fault, fault);
        REQUIRE(!lsm_service_backend_action_on_bus(client, "zeta.service",
            fault == 6U ? LSM_SERVICE_ACTION_ENABLE : LSM_SERVICE_ACTION_START,
            NULL, &error));
        REQUIRE(error != NULL);
        g_clear_error(&error);
    }
    REQUIRE(atomic_load(&fixture->reloads) == 3U);
    atomic_store(&fixture->fault, 0U);
    GCancellable *cancel = g_cancellable_new();
    g_cancellable_cancel(cancel);
    entries = NULL;
    count = 99U;
    const bool collected = lsm_service_backend_collect_on_bus(
        client, &entries, &count, cancel, &error);
    g_object_unref(cancel);
    REQUIRE(!collected && entries == NULL && count == 0U && error != NULL);
    g_clear_error(&error);
    return true;
}

/* The logind fixture uses the same isolated native bus as the service
 * fixture. It cannot terminate any real desktop or login session. */
typedef struct {
    atomic_uint fault;
    atomic_uint terminations;
    atomic_bool bad_arguments;
} UserFixture;

static GDBusMessage *user_fixture_filter(GDBusConnection *connection,
    GDBusMessage *message, gboolean incoming, gpointer user_data)
{
    if (!incoming || g_dbus_message_get_message_type(message) !=
            G_DBUS_MESSAGE_TYPE_METHOD_CALL) return message;
    const char *interface = g_dbus_message_get_interface(message);
    const char *path = g_dbus_message_get_path(message);
    const bool manager = g_strcmp0(interface, "org.freedesktop.login1.Manager") == 0 &&
                         g_strcmp0(path, "/org/freedesktop/login1") == 0;
    const bool properties = g_strcmp0(interface, "org.freedesktop.DBus.Properties") == 0 &&
                            g_strcmp0(path, "/org/freedesktop/login1/session/fixture") == 0;
    if (!manager && !properties) return message;
    UserFixture *fixture = user_data;
    const unsigned fault = atomic_load(&fixture->fault);
    const char *method = g_dbus_message_get_member(message);
    GVariant *body = NULL;
    GDBusMessage *reply = NULL;
    if (manager && g_strcmp0(method, "ListSessions") == 0) {
        if (fault == 1U) body = g_variant_new("(s)", "wrong signature");
        else {
            GVariantBuilder rows;
            g_variant_builder_init(&rows, G_VARIANT_TYPE("a(susso)"));
            if (fault != 8U) {
                g_variant_builder_add(&rows, "(susso)", "fixture", (guint32)424242U,
                    "fixture-user", "seat0", "/org/freedesktop/login1/session/fixture");
                if (fault == 2U)
                    g_variant_builder_add(&rows, "(susso)", "fixture", (guint32)424242U,
                        "other-user", "seat1", "/org/freedesktop/login1/session/other");
            }
            body = g_variant_new("(a(susso))", &rows);
        }
    } else if (properties && g_strcmp0(method, "GetAll") == 0) {
        GVariant *args = g_dbus_message_get_body(message);
        GVariant *expected = g_variant_ref_sink(g_variant_new("(s)", "org.freedesktop.login1.Session"));
        if (!args || !g_variant_equal(args, expected))
            atomic_store(&fixture->bad_arguments, true);
        g_variant_unref(expected);
        if (fault == 3U) body = g_variant_new("(s)", "wrong signature");
        else if (fault == 4U) reply = g_dbus_message_new_method_error_literal(
            message, "org.freedesktop.DBus.Error.AccessDenied", "properties denied");
        else {
            GVariantBuilder dict;
            g_variant_builder_init(&dict, G_VARIANT_TYPE("a{sv}"));
            g_variant_builder_add(&dict, "{sv}", "State", g_variant_new_string("active"));
            g_variant_builder_add(&dict, "{sv}", "Type", g_variant_new_string("wayland"));
            g_variant_builder_add(&dict, "{sv}", "Class", g_variant_new_string("user"));
            g_variant_builder_add(&dict, "{sv}", "Remote",
                fault == 5U ? g_variant_new_string("false") : g_variant_new_boolean(TRUE));
            g_variant_builder_add(&dict, "{sv}", "RemoteHost", g_variant_new_string("fixture-host"));
            g_variant_builder_add(&dict, "{sv}", "Leader", g_variant_new_uint32(12345U));
            g_variant_builder_add(&dict, "{sv}", "Timestamp", g_variant_new_uint64(123456789U));
            body = g_variant_new("(a{sv})", &dict);
        }
    } else if (manager && g_strcmp0(method, "TerminateSession") == 0) {
        GVariant *args = g_dbus_message_get_body(message);
        GVariant *expected = g_variant_ref_sink(g_variant_new("(s)", "fixture"));
        if (!args || !g_variant_equal(args, expected))
            atomic_store(&fixture->bad_arguments, true);
        g_variant_unref(expected);
        atomic_fetch_add(&fixture->terminations, 1U);
        if (fault == 6U) body = g_variant_new("(s)", "wrong signature");
        else if (fault == 7U) reply = g_dbus_message_new_method_error_literal(
            message, "org.freedesktop.DBus.Error.AccessDenied", "termination denied");
        else body = g_variant_new("()");
    } else reply = g_dbus_message_new_method_error_literal(
        message, "org.freedesktop.DBus.Error.UnknownMethod", "unexpected fixture call");

    if (!reply) {
        reply = g_dbus_message_new_method_reply(message);
        g_dbus_message_set_body(reply, body);
    }
    (void)g_dbus_connection_send_message(connection, reply,
        G_DBUS_SEND_MESSAGE_FLAGS_NONE, NULL, NULL);
    g_object_unref(reply);
    g_object_unref(message);
    return NULL;
}

static bool user_fixture_checks(GDBusConnection *client, UserFixture *fixture)
{
    LsmUserSession *rows = NULL;
    size_t count = 0U;
    GError *error = NULL;
    REQUIRE(lsm_user_backend_collect_on_bus(client, &rows, &count, NULL, &error));
    REQUIRE(!error && rows && count == 1U);
    REQUIRE(strcmp(rows[0].id, "fixture") == 0 &&
            strcmp(rows[0].account_identity, "uid:424242") == 0 &&
            strcmp(rows[0].username, "fixture-user") == 0 &&
            strcmp(rows[0].state, "active") == 0 &&
            strcmp(rows[0].type, "wayland") == 0 &&
            strcmp(rows[0].remote_host, "fixture-host") == 0 &&
            rows[0].remote && rows[0].leader == 12345U &&
            rows[0].timestamp_usec == 123456789U);
    lsm_user_backend_free(rows);
    for (unsigned fault = 1U; fault <= 5U; ++fault) {
        atomic_store(&fixture->fault, fault);
        rows = NULL;
        count = 99U;
        REQUIRE(!lsm_user_backend_collect_on_bus(client, &rows, &count, NULL, &error));
        REQUIRE(error && !rows && count == 0U);
        g_clear_error(&error);
    }
    atomic_store(&fixture->fault, 8U);
    REQUIRE(lsm_user_backend_collect_on_bus(client, &rows, &count, NULL, &error));
    REQUIRE(!rows && count == 0U && !error);
    atomic_store(&fixture->fault, 0U);
    REQUIRE(lsm_user_backend_terminate_on_bus(client, "fixture", NULL, &error));
    REQUIRE(!error);
    for (unsigned fault = 6U; fault <= 7U; ++fault) {
        atomic_store(&fixture->fault, fault);
        REQUIRE(!lsm_user_backend_terminate_on_bus(client, "fixture", NULL, &error));
        REQUIRE(error != NULL);
        g_clear_error(&error);
    }
    atomic_store(&fixture->fault, 0U);
    GCancellable *cancel = g_cancellable_new();
    g_cancellable_cancel(cancel);
    REQUIRE(!lsm_user_backend_collect_on_bus(client, &rows, &count, cancel, &error));
    g_object_unref(cancel);
    REQUIRE(error != NULL && !rows && count == 0U);
    g_clear_error(&error);
    REQUIRE(atomic_load(&fixture->terminations) == 3U &&
            !atomic_load(&fixture->bad_arguments));
    return true;
}

static bool user_bus_checks(GDBusConnection *server, GDBusConnection *client)
{
    UserFixture fixture = {0};
    guint filter = g_dbus_connection_add_filter(server, user_fixture_filter, &fixture, NULL);
    GVariant *name = g_dbus_connection_call_sync(server,
        "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "RequestName",
        g_variant_new("(su)", "org.freedesktop.login1", (guint32)0U),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
    bool okay = false;
    if (name) {
        guint32 result = 0U;
        g_variant_get(name, "(u)", &result);
        g_variant_unref(name);
        if (result == 1U) okay = user_fixture_checks(client, &fixture);
    }
    g_dbus_connection_remove_filter(server, filter);
    return okay;
}

static bool service_bus_contract(void)
{
    /* Launch the disposable native message bus directly. GTestDBus starts
     * a fork-only watcher, which inherits GIO worker allocations from this
     * already multithreaded suite and has emitted LeakSanitizer reports at
     * watcher exit. An exec'd daemon isolates its own memory and does not
     * change the process-wide session-bus environment. Leak checking stays
     * enabled for the qualification runner and every product call. */
    GError *spawn_error = NULL;
    GSubprocess *daemon = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE,
        &spawn_error, "dbus-daemon", "--session", "--nofork",
        "--print-address=1", NULL);
    if (!daemon) {
        if (spawn_error) {
            fprintf(stderr, "Private D-Bus startup: %s\n", spawn_error->message);
            g_error_free(spawn_error);
        }
        return false;
    }
    GDataInputStream *output = g_data_input_stream_new(
        g_subprocess_get_stdout_pipe(daemon));
    gchar *address = g_data_input_stream_read_line(output, NULL, NULL, &spawn_error);
    if (!address || !*address) {
        if (spawn_error) g_error_free(spawn_error);
        g_free(address);
        g_object_unref(output);
        g_subprocess_force_exit(daemon);
        (void)g_subprocess_wait(daemon, NULL, NULL);
        g_object_unref(daemon);
        return false;
    }
    const GDBusConnectionFlags flags = G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION;
    GDBusConnection *server = g_dbus_connection_new_for_address_sync(
        address, flags, NULL, NULL, NULL);
    GDBusConnection *client = g_dbus_connection_new_for_address_sync(
        address, flags, NULL, NULL, NULL);
    ServiceFixture fixture = {0};
    bool okay = false;
    guint filter = 0U;
    if (server && client) {
        filter = g_dbus_connection_add_filter(server, service_fixture_filter,
                                              &fixture, NULL);
        GVariant *name = g_dbus_connection_call_sync(server,
            "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "RequestName",
            g_variant_new("(su)", "org.freedesktop.systemd1", (guint32)0U),
            G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
        if (name) {
            guint32 result = 0U;
            g_variant_get(name, "(u)", &result);
            g_variant_unref(name);
            if (result == 1U) {
                const bool service_okay = service_fixture_checks(client, &fixture);
                const bool user_okay = user_bus_checks(server, client);
                okay = service_okay && user_okay;
            }
        }
    }
    if (client) {
        (void)g_dbus_connection_close_sync(client, NULL, NULL);
        g_object_unref(client);
    }
    if (server) {
        if (filter) g_dbus_connection_remove_filter(server, filter);
        (void)g_dbus_connection_close_sync(server, NULL, NULL);
        g_object_unref(server);
    }
    g_free(address);
    g_object_unref(output);
    g_subprocess_force_exit(daemon);
    (void)g_subprocess_wait(daemon, NULL, NULL);
    g_object_unref(daemon);
    REQUIRE(okay);
    return true;
}


/* Independent exact byte oracle for the published CSV schema. Exercise
 * spreadsheet safety, unavailable fields, selected identities, native mode
 * preservation and failure-atomic replacement of an existing document. */
static bool export_bytes_contract(void)
{
    LsmProcessInfo rows[3] = {0};
    rows[0] = (LsmProcessInfo){
        .pid = 42U, .ppid = 7U, .instance_id = 111U,
        .name = "A,\"B\"", .user = "=SUM(1,2)", .state = "running",
        .cpu_percent = 12.5, .cpu_time_nanoseconds = 123U,
        .rss_bytes = 4096U, .threads = 3U,
        .read_bytes_per_sec = 4.25, .write_bytes_per_sec = 5.5,
        .io_rate_available = true, .gpu_available = true,
        .gpu_percent = 6.75, .gpu_engine = "engine", .gpu_memory_bytes = 8192U,
        .read_bytes = 100U, .write_bytes = 200U, .io_totals_available = true,
        .handle_count = 8U, .handle_count_available = true,
        .context_switches = 9U, .page_faults = 10U,
        .priority = LSM_PROCESS_PRIORITY_ABOVE_NORMAL,
        .executable = "/bin/a b", .command = "\t@formula \"x\"\ny"
    };
    rows[1] = (LsmProcessInfo){.pid = 43U, .instance_id = 222U,
        .name = "Plain", .priority = LSM_PROCESS_PRIORITY_NORMAL,
        .read_bytes_per_sec = NAN, .write_bytes_per_sec = NAN, .gpu_percent = NAN};
    rows[2] = (LsmProcessInfo){.pid = 42U, .instance_id = 999U, .name = "stale"};
    const LsmProcessId pids[] = {42U, 43U};
    const LsmProcessInstanceId instances[] = {111U, 222U};
    LsmProcessExportView view = {
        .processes = rows, .process_count = 3U,
        .selected_group_pids = pids, .selected_group_instance_ids = instances,
        .selected_group_count = 2U
    };
    const char expected[] =
        "Name,PID,Parent PID,User,Status,CPU (%),CPU time (ns),Memory (bytes),Threads,Read (bytes/s),Write (bytes/s),GPU (%),GPU engine,GPU memory (bytes),Read total (bytes),Write total (bytes),Handles,Context switches,Page faults,Priority,Executable,Command\n"
        "\"A,\"\"B\"\"\",42,7,\"'=SUM(1,2)\",\"running\",12.500,123,4096,3,4.250,5.500,6.750,\"engine\",8192,100,200,8,9,10,\"Above normal\",\"/bin/a b\",\"' @formula \"\"x\"\"y\"\n"
        "\"Plain\",43,0,\"\",\"\",0.000,0,0,0,,,,\"N/A\",0,,,,0,0,\"Normal\",\"\",\"\"\n";
    char path[1024], error[256];
    REQUIRE(path_for(path, sizeof(path), "qualification-export.csv"));
    REQUIRE(write_fixture("qualification-export.csv", "previous document"));
    REQUIRE(chmod(path, 0640) == 0);
    REQUIRE(lsm_process_export_selection_count(&view) == 2U);
    REQUIRE(lsm_process_export_write_view(&view, path, error, sizeof(error)));
    REQUIRE(error[0] == '\0');
    struct stat information;
    REQUIRE(stat(path, &information) == 0 && (information.st_mode & 0777U) == 0640U);
    char *contents = NULL;
    gsize length = 0U;
    REQUIRE(g_file_get_contents(path, &contents, &length, NULL));
    const bool exact = length == sizeof(expected) - 1U &&
        memcmp(contents, expected, sizeof(expected) - 1U) == 0;
    g_free(contents);
    REQUIRE(exact);

    /* The second selected row fails after the first row was serialized.
     * The previously published file must remain byte-for-byte unchanged. */
    rows[1].cpu_percent = NAN;
    REQUIRE(!lsm_process_export_write_view(&view, path, error, sizeof(error)));
    REQUIRE(error[0] != '\0');
    rows[1].cpu_percent = 0.0;
    view.selected_group_instance_ids = NULL;
    REQUIRE(!lsm_process_export_write_view(&view, path, error, sizeof(error)));
    view.selected_group_instance_ids = instances;

    char blocked[1024], denied_path[1024];
    REQUIRE(path_for(blocked, sizeof(blocked), "export-denied"));
    REQUIRE(path_for(denied_path, sizeof(denied_path), "export-denied/document.csv"));
    REQUIRE(mkdir(blocked, 0700) == 0);
    REQUIRE(write_fixture("export-denied/document.csv", "protected document"));
    REQUIRE(chmod(blocked, 0500) == 0);
    bool denied = false;
    if (geteuid() != 0U) {
        denied = !lsm_process_export_write_view(&view, denied_path, error, sizeof(error));
    } else {
        /* Root can bypass mode bits. Observe a real unprivileged child
         * instead of silently skipping the permission-denial contract. */
        const pid_t worker = fork();
        if (worker == 0) {
            if (setgid(65534U) != 0 || setuid(65534U) != 0) _exit(2);
            _exit(!lsm_process_export_write_view(&view, denied_path,
                                                error, sizeof(error)) ? 0 : 1);
        }
        int status = 0;
        denied = worker > 0 && waitpid(worker, &status, 0) == worker &&
                 WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    REQUIRE(chmod(blocked, 0700) == 0);
    REQUIRE(denied);
    REQUIRE(g_file_get_contents(denied_path, &contents, &length, NULL));
    const bool protected_file = strcmp(contents, "protected document") == 0;
    g_free(contents);
    REQUIRE(protected_file);
    REQUIRE(g_file_get_contents(path, &contents, &length, NULL));
    const bool preserved = length == sizeof(expected) - 1U &&
        memcmp(contents, expected, sizeof(expected) - 1U) == 0;
    g_free(contents);
    REQUIRE(preserved);
    REQUIRE(stat(path, &information) == 0 && (information.st_mode & 0777U) == 0640U);
    return true;
}


/* Reload the actual production history model and publish its normalized
 * result. The oracle compares on-disk records, not private hash values. */
static bool history_reload_contract(void)
{
    char directory[1024], path[1024];
    REQUIRE(path_for(directory, sizeof(directory), "history-model"));
    REQUIRE(path_for(path, sizeof(path), "history-model/app-history.tsv"));
    REQUIRE(mkdir(directory, 0700) == 0);
    const char alpha[] = "a|/bin/a\tAlpha\tuser\t/bin/a\t12.500000\t30.250000\t123\t456\t789\t100\t200";
    const char beta[] = "b|/bin/b\tBeta\tuser\t/bin/b\t2.000000\t3.000000\t4\t5\t6\t100\t200";
    const char gamma[] = "c|/bin/c\tGamma\tuser\t/bin/c\t0.000000\t0.000000\t0\t0\t0\t100\t200";
    GString *seed = g_string_new("# System-Monitor App History v1\n");
    REQUIRE(seed != NULL);
    g_string_append_printf(seed, "%s\n", alpha);
    g_string_append(seed,
        "a|/bin/a\tOld alpha\tuser\t/bin/a\t1\t2\t3\t4\t5\t80\t90\n");
    g_string_append(seed, "\tEmpty identity\tuser\t/bin/invalid\t1\t2\t3\t4\t5\t1\t2\n");
    const char binary[] = "binary\tBad\tuser\t/bin/bad\t1\t2\t3\t4\t5\t1\t2\0junk\n";
    g_string_append_len(seed, binary, (gssize)(sizeof(binary) - 1U));
    g_string_append_printf(seed, "%s\r\n", beta);
    for (size_t i = 0U; i < 17000U; ++i) g_string_append_c(seed, 'x');
    g_string_append_c(seed, '\n');
    g_string_append_printf(seed, "%s\n", gamma);
    g_string_append(seed, "bad-number\tBad\tuser\t/bin/bad\tnan\t2\t3\t4\t5\t1\t2\n");
    g_string_append(seed, "torn\tTorn\tuser\t/bin/torn\t1\t2\t3\t4\t5\t1\t2");
    const bool seeded = g_file_set_contents(path, seed->str, (gssize)seed->len, NULL);
    g_string_free(seed, TRUE);
    REQUIRE(seeded);

    LsmApp *app = lsm_app_create();
    REQUIRE(app != NULL);
    const int directory_length = snprintf(app->paths.config_dir,
        sizeof(app->paths.config_dir), "%s", directory);
    REQUIRE(directory_length > 0 &&
            (size_t)directory_length < sizeof(app->paths.config_dir));
    const LsmProcessInfo no_rows = {0};
    lsm_app_history_ingest(app, &no_rows, 0U);
    lsm_history_save(app);
    lsm_history_destroy(app);
    lsm_app_free(app);

    char *contents = NULL;
    REQUIRE(g_file_get_contents(path, &contents, NULL, NULL));
    gchar **lines = g_strsplit(contents, "\n", -1);
    bool found_alpha = false, found_beta = false, found_gamma = false;
    bool canonical = g_strv_length(lines) == 5U &&
        strcmp(lines[0], "# System-Monitor App History v1") == 0 &&
        lines[4][0] == '\0';
    if (canonical) {
        for (size_t i = 1U; i < 4U; ++i) {
            if (strcmp(lines[i], alpha) == 0) found_alpha = true;
            else if (strcmp(lines[i], beta) == 0) found_beta = true;
            else if (strcmp(lines[i], gamma) == 0) found_gamma = true;
            else canonical = false;
        }
    }
    g_strfreev(lines);
    g_free(contents);
    REQUIRE(canonical && found_alpha && found_beta && found_gamma);

    /* A separate application lifetime must reload the durable values and
     * add only the new native instance's counter deltas. */
    app = lsm_app_create();
    REQUIRE(app != NULL);
    const int length = snprintf(app->paths.config_dir,
        sizeof(app->paths.config_dir), "%s", directory);
    REQUIRE(length > 0 && (size_t)length < sizeof(app->paths.config_dir));
    LsmProcessInfo process = {.pid = 42U, .instance_id = 1234U,
        .account_identity = "a", .executable = "/bin/a", .name = "Alpha",
        .user = "user", .cpu_time_nanoseconds = 10000000000ULL,
        .read_bytes = 100U, .write_bytes = 200U, .rss_bytes = 500U,
        .io_totals_available = true};
    lsm_app_history_ingest(app, &process, 1U);
    process.cpu_time_nanoseconds += 2000000000ULL;
    process.read_bytes += 17U;
    process.write_bytes += 23U;
    process.rss_bytes = 1000U;
    lsm_app_history_ingest(app, &process, 1U);
    lsm_history_save(app);
    lsm_history_destroy(app);
    lsm_app_free(app);
    REQUIRE(g_file_get_contents(path, &contents, NULL, NULL));
    lines = g_strsplit(contents, "\n", -1);
    bool accumulated = false;
    found_beta = false;
    found_gamma = false;
    canonical = g_strv_length(lines) == 5U;
    if (canonical) {
        for (size_t i = 1U; i < 4U; ++i) {
            if (strcmp(lines[i], beta) == 0) found_beta = true;
            else if (strcmp(lines[i], gamma) == 0) found_gamma = true;
            else {
                gchar **fields = g_strsplit(lines[i], "\t", -1);
                if (g_strv_length(fields) == 11U &&
                    strcmp(fields[0], "a|/bin/a") == 0 &&
                    strcmp(fields[4], "14.500000") == 0 &&
                    strcmp(fields[6], "140") == 0 &&
                    strcmp(fields[7], "479") == 0 &&
                    strcmp(fields[8], "1000") == 0 &&
                    strcmp(fields[9], "100") == 0) accumulated = true;
                else canonical = false;
                g_strfreev(fields);
            }
        }
    }
    g_strfreev(lines);
    g_free(contents);
    REQUIRE(canonical && accumulated && found_beta && found_gamma);
    return true;
}

/* Read native PSI through an independent fixed-format stdio oracle. Kernel
 * counters can advance between reads; bracket the production sample rather
 * than requiring equality with a separately timed observation. */
static bool native_pressure_total(const char *path, uint64_t *total)
{
    FILE *file = fopen(path, "r");
    if (!file) return false;
    double a = 0.0, b = 0.0, c = 0.0;
    unsigned long long value = 0U;
    const int matched = fscanf(file, "some avg10=%lf avg60=%lf avg300=%lf total=%llu",
                               &a, &b, &c, &value);
    const bool okay = fclose(file) == 0 && matched == 4 &&
                      percent(a) && percent(b) && percent(c);
    if (okay) *total = (uint64_t)value;
    return okay;
}

static bool pressure_contract(void)
{
    LsmPressureInfo info = {0};
    REQUIRE(lsm_pressure_parse(
        "full total=9 avg300=3 avg60=2 avg10=1 extension=on\n"
        "some extension=off avg300=6 total=18446744073709551615 avg10=0 avg60=4\n",
        &info));
    REQUIRE(info.available && info.full_available &&
            info.some_total_us == UINT64_MAX && info.full_total_us == 9U &&
            approximately(info.some_avg10, 0.0) &&
            approximately(info.some_avg60, 4.0) &&
            approximately(info.some_avg300, 6.0) &&
            approximately(info.full_avg10, 1.0));
    const char *invalid[] = {
        "some avg10=0 avg60=1 avg300=2 total=3 next=x next=y\n",
        "some avg10=0 avg60=1 avg300=2 total=3 avg10=0\n",
        "some avg10=0 avg60=1 avg300=2 total=18446744073709551616\n",
        "some avg10=0 avg60=1 avg300=2 total=3 next=a=b\n",
        "some avg10=0 avg60=1 avg300=2 total=3 next=\n",
        "some avg10=0 avg60=1 avg300=2 total=3\nfull avg10=0 avg60=1 total=3\n",
        "some avg10=0 avg60=1 avg300=2 total=3\nsome avg10=0 avg60=1 avg300=2 total=3\n",
        "some avg10=0 avg60=1 avg300=2 total=3",
        "some avg10=-1 avg60=1 avg300=2 total=3\n",
        "some avg10=101 avg60=1 avg300=2 total=3\n",
        "some avg10=inf avg60=1 avg300=2 total=3\n"
    };
    for (size_t i = 0U; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        info.available = true;
        info.full_available = true;
        info.some_total_us = UINT64_MAX;
        REQUIRE(!lsm_pressure_parse(invalid[i], &info));
        REQUIRE(!info.available && !info.full_available &&
                info.some_total_us == 0U && info.full_total_us == 0U);
    }
    const char *paths[] = {"/proc/pressure/cpu", "/proc/pressure/memory",
                           "/proc/pressure/io"};
    for (size_t i = 0U; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        uint64_t before = 0U, after = 0U;
        REQUIRE(native_pressure_total(paths[i], &before));
        REQUIRE(lsm_pressure_read(paths[i], &info));
        REQUIRE(native_pressure_total(paths[i], &after));
        REQUIRE(info.available && before <= info.some_total_us &&
                info.some_total_us <= after &&
                percent(info.some_avg10) && percent(info.some_avg60) &&
                percent(info.some_avg300));
        if (i != 0U) REQUIRE(info.full_available);
        if (info.full_available)
            REQUIRE(percent(info.full_avg10) && percent(info.full_avg60) &&
                    percent(info.full_avg300));
    }
    return true;
}

/* Separate-process qualification uses Common's independently built native
 * clock and calendar modules at their canonical installed locations. The
 * oracle is literal civil arithmetic (not a second call to the renderer). */
static bool temporal_resource_contract(void)
{
    REQUIRE(setlocale(LC_ALL, "C") != NULL);
    REQUIRE(setenv("TZ", "UTC0", 1) == 0);
    tzset();
    char marker[1024];
    REQUIRE(path_for(marker, sizeof(marker), "temporal-provider-marker"));
    REQUIRE(setenv("INFILTRATR_TEMPORAL_PROVIDER_MARKER_PATH", marker, 1) == 0);
    char text[LSM_TEMPORAL_PRESENTATION_CAPACITY];
    REQUIRE(lsm_temporal_format_epoch_microseconds(-1, true, true, true,
                                                    text, sizeof(text)));
    REQUIRE(strcmp(text, "12/31/69 23:59:59 +0000") == 0);
    REQUIRE(lsm_temporal_format_epoch_seconds(0, true, true, false,
                                             text, sizeof(text)));
    REQUIRE(strcmp(text, "01/01/70 00:00 +0000") == 0);
    REQUIRE(lsm_temporal_format_duration_seconds(90061U, text, sizeof(text)));
    REQUIRE(strcmp(text, "1d 01:01:01") == 0);
    REQUIRE(lsm_temporal_format_remaining_seconds(3661U, text, sizeof(text)));
    REQUIRE(strcmp(text, "1h 01m") == 0);
    REQUIRE(lsm_temporal_format_remaining_seconds(0U, text, sizeof(text)));
    REQUIRE(strcmp(text, "N/A") == 0);
    REQUIRE(!lsm_temporal_format_epoch_seconds(INT64_MAX, true, true, true,
                                               text, sizeof(text)));
    REQUIRE(strcmp(text, "N/A") == 0);
    char short_text[4];
    REQUIRE(!lsm_temporal_format_epoch_seconds(0, true, true, true,
                                              short_text, sizeof(short_text)));
    REQUIRE(strcmp(short_text, "N/A") == 0);

    REQUIRE(write_fixture("temporal-provider-marker",
        "provider=system-settings\npolicy-version=3\ncontract=infiltratr-temporal-v3\n"));
    InfiltratrTemporalPolicyV3 policy;
    REQUIRE(infiltratr_temporal_policy_v3_default(&policy));
    strcpy(policy.clock_mode, "standard-24");
    strcpy(policy.calendar, "thai-buddhist-solar");
    policy.show_seconds = true;
    REQUIRE(infiltratr_temporal_posix_policy_save(&policy) == 0);
    settle(600U); /* Production refresh interval is 500 ms. */
    /* POSIX TZ defines a positive civil offset of 05:30:45, deliberately
     * including seconds. -1 microsecond must floor to the previous second. */
    REQUIRE(setenv("TZ", "TST-5:30:45", 1) == 0);
    tzset();
    REQUIRE(lsm_temporal_format_epoch_microseconds(-1, true, true, false,
                                                    text, sizeof(text)));
    REQUIRE(strcmp(text, "1 January 2513 B.E. 05:30:44 +053045") == 0);
    REQUIRE(lsm_temporal_format_epoch_microseconds(0, false, true, false,
                                                   text, sizeof(text)));
    REQUIRE(strcmp(text, "05:30:45 +053045") == 0);
    REQUIRE(lsm_temporal_format_duration_seconds(90061U, text, sizeof(text)));
    REQUIRE(strcmp(text, "1d 01:01:01") == 0);
    REQUIRE(!lsm_temporal_format_duration_seconds(UINT64_MAX, text, sizeof(text)));
    REQUIRE(strcmp(text, "N/A") == 0);

    /* A calendar selection remains active when the clock switches to
     * native locale mode; policy precision overrides the caller default. */
    strcpy(policy.clock_mode, "standard");
    policy.show_seconds = false;
    REQUIRE(infiltratr_temporal_posix_policy_save(&policy) == 0);
    settle(600U);
    REQUIRE(lsm_temporal_format_epoch_seconds(0, true, true, true,
                                             text, sizeof(text)));
    REQUIRE(strcmp(text, "1 January 2513 B.E. 05:30 +053045") == 0);
    REQUIRE(lsm_temporal_format_duration_seconds(90061U, text, sizeof(text)));
    REQUIRE(strcmp(text, "1d 01:01") == 0);
    REQUIRE(!lsm_temporal_format_epoch_seconds(0, true, true, true,
                                              short_text, sizeof(short_text)));
    REQUIRE(strcmp(short_text, "N/A") == 0);
    /* Losing authority returns to native presentation, never stale
     * selected resources. Canonical time remains unchanged. */
    REQUIRE(unlink(marker) == 0);
    settle(600U);
    REQUIRE(setenv("TZ", "UTC0", 1) == 0);
    tzset();
    REQUIRE(lsm_temporal_format_epoch_seconds(0, true, true, true,
                                             text, sizeof(text)));
    REQUIRE(strcmp(text, "01/01/70 00:00:00 +0000") == 0);
    return true;
}

/* The oracle reads the kernel's independent /proc/diskstats view before
 * and after the production sysfs sample; neither parser calls the other. */
static bool independent_disk_sectors(const char *name, uint64_t *read_sectors,
                                     uint64_t *write_sectors)
{
    FILE *stream = fopen("/proc/diskstats", "r");
    if (!stream) return false;
    char line[1024], device[64];
    bool found = false;
    while (fgets(line, sizeof(line), stream)) {
        unsigned major_number, minor_number;
        unsigned long long fields[7];
        if (sscanf(line, "%u %u %63s %llu %llu %llu %llu %llu %llu %llu",
            &major_number, &minor_number, device, &fields[0], &fields[1], &fields[2],
            &fields[3], &fields[4], &fields[5], &fields[6]) != 10) continue;
        if (strcmp(name, device) != 0) continue;
        *read_sectors = (uint64_t)fields[2];
        *write_sectors = (uint64_t)fields[6];
        found = true;
        break;
    }
    return fclose(stream) == 0 && found;
}

static bool native_disk_counter_contract(void)
{
    LsmSystemSources *sources = NULL;
    REQUIRE(lsm_sources_init(&sources));
    LsmBlockDeviceRecord records[LSM_MAX_DISKS] = {0};
    size_t count = 0U;
    REQUIRE(lsm_sources_list_block_devices_checked(sources, records, LSM_MAX_DISKS, &count));
    REQUIRE(count > 0U);
    for (size_t i = 0U; i < count; ++i) {
        uint64_t rb = 0U, wb = 0U, ra = 0U, wa = 0U;
        LsmDiskCounters counters = {0};
        REQUIRE(records[i].instance_identity[0]);
        REQUIRE(independent_disk_sectors(records[i].name, &rb, &wb));
        REQUIRE(lsm_sources_read_block_counters(sources, records[i].name,
            records[i].instance_identity, &counters));
        REQUIRE(independent_disk_sectors(records[i].name, &ra, &wa));
        REQUIRE(rb <= counters.read_sectors && counters.read_sectors <= ra);
        REQUIRE(wb <= counters.write_sectors && counters.write_sectors <= wa);
        REQUIRE(!lsm_sources_read_block_counters(sources, records[i].name,
            "diskseq:invalid-test-identity", &counters));
        REQUIRE(counters.read_sectors == 0U && counters.write_sectors == 0U);
    }
    lsm_sources_destroy(sources);
    return true;
}

static bool disk_replacement_contract(void)
{
    char root[1024], block[1024], device[1024];
    REQUIRE(path_for(root, sizeof(root), "disk-sys"));
    REQUIRE(path_for(block, sizeof(block), "disk-sys/block"));
    REQUIRE(path_for(device, sizeof(device), "disk-sys/block/sdz"));
    REQUIRE(mkdir(root, 0700) == 0 && mkdir(block, 0700) == 0 &&
            mkdir(device, 0700) == 0);
    REQUIRE(write_fixture("disk-sys/block/sdz/diskseq", "100\n"));
    REQUIRE(write_fixture("disk-sys/block/sdz/size", "4096\n"));
    REQUIRE(write_fixture("disk-sys/block/sdz/stat", "1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17\n"));
    REQUIRE(setenv("LSM_SYSFS_ROOT", root, 1) == 0 &&
            setenv("LSM_DEV_ROOT", root, 1) == 0);
    LsmSystemSources *sources = NULL;
    const bool initialised = lsm_sources_init(&sources);
    REQUIRE(unsetenv("LSM_SYSFS_ROOT") == 0 && unsetenv("LSM_DEV_ROOT") == 0);
    REQUIRE(initialised);
    LsmBlockDeviceRecord row[1] = {0};
    size_t count = 0U;
    LsmDiskCounters counters = {0};
    REQUIRE(lsm_sources_list_block_devices_checked(sources, row, 1U, &count));
    REQUIRE(count == 1U && row[0].size_bytes == 2097152U &&
            strcmp(row[0].instance_identity, "diskseq:100") == 0);
    REQUIRE(lsm_sources_read_block_counters(sources, "sdz", row[0].instance_identity, &counters));
    REQUIRE(counters.read_operations == 1U && counters.read_sectors == 3U &&
            counters.read_ms == 4U && counters.write_operations == 5U &&
            counters.write_sectors == 7U && counters.write_ms == 8U &&
            counters.in_progress_operations == 9U && counters.io_ms == 10U &&
            counters.weighted_io_ms == 11U);
    LsmDiskInfo *disk = calloc(1U, sizeof(*disk));
    REQUIRE(disk != NULL);
    LsmDiskAccountingState state = {0};
    lsm_disk_accounting_update(disk, &state, &counters, 1.0);
    REQUIRE(isnan(disk->read_bytes_per_sec));
    REQUIRE(write_fixture("disk-sys/block/sdz/stat", "2 2 13 4 6 6 27 8 0 20 21\n"));
    REQUIRE(lsm_sources_read_block_counters(sources, "sdz", row[0].instance_identity, &counters));
    lsm_disk_accounting_update(disk, &state, &counters, 1.0);
    REQUIRE(approximately(disk->read_bytes_per_sec, 5120.0));
    REQUIRE(approximately(disk->write_bytes_per_sec, 10240.0));
    REQUIRE(write_fixture("disk-sys/block/sdz/diskseq", "101\n"));
    REQUIRE(!lsm_sources_read_block_counters(sources, "sdz", row[0].instance_identity, &counters));
    lsm_disk_accounting_update(disk, &state, NULL, 1.0);
    REQUIRE(isnan(disk->read_bytes_per_sec));
    REQUIRE(lsm_sources_list_block_devices_checked(sources, row, 1U, &count));
    REQUIRE(count == 1U && strcmp(row[0].instance_identity, "diskseq:101") == 0);
    REQUIRE(lsm_sources_read_block_counters(sources, "sdz", row[0].instance_identity, &counters));
    lsm_disk_accounting_update(disk, &state, &counters, 1.0);
    REQUIRE(isnan(disk->read_bytes_per_sec));
    const char *invalid[] = {"1 2 3\n", "1 2 -3 4 5 6 7 8 9 10 11\n",
        "1 2 18446744073709551616 4 5 6 7 8 9 10 11\n",
        "1 2 3 4 5 6 7 8 9 10 11 invalid\n", "1 2 3 4 5 6 7 8 9 10 11"};
    for (size_t i = 0U; i < sizeof(invalid)/sizeof(invalid[0]); ++i) {
        REQUIRE(write_fixture("disk-sys/block/sdz/stat", invalid[i]));
        REQUIRE(!lsm_sources_read_block_counters(sources, "sdz", row[0].instance_identity, &counters));
        REQUIRE(counters.read_sectors == 0U && counters.write_sectors == 0U);
    }
    free(disk);
    lsm_sources_destroy(sources);
    return true;
}

/* Only run in the isolated veth namespace created by the qualification
 * recipe. Send a bounded set of experimental Ethernet frames to the peer;
 * no host interface, external network or DNS service is used. */
static bool transfer_veth_frames(int tx, int rx, unsigned tx_index)
{
    struct timeval timeout = {.tv_sec = 2, .tv_usec = 0};
    REQUIRE(setsockopt(rx, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    struct sockaddr_ll destination = {0};
    destination.sll_family = AF_PACKET;
    destination.sll_protocol = htons(0x88b5U);
    destination.sll_ifindex = (int)tx_index;
    destination.sll_halen = 6U;
    const unsigned char peer_mac[] = {2, 0, 0, 0, 0, 0x22};
    const unsigned char local_mac[] = {2, 0, 0, 0, 0, 0x11};
    memcpy(destination.sll_addr, peer_mac, sizeof(peer_mac));
    unsigned char frame[128] = {0}, received[128];
    memcpy(frame, peer_mac, 6U);
    memcpy(frame + 6U, local_mac, 6U);
    frame[12] = 0x88U; frame[13] = 0xb5U;
    for (unsigned i = 0U; i < 128U; ++i) {
        frame[14] = (unsigned char)i;
        REQUIRE(sendto(tx, frame, sizeof(frame), 0,
            (const struct sockaddr *)&destination, sizeof(destination)) == (ssize_t)sizeof(frame));
        REQUIRE(recv(rx, received, sizeof(received), 0) == (ssize_t)sizeof(received));
        REQUIRE(memcmp(frame, received, sizeof(frame)) == 0);
    }
    return true;
}

static bool veth_counter_pair(LsmSystemSources *sources, const char *left, const char *right,
                             LsmNetworkCounterRecord *tx, LsmNetworkCounterRecord *rx)
{
    LsmNetworkCounterRecord rows[LSM_MAX_NETS] = {0};
    size_t count = 0U;
    REQUIRE(lsm_sources_read_network_counters_checked(sources, rows, LSM_MAX_NETS, &count));
    bool found_left = false, found_right = false;
    for (size_t i = 0U; i < count; ++i) {
        if (strcmp(rows[i].name, left) == 0) { *tx = rows[i]; found_left = true; }
        if (strcmp(rows[i].name, right) == 0) { *rx = rows[i]; found_right = true; }
    }
    REQUIRE(count == 2U && found_left && found_right);
    return true;
}

static bool native_veth_checks(LsmSystemSources *sources, int tx, int rx,
                               int control, unsigned tx_index)
{
    REQUIRE(native_network_counter_oracle(sources));
    LsmNetworkCounterRecord before_tx, before_rx, after_tx, after_rx;
    REQUIRE(veth_counter_pair(sources, "lsmqa0", "lsmqa1", &before_tx, &before_rx));
    uint64_t native_tx = 0U, native_rx = 0U;
    REQUIRE(native_interface_value("lsmqa0", "statistics/tx_bytes", &native_tx));
    REQUIRE(native_interface_value("lsmqa1", "statistics/rx_bytes", &native_rx));
    REQUIRE(transfer_veth_frames(tx, rx, tx_index));
    REQUIRE(veth_counter_pair(sources, "lsmqa0", "lsmqa1", &after_tx, &after_rx));
    uint64_t final_tx = 0U, final_rx = 0U;
    REQUIRE(native_interface_value("lsmqa0", "statistics/tx_bytes", &final_tx));
    REQUIRE(native_interface_value("lsmqa1", "statistics/rx_bytes", &final_rx));
    REQUIRE(final_tx >= native_tx + 128U * 128U && final_rx >= native_rx + 128U * 128U);
    REQUIRE(after_tx.tx_bytes >= before_tx.tx_bytes + 128U * 128U &&
            after_rx.rx_bytes >= before_rx.rx_bytes + 128U * 128U);
    REQUIRE(after_tx.tx_bytes <= final_tx && after_rx.rx_bytes <= final_rx);
    REQUIRE(strcmp(before_tx.instance_identity, after_tx.instance_identity) == 0 &&
            strcmp(before_rx.instance_identity, after_rx.instance_identity) == 0);

    /* Drain pre-existing events and require a quiet event socket before
     * changing the isolated link. A permanent 'changed' fallback fails. */
    bool quiet = false;
    for (unsigned i = 0U; i < 20U && !quiet; ++i) {
        quiet = !lsm_sources_network_topology_changed(sources);
        if (!quiet) settle(50U);
    }
    REQUIRE(quiet);
    struct ifreq request = {0};
    strcpy(request.ifr_name, "lsmqa1");
    REQUIRE(ioctl(control, SIOCGIFFLAGS, &request) == 0);
    request.ifr_flags = (short)(request.ifr_flags & ~IFF_UP);
    REQUIRE(ioctl(control, SIOCSIFFLAGS, &request) == 0);
    strcpy(request.ifr_newname, "lsmqa2");
    REQUIRE(ioctl(control, SIOCSIFNAME, &request) == 0);
    memset(&request, 0, sizeof(request));
    strcpy(request.ifr_name, "lsmqa2");
    REQUIRE(ioctl(control, SIOCGIFFLAGS, &request) == 0);
    request.ifr_flags = (short)(request.ifr_flags | IFF_UP);
    REQUIRE(ioctl(control, SIOCSIFFLAGS, &request) == 0);
    bool changed = false;
    for (unsigned i = 0U; i < 20U && !changed; ++i) {
        changed = lsm_sources_network_topology_changed(sources);
        if (!changed) settle(50U);
    }
    REQUIRE(changed && if_nametoindex("lsmqa1") == 0U && if_nametoindex("lsmqa2") > 0U);
    REQUIRE(veth_counter_pair(sources, "lsmqa0", "lsmqa2", &after_tx, &after_rx));
    REQUIRE(strcmp(before_rx.instance_identity, after_rx.instance_identity) == 0);
    REQUIRE(native_network_counter_oracle(sources));
    return true;
}

static bool native_veth_contract(void)
{
    const unsigned tx_index = if_nametoindex("lsmqa0");
    const unsigned rx_index = if_nametoindex("lsmqa1");
    REQUIRE(tx_index > 0U && rx_index > 0U && tx_index != rx_index);
    LsmSystemSources *sources = NULL;
    REQUIRE(lsm_sources_init(&sources));
    int tx = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(0x88b5U));
    int rx = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(0x88b5U));
    int control = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_ll address = {0};
    address.sll_family = AF_PACKET;
    address.sll_protocol = htons(0x88b5U);
    address.sll_ifindex = (int)rx_index;
    const bool okay = tx >= 0 && rx >= 0 && control >= 0 &&
        bind(rx, (const struct sockaddr *)&address, sizeof(address)) == 0 &&
        native_veth_checks(sources, tx, rx, control, tx_index);
    if (tx >= 0) close(tx);
    if (rx >= 0) close(rx);
    if (control >= 0) close(control);
    lsm_sources_destroy(sources);
    return okay;
}

/* Resolve the workspace filesystem's actual kernel block identity. Test
 * only a disposable regular file; never write a raw device or existing file. */
static bool workload_disk_members(const char *device,
    const LsmBlockDeviceRecord *rows, size_t count, bool *selected, unsigned depth)
{
    /* Follow native device-mapper/RAID backing edges before considering
     * the whole-device inventory. Partitions resolve to their parent disk.
     * No guessed disk name or arbitrary unrelated disk is acceptable. */
    if (depth >= 16U) return false;
    char path[4096], child[4096];
    int n = snprintf(path, sizeof(path), "%s/slaves", device);
    if (n <= 0 || (size_t)n >= sizeof(path)) return false;
    DIR *slaves = opendir(path);
    bool has_slaves = false, okay = true;
    if (slaves) {
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(slaves);
            if (!entry) {
                if (errno != 0) okay = false;
                break;
            }
            if (entry->d_name[0] == '.') continue;
            has_slaves = true;
            n = snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
            if (n <= 0 || (size_t)n >= sizeof(child)) { okay = false; break; }
            char *resolved = realpath(child, NULL);
            if (!resolved) { okay = false; break; }
            const bool member = workload_disk_members(resolved, rows, count, selected, depth + 1U);
            free(resolved);
            if (!member) { okay = false; break; }
        }
        if (closedir(slaves) != 0) okay = false;
    } else if (errno != ENOENT && errno != ENOTDIR) return false;
    if (!okay || has_slaves) return okay;

    n = snprintf(path, sizeof(path), "%s/partition", device);
    if (n <= 0 || (size_t)n >= sizeof(path)) return false;
    if (access(path, F_OK) == 0) {
        const char *slash = strrchr(device, '/');
        if (!slash || slash == device || (size_t)(slash - device) >= sizeof(child)) return false;
        memcpy(child, device, (size_t)(slash - device));
        child[slash - device] = '\0';
        return workload_disk_members(child, rows, count, selected, depth + 1U);
    }
    const char *name = strrchr(device, '/');
    if (!name || !name[1]) return false;
    for (size_t i = 0U; i < count; ++i) {
        if (strcmp(name + 1, rows[i].name) == 0) {
            selected[i] = true;
            return true;
        }
    }
    fprintf(stderr, "Disk workload: backing device %s is not in native inventory\n", name + 1);
    return false;
}

static bool workload_file_members(int fd, const LsmBlockDeviceRecord *rows,
                                  size_t count, bool *selected)
{
    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) return false;
    char link[256];
    const int n = snprintf(link, sizeof(link), "/sys/dev/block/%u:%u",
                           major(info.st_dev), minor(info.st_dev));
    if (n <= 0 || (size_t)n >= sizeof(link)) return false;
    char *device = realpath(link, NULL);
    if (!device) {
        fprintf(stderr, "Disk workload: cannot resolve file device %u:%u: %s\n",
                major(info.st_dev), minor(info.st_dev), strerror(errno));
        return false;
    }
    fprintf(stderr, "Disk workload: file device %u:%u resolves to %s\n",
            major(info.st_dev), minor(info.st_dev), device);
    memset(selected, 0, count * sizeof(*selected));
    const bool okay = workload_disk_members(device, rows, count, selected, 0U);
    free(device);
    return okay;
}

typedef struct {
    uint64_t before_read, before_write, after_read, after_write;
    LsmDiskCounters before;
} WorkloadDiskSample;

static bool disk_workload_checks(LsmSystemSources *sources,
    const LsmBlockDeviceRecord *rows, size_t count, const bool *selected,
    int fd, const char *path, unsigned char *buffer)
{
    const size_t chunk = 1024U * 1024U;
    const uint64_t sectors = 16U * chunk / 512U;
    WorkloadDiskSample samples[LSM_MAX_DISKS] = {0};
    size_t members = 0U;
    for (size_t i = 0U; i < count; ++i) {
        if (!selected[i]) continue;
        ++members;
        fprintf(stderr, "Disk workload: monitoring backing device %s\n", rows[i].name);
        REQUIRE(lsm_sources_read_block_counters(sources, rows[i].name,
            rows[i].instance_identity, &samples[i].before));
        REQUIRE(independent_disk_sectors(rows[i].name,
            &samples[i].before_read, &samples[i].before_write));
    }
    REQUIRE(members > 0U);
    memset(buffer, 0x6d, chunk);
    for (unsigned i = 0U; i < 16U; ++i)
        REQUIRE(write(fd, buffer, chunk) == (ssize_t)chunk);
    REQUIRE(fdatasync(fd) == 0);
    int reader = open(path, O_RDONLY | O_DIRECT | O_CLOEXEC);
    if (reader < 0) fprintf(stderr, "Disk workload: direct-read open: %s\n", strerror(errno));
    REQUIRE(reader >= 0);
    bool okay = true;
    for (unsigned i = 0U; i < 16U && okay; ++i) {
        memset(buffer, 0, chunk);
        okay = read(reader, buffer, chunk) == (ssize_t)chunk;
        for (size_t j = 0U; okay && j < chunk; ++j)
            okay = buffer[j] == 0x6d;
    }
    okay = close(reader) == 0 && okay;
    REQUIRE(okay);
    /* A striped or mirrored native stack may distribute I/O across disks.
     * Require the full workload in aggregate, plus an independent
     * per-device bracket for every production sample. */
    bool observed = false;
    uint64_t read_delta = 0U, write_delta = 0U;
    for (unsigned attempt = 0U; attempt < 40U && !observed; ++attempt) {
        read_delta = 0U;
        write_delta = 0U;
        for (size_t i = 0U; i < count; ++i) {
            if (!selected[i]) continue;
            WorkloadDiskSample *sample = &samples[i];
            REQUIRE(independent_disk_sectors(rows[i].name,
                &sample->after_read, &sample->after_write));
            REQUIRE(sample->after_read >= sample->before_read &&
                    sample->after_write >= sample->before_write);
            uint64_t rd = sample->after_read - sample->before_read;
            uint64_t wr = sample->after_write - sample->before_write;
            read_delta += rd > sectors ? sectors : rd;
            write_delta += wr > sectors ? sectors : wr;
        }
        observed = read_delta >= sectors && write_delta >= sectors;
        if (!observed) settle(50U);
    }
    fprintf(stderr, "Disk workload: independently observed at least %llu read and %llu write sectors\n",
            (unsigned long long)read_delta, (unsigned long long)write_delta);
    REQUIRE(observed);
    read_delta = 0U;
    write_delta = 0U;
    for (size_t i = 0U; i < count; ++i) {
        if (!selected[i]) continue;
        WorkloadDiskSample *sample = &samples[i];
        LsmDiskCounters after = {0};
        REQUIRE(lsm_sources_read_block_counters(sources, rows[i].name,
            rows[i].instance_identity, &after));
        uint64_t final_read = 0U, final_write = 0U;
        REQUIRE(independent_disk_sectors(rows[i].name, &final_read, &final_write));
        REQUIRE(sample->after_read <= after.read_sectors && after.read_sectors <= final_read &&
                sample->after_write <= after.write_sectors && after.write_sectors <= final_write);
        REQUIRE(after.read_sectors >= sample->before.read_sectors &&
                after.write_sectors >= sample->before.write_sectors);
        const uint64_t rd = after.read_sectors - sample->before.read_sectors;
        const uint64_t wr = after.write_sectors - sample->before.write_sectors;
        read_delta += rd > sectors ? sectors : rd;
        write_delta += wr > sectors ? sectors : wr;
    }
    REQUIRE(read_delta >= sectors && write_delta >= sectors);
    return true;
}

static bool native_disk_workload_contract(void)
{
    LsmSystemSources *sources = NULL;
    REQUIRE(lsm_sources_init(&sources));
    LsmBlockDeviceRecord rows[LSM_MAX_DISKS] = {0};
    size_t count = 0U;
    const bool inventory = lsm_sources_list_block_devices_checked(
        sources, rows, LSM_MAX_DISKS, &count);
    if (!inventory || !count) {
        fprintf(stderr, "Disk workload: native inventory failed or empty (count=%zu): %s\n",
                count, strerror(errno));
        lsm_sources_destroy(sources);
        return false;
    }
    /* Select the file before resolving its backing device. Runner workspaces
     * can be on logical volumes or virtual filesystems. Alternate writable
     * locations are preflight choices only; once I/O starts, any failed
     * assertion fails the qualification, without retrying another disk. */
    const char *directories[] = {".", getenv("RUNNER_TEMP"), "/var/tmp", "/tmp"};
    char path[4096];
    bool selected[LSM_MAX_DISKS] = {false};
    int fd = -1;
    for (size_t i = 0U; i < sizeof(directories)/sizeof(directories[0]); ++i) {
        if (!directories[i] || !*directories[i]) continue;
        const int n = snprintf(path, sizeof(path), "%s/.system-monitor-io-qualification-XXXXXX",
                               directories[i]);
        if (n <= 0 || (size_t)n >= sizeof(path)) continue;
        fd = mkstemp(path);
        if (fd < 0) {
            fprintf(stderr, "Disk workload: cannot create fixture in %s: %s\n",
                    directories[i], strerror(errno));
            continue;
        }
        if (workload_file_members(fd, rows, count, selected)) break;
        const bool closed = close(fd) == 0;
        const bool removed = unlink(path) == 0;
        fd = -1;
        if (!closed || !removed) {
            lsm_sources_destroy(sources);
            return false;
        }
    }
    void *buffer = NULL;
    const int allocation = fd >= 0 ? posix_memalign(&buffer, 4096U, 1024U * 1024U) : EINVAL;
    if (fd < 0) fprintf(stderr, "Disk workload: no writable native block-backed fixture location\n");
    else if (allocation) fprintf(stderr, "Disk workload: aligned allocation: %s\n", strerror(allocation));
    bool okay = fd >= 0 && allocation == 0 &&
        disk_workload_checks(sources, rows, count, selected, fd, path, buffer);
    free(buffer);
    if (fd >= 0) {
        okay = close(fd) == 0 && okay;
        okay = unlink(path) == 0 && okay;
    }
    lsm_sources_destroy(sources);
    REQUIRE(okay);
    return true;
}

typedef struct {
    uint64_t rss_kib;
    unsigned threads, descriptors;
    double cpu_seconds;
} NativeWorkerResources;

static bool linux_worker_resources(NativeWorkerResources *out)
{
    memset(out, 0, sizeof(*out));
    FILE *stream = fopen("/proc/self/status", "r");
    if (!stream) return false;
    char line[512];
    bool rss = false, threads = false;
    while (fgets(line, sizeof(line), stream)) {
        unsigned long long kib = 0U;
        unsigned count = 0U;
        if (sscanf(line, "VmRSS: %llu kB", &kib) == 1) {
            out->rss_kib = (uint64_t)kib; rss = true;
        }
        if (sscanf(line, "Threads: %u", &count) == 1) {
            out->threads = count; threads = true;
        }
    }
    const bool closed = fclose(stream) == 0;
    DIR *directory = opendir("/proc/self/fd");
    if (!directory) return false;
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL)
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
            ++out->descriptors;
    const bool dir_closed = closedir(directory) == 0;
    struct timespec cpu;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu) != 0) return false;
    out->cpu_seconds = (double)cpu.tv_sec + (double)cpu.tv_nsec / 1e9;
    return rss && threads && closed && dir_closed && out->descriptors > 0U;
}

static bool sustained_scanner_sample(LsmProcessScanner *scanner, unsigned index)
{
    const unsigned flags = index % 4U == 0U ? LSM_PROCESS_SCAN_EXECUTABLE :
                           LSM_PROCESS_SCAN_NONE;
    for (unsigned burst = 0U; burst < 50U; ++burst)
        REQUIRE(lsm_process_scanner_request(scanner, flags));
    LsmProcessInfo *rows = NULL;
    size_t count = 0U;
    const double deadline = monotonic_seconds() + 4.0;
    while (!lsm_process_scanner_take(scanner, &rows, &count) &&
           monotonic_seconds() < deadline) settle(5U);
    const bool okay = rows && count > 0U;
    lsm_process_list_free(rows);
    REQUIRE(okay);
    settle(50U);
    return true;
}

/* Run in a fresh process to avoid attributing unrelated GTK, D-Bus or
 * hardware-provider worker allocations to the process scanner. */
static bool sustained_worker_contract(void)
{
    NativeWorkerResources initial, baseline, peak, final;
    REQUIRE(linux_worker_resources(&initial));
    LsmProcessScanner *scanner = lsm_process_scanner_create();
    REQUIRE(scanner != NULL);
    bool okay = true;
    for (unsigned i = 0U; okay && i < 12U; ++i)
        okay = sustained_scanner_sample(scanner, i);
    okay = linux_worker_resources(&baseline) && okay;
    peak = baseline;
    const double start = monotonic_seconds();
    for (unsigned i = 0U; okay && i < 120U; ++i) {
        NativeWorkerResources current;
        okay = sustained_scanner_sample(scanner, i) &&
               linux_worker_resources(&current);
        if (okay) {
            if (current.rss_kib > peak.rss_kib) peak.rss_kib = current.rss_kib;
            if (current.descriptors > peak.descriptors) peak.descriptors = current.descriptors;
            if (current.threads > peak.threads) peak.threads = current.threads;
        }
    }
    const double wall = monotonic_seconds() - start;
    NativeWorkerResources end;
    okay = linux_worker_resources(&end) && okay;
    lsm_process_scanner_destroy(scanner);
    const double deadline = monotonic_seconds() + 3.0;
    do {
        okay = linux_worker_resources(&final) && okay;
        if (final.threads <= initial.threads) break;
        settle(20U);
    } while (monotonic_seconds() < deadline);
    /* Sanitizer quarantine intentionally retains freed heap allocations.
     * Keep a finite measured budget in each mode, not a skipped assertion. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    const uint64_t rss_budget = 256U * 1024U;
#else
    const uint64_t rss_budget = 64U * 1024U;
#endif
    printf("Worker resources: wall=%.3fs CPU=%.3fs RSS peak delta=%llu (1024-byte units) fd peak=%u threads peak=%u final=%u\n",
        wall, end.cpu_seconds - baseline.cpu_seconds,
        (unsigned long long)(peak.rss_kib - baseline.rss_kib),
        peak.descriptors, peak.threads, final.threads);
    REQUIRE(okay && wall >= 6.0 && wall < 60.0 &&
            end.cpu_seconds >= baseline.cpu_seconds &&
            end.cpu_seconds - baseline.cpu_seconds <= wall * 0.8 &&
            peak.rss_kib - baseline.rss_kib <= rss_budget &&
            peak.descriptors <= baseline.descriptors + 4U &&
            peak.threads <= baseline.threads + 1U &&
            final.descriptors <= initial.descriptors + 2U &&
            final.threads <= initial.threads);
    return true;
}

typedef bool (*Contract)(void);

int main(int argc, char **argv)
{
    const bool workers_only = argc == 2 && strcmp(argv[1], "--workers") == 0;
    const bool gui_only = argc == 2 && strcmp(argv[1], "--gui") == 0;
    const bool temporal_only = argc == 2 && strcmp(argv[1], "--temporal") == 0;
    const bool network_only = argc == 2 && strcmp(argv[1], "--network-workload") == 0;
    const bool sustained_only = argc == 2 && strcmp(argv[1], "--workers-sustained") == 0;
    if (argc > 2 || (argc == 2 && !workers_only && !gui_only && !temporal_only && !network_only && !sustained_only)) return EXIT_FAILURE;
    char root[] = "/tmp/system-monitor-qualification-XXXXXX";
    if (!mkdtemp(root)) return EXIT_FAILURE;
    (void)snprintf(fixture_root, sizeof(fixture_root), "%s", root);
    char home[1024];
    if (!path_for(home, sizeof(home), "home") || mkdir(home, 0700) != 0 ||
        setenv("HOME", home, 1) != 0 || setenv("XDG_CONFIG_HOME", home, 1) != 0 ||
        setenv("XDG_CACHE_HOME", home, 1) != 0 || setenv("XDG_DATA_HOME", home, 1) != 0)
        return EXIT_FAILURE;
    if (sustained_only) {
        const bool okay = sustained_worker_contract();
        printf("%s: sustained native Linux worker CPU, RSS, descriptor and thread bounds\n", okay ? "PASS" : "FAIL");
        return okay ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (network_only) {
        const bool okay = native_veth_contract();
        printf("%s: isolated veth traffic, native counter bounds and link rename events\n", okay ? "PASS" : "FAIL");
        return okay ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (temporal_only) {
        const bool okay = temporal_resource_contract();
        printf("%s: independent native clock/calendar resources, civil offsets and duration\n",
               okay ? "PASS" : "FAIL");
        return okay ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    static const struct { const char *name; Contract run; } cases[] = {
        {"independent counter arithmetic and missing-data semantics", accounting_contract},
        {"live native telemetry and hardware inventory", live_monitor_contract},
        {"real process identity, control, reversible policy and export", process_contract},
        {"mount inventory, local capacity and blocked-provider recovery", filesystem_contract},
        {"concurrent process-worker lifetime", scanner_contract},
        {"real GTK page navigation and shutdown", gui_contract},
        {"history, snapshot and recording persistence", persistence_contract},
        {"XDG startup round trip and write containment", startup_contract},
        {"thermal and GPU availability policy", capability_contract},
        {"SMBIOS exact memory inventory and every truncated prefix", memory_inventory_contract},
        {"CPU hotplug baselines, missing event counters and overflow", cpu_topology_contract},
        {"Memory detail refresh and exact overflow boundaries", memory_fields_contract},
        {"HID++ battery response and request wire contracts", peripheral_protocol_contract},
        {"Accelerator units, provider failures and counter recovery", accelerator_contract},
        {"Concurrent large mount namespace and binary corruption rejection", filesystem_namespace_contract},
        {"Native pinned CPU workload and independent scheduler counter oracle", native_cpu_workload_contract},
        {"XDG application catalogue precedence, aliases and masking", application_catalog_contract},
        {"XDG startup desktop visibility, TryExec and precedence", startup_policy_contract},
        {"Recording import corruption and history atomic failure preservation", persistence_failure_contract},
        {"Native network identity and bracketed sysfs byte-counter oracle", native_network_counter_contract},
        {"Isolated native service and user-session D-Bus replies, actions, denial and cancellation", service_bus_contract},
        {"Exact CSV export, formula safety, native permissions and atomic failures", export_bytes_contract},
        {"Production history model reload, corrupt-row recovery and cumulative deltas", history_reload_contract},
        {"PSI duplicate extensions, malformed records and native counter bounds", pressure_contract},
        {"Native disk sectors bracketed by independent procfs samples", native_disk_counter_contract},
        {"Block replacement identity, malformed stats and baseline recovery", disk_replacement_contract},
        {"Native synced write and direct-read workload on resolved backing disks", native_disk_workload_contract},
        {"Deterministic scanner cancellation, coalescing and provider failure recovery", scanner_cancellation_contract}
    };
    unsigned failures = 0U, executed = 0U;
    for (size_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (workers_only && cases[i].run != filesystem_contract &&
            cases[i].run != scanner_contract && cases[i].run != filesystem_namespace_contract &&
            cases[i].run != scanner_cancellation_contract) continue;
        if (gui_only && i != 5U) continue;
        if (!workers_only && !gui_only && i == 5U) continue;
        const bool okay = cases[i].run();
        printf("%s: %s\n", okay ? "PASS" : "FAIL", cases[i].name);
        fflush(stdout);
        executed++;
        if (!okay) failures++;
        atomic_store(&hold_remote, false);
        if (disposable_child > 0) {
            (void)kill(disposable_child, SIGKILL);
            (void)waitpid(disposable_child, NULL, 0);
            disposable_child = -1;
        }
        (void)unsetenv("LSM_PROCFS_ROOT");
    }
    printf("Qualification: %u executed, %u failed\n", executed, failures);
    return executed > 0U && failures == 0U ? EXIT_SUCCESS : EXIT_FAILURE;
}

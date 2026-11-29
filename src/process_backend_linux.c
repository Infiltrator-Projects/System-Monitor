// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file process_backend_linux.c
 * @brief Linux implementation of the platform-neutral process backend.
 *
 * Process identity and scheduler counters come from the documented procfs
 * process interfaces. Expensive details such as executable paths and open
 * descriptor counts are collected only when the corresponding column or
 * details dialog requests them.
 *
 * The retained-state design is central to correctness and performance. Each
 * process is identified by (PID, start_ticks), prior samples are kept in a
 * PID-sorted vector, and current rows locate baselines by binary search. This
 * prevents PID reuse from contaminating deltas while avoiding a quadratic scan.
 * Immutable machine constants, NSS work buffers and UID results are cached for
 * the backend lifetime. The public context is serial and GTK-independent.
 *
 * @author Shannon Smith
 * @copyright Copyright (c) 2016-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "process_backend.h"
#include "process_backend_linux_internal.h"
#include "common.h"
#include "compiler.h"
#include "process_gpu.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/capability.h>
#include <math.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef IOPRIO_CLASS_SHIFT
#define IOPRIO_CLASS_SHIFT 13
#endif
#ifndef IOPRIO_CLASS_BE
#define IOPRIO_CLASS_BE 2
#endif
#ifndef IOPRIO_CLASS_IDLE
#define IOPRIO_CLASS_IDLE 3
#endif
#ifndef IOPRIO_WHO_PROCESS
#define IOPRIO_WHO_PROCESS 1
#endif
#define LSM_IOPRIO_VALUE(class_id, data) (((class_id) << IOPRIO_CLASS_SHIFT) | (data))
#define LSM_PROCESS_METADATA_REFRESH_SECONDS 5.0
#define LSM_PROCESS_GPU_REFRESH_SECONDS 2.0
#define LSM_PROCESS_GPU_NEGATIVE_REFRESH_SECONDS 10.0

typedef struct {
    uint64_t cpu_ticks;
    uint64_t start_ticks;
    int nice_value;
} LinuxProcessStat;

typedef struct {
    uid_t uid;
    bool uid_available;
} LinuxProcessStatus;

typedef struct {
    pid_t pid;
    uint64_t start_ticks;
    uint64_t cpu_ticks;
    uint64_t read_bytes;
    uint64_t write_bytes;
    bool io_available;
    double sampled_at;
    double gpu_sampled_at;
    LsmProcessGpuSnapshot gpu;
    double gpu_percent;
    uint64_t gpu_memory_bytes;
    char gpu_engine[256];
    char *command;
    char *executable;
    char *cgroup_path;
    double command_sampled_at;
    double executable_sampled_at;
    double cgroup_sampled_at;
    bool gpu_snapshot_valid;
    bool gpu_available;
    bool gpu_memory_available;
    bool cgroup_v2;
    unsigned generation;
} PreviousProcessSample;

typedef struct {
    size_t index;
    PreviousProcessSample before;
} PreviousProcessMutation;

typedef struct {
    pid_t pid;
    pid_t ppid;
    LsmProcessInstanceId instance_id;
    unsigned depth;
} PidParent;

typedef struct {
    uid_t uid;
    char name[64];
} UidNameEntry;

/* The process-scanner worker owns and scans this context serially. GTK sees
 * completed plain-data snapshots, never these mutable baselines. Independent
 * inspectors may own separate contexts; start_ticks protects PID reuse. */
struct LsmProcessBackend {
    PreviousProcessSample *samples;
    size_t sample_count;
    size_t sample_capacity;
    PreviousProcessMutation *mutations;
    size_t mutation_capacity;
    unsigned generation;
    uint64_t previous_total_cpu_ticks;

    /* Immutable machine constants are captured once rather than queried for
     * every process scan. They cannot change during a booted process lifetime. */
    uint64_t total_memory_bytes;
    long ticks_per_second;
    int64_t boot_time_epoch;

    /* A desktop normally has hundreds of processes but only a handful of UIDs.
     * Caching NSS results avoids a getpwuid_r() lookup for every row on every
     * refresh while preserving numeric fallback for unknown identities. */
    UidNameEntry *uid_names;
    size_t uid_name_count;
    size_t uid_name_capacity;
    char *passwd_buffer;
    size_t passwd_buffer_size;
    uid_t current_uid;
};

static bool native_pid(LsmProcessId id, pid_t *pid)
{
    if (!pid || id == 0U || id > (LsmProcessId)INT_MAX) {
        errno = EINVAL;
        return false;
    }
    *pid = (pid_t)id;
    return true;
}

static LsmProcessPriority priority_from_nice(int nice_value)
{
    if (nice_value <= -10) return LSM_PROCESS_PRIORITY_HIGH;
    if (nice_value < 0) return LSM_PROCESS_PRIORITY_ABOVE_NORMAL;
    if (nice_value == 0) return LSM_PROCESS_PRIORITY_NORMAL;
    if (nice_value <= 10) return LSM_PROCESS_PRIORITY_BELOW_NORMAL;
    return LSM_PROCESS_PRIORITY_LOW;
}

static bool efficiency_mode_active(pid_t pid, LsmProcessInstanceId instance_id);

static int nice_from_priority(LsmProcessPriority priority)
{
    switch (priority) {
        case LSM_PROCESS_PRIORITY_HIGH: return -10;
        case LSM_PROCESS_PRIORITY_ABOVE_NORMAL: return -5;
        case LSM_PROCESS_PRIORITY_NORMAL: return 0;
        case LSM_PROCESS_PRIORITY_BELOW_NORMAL: return 5;
        case LSM_PROCESS_PRIORITY_LOW: return 10;
    }
    return 0;
}

static int signal_from_control(LsmProcessControl action)
{
    switch (action) {
        case LSM_PROCESS_CONTROL_TERMINATE: return SIGTERM;
        case LSM_PROCESS_CONTROL_SUSPEND: return SIGSTOP;
        case LSM_PROCESS_CONTROL_RESUME: return SIGCONT;
        case LSM_PROCESS_CONTROL_FORCE_TERMINATE: return SIGKILL;
    }
    return 0;
}

static bool parse_proc_pid(const char *name, pid_t *pid)
{
    uint64_t value = 0U;
    if (!pid ||
        !infiltratr_parse_u64_range(name, 10U, 1U, (uint64_t)INT_MAX,
                                    &value))
        return false;
    *pid = (pid_t)value;
    return true;
}

static bool parse_prefixed_u64(const char *line, const char *prefix,
                               uint64_t *value)
{
    if (!line || !prefix || !value ||
        !lsm_string_starts_with(line, prefix))
        return false;
    const char *cursor = line + strlen(prefix);
    return lsm_parse_u64_token(&cursor, 10U, value);
}

static int compare_sample_pid(const void *left, const void *right)
{
    const PreviousProcessSample *a = left;
    const PreviousProcessSample *b = right;
    return a->pid > b->pid ? 1 : a->pid < b->pid ? -1 : 0;
}

/* The retained sample vector is sorted by PID at the end of every scan. During
 * the next scan, binary search therefore reduces lookup from O(P^2) to
 * O(P log P). Newly observed PIDs are appended after the searchable prefix;
 * each PID appears at most once in a /proc enumeration, so they need not enter
 * the search set until the vector is sorted again. */
static PreviousProcessSample *find_or_create_sample(LsmProcessBackend *backend,
                                                     size_t searchable_count,
                                                     pid_t pid)
{
    size_t low = 0U;
    size_t high = searchable_count;
    while (low < high) {
        const size_t middle = low + (high - low) / 2U;
        const pid_t candidate = backend->samples[middle].pid;
        if (candidate < pid)
            low = middle + 1U;
        else
            high = middle;
    }
    if (low < searchable_count && backend->samples[low].pid == pid)
        return &backend->samples[low];

    if (!lsm_array_reserve((void **)&backend->samples,
                           &backend->sample_capacity,
                           sizeof(*backend->samples),
                           backend->sample_count + 1U, 1024U))
        return NULL;

    PreviousProcessSample *sample = &backend->samples[backend->sample_count++];
    memset(sample, 0, sizeof(*sample));
    sample->pid = pid;
    return sample;
}

static void sample_metadata_free(PreviousProcessSample *sample)
{
    if (!sample) return;
    free(sample->command);
    free(sample->executable);
    free(sample->cgroup_path);
    sample->command = NULL;
    sample->executable = NULL;
    sample->cgroup_path = NULL;
}

static void rollback_sample_mutations(
    LsmProcessBackend *backend,
    const PreviousProcessMutation *mutations,
    size_t mutation_count,
    size_t original_sample_count,
    unsigned original_generation)
{
    if (!backend) return;
    for (size_t position = mutation_count; position > 0U; position--) {
        const PreviousProcessMutation *mutation = &mutations[position - 1U];
        if (mutation->index >= backend->sample_count) continue;
        PreviousProcessSample *current = &backend->samples[mutation->index];
        if (current->command != mutation->before.command)
            free(current->command);
        if (current->executable != mutation->before.executable)
            free(current->executable);
        if (current->cgroup_path != mutation->before.cgroup_path)
            free(current->cgroup_path);
        *current = mutation->before;
    }
    for (size_t index = original_sample_count;
         index < backend->sample_count; index++)
        sample_metadata_free(&backend->samples[index]);
    backend->sample_count = original_sample_count;
    backend->generation = original_generation;
}

static void commit_sample_mutations(
    LsmProcessBackend *backend,
    const PreviousProcessMutation *mutations,
    size_t mutation_count)
{
    if (!backend) return;
    for (size_t position = 0U; position < mutation_count; position++) {
        const PreviousProcessMutation *mutation = &mutations[position];
        if (mutation->index >= backend->sample_count) continue;
        const PreviousProcessSample *current = &backend->samples[mutation->index];
        if (current->command != mutation->before.command)
            free(mutation->before.command);
        if (current->executable != mutation->before.executable)
            free(mutation->before.executable);
        if (current->cgroup_path != mutation->before.cgroup_path)
            free(mutation->before.cgroup_path);
    }
}

static const char *state_name(char state)
{
    switch (state) {
        case 'R': return "Running";
        case 'S': return "Sleeping";
        case 'D': return "Disk sleep";
        case 'Z': return "Zombie";
        case 'T': case 't': return "Stopped";
        case 'I': return "Idle";
        case 'X': case 'x': return "Dead";
        case 'W': return "Paging";
        default: return "Unknown";
    }
}

/* /proc/PID/stat field 2 may contain spaces and parentheses. The code
 * locates that field first, then tokenises fields 3 onward by their documented
 * numeric positions. Complete numeric tokens use Common's strict parsers so a
 * malformed or overflowing kernel record is rejected rather than coerced. */
static bool read_process_stat(pid_t pid, LsmProcessInfo *process,
                              LinuxProcessStat *native_stat)
{
    if (!process || !native_stat) return false;
    *native_stat = (LinuxProcessStat){0};
    char path[128], text[8192];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    if (infiltratr_read_text_file_ex(path, text, sizeof(text), NULL) !=
        INFILTRATR_IO_OK) return false;

    char *left = strchr(text, '(');
    char *right = strrchr(text, ')');
    if (!left || !right || right <= left) return false;
    *right = '\0';
    lsm_copy_string(process->name, sizeof(process->name), left + 1);

    char *save = NULL;
    char *token = strtok_r(right + 2, " ", &save);
    unsigned field = 3;
    char state = '?';
    bool have_ppid = false, have_start = false;
    uint64_t utime = 0, stime = 0, minflt = 0, majflt = 0;
    int nice_value = 0;

    while (token) {
        uint64_t unsigned_value = 0U;
        int64_t signed_value = 0;
        switch (field) {
            case 3:
                state = token[0];
                break;
            case 4:
                if (!infiltratr_parse_u64(token, 10U, &unsigned_value))
                    return false;
                process->ppid = (LsmProcessId)unsigned_value;
                have_ppid = true;
                break;
            case 10:
                if (!infiltratr_parse_u64(token, 10U, &minflt)) return false;
                break;
            case 12:
                if (!infiltratr_parse_u64(token, 10U, &majflt)) return false;
                break;
            case 14:
                if (!infiltratr_parse_u64(token, 10U, &utime)) return false;
                break;
            case 15:
                if (!infiltratr_parse_u64(token, 10U, &stime)) return false;
                break;
            case 19:
                if (!infiltratr_parse_i64_range(
                        token, 10U, INT_MIN, INT_MAX, &signed_value))
                    return false;
                nice_value = (int)signed_value;
                break;
            case 20:
                if (!infiltratr_parse_u64(token, 10U, &unsigned_value))
                    return false;
                process->threads = unsigned_value <= UINT_MAX
                    ? (unsigned)unsigned_value : UINT_MAX;
                break;
            case 22:
                if (!infiltratr_parse_u64(token, 10U,
                                          &native_stat->start_ticks))
                    return false;
                have_start = true;
                break;
            default:
                break;
        }
        if (field >= 22) break;
        token = strtok_r(NULL, " ", &save);
        field++;
    }

    if (!have_ppid || !have_start) return false;
    native_stat->cpu_ticks = lsm_u64_add_saturating(utime, stime);
    native_stat->nice_value = nice_value;
    process->nice_value = nice_value;
    process->nice_value_available = true;
    process->page_faults = lsm_u64_add_saturating(minflt, majflt);
    snprintf(process->state, sizeof(process->state), "%s", state_name(state));
    return true;
}

static bool process_identity_pid(LsmProcessId process_id,
                                 LsmProcessInstanceId instance_id,
                                 pid_t *pid)
{
    if (!native_pid(process_id, pid) || instance_id == 0U) {
        errno = EINVAL;
        return false;
    }
    LsmProcessInfo process = { .pid = process_id };
    LinuxProcessStat native_stat = {0};
    errno = 0;
    if (!read_process_stat(*pid, &process, &native_stat)) {
        if (errno == 0 || errno == ENOENT) errno = ESRCH;
        return false;
    }
    if (native_stat.start_ticks != instance_id) {
        errno = ESRCH;
        return false;
    }
    return true;
}

bool lsm_process_identity_matches(LsmProcessId process_id,
                                  LsmProcessInstanceId instance_id)
{
    pid_t pid = 0;
    return process_identity_pid(process_id, instance_id, &pid);
}

static void resolve_process_user(LsmProcessBackend *backend, uid_t uid,
                                 LsmProcessInfo *process)
{
    (void)snprintf(process->account_identity, sizeof(process->account_identity),
                   "uid:%llu", (unsigned long long)uid);
    for (size_t index = 0U; index < backend->uid_name_count; index++) {
        if (backend->uid_names[index].uid == uid) {
            lsm_copy_string(process->user, sizeof(process->user),
                            backend->uid_names[index].name);
            return;
        }
    }

    char resolved_name[sizeof(process->user)];
    resolved_name[0] = '\0';
    if (backend->passwd_buffer && backend->passwd_buffer_size > 0U) {
        struct passwd record;
        struct passwd *result = NULL;
        const int status = getpwuid_r(uid, &record,
                                      backend->passwd_buffer,
                                      backend->passwd_buffer_size, &result);
        if (status == 0 && result && result->pw_name)
            lsm_copy_string(resolved_name, sizeof(resolved_name), result->pw_name);
    }
    if (!resolved_name[0])
        (void)snprintf(resolved_name, sizeof(resolved_name), "%llu",
                       (unsigned long long)uid);

    if (lsm_array_reserve(
            (void **)&backend->uid_names, &backend->uid_name_capacity,
            sizeof(*backend->uid_names),
            backend->uid_name_count + 1U, 16U)) {
        UidNameEntry *entry =
            &backend->uid_names[backend->uid_name_count++];
        entry->uid = uid;
        lsm_copy_string(entry->name, sizeof(entry->name), resolved_name);
    }
    lsm_copy_string(process->user, sizeof(process->user), resolved_name);
}

static void read_process_status(LsmProcessBackend *backend, pid_t pid,
                                LsmProcessInfo *process,
                                LinuxProcessStatus *native_status)
{
    if (!native_status) return;
    *native_status = (LinuxProcessStatus){0};
    char path[128];
    char text[4096];
    (void)snprintf(path, sizeof(path), "/proc/%d/status", pid);
    if (infiltratr_read_text_file_ex(path, text, sizeof(text), NULL) !=
        INFILTRATR_IO_OK) return;

    uint64_t voluntary = 0U;
    uint64_t involuntary = 0U;
    uint64_t rss_file_kib = 0U;
    uint64_t rss_shmem_kib = 0U;
    bool have_rss_file = false;
    bool have_rss_shmem = false;
    char *line = text;
    while (*line) {
        char *next = strchr(line, '\n');
        if (next) *next = '\0';

        uint64_t value = 0U;
        if (parse_prefixed_u64(line, "Uid:", &value)) {
            native_status->uid = (uid_t)value;
            native_status->uid_available = true;
        } else if (parse_prefixed_u64(line, "VmSize:", &value)) {
            uint64_t bytes = 0U;
            if (lsm_u64_multiply_checked(value, 1024U, &bytes)) {
                process->virtual_memory_bytes = bytes;
                process->virtual_memory_available = true;
            }
        } else if (parse_prefixed_u64(line, "VmRSS:", &value)) {
            uint64_t rss_bytes = 0U;
            process->rss_bytes = lsm_u64_multiply_checked(
                value, 1024U, &rss_bytes) ? rss_bytes : 0U;
        } else if (parse_prefixed_u64(line, "RssFile:", &value)) {
            rss_file_kib = value;
            have_rss_file = true;
        } else if (parse_prefixed_u64(line, "RssShmem:", &value)) {
            rss_shmem_kib = value;
            have_rss_shmem = true;
        } else if (parse_prefixed_u64(line, "Threads:", &value))
            process->threads = value <= UINT_MAX ? (unsigned)value : UINT_MAX;
        else if (parse_prefixed_u64(line, "voluntary_ctxt_switches:", &value))
            voluntary = value;
        else if (parse_prefixed_u64(line, "nonvoluntary_ctxt_switches:", &value))
            involuntary = value;

        if (!next) break;
        line = next + 1;
    }
    process->context_switches =
        lsm_u64_add_saturating(voluntary, involuntary);
    if (have_rss_file || have_rss_shmem) {
        const uint64_t shared_kib =
            lsm_u64_add_saturating(rss_file_kib, rss_shmem_kib);
        uint64_t shared_bytes = 0U;
        if (lsm_u64_multiply_checked(shared_kib, 1024U, &shared_bytes)) {
            process->shared_memory_bytes = shared_bytes;
            process->shared_memory_available = true;
        }
    }
    if (native_status->uid_available)
        resolve_process_user(backend, native_status->uid, process);
}

static void read_process_command(pid_t pid, LsmProcessInfo *process)
{
    char path[128];
    (void)snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    const int descriptor = open(path, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) {
        (void)snprintf(process->command, sizeof(process->command),
                       "[%s]", process->name);
        return;
    }

    ssize_t result;
    do {
        result = read(descriptor, process->command, sizeof(process->command) - 1U);
    } while (result < 0 && errno == EINTR);
    (void)close(descriptor);
    if (result <= 0) {
        (void)snprintf(process->command, sizeof(process->command),
                       "[%s]", process->name);
        return;
    }

    size_t length = (size_t)result;
    process->command[length] = '\0';
    for (size_t index = 0U; index < length; index++) {
        const unsigned char value = (unsigned char)process->command[index];
        if (value == '\0' || value == '\n' || value == '\r' || value == '\t' ||
            value < 0x20U || value == 0x7fU)
            process->command[index] = ' ';
    }
    while (length > 0U && process->command[length - 1U] == ' ')
        process->command[--length] = '\0';
}

static void read_process_cgroup(pid_t pid, LsmProcessInfo *process)
{
    if (!process) return;
    process->cgroup_path[0] = '\0';
    process->cgroup_v2 = false;

    char path[128];
    char text[4096];
    (void)snprintf(path, sizeof(path), "/proc/%d/cgroup", pid);
    if (infiltratr_read_text_file_ex(path, text, sizeof(text), NULL) !=
        INFILTRATR_IO_OK)
        return;

    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        if (!lsm_string_starts_with(line, "0::")) continue;
        const char *group = line + 3U;
        if (!*group) group = "/";
        if (strlen(group) >= sizeof(process->cgroup_path)) return;
        lsm_copy_string(process->cgroup_path, sizeof(process->cgroup_path),
                        group);
        process->cgroup_v2 = true;
        break;
    }
}


static void trim_kernel_text(char *text)
{
    if (!text) return;
    size_t length = strlen(text);
    while (length > 0U &&
           (text[length - 1U] == '\n' || text[length - 1U] == '\r' ||
            text[length - 1U] == ' ' || text[length - 1U] == '\t'))
        text[--length] = '\0';
    char *start = text;
    while (*start == ' ' || *start == '\t') start++;
    if (start != text) memmove(text, start, strlen(start) + 1U);
}

static bool read_process_text_field(pid_t pid, const char *field,
                                    char *output, size_t output_size)
{
    if (!field || !output || output_size == 0U) return false;
    output[0] = '\0';
    char path[160];
    const int written = snprintf(path, sizeof(path), "/proc/%d/%s", pid, field);
    if (written < 0 || (size_t)written >= sizeof(path)) return false;
    if (infiltratr_read_text_file_ex(path, output, output_size, NULL) !=
        INFILTRATR_IO_OK)
        return false;
    trim_kernel_text(output);
    return output[0] != '\0';
}

static void read_process_writable_memory(pid_t pid, LsmProcessInfo *process)
{
    if (!process) return;
    char path[128];
    char text[16384];
    (void)snprintf(path, sizeof(path), "/proc/%d/smaps_rollup", pid);
    if (infiltratr_read_text_file_ex(path, text, sizeof(text), NULL) !=
        INFILTRATR_IO_OK)
        return;

    char *line = text;
    while (*line) {
        char *next = strchr(line, '\n');
        if (next) *next = '\0';
        uint64_t value = 0U;
        if (parse_prefixed_u64(line, "Private_Dirty:", &value)) {
            uint64_t bytes = 0U;
            if (lsm_u64_multiply_checked(value, 1024U, &bytes)) {
                process->writable_memory_bytes = bytes;
                process->writable_memory_available = true;
            }
            break;
        }
        if (!next) break;
        line = next + 1;
    }
}

static bool safe_session_identifier(const char *session)
{
    if (!session || !*session) return false;
    for (const unsigned char *cursor = (const unsigned char *)session;
         *cursor; cursor++) {
        if (!lsm_ascii_is_alnum(*cursor) && *cursor != '-' && *cursor != '_')
            return false;
    }
    return true;
}

static void derive_systemd_process_identity(LsmProcessInfo *process)
{
    if (!process || !process->cgroup_path[0]) return;

    const char *last = strrchr(process->cgroup_path, '/');
    last = last ? last + 1 : process->cgroup_path;
    if (*last && strlen(last) < sizeof(process->unit))
        lsm_copy_string(process->unit, sizeof(process->unit), last);

    const char *session = strstr(process->cgroup_path, "/session-");
    if (session) {
        session += strlen("/session-");
        const char *end = strstr(session, ".scope");
        if (end && end > session) {
            const size_t length = (size_t)(end - session);
            if (length < sizeof(process->session)) {
                memcpy(process->session, session, length);
                process->session[length] = '\0';
            }
        }
    }

    if (process->user[0])
        lsm_copy_string(process->owner, sizeof(process->owner), process->user);

    if (!safe_session_identifier(process->session)) return;
    char path[192];
    const int written = snprintf(path, sizeof(path), "/run/systemd/sessions/%s",
                                 process->session);
    if (written < 0 || (size_t)written >= sizeof(path)) return;
    char text[4096];
    if (infiltratr_read_text_file_ex(path, text, sizeof(text), NULL) !=
        INFILTRATR_IO_OK)
        return;
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        if (lsm_string_starts_with(line, "SEAT="))
            lsm_copy_string(process->seat, sizeof(process->seat), line + 5U);
        else if (lsm_string_starts_with(line, "USER="))
            lsm_copy_string(process->owner, sizeof(process->owner), line + 5U);
    }
}

static void read_process_technical(pid_t pid, LsmProcessInfo *process)
{
    if (!process) return;
    (void)read_process_text_field(pid, "wchan", process->waiting_channel,
                                  sizeof(process->waiting_channel));
    if (strcmp(process->waiting_channel, "0") == 0)
        process->waiting_channel[0] = '\0';
    (void)read_process_text_field(pid, "attr/current",
                                  process->security_context,
                                  sizeof(process->security_context));
    read_process_writable_memory(pid, process);
    derive_systemd_process_identity(process);
}

static bool read_process_io(pid_t pid, LsmProcessInfo *process)
{
    if (!process) return false;
    char path[128];
    char text[1024];
    (void)snprintf(path, sizeof(path), "/proc/%d/io", pid);
    if (infiltratr_read_text_file_ex(path, text, sizeof(text), NULL) !=
        INFILTRATR_IO_OK)
        return false;

    bool have_read = false;
    bool have_write = false;
    char *line = text;
    while (*line) {
        char *next = strchr(line, '\n');
        if (next) *next = '\0';
        uint64_t value = 0U;
        if (parse_prefixed_u64(line, "read_bytes:", &value)) {
            process->read_bytes = value;
            have_read = true;
        } else if (parse_prefixed_u64(line, "write_bytes:", &value)) {
            process->write_bytes = value;
            have_write = true;
        }
        if (!next) break;
        line = next + 1;
    }
    return have_read && have_write;
}

static void read_process_executable(pid_t pid, LsmProcessInfo *process)
{
    char path[128];
    snprintf(path, sizeof(path), "/proc/%d/exe", pid);
    ssize_t length = readlink(path, process->executable, sizeof(process->executable) - 1);
    if (length < 0) {
        process->executable[0] = '\0';
        return;
    }
    process->executable[length] = '\0';
}

static bool count_process_fds(pid_t pid, unsigned *count)
{
    if (!count) return false;
    *count = 0U;
    char path[128];
    (void)snprintf(path, sizeof(path), "/proc/%d/fd", pid);
    DIR *directory = opendir(path);
    if (!directory) return false;

    unsigned value = 0U;
    bool complete = true;
    int enumeration_error = 0;
    struct dirent *entry = NULL;
    for (;;) {
        errno = 0;
        entry = readdir(directory);
        if (!entry) {
            if (errno != 0) {
                complete = false;
                enumeration_error = errno;
            }
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0)
            continue;
        if (value == UINT_MAX) {
            complete = false;
            enumeration_error = EOVERFLOW;
            continue;
        }
        value++;
    }
    if (closedir(directory) != 0 && complete) {
        complete = false;
        enumeration_error = errno != 0 ? errno : EIO;
    }
    if (!complete) {
        errno = enumeration_error != 0 ? enumeration_error : EIO;
        return false;
    }
    *count = value;
    return true;
}

bool lsm_process_enrich(LsmProcessId process_id, LsmProcessInfo *process,
                        unsigned scan_flags)
{
    pid_t pid = 0;
    if (!process || process->pid != process_id ||
        !process_identity_pid(process_id, process->instance_id, &pid))
        return false;
    if (scan_flags & LSM_PROCESS_SCAN_EXECUTABLE)
        read_process_executable(pid, process);
    if (scan_flags & LSM_PROCESS_SCAN_HANDLE_COUNT)
        process->handle_count_available =
            count_process_fds(pid, &process->handle_count);
    if ((scan_flags & LSM_PROCESS_SCAN_CGROUP) != 0U ||
        ((scan_flags & LSM_PROCESS_SCAN_TECHNICAL) != 0U &&
         !process->cgroup_path[0]))
        read_process_cgroup(pid, process);
    if (scan_flags & LSM_PROCESS_SCAN_TECHNICAL)
        read_process_technical(pid, process);
    if (process_identity_pid(process_id, process->instance_id, &pid))
        return true;
    if (scan_flags & LSM_PROCESS_SCAN_EXECUTABLE)
        process->executable[0] = '\0';
    if (scan_flags & LSM_PROCESS_SCAN_HANDLE_COUNT) {
        process->handle_count = 0U;
        process->handle_count_available = false;
    }
    if (scan_flags & LSM_PROCESS_SCAN_CGROUP) {
        process->cgroup_path[0] = '\0';
        process->cgroup_v2 = false;
    }
    if (scan_flags & LSM_PROCESS_SCAN_TECHNICAL) {
        process->waiting_channel[0] = '\0';
        process->security_context[0] = '\0';
        process->unit[0] = '\0';
        process->session[0] = '\0';
        process->seat[0] = '\0';
        process->owner[0] = '\0';
        process->writable_memory_bytes = 0U;
        process->writable_memory_available = false;
    }
    return false;
}

bool lsm_process_linux_parse_total_cpu_ticks(const char *text,
                                             uint64_t *total)
{
    if (!text || !total || !lsm_string_starts_with(text, "cpu"))
        return false;

    const char *cursor = text + 3U;
    uint64_t fields[8] = {0U};
    size_t count = 0U;
    while (count < LSM_ARRAY_LENGTH(fields) &&
           lsm_parse_u64_token(&cursor, 10U, &fields[count]))
        count++;
    if (count < 4U) return false;

    uint64_t sum = 0U;
    for (size_t index = 0U; index < count; index++)
        sum = lsm_u64_add_saturating(sum, fields[index]);
    *total = sum;
    return true;
}

static bool read_total_cpu_ticks(uint64_t *total)
{
    if (!total) return false;
    char *text = NULL;
    size_t length = 0U;
    if (lsm_read_text_file_alloc("/proc/stat", &text, &length) !=
        INFILTRATR_IO_OK)
        return false;

    uint64_t parsed = 0U;
    const bool valid_text = memchr(text, '\0', length) == NULL;
    const bool okay =
        valid_text &&
        lsm_process_linux_parse_total_cpu_ticks(text, &parsed);
    free(text);
    if (!okay) return false;
    *total = parsed;
    return true;
}

static int64_t read_boot_time(void)
{
    char *text = NULL;
    size_t length = 0U;
    if (lsm_read_text_file_alloc("/proc/stat", &text, &length) !=
        INFILTRATR_IO_OK)
        return 0;
    if (memchr(text, '\0', length) != NULL) {
        free(text);
        return 0;
    }

    int64_t boot = 0;
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        if (!lsm_string_starts_with(line, "btime")) continue;
        const char *cursor = line + 5U;
        int64_t value = 0;
        if (!infiltratr_parse_i64_token(&cursor, 10U, &value))
            continue;
        while (*cursor && lsm_ascii_is_space((unsigned char)*cursor)) cursor++;
        if (*cursor == '\0') {
            boot = value;
            break;
        }
    }
    free(text);
    return boot;
}

bool lsm_process_linux_parse_uptime_record(const char *text, double *uptime)
{
    if (!text || !uptime) return false;
    const char *cursor = text;
    double value = 0.0;
    if (!lsm_parse_double_token(&cursor, false, &value) ||
        (*cursor != '\0' &&
         !lsm_ascii_is_space((unsigned char)*cursor)) ||
        !isfinite(value) || value < 0.0)
        return false;
    *uptime = value;
    return true;
}

static double read_uptime_seconds(void)
{
    char text[128];
    if (!lsm_read_text_file("/proc/uptime", text, sizeof(text))) return 0.0;
    double uptime = 0.0;
    return lsm_process_linux_parse_uptime_record(text, &uptime) ? uptime : 0.0;
}

double lsm_process_cpu_total_percent(uint64_t process_delta,
                                     uint64_t system_delta)
{
    return lsm_percent_u64(process_delta, system_delta);
}

size_t lsm_process_scan(LsmProcessBackend *backend,
                        LsmProcessInfo **out_processes,
                        unsigned scan_flags)
{
    if (!backend || !out_processes) return 0;
    *out_processes = NULL;

    uint64_t current_total_ticks = 0U;
    if (!read_total_cpu_ticks(&current_total_ticks)) return 0;

    uint64_t total_delta = 0U;
    (void)lsm_u64_counter_delta(
        current_total_ticks, backend->previous_total_cpu_ticks, &total_delta);

    DIR *directory = opendir("/proc");
    if (!directory) return 0;

    const size_t searchable_sample_count = backend->sample_count;
    const size_t original_sample_count = backend->sample_count;
    const unsigned original_generation = backend->generation;
    size_t count = 0U;
    size_t capacity = 512U;
    LsmProcessInfo *processes = calloc(capacity, sizeof(*processes));
    if (!processes) {
        closedir(directory);
        return 0;
    }
    if (searchable_sample_count > backend->mutation_capacity &&
        !lsm_array_reserve(
            (void **)&backend->mutations, &backend->mutation_capacity,
            sizeof(*backend->mutations), searchable_sample_count, 1024U)) {
        free(processes);
        closedir(directory);
        return 0;
    }
    PreviousProcessMutation *mutations = backend->mutations;
    size_t mutation_count = 0U;
    backend->generation++;
    if (backend->generation == 0U) backend->generation = 1U;

    const uint64_t total_memory = backend->total_memory_bytes;
    const long ticks_per_second = backend->ticks_per_second;
    const int64_t boot_time = backend->boot_time_epoch;
    const double uptime = read_uptime_seconds();
    const double sampled_at = lsm_monotonic_seconds();

    bool scan_failed = false;
    int scan_error = 0;
    struct dirent *entry = NULL;
    for (;;) {
        errno = 0;
        entry = readdir(directory);
        if (!entry) {
            if (errno != 0) {
                scan_failed = true;
                scan_error = errno;
            }
            break;
        }
        pid_t pid = 0;
        if (!parse_proc_pid(entry->d_name, &pid)) continue;

        if (!lsm_array_reserve((void **)&processes, &capacity,
                               sizeof(*processes), count + 1U, 512U)) {
            scan_failed = true;
            scan_error = errno != 0 ? errno : ENOMEM;
            break;
        }

        LsmProcessInfo process = {0};
        LinuxProcessStat native_stat = {0};
        LinuxProcessStatus native_status = {0};
        process.pid = (LsmProcessId)pid;
        if (!read_process_stat(pid, &process, &native_stat)) continue;
        process.instance_id = native_stat.start_ticks;
        process.priority = priority_from_nice(native_stat.nice_value);
        process.efficiency_mode = efficiency_mode_active(pid, process.instance_id);

        PreviousProcessSample *sample = find_or_create_sample(
            backend, searchable_sample_count, pid);
        if (!sample) {
            scan_failed = true;
            scan_error = errno != 0 ? errno : ENOMEM;
            break;
        }
        const size_t sample_index = (size_t)(sample - backend->samples);
        if (sample_index < searchable_sample_count) {
            mutations[mutation_count].index = sample_index;
            mutations[mutation_count].before = *sample;
            mutation_count++;
        }
        const bool same_process =
            sample->start_ticks == process.instance_id &&
            sample->start_ticks != 0U;

        read_process_status(backend, pid, &process, &native_status);
        process.owned_by_current_user = native_status.uid_available &&
            native_status.uid == backend->current_uid;

        const double command_age = sample
            ? sampled_at - sample->command_sampled_at : INFINITY;
        if (same_process && sample->command &&
            command_age >= 0.0 &&
            command_age < LSM_PROCESS_METADATA_REFRESH_SECONDS) {
            lsm_copy_string(process.command, sizeof(process.command),
                            sample->command);
        } else {
            read_process_command(pid, &process);
            char *command = strdup(process.command);
            if (command) {
                sample->command = command;
                sample->command_sampled_at = sampled_at;
            }
        }

        if ((scan_flags & LSM_PROCESS_SCAN_EXECUTABLE) != 0U) {
            const double executable_age =
                sampled_at - sample->executable_sampled_at;
            if (same_process && sample->executable &&
                executable_age >= 0.0 &&
                executable_age < LSM_PROCESS_METADATA_REFRESH_SECONDS) {
                lsm_copy_string(process.executable,
                                sizeof(process.executable),
                                sample->executable);
            } else {
                read_process_executable(pid, &process);
                char *executable = strdup(process.executable);
                if (executable) {
                    sample->executable = executable;
                    sample->executable_sampled_at = sampled_at;
                }
            }
        }

        process.io_totals_available = read_process_io(pid, &process);
        process.io_rate_available = false;

        unsigned enrich_flags =
            scan_flags & ~LSM_PROCESS_SCAN_EXECUTABLE;
        const double cgroup_age = sample
            ? sampled_at - sample->cgroup_sampled_at : INFINITY;
        if ((scan_flags & LSM_PROCESS_SCAN_CGROUP) != 0U &&
            same_process && sample->cgroup_path &&
            cgroup_age >= 0.0 &&
            cgroup_age < LSM_PROCESS_METADATA_REFRESH_SECONDS) {
            lsm_copy_string(process.cgroup_path, sizeof(process.cgroup_path),
                            sample->cgroup_path);
            process.cgroup_v2 = sample->cgroup_v2;
            enrich_flags &= ~LSM_PROCESS_SCAN_CGROUP;
        }
        if (enrich_flags)
            (void)lsm_process_enrich(pid, &process, enrich_flags);
        if ((scan_flags & LSM_PROCESS_SCAN_CGROUP) != 0U &&
            (enrich_flags & LSM_PROCESS_SCAN_CGROUP) != 0U && sample) {
            char *cgroup = strdup(process.cgroup_path);
            if (cgroup) {
                sample->cgroup_path = cgroup;
                sample->cgroup_v2 = process.cgroup_v2;
                sample->cgroup_sampled_at = sampled_at;
            }
        }

        process.memory_percent =
            lsm_percent_u64(process.rss_bytes, total_memory);
        const uint64_t cpu_ticks = native_stat.cpu_ticks;
        if (ticks_per_second > 0) {
            process.cpu_time_seconds = cpu_ticks / (uint64_t)ticks_per_second;
            const long double ns = ((long double)cpu_ticks * 1000000000.0L) /
                                   (long double)ticks_per_second;
            process.cpu_time_nanoseconds = ns >= (long double)UINT64_MAX
                ? UINT64_MAX : (uint64_t)ns;
            double started_after_boot = (double)process.instance_id /
                                        (double)ticks_per_second;
            process.start_time_epoch = boot_time > 0 ?
                boot_time + (int64_t)started_after_boot : 0;
            process.elapsed_seconds = uptime > started_after_boot ?
                (uint64_t)(uptime - started_after_boot) : 0;
        }

        if (sample) {
            uint64_t process_delta = 0U;
            if (same_process && total_delta > 0U &&
                lsm_u64_counter_delta(
                    cpu_ticks, sample->cpu_ticks, &process_delta)) {
                process.cpu_percent = lsm_process_cpu_total_percent(
                    process_delta, total_delta);
            }
            double interval = sampled_at - sample->sampled_at;
            if (same_process && process.io_totals_available &&
                sample->io_available && sample->sampled_at > 0.0 &&
                interval > 0.0) {
                const bool read_ok = lsm_u64_counter_rate(
                    process.read_bytes, sample->read_bytes, 1.0L, interval,
                    &process.read_bytes_per_sec);
                const bool write_ok = lsm_u64_counter_rate(
                    process.write_bytes, sample->write_bytes, 1.0L, interval,
                    &process.write_bytes_per_sec);
                process.io_rate_available = read_ok && write_ok;
            }
            if ((scan_flags & LSM_PROCESS_SCAN_GPU) != 0U) {
                const double gpu_interval =
                    sampled_at - sample->gpu_sampled_at;
                const double gpu_refresh_interval =
                    same_process && !sample->gpu_snapshot_valid
                        ? LSM_PROCESS_GPU_NEGATIVE_REFRESH_SECONDS
                        : LSM_PROCESS_GPU_REFRESH_SECONDS;
                const bool gpu_due =
                    !same_process || sample->gpu_sampled_at <= 0.0 ||
                    gpu_interval < 0.0 ||
                    gpu_interval >= gpu_refresh_interval;

                if (gpu_due) {
                    LsmProcessGpuSnapshot gpu;
                    if (lsm_process_gpu_read("/proc", pid, &gpu)) {
                        process.gpu_memory_bytes = gpu.memory_available
                            ? gpu.memory_bytes : 0U;
                        process.gpu_memory_available = gpu.memory_available;
                        if (same_process && sample->gpu_snapshot_valid)
                            lsm_process_gpu_normalise(&gpu, &sample->gpu);
                        process.gpu_available =
                            same_process && sample->gpu_snapshot_valid &&
                            lsm_process_gpu_calculate_engine(
                                &gpu, &sample->gpu, gpu_interval,
                                &process.gpu_percent, process.gpu_engine,
                                sizeof(process.gpu_engine));
                        sample->gpu = gpu;
                        sample->gpu_snapshot_valid = true;
                    } else {
                        process.gpu_available = false;
                        process.gpu_memory_available = false;
                        sample->gpu_snapshot_valid = false;
                    }
                    sample->gpu_percent = process.gpu_percent;
                    sample->gpu_memory_bytes = process.gpu_memory_bytes;
                    lsm_copy_string(sample->gpu_engine,
                                    sizeof(sample->gpu_engine),
                                    process.gpu_engine);
                    sample->gpu_available = process.gpu_available;
                    sample->gpu_memory_available =
                        process.gpu_memory_available;
                    sample->gpu_sampled_at = sampled_at;
                } else {
                    process.gpu_percent = sample->gpu_percent;
                    process.gpu_memory_bytes = sample->gpu_memory_bytes;
                    lsm_copy_string(process.gpu_engine,
                                    sizeof(process.gpu_engine),
                                    sample->gpu_engine);
                    process.gpu_available = sample->gpu_available;
                    process.gpu_memory_available =
                        sample->gpu_memory_available;
                }
            }
            sample->start_ticks = process.instance_id;
            sample->cpu_ticks = cpu_ticks;
            if (process.io_totals_available) {
                sample->read_bytes = process.read_bytes;
                sample->write_bytes = process.write_bytes;
            }
            sample->io_available = process.io_totals_available;
            sample->sampled_at = sampled_at;
            sample->generation = backend->generation;
        }
        processes[count++] = process;
    }
    if (closedir(directory) != 0 && !scan_failed) {
        scan_failed = true;
        scan_error = errno != 0 ? errno : EIO;
    }
    if (scan_failed) {
        rollback_sample_mutations(
            backend, mutations, mutation_count,
            original_sample_count, original_generation);
        free(processes);
        errno = scan_error != 0 ? scan_error : EIO;
        return 0U;
    }

    commit_sample_mutations(backend, mutations, mutation_count);

    /* Commit the aggregate CPU baseline only after a complete process scan.
     * A transient /proc or allocation failure must not poison the next delta. */
    backend->previous_total_cpu_ticks = current_total_ticks;

    /* Removing entries from a sorted prefix preserves its ordering. A qsort is
     * required only when newly observed PIDs were appended during this scan. */
    const bool samples_appended =
        backend->sample_count > searchable_sample_count;

    /* Drop retained samples after their process disappears. Dynamic metadata
     * belongs to the retained identity, so release dead entries before compacting
     * the PID-sorted vector. */
    size_t write = 0U;
    for (size_t i = 0U; i < backend->sample_count; i++) {
        if (backend->samples[i].generation != backend->generation) {
            sample_metadata_free(&backend->samples[i]);
            continue;
        }
        if (write != i) {
            backend->samples[write] = backend->samples[i];
            backend->samples[i].command = NULL;
            backend->samples[i].executable = NULL;
            backend->samples[i].cgroup_path = NULL;
        }
        write++;
    }
    backend->sample_count = write;
    if (samples_appended && backend->sample_count > 1U)
        qsort(backend->samples, backend->sample_count,
              sizeof(*backend->samples), compare_sample_pid);

    /* Presentation owns ordering. Overview performs a bounded top-N selection,
     * while GTK process models apply their configured sort without physically
     * moving these multi-kilobyte records in the backend. */
    *out_processes = processes;
    return count;
}

bool lsm_process_set_priority(LsmProcessId process_id,
                              LsmProcessInstanceId instance_id,
                              LsmProcessPriority priority)
{
    pid_t pid = 0;
    if (!process_identity_pid(process_id, instance_id, &pid)) return false;
    if (pid <= 1) {
        errno = EINVAL;
        return false;
    }
    const int nice_value = nice_from_priority(priority);
    return setpriority(PRIO_PROCESS, (id_t)pid, nice_value) == 0;
}

bool lsm_process_set_nice(LsmProcessId process_id,
                          LsmProcessInstanceId instance_id,
                          int nice_value)
{
    pid_t pid = 0;
    if (nice_value < -20 || nice_value > 19) {
        errno = EINVAL;
        return false;
    }
    if (!process_identity_pid(process_id, instance_id, &pid)) return false;
    if (pid <= 1) {
        errno = EINVAL;
        return false;
    }
    return setpriority(PRIO_PROCESS, (id_t)pid, nice_value) == 0;
}

typedef struct {
    pid_t pid;
    LsmProcessInstanceId instance_id;
    int original_nice;
    int original_ioprio;
    bool restore_ioprio;
    bool captured;
} LsmEfficiencyRestoreState;

#define LSM_EFFICIENCY_RESTORE_CAPACITY 1024U
static atomic_flag efficiency_restore_lock = ATOMIC_FLAG_INIT;
static LsmEfficiencyRestoreState
    efficiency_restore_states[LSM_EFFICIENCY_RESTORE_CAPACITY];

static void efficiency_restore_lock_acquire(void)
{
    while (atomic_flag_test_and_set_explicit(
               &efficiency_restore_lock, memory_order_acquire))
        sched_yield();
}

static void efficiency_restore_lock_release(void)
{
    atomic_flag_clear_explicit(&efficiency_restore_lock, memory_order_release);
}

static LsmEfficiencyRestoreState *efficiency_restore_find(
    pid_t pid, LsmProcessInstanceId instance_id)
{
    for (size_t index = 0U; index < LSM_EFFICIENCY_RESTORE_CAPACITY; index++) {
        LsmEfficiencyRestoreState *state = &efficiency_restore_states[index];
        if (state->captured && state->pid == pid &&
            state->instance_id == instance_id)
            return state;
    }
    return NULL;
}

static LsmEfficiencyRestoreState *efficiency_restore_reserve(
    pid_t pid, LsmProcessInstanceId instance_id)
{
    LsmEfficiencyRestoreState *state =
        efficiency_restore_find(pid, instance_id);
    if (state) return state;
    for (size_t index = 0U; index < LSM_EFFICIENCY_RESTORE_CAPACITY; index++) {
        state = &efficiency_restore_states[index];
        if (state->captured) continue;
        memset(state, 0, sizeof(*state));
        state->pid = pid;
        state->instance_id = instance_id;
        state->captured = true;
        return state;
    }
    return NULL;
}

static bool efficiency_mode_active(pid_t pid, LsmProcessInstanceId instance_id)
{
    efficiency_restore_lock_acquire();
    const bool active = efficiency_restore_find(pid, instance_id) != NULL;
    efficiency_restore_lock_release();
    return active;
}

/* Linux permits a decrease in nice only within the target's RLIMIT_NICE,
 * or with CAP_SYS_NICE. Refuse an irreversible change before touching I/O. */
static bool efficiency_can_restore_nice(pid_t pid, int original_nice)
{
    struct rlimit limit;
    if (prlimit(pid, RLIMIT_NICE, NULL, &limit) == 0 &&
        (limit.rlim_cur == RLIM_INFINITY ||
         limit.rlim_cur >= (rlim_t)(20 - original_nice)))
        return true;
#ifdef SYS_capget
    struct __user_cap_header_struct header = {
        .version = _LINUX_CAPABILITY_VERSION_3,
        .pid = 0
    };
    struct __user_cap_data_struct data[2] = {{0}};
    if (syscall(SYS_capget, &header, data) == 0 &&
        (data[CAP_SYS_NICE / 32].effective &
         (UINT32_C(1) << (CAP_SYS_NICE % 32))) != 0U)
        return true;
#endif
    errno = EPERM;
    return false;
}

bool lsm_process_set_efficiency(LsmProcessId process_id,
                                LsmProcessInstanceId instance_id,
                                bool enabled)
{
    pid_t pid = 0;
    if (!process_identity_pid(process_id, instance_id, &pid)) return false;
    if (pid <= 1) {
        errno = EINVAL;
        return false;
    }

    efficiency_restore_lock_acquire();
    LsmEfficiencyRestoreState *state =
        efficiency_restore_find(pid, instance_id);
    int failure = 0;

    if (enabled) {
        if (state) goto done;
        errno = 0;
        const int original_nice = getpriority(PRIO_PROCESS, (id_t)pid);
        if (errno != 0) {
            failure = errno;
            goto done;
        }
        const int target_nice = original_nice < 10 ? 10 : original_nice;
        if (target_nice != original_nice &&
            !efficiency_can_restore_nice(pid, original_nice)) {
            failure = errno;
            goto done;
        }
        state = efficiency_restore_reserve(pid, instance_id);
        if (!state) {
            failure = ENOSPC;
            goto done;
        }
        state->original_nice = original_nice;

        /* Preserve a pre-existing realtime/idle I/O policy. Only ordinary
         * best-effort or inherited policies are lowered by this mode. */
#if defined(SYS_ioprio_get) && defined(SYS_ioprio_set)
        const long current_ioprio =
            syscall(SYS_ioprio_get, IOPRIO_WHO_PROCESS, pid);
        if (current_ioprio >= 0) {
            const int io_class = (int)current_ioprio >> IOPRIO_CLASS_SHIFT;
            if (io_class == 0 || io_class == IOPRIO_CLASS_BE) {
                if (!process_identity_pid(process_id, instance_id, &pid) ||
                    syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, pid,
                            LSM_IOPRIO_VALUE(IOPRIO_CLASS_IDLE, 0)) != 0) {
                    failure = errno;
                    memset(state, 0, sizeof(*state));
                    goto done;
                }
                state->original_ioprio = (int)current_ioprio;
                state->restore_ioprio = true;
            }
        }
#endif
        if (target_nice != original_nice &&
            (!process_identity_pid(process_id, instance_id, &pid) ||
             setpriority(PRIO_PROCESS, (id_t)pid, target_nice) != 0)) {
            failure = errno;
#if defined(SYS_ioprio_set)
            if (state->restore_ioprio &&
                process_identity_pid(process_id, instance_id, &pid) &&
                syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, pid,
                        state->original_ioprio) != 0)
                goto done; /* Retain the actual outstanding restore state. */
#endif
            memset(state, 0, sizeof(*state));
        }
        goto done;
    }

    /* A low nice value is not an ownership token. Never invent restoration
     * settings for a process that this monitor did not modify. */
    if (!state) {
        failure = ENOENT;
        goto done;
    }
    if (!process_identity_pid(process_id, instance_id, &pid)) {
        failure = errno;
        goto done;
    }
    errno = 0;
    const int current_nice = getpriority(PRIO_PROCESS, (id_t)pid);
    if (errno != 0) {
        failure = errno;
        goto done;
    }
    if (current_nice != state->original_nice &&
        setpriority(PRIO_PROCESS, (id_t)pid, state->original_nice) != 0) {
        failure = errno;
        goto done;
    }
#if defined(SYS_ioprio_set)
    if (state->restore_ioprio &&
        (!process_identity_pid(process_id, instance_id, &pid) ||
         syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, pid,
                 state->original_ioprio) != 0)) {
        failure = errno;
        if (current_nice != state->original_nice &&
            process_identity_pid(process_id, instance_id, &pid))
            (void)setpriority(PRIO_PROCESS, (id_t)pid, current_nice);
        goto done;
    }
#endif
    memset(state, 0, sizeof(*state));

done:
    efficiency_restore_lock_release();
    errno = failure;
    return failure == 0;
}

size_t lsm_process_affinity_get(LsmProcessId process_id,
                                LsmProcessInstanceId instance_id,
                                bool *enabled, size_t capacity)
{
    pid_t pid = 0;
    if (!enabled || capacity == 0U) {
        errno = EINVAL;
        return 0U;
    }
    if (!process_identity_pid(process_id, instance_id, &pid)) return 0U;
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(pid, sizeof(set), &set) != 0) return 0;

    long configured = sysconf(_SC_NPROCESSORS_CONF);
    size_t count = configured > 0 ? (size_t)configured : capacity;
    if (count > capacity) count = capacity;
    if (count > CPU_SETSIZE) count = CPU_SETSIZE;
    for (size_t i = 0; i < count; i++) enabled[i] = CPU_ISSET((int)i, &set) != 0;
    return count;
}

bool lsm_process_affinity_set(LsmProcessId process_id,
                              LsmProcessInstanceId instance_id,
                              const bool *enabled, size_t count)
{
    pid_t pid = 0;
    if (!enabled || count == 0U || count > CPU_SETSIZE) {
        errno = EINVAL;
        return false;
    }
    if (!process_identity_pid(process_id, instance_id, &pid)) return false;
    if (pid <= 1) {
        errno = EINVAL;
        return false;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    bool any = false;
    for (size_t i = 0; i < count; i++) {
        if (enabled[i]) {
            CPU_SET((int)i, &set);
            any = true;
        }
    }
    if (!any) {
        errno = EINVAL;
        return false;
    }
    return sched_setaffinity(pid, sizeof(set), &set) == 0;
}

static bool read_pid_parent(pid_t pid, PidParent *item)
{
    if (!item) return false;
    LsmProcessInfo process = { .pid = (LsmProcessId)pid };
    LinuxProcessStat native_stat = {0};
    if (!read_process_stat(pid, &process, &native_stat)) return false;
    item->pid = pid;
    item->ppid = process.ppid <= (LsmProcessId)INT_MAX
        ? (pid_t)process.ppid : 0;
    item->instance_id = native_stat.start_ticks;
    item->depth = 0U;
    return true;
}

static int compare_pid_parent_pid(const void *left, const void *right)
{
    const PidParent *a = left;
    const PidParent *b = right;
    return a->pid > b->pid ? 1 : a->pid < b->pid ? -1 : 0;
}

static const PidParent *find_pid_parent(const PidParent *items, size_t count,
                                        pid_t pid)
{
    size_t low = 0U;
    size_t high = count;
    while (low < high) {
        const size_t middle = low + (high - low) / 2U;
        if (items[middle].pid < pid)
            low = middle + 1U;
        else
            high = middle;
    }
    return low < count && items[low].pid == pid ? &items[low] : NULL;
}

/* Parent resolution is performed by binary search over a PID-sorted snapshot.
 * Signalling a large tree is not a periodic hot path, but avoiding the former
 * nested linear walk keeps the GUI responsive on hosts with thousands of
 * processes and deeply nested service trees. */
static unsigned process_depth(const PidParent *items, size_t count,
                              size_t index, pid_t root)
{
    unsigned depth = 0U;
    pid_t current = items[index].pid;
    for (size_t guard = 0U; guard < count && current != root; guard++) {
        const PidParent *record = find_pid_parent(items, count, current);
        if (!record) return 0U;
        current = record->ppid;
        depth++;
    }
    return current == root ? depth : 0U;
}

static int compare_depth_descending(const void *left, const void *right)
{
    const PidParent *a = left, *b = right;
    if (a->depth < b->depth) return 1;
    if (a->depth > b->depth) return -1;
    return a->pid > b->pid ? -1 : a->pid < b->pid ? 1 : 0;
}

bool lsm_process_control_tree(LsmProcessId root_id,
                              LsmProcessInstanceId root_instance_id,
                              LsmProcessControl action)
{
    pid_t root_pid = 0;
    const int signal_number = signal_from_control(action);
    if (!process_identity_pid(root_id, root_instance_id, &root_pid)) return false;
    if (root_pid <= 1 || signal_number <= 0) {
        errno = EINVAL;
        return false;
    }

    DIR *directory = opendir("/proc");
    if (!directory) return false;
    size_t count = 0U, capacity = 256U;
    PidParent *items = calloc(capacity, sizeof(*items));
    if (!items) {
        closedir(directory);
        return false;
    }

    bool enumeration_failed = false;
    int enumeration_error = 0;
    struct dirent *entry = NULL;
    for (;;) {
        errno = 0;
        entry = readdir(directory);
        if (!entry) {
            if (errno != 0) {
                enumeration_failed = true;
                enumeration_error = errno;
            }
            break;
        }
        pid_t pid = 0;
        if (!parse_proc_pid(entry->d_name, &pid)) continue;
        PidParent item = {0};
        if (pid <= 1 || !read_pid_parent(pid, &item)) continue;
        if (!lsm_array_reserve((void **)&items, &capacity, sizeof(*items),
                               count + 1U, 256U)) {
            enumeration_failed = true;
            enumeration_error = errno != 0 ? errno : ENOMEM;
            break;
        }
        items[count++] = item;
    }
    if (closedir(directory) != 0 && !enumeration_failed) {
        enumeration_failed = true;
        enumeration_error = errno != 0 ? errno : EIO;
    }
    if (enumeration_failed) {
        free(items);
        errno = enumeration_error != 0 ? enumeration_error : EIO;
        return false;
    }
    if (!process_identity_pid(root_id, root_instance_id, &root_pid)) {
        free(items);
        return false;
    }
    if (count > 1U)
        qsort(items, count, sizeof(*items), compare_pid_parent_pid);

    PidParent *descendant_items = calloc(count ? count : 1U,
                                         sizeof(*descendant_items));
    if (!descendant_items) {
        free(items);
        return false;
    }
    size_t descendants = 0U;
    for (size_t i = 0U; i < count; i++) {
        unsigned depth = process_depth(items, count, i, root_pid);
        if (depth > 0U) {
            descendant_items[descendants] = items[i];
            descendant_items[descendants++].depth = depth;
        }
    }
    qsort(descendant_items, descendants, sizeof(*descendant_items),
          compare_depth_descending);

    bool success = true;
    int saved_errno = 0;
    for (size_t i = 0U; i < descendants; i++) {
        if (!lsm_process_control((LsmProcessId)descendant_items[i].pid,
                                 descendant_items[i].instance_id, action) &&
            errno != ESRCH) {
            if (!saved_errno) saved_errno = errno;
            success = false;
        }
    }
    if (!lsm_process_control(root_id, root_instance_id, action) && errno != ESRCH) {
        if (!saved_errno) saved_errno = errno;
        success = false;
    }
    free(descendant_items);
    free(items);
    if (!success) errno = saved_errno;
    return success;
}

void lsm_process_list_free(LsmProcessInfo *processes)
{
    free(processes);
}

LsmProcessBackend *lsm_process_backend_create(void)
{
    LsmProcessBackend *backend = calloc(1U, sizeof(*backend));
    if (!backend) return NULL;

    const long page_size = sysconf(_SC_PAGESIZE);
    const long pages = sysconf(_SC_PHYS_PAGES);
    backend->total_memory_bytes = 0U;
    if (page_size > 0 && pages > 0)
        (void)lsm_u64_multiply_checked(
            (uint64_t)page_size, (uint64_t)pages,
            &backend->total_memory_bytes);
    backend->ticks_per_second = sysconf(_SC_CLK_TCK);
    backend->boot_time_epoch = read_boot_time();
    backend->current_uid = getuid();

    long suggested = sysconf(_SC_GETPW_R_SIZE_MAX);
    if (suggested < 4096L) suggested = 4096L;
    if (suggested > 65536L) suggested = 65536L;
    backend->passwd_buffer_size = (size_t)suggested;
    backend->passwd_buffer = malloc(backend->passwd_buffer_size);
    if (!backend->passwd_buffer) backend->passwd_buffer_size = 0U;
    return backend;
}

void lsm_process_backend_destroy(LsmProcessBackend *backend)
{
    if (!backend) return;
    for (size_t index = 0U; index < backend->sample_count; index++)
        sample_metadata_free(&backend->samples[index]);
    free(backend->passwd_buffer);
    free(backend->uid_names);
    free(backend->mutations);
    free(backend->samples);
    free(backend);
}

static bool signal_with_pidfd(LsmProcessId process_id,
                              LsmProcessInstanceId instance_id,
                              int signal_number, bool *unsupported)
{
    if (unsupported) *unsupported = false;
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
    pid_t pid = 0;
    if (!process_identity_pid(process_id, instance_id, &pid)) return false;
    if (pid <= 1 || signal_number <= 0) {
        errno = EINVAL;
        return false;
    }

    const long opened = syscall(SYS_pidfd_open, pid, 0U);
    if (opened < 0) {
        if (errno == ENOSYS && unsupported) *unsupported = true;
        return false;
    }
    const int pidfd = (int)opened;

    /* Opening a pidfd closes the signal-time PID-reuse race only after the
     * numeric /proc identity has been checked again. If the original process
     * exited before pidfd_open(), this second check rejects a reused PID. */
    if (!process_identity_pid(process_id, instance_id, &pid)) {
        const int saved_errno = errno;
        (void)close(pidfd);
        errno = saved_errno;
        return false;
    }

    const long result = syscall(
        SYS_pidfd_send_signal, pidfd, signal_number, NULL, 0U);
    const int saved_errno = result == 0 ? 0 : errno;
    (void)close(pidfd);
    if (result == 0) return true;
    errno = saved_errno;
    if (errno == ENOSYS && unsupported) *unsupported = true;
    return false;
#else
    (void)process_id;
    (void)instance_id;
    (void)signal_number;
    if (unsupported) *unsupported = true;
    errno = ENOSYS;
    return false;
#endif
}

bool lsm_process_control(LsmProcessId process_id,
                         LsmProcessInstanceId instance_id,
                         LsmProcessControl action)
{
    const int signal_number = signal_from_control(action);
    if (signal_number <= 0) {
        errno = EINVAL;
        return false;
    }

    bool pidfd_unsupported = false;
    if (signal_with_pidfd(
            process_id, instance_id, signal_number, &pidfd_unsupported))
        return true;
    if (!pidfd_unsupported) return false;

    /* Older kernels retain the existing validated numeric-PID fallback. */
    pid_t pid = 0;
    if (!process_identity_pid(process_id, instance_id, &pid)) return false;
    if (pid <= 1) {
        errno = EINVAL;
        return false;
    }
    return kill(pid, signal_number) == 0;
}

void lsm_process_error_message(char *buffer, size_t size)
{
    if (!buffer || size == 0U) return;
    const int error = errno;
    if (error == 0) {
        (void)snprintf(buffer, size, "Unknown process backend error");
        return;
    }
    lsm_copy_string(buffer, size, strerror(error));
}

// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file windows_history_view.c
 * @brief Observed application deltas and explicitly encoded durable records.
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "windows_history_view.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

enum { HISTORY_LIMIT = 4096, SAMPLE_LIMIT = 32768,
       TEXT_BYTES = 128 + LSM_PATH_LEN + LSM_NAME_LEN + 64,
       RECORD_BYTES = TEXT_BYTES + 6 * 8, HEADER_BYTES = 24 };

typedef struct {
    LsmProcessId pid;
    LsmProcessInstanceId instance;
    size_t input, row;
    uint64_t cpu, read, written;
    bool io;
} Baseline;

struct LsmWindowsHistory {
    LsmWindowsHistoryRow *rows;
    Baseline *previous;
    size_t count, previous_count;
    uint64_t previous_ms;
    bool sampled, limited, dirty;
    HANDLE lock;
    wchar_t path[32768];
};

static const unsigned char magic[8] = {'L','S','M','W','H','I','S',1};

static uint64_t plus(uint64_t a, uint64_t b)
{
    return b > UINT64_MAX - a ? UINT64_MAX : a + b;
}

static void encode_u64(unsigned char *out, uint64_t value)
{
    for (unsigned i = 0; i < 8; ++i) out[i] = (unsigned char)(value >> (i * 8U));
}

static uint64_t decode_u64(const unsigned char *data)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value |= (uint64_t)data[i] << (i * 8U);
    return value;
}

static uint64_t checksum(const unsigned char *data, size_t size)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static bool text_valid(const char *value, size_t capacity, bool required)
{
    const char *end = memchr(value, '\0', capacity);
    return end && (!required || end != value) &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1, NULL, 0) > 0;
}

static bool same_key(const LsmWindowsHistoryRow *row, const char *account,
                     const char *executable)
{
    return strcmp(row->account, account) == 0 &&
           strcmp(row->executable, executable) == 0;
}

static void encode_row(unsigned char *out, const LsmWindowsHistoryRow *row)
{
    size_t offset = 0;
#define STORE_TEXT(field) do { memcpy(out + offset, row->field, sizeof(row->field)); offset += sizeof(row->field); } while (0)
    STORE_TEXT(account); STORE_TEXT(executable); STORE_TEXT(name); STORE_TEXT(user);
#undef STORE_TEXT
    const uint64_t values[] = {row->cpu_ns, row->active_ms, row->read_bytes,
        row->write_bytes, row->peak_rss, row->last_active};
    for (size_t i = 0; i < 6; ++i) encode_u64(out + offset + i * 8U, values[i]);
}

static bool decode_row(LsmWindowsHistoryRow *row, const unsigned char *in)
{
    size_t offset = 0;
#define LOAD_TEXT(field) do { memcpy(row->field, in + offset, sizeof(row->field)); offset += sizeof(row->field); } while (0)
    LOAD_TEXT(account); LOAD_TEXT(executable); LOAD_TEXT(name); LOAD_TEXT(user);
#undef LOAD_TEXT
    if (!text_valid(row->account, sizeof(row->account), true) ||
        !text_valid(row->executable, sizeof(row->executable), true) ||
        !text_valid(row->name, sizeof(row->name), false) ||
        !text_valid(row->user, sizeof(row->user), false)) return false;
    row->cpu_ns = decode_u64(in + offset);
    row->active_ms = decode_u64(in + offset + 8U);
    row->read_bytes = decode_u64(in + offset + 16U);
    row->write_bytes = decode_u64(in + offset + 24U);
    row->peak_rss = decode_u64(in + offset + 32U);
    row->last_active = decode_u64(in + offset + 40U);
    return true;
}

static bool load_file(LsmWindowsHistory *history)
{
    HANDLE file = CreateFileW(history->path, GENERIC_READ, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    LARGE_INTEGER size;
    unsigned char header[HEADER_BYTES];
    DWORD read = 0;
    bool okay = GetFileSizeEx(file, &size) && size.QuadPart >= HEADER_BYTES &&
        ReadFile(file, header, sizeof(header), &read, NULL) && read == sizeof(header) &&
        memcmp(header, magic, sizeof(magic)) == 0;
    uint64_t count = okay ? decode_u64(header + 8U) : 0;
    okay = okay && count <= HISTORY_LIMIT &&
        size.QuadPart == (LONGLONG)(HEADER_BYTES + count * RECORD_BYTES);
    const size_t bytes = (size_t)count * RECORD_BYTES;
    unsigned char *body = okay ? malloc(bytes ? bytes : 1U) : NULL;
    if (okay) okay = body && ReadFile(file, body, (DWORD)bytes, &read, NULL) &&
        read == (DWORD)bytes && checksum(body, bytes) == decode_u64(header + 16U);
    for (size_t i = 0; okay && i < (size_t)count; ++i) {
        LsmWindowsHistoryRow *row = &history->rows[i];
        okay = decode_row(row, body + i * RECORD_BYTES);
        for (size_t j = 0; okay && j < i; ++j)
            if (same_key(&history->rows[j], row->account, row->executable)) okay = false;
    }
    free(body);
    CloseHandle(file);
    if (okay) history->count = (size_t)count;
    return okay;
}

LsmWindowsHistory *lsm_windows_history_open(const wchar_t *path)
{
    LsmWindowsHistory *history = calloc(1U, sizeof(*history));
    if (!history) return NULL;
    history->lock = INVALID_HANDLE_VALUE;
    history->rows = calloc(HISTORY_LIMIT, sizeof(*history->rows));
    if (!history->rows) { lsm_windows_history_close(history); return NULL; }
    if (!path) return history;
    const size_t length = wcslen(path);
    if (!length || length + 6U >= sizeof(history->path) / sizeof(history->path[0])) {
        lsm_windows_history_close(history); return NULL;
    }
    wcscpy(history->path, path);
    wchar_t lock_path[32768];
    wcscpy(lock_path, path);
    wcscat(lock_path, L".lock");
    history->lock = CreateFileW(lock_path, GENERIC_READ | GENERIC_WRITE, 0,
        NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (history->lock == INVALID_HANDLE_VALUE || !load_file(history)) {
        lsm_windows_history_close(history); return NULL;
    }
    return history;
}

LsmWindowsHistory *lsm_windows_history_open_default(void)
{
    wchar_t path[MAX_PATH];
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE,
                               NULL, SHGFP_TYPE_CURRENT, path))) return NULL;
    if (wcslen(path) + 40U >= MAX_PATH) return NULL;
    wcscat(path, L"\\Infiltrator");
    if (!CreateDirectoryW(path, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return NULL;
    wcscat(path, L"\\System Monitor");
    if (!CreateDirectoryW(path, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return NULL;
    wcscat(path, L"\\app-history.bin");
    return lsm_windows_history_open(path);
}

void lsm_windows_history_close(LsmWindowsHistory *history)
{
    if (!history) return;
    if (history->lock != INVALID_HANDLE_VALUE) CloseHandle(history->lock);
    free(history->rows);
    free(history->previous);
    free(history);
}

static int compare_baseline(const void *left, const void *right)
{
    const Baseline *a = left, *b = right;
    if (a->pid != b->pid) return a->pid < b->pid ? -1 : 1;
    if (a->instance != b->instance) return a->instance < b->instance ? -1 : 1;
    return 0;
}

bool lsm_windows_history_ingest(LsmWindowsHistory *history,
    const LsmProcessInfo *processes, size_t count, uint64_t now_ms, uint64_t epoch)
{
    if (!history || (!processes && count) || count > SAMPLE_LIMIT) return false;
    Baseline *next = calloc(count ? count : 1U, sizeof(*next));
    uint64_t *rss = calloc(HISTORY_LIMIT, sizeof(*rss));
    bool *seen = calloc(HISTORY_LIMIT, sizeof(*seen));
    if (!next || !rss || !seen) { free(next); free(rss); free(seen); return false; }
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        const LsmProcessInfo *p = &processes[i];
        if (!p->pid || !p->instance_id ||
            !text_valid(p->account_identity, sizeof(p->account_identity), true) ||
            !text_valid(p->executable, sizeof(p->executable), true) ||
            !text_valid(p->name, sizeof(p->name), false) ||
            !text_valid(p->user, sizeof(p->user), false)) continue;
        next[used++] = (Baseline){.pid=p->pid, .instance=p->instance_id, .input=i,
            .cpu=p->cpu_time_nanoseconds, .read=p->read_bytes,
            .written=p->write_bytes, .io=p->io_totals_available};
    }
    qsort(next, used, sizeof(*next), compare_baseline);
    for (size_t i = 1; i < used; ++i)
        if (next[i-1].pid == next[i].pid) {
            free(next); free(rss); free(seen); return false;
        }
    const uint64_t elapsed = history->sampled && now_ms >= history->previous_ms &&
        now_ms - history->previous_ms <= 60000U ? now_ms - history->previous_ms : 0U;
    for (size_t i = 0; i < used; ++i) {
        Baseline *sample = &next[i];
        const LsmProcessInfo *p = &processes[sample->input];
        size_t row = 0;
        while (row < history->count &&
               !same_key(&history->rows[row], p->account_identity, p->executable)) ++row;
        if (row == history->count) {
            if (row == HISTORY_LIMIT) {
                history->limited = true;
                sample->row = SIZE_MAX;
                continue;
            }
            LsmWindowsHistoryRow *entry = &history->rows[history->count++];
            strcpy(entry->account, p->account_identity);
            strcpy(entry->executable, p->executable);
            strcpy(entry->name, p->name);
            strcpy(entry->user, p->user);
            entry->last_active = epoch;
        }
        sample->row = row;
        LsmWindowsHistoryRow *entry = &history->rows[row];
        const Baseline *old = history->previous_count ? bsearch(sample, history->previous,
            history->previous_count, sizeof(*sample), compare_baseline) : NULL;
        if (old && old->row == row) {
            const uint64_t cpu = sample->cpu >= old->cpu ? sample->cpu - old->cpu : 0;
            const uint64_t read = sample->io && old->io && sample->read >= old->read ?
                sample->read - old->read : 0;
            const uint64_t written = sample->io && old->io && sample->written >= old->written ?
                sample->written - old->written : 0;
            entry->cpu_ns = plus(entry->cpu_ns, cpu);
            entry->read_bytes = plus(entry->read_bytes, read);
            entry->write_bytes = plus(entry->write_bytes, written);
            if (!seen[row]) {
                entry->active_ms = plus(entry->active_ms, elapsed);
                seen[row] = true;
            }
            if (cpu || read || written) entry->last_active = epoch;
        }
        rss[row] = plus(rss[row], p->rss_bytes);
        if (rss[row] > entry->peak_rss) entry->peak_rss = rss[row];
        history->dirty = true;
    }
    free(rss);
    free(seen);
    free(history->previous);
    history->previous = next;
    history->previous_count = used;
    history->previous_ms = now_ms;
    history->sampled = true;
    return true;
}

const LsmWindowsHistoryRow *lsm_windows_history_rows(const LsmWindowsHistory *history,
    size_t *count)
{
    if (count) *count = history ? history->count : 0;
    return history ? history->rows : NULL;
}

bool lsm_windows_history_limited(const LsmWindowsHistory *history)
{
    return history && history->limited;
}

bool lsm_windows_history_save(LsmWindowsHistory *history)
{
    if (!history || history->lock == INVALID_HANDLE_VALUE) return false;
    if (!history->dirty) return true;
    const size_t bytes = history->count * RECORD_BYTES;
    unsigned char *body = malloc(bytes ? bytes : 1U);
    if (!body) return false;
    for (size_t i = 0; i < history->count; ++i)
        encode_row(body + i * RECORD_BYTES, &history->rows[i]);
    unsigned char header[HEADER_BYTES];
    memcpy(header, magic, sizeof(magic));
    encode_u64(header + 8U, history->count);
    encode_u64(header + 16U, checksum(body, bytes));
    wchar_t temp[32768];
    wcscpy(temp, history->path);
    wcscat(temp, L".tmp");
    HANDLE file = CreateFileW(temp, GENERIC_WRITE, 0, NULL,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD wrote = 0;
    bool okay = file != INVALID_HANDLE_VALUE &&
        WriteFile(file, header, sizeof(header), &wrote, NULL) && wrote == sizeof(header) &&
        WriteFile(file, body, (DWORD)bytes, &wrote, NULL) && wrote == (DWORD)bytes &&
        FlushFileBuffers(file);
    if (file != INVALID_HANDLE_VALUE) okay = CloseHandle(file) && okay;
    free(body);
    if (okay) okay = MoveFileExW(temp, history->path,
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
    if (!okay) (void)DeleteFileW(temp);
    else history->dirty = false;
    return okay;
}

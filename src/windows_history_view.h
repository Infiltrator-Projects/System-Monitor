// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file windows_history_view.h
 * @brief Windows application history aggregation and atomic persistence.
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#ifndef SYSTEM_MONITOR_WINDOWS_HISTORY_VIEW_H
#define SYSTEM_MONITOR_WINDOWS_HISTORY_VIEW_H
#include "process_model.h"
#include <wchar.h>

typedef struct LsmWindowsHistory LsmWindowsHistory;

/** Retained observed resource usage, keyed by account and executable. */
typedef struct {
    char account[128];
    char executable[LSM_PATH_LEN];
    char name[LSM_NAME_LEN];
    char user[64];
    uint64_t cpu_ns, active_ms, read_bytes, write_bytes, peak_rss, last_active;
} LsmWindowsHistoryRow;

/** Open an exclusively owned history file, or an in-memory model for NULL. */
LsmWindowsHistory *lsm_windows_history_open(const wchar_t *path);
/** Open the normal per-user Local AppData history file. */
LsmWindowsHistory *lsm_windows_history_open_default(void);
/** Release the model and its exclusive writer lock; does not save implicitly. */
void lsm_windows_history_close(LsmWindowsHistory *history);
/** Ingest a complete process snapshot and monotonic/epoch timestamps. */
bool lsm_windows_history_ingest(LsmWindowsHistory *history,
    const LsmProcessInfo *processes, size_t count, uint64_t now_ms, uint64_t epoch);
/** Borrow retained rows until the next mutation. */
const LsmWindowsHistoryRow *lsm_windows_history_rows(const LsmWindowsHistory *history,
    size_t *count);
/** True when new identities could not be retained at the bounded capacity. */
bool lsm_windows_history_limited(const LsmWindowsHistory *history);
/** Save an atomic, flushed snapshot; an in-memory model cannot be saved. */
bool lsm_windows_history_save(LsmWindowsHistory *history);
#endif

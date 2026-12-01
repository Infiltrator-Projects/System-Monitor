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

/** Opaque, exclusively owned application-history state. */
typedef struct LsmWindowsHistory LsmWindowsHistory;

/** Retained observed resource usage, keyed by account and executable. */
typedef struct {
    char account[128]; /**< Native account identity. */
    char executable[LSM_PATH_LEN]; /**< Observed executable path. */
    char name[LSM_NAME_LEN]; /**< Application display name. */
    char user[64]; /**< Account display name. */
    uint64_t cpu_ns; /**< Observed cumulative CPU nanoseconds. */
    uint64_t active_ms; /**< Observed elapsed active milliseconds. */
    uint64_t read_bytes; /**< Observed cumulative input bytes. */
    uint64_t write_bytes; /**< Observed cumulative output bytes. */
    uint64_t peak_rss; /**< Peak aggregate resident bytes. */
    uint64_t last_active; /**< Last observed activity, epoch seconds. */
} LsmWindowsHistoryRow;

/**
 * Open an exclusively owned history file, or an in-memory model for NULL.
 * @param [in] path Native history filename, or NULL for memory-only operation.
 * @return Owned history model, or NULL on allocation, lock or validation failure.
 */
LsmWindowsHistory *lsm_windows_history_open(const wchar_t *path);
/**
 * Open the normal per-user Local AppData history file.
 * @return Owned history model, or NULL if the file cannot be safely opened.
 */
LsmWindowsHistory *lsm_windows_history_open_default(void);
/**
 * Release the model and its exclusive writer lock; does not save implicitly.
 * @param [in,out] history Owned history model, or NULL.
 */
void lsm_windows_history_close(LsmWindowsHistory *history);
/**
 * Ingest a complete process snapshot and monotonic/epoch timestamps.
 * @param [in,out] history Owned model to update.
 * @param [in] processes Snapshot array, or NULL for zero rows.
 * @param [in] count Number of process records.
 * @param [in] now_ms Monotonic sample time in milliseconds.
 * @param [in] epoch Wall-clock sample time in epoch seconds.
 * @return True on success, false for invalid input or allocation failure.
 */
bool lsm_windows_history_ingest(LsmWindowsHistory *history,
    const LsmProcessInfo *processes, size_t count, uint64_t now_ms, uint64_t epoch);
/**
 * Borrow retained rows until the next mutation.
 * @param [in] history History model.
 * @param [out] count Optional number of retained rows.
 * @return Borrowed row array, or NULL for an absent model.
 */
const LsmWindowsHistoryRow *lsm_windows_history_rows(const LsmWindowsHistory *history,
    size_t *count);
/**
 * Report whether the bounded history capacity has been reached.
 * @param [in] history History model.
 * @return True when new identities could not be retained.
 */
bool lsm_windows_history_limited(const LsmWindowsHistory *history);
/**
 * Save an atomic, flushed snapshot; an in-memory model cannot be saved.
 * @param [in,out] history Exclusive writer model.
 * @return True when the current snapshot is durable, false on failure.
 */
bool lsm_windows_history_save(LsmWindowsHistory *history);
#endif

// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file filesystem_inventory.h
 * @brief Native, toolkit-independent inventory of mounted Linux filesystems.
 *
 * This module owns the operating-system boundary for the graphical File
 * Systems page. It parses the kernel mountinfo ABI, queries capacity with
 * statvfs(3), classifies implementation mounts, and returns one coherent
 * caller-owned snapshot. Keeping those operations outside GTK presentation
 * code preserves testability and prevents view refresh logic from acquiring
 * filesystem-policy responsibilities.
 *
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#ifndef SYSTEM_MONITOR_FILESYSTEM_INVENTORY_H
#define SYSTEM_MONITOR_FILESYSTEM_INVENTORY_H

#include "monitor_types.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/statvfs.h>

/** One mounted filesystem and its most recent capacity snapshot. */
typedef struct {
    char source[LSM_PATH_LEN];       /**< Kernel-reported device or remote source. */
    char target[LSM_PATH_LEN];       /**< Decoded mount point. */
    char filesystem[64];             /**< Kernel filesystem type. */
    uint64_t total_bytes;            /**< Total addressable bytes when available. */
    uint64_t free_bytes;             /**< All free bytes, including privileged reserve. */
    uint64_t used_bytes;             /**< Bytes unavailable to all users. */
    uint64_t available_bytes;        /**< Bytes available to an unprivileged user. */
    unsigned used_percent;           /**< Clamped percentage in the inclusive range 0..100. */
    bool capacity_available;         /**< True only when statvfs(3) succeeded. */
    bool normally_visible;           /**< True for ordinary local or network storage. */
} LsmFilesystemInfo;

/**
 * Collect all visible mount records from the current process mount namespace.
 *
 * The result is sorted by mount point and then source for deterministic GUI
 * presentation. Failure to query one mount's capacity does not discard the
 * mount record; @ref LsmFilesystemInfo::capacity_available distinguishes that
 * partial result. The function performs no allocation when @p out_items is
 * NULL and never invokes another executable.
 *
 * @param [out] out_items Receives a heap array owned by the caller, or NULL.
 * @param [out] out_count Receives the number of records in the snapshot.
 * @return true for a complete snapshot, including a valid empty namespace;
 *         false when mountinfo cannot be read or allocation fails.
 * Complexity: O(M log M), where M is the number of mountinfo records.
 * Thread safety: safe for concurrent callers; capacity workers are globally
 * bounded and never retain caller-owned storage. Capacity waits are bounded
 * independently for local and potentially remote mounts; delayed values remain
 * unavailable. Interactive callers still run collection away from presentation.
 */
bool lsm_filesystem_inventory_collect(LsmFilesystemInfo **out_items,
                                      size_t *out_count);

/** Native capacity-reader signature. A reader can remain active after timeout. */
typedef int (*LsmFilesystemCapacityReader)(const char *path,
                                           struct statvfs *information);

/**
 * Collect with an explicitly supplied capacity reader, using the same bounded
 * worker scheduling and publication rules as the native statvfs entry point.
 * @param [out] out_items Receives caller-owned snapshot storage.
 * @param [out] out_count Receives mount record count.
 * @param reader Thread-safe function with process-lifetime validity.
 * @return true when mount enumeration completed; individual timed-out
 *         or failed capacity queries are explicitly unavailable.
 */
bool lsm_filesystem_inventory_collect_with_reader(
    LsmFilesystemInfo **out_items, size_t *out_count,
    LsmFilesystemCapacityReader reader);

/**
 * Release an array returned by lsm_filesystem_inventory_collect().
 *
 * @param [in,out] items Array to release, or NULL.
 */
void lsm_filesystem_inventory_free(LsmFilesystemInfo *items);

#endif

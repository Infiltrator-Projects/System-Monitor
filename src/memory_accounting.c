// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file memory_accounting.c
 * @brief Overflow-safe Linux meminfo parsing and byte accounting.
 *
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#define _POSIX_C_SOURCE 200809L

#include "memory_accounting.h"

#include "common.h"

#include <infiltratr/quantity.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static bool parse_quantity(char *line, char **key, uint64_t *bytes)
{
    if (!line || !key || !bytes) return false;
    char *separator = strchr(line, ':');
    if (!separator) return false;
    *separator = '\0';
    lsm_trim(line);

    uint64_t parsed = 0U;
    if (!infiltratr_parse_binary_quantity_u64(separator + 1, &parsed))
        return false;
    *key = line;
    *bytes = parsed;
    return true;
}

bool lsm_memory_accounting_read(const char *path, LsmMemoryInfo *memory,
                                bool refresh_details)
{
    if (!path || !memory) return false;
    FILE *file = fopen(path, "r");
    if (!file) return false;

    uint64_t available = 0U;
    uint64_t cached = 0U;
    uint64_t reclaimable = 0U;
    uint64_t shared = 0U;
    uint64_t corrupted = 0U;
    uint64_t committed = 0U;
    uint64_t commit_limit = 0U;
    uint64_t nonreclaimable = 0U;
    uint64_t page_tables = 0U;
    bool have_available = false;
    bool have_cached = false;
    bool have_reclaimable = false;
    bool have_shared = false;
    bool have_corrupted = false;
    bool have_committed = false;
    bool have_commit_limit = false;
    bool have_nonreclaimable = false;
    bool have_page_tables = false;

    char line[256];
    while (fgets(line, sizeof(line), file)) {
        char *key = NULL;
        uint64_t bytes = 0U;
        if (!parse_quantity(line, &key, &bytes)) continue;
        if (strcmp(key, "MemAvailable") == 0) {
            available = bytes;
            have_available = true;
        } else if (strcmp(key, "Committed_AS") == 0) {
            committed = bytes;
            have_committed = true;
        } else if (strcmp(key, "CommitLimit") == 0) {
            commit_limit = bytes;
            have_commit_limit = true;
        } else if (refresh_details && strcmp(key, "Cached") == 0) {
            cached = bytes;
            have_cached = true;
        } else if (refresh_details && strcmp(key, "SReclaimable") == 0) {
            reclaimable = bytes;
            have_reclaimable = true;
        } else if (refresh_details && strcmp(key, "Shmem") == 0) {
            shared = bytes;
            have_shared = true;
        } else if (refresh_details && strcmp(key, "SUnreclaim") == 0) {
            nonreclaimable = bytes;
            have_nonreclaimable = true;
        } else if (refresh_details && strcmp(key, "PageTables") == 0) {
            page_tables = bytes;
            have_page_tables = true;
        } else if (refresh_details &&
                   strcmp(key, "HardwareCorrupted") == 0) {
            corrupted = bytes;
            have_corrupted = true;
        }
    }
    /* Reading and closing are independent obligations. A failed read must
     * not retain the descriptor or publish any partially parsed metrics. */
    const bool read_ok = ferror(file) == 0;
    const bool close_ok = fclose(file) == 0;
    const bool complete = read_ok && close_ok;
    if (!complete || !have_available)
        return false;

    /* Compute the cache difference before publishing any fields. Subtract
     * shared memory before adding the remaining components so a representable
     * result is not lost to premature saturation of an intermediate sum. */
    uint64_t cache_bytes = 0U;
    const uint64_t original_reclaimable = reclaimable;
    if (refresh_details && (have_cached || have_reclaimable || have_shared)) {
        if (cached >= shared) cached -= shared;
        else {
            shared -= cached;
            cached = 0U;
            reclaimable = reclaimable >= shared ? reclaimable - shared : 0U;
        }
        if (!lsm_u64_add_checked(cached, reclaimable, &cache_bytes))
            return false;
    }

    memory->available_bytes = available;
    memory->committed_bytes = have_committed ? committed : 0U;
    memory->commit_limit_bytes = have_commit_limit ? commit_limit : 0U;
    if (refresh_details) {
        memory->cached_bytes = cache_bytes;
        memory->kernel_reclaimable_bytes =
            have_reclaimable ? original_reclaimable : 0U;
        memory->kernel_nonreclaimable_bytes =
            have_nonreclaimable ? nonreclaimable : 0U;
        memory->page_tables_bytes = have_page_tables ? page_tables : 0U;
        memory->hardware_corrupted_bytes =
            have_corrupted ? corrupted : 0U;
    }
    return have_available;
}

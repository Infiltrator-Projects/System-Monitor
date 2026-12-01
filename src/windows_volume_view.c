// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file windows_volume_view.c
 * @brief Unique physical-volume projection of a completed native snapshot.
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "windows_volume_view.h"

#include <string.h>

/* Windows volume GUID paths are case insensitive. Fold ASCII only:
 * native volume identities are ASCII, not locale-sensitive display text. */
static unsigned char volume_ascii_fold(unsigned char value)
{
    return value >= 'A' && value <= 'Z'
        ? (unsigned char)(value + ('a' - 'A')) : value;
}

static bool volume_identity_equal(const char *a, const char *b)
{
    while (*a && *b) {
        if (volume_ascii_fold((unsigned char)*a++) !=
            volume_ascii_fold((unsigned char)*b++)) return false;
    }
    return *a == *b;
}

bool lsm_windows_volume_view(const LsmMonitor *monitor,
                             const LsmPartitionInfo **rows,
                             size_t capacity, size_t *out_count)
{
    if (!out_count) return false;
    *out_count = 0U;
    if (!monitor || !rows || capacity == 0U ||
        monitor->disk_count > LSM_MAX_DISKS) return false;
    size_t count = 0U;
    for (size_t disk = 0U; disk < monitor->disk_count; ++disk) {
        const LsmDiskInfo *entry = &monitor->disks[disk];
        if (entry->partition_count > LSM_MAX_PARTITIONS) return false;
        for (size_t index = 0U; index < entry->partition_count; ++index) {
            const LsmPartitionInfo *volume = &entry->partitions[index];
            if (!volume->device[0] ||
                !memchr(volume->device, '\0', sizeof(volume->device)) ||
                !memchr(volume->mount_point, '\0', sizeof(volume->mount_point)) ||
                !memchr(volume->filesystem, '\0', sizeof(volume->filesystem)) ||
                (volume->usage_known && volume->used_bytes > volume->total_bytes))
                return false;
            size_t match = 0U;
            while (match < count &&
                   !volume_identity_equal(rows[match]->device, volume->device))
                ++match;
            if (match < count) {
                const LsmPartitionInfo *prior = rows[match];
                if (prior->usage_known && volume->usage_known &&
                    (prior->total_bytes != volume->total_bytes ||
                     prior->used_bytes != volume->used_bytes))
                    return false;
                if (!prior->usage_known && volume->usage_known)
                    rows[match] = volume;
            } else {
                if (count == capacity) return false;
                rows[count++] = volume;
            }
        }
    }
    *out_count = count;
    return true;
}

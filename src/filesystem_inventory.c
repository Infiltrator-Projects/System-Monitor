// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file filesystem_inventory.c
 * @brief Toolkit-independent mountinfo and statvfs filesystem collector.
 *
 * Mount membership comes from /proc/self/mountinfo because it is namespace
 * aware and preserves the source and filesystem type required by the GUI.
 * Capacity is read independently for each mount so one failed query does not
 * discard other records. Bounded, independent local and remote workers keep
 * a stalled statvfs(3) from withholding the entire inventory.
 *
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "filesystem_inventory.h"

#include "common.h"
#include "mountinfo.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <time.h>

#define FILESYSTEM_INITIAL_CAPACITY 32U
#define FILESYSTEM_LOCAL_WORKERS 16U
#define FILESYSTEM_REMOTE_WORKERS 4U
#define FILESYSTEM_CAPACITY_WAIT_NS 350000000L

/** Growable accumulator used while streaming one mount namespace inventory. */
typedef struct {
    LsmFilesystemInfo *items; /**< Owned filesystem records collected so far. */
    size_t count; /**< Number of populated records in @ref items. */
    size_t capacity; /**< Allocated record capacity. */
    bool allocation_failed; /**< Whether growth failed and collection stopped early. */
} FilesystemCollector;

static bool filesystem_type_is_desktop_storage(const char *type)
{
    static const char *const types[] = {
        "ext2", "ext3", "ext4", "xfs", "btrfs", "f2fs", "jfs", "reiserfs",
        "vfat", "msdos", "exfat", "ntfs", "ntfs3", "fuseblk", "fuse",
        "zfs", "bcachefs", "udf", "iso9660", "nfs", "nfs4", "cifs", "smb3",
        "sshfs", "9p"
    };
    if (!type) return false;
    for (size_t index = 0U; index < LSM_ARRAY_LENGTH(types); index++)
        if (strcmp(type, types[index]) == 0) return true;
    return false;
}

static bool filesystem_default_visible(const LsmMountInfoEntry *entry)
{
    if (!entry) return false;
    if (strcmp(entry->target, "/") == 0) return true;
    if (lsm_string_starts_with(entry->source, "/dev/")) return true;
    return filesystem_type_is_desktop_storage(entry->filesystem);
}

static bool collector_reserve(FilesystemCollector *collector)
{
    if (!collector) return false;
    return lsm_array_reserve((void **)&collector->items,
                             &collector->capacity,
                             sizeof(*collector->items),
                             collector->count + 1U,
                             FILESYSTEM_INITIAL_CAPACITY);
}

static void collect_capacity(LsmFilesystemInfo *item,
                             LsmFilesystemCapacityReader reader)
{
    struct statvfs information;
    if (reader(item->target, &information) != 0) return;

    const uint64_t block_size = information.f_frsize ?
        (uint64_t)information.f_frsize : (uint64_t)information.f_bsize;
    uint64_t total = 0U;
    uint64_t free_all = 0U;
    uint64_t available = 0U;
    if (!lsm_u64_multiply_checked(
            (uint64_t)information.f_blocks, block_size, &total) ||
        !lsm_u64_multiply_checked(
            (uint64_t)information.f_bfree, block_size, &free_all) ||
        !lsm_u64_multiply_checked(
            (uint64_t)information.f_bavail, block_size, &available))
        return;

    item->capacity_available = true;
    item->total_bytes = total;
    item->free_bytes = free_all < total ? free_all : total;
    item->available_bytes = available < total ? available : total;
    item->used_bytes = total >= item->free_bytes
        ? total - item->free_bytes : 0U;
    if (total != 0U) {
        item->used_percent = (unsigned)lsm_percent_u64(
            item->used_bytes, total);
    }
}

/* A worker never holds a caller-owned pointer. Its slot remains occupied
 * until both the kernel query and the collector's ownership have ended. */
typedef struct {
    bool occupied;
    bool waiting;
    bool finished;
    LsmFilesystemInfo item;
    LsmFilesystemCapacityReader reader;
} FilesystemCapacitySlot;

static FilesystemCapacitySlot capacity_slots[
    FILESYSTEM_LOCAL_WORKERS + FILESYSTEM_REMOTE_WORKERS];
static pthread_mutex_t capacity_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t capacity_once = PTHREAD_ONCE_INIT;
static pthread_cond_t capacity_changed;
static pthread_attr_t capacity_attributes;
static bool capacity_ready;

static void initialise_capacity_workers(void)
{
    pthread_condattr_t condition_attributes;
    if (pthread_condattr_init(&condition_attributes) != 0) return;
    const int clock_status = pthread_condattr_setclock(
        &condition_attributes, CLOCK_MONOTONIC);
    const int condition_status = clock_status == 0 ?
        pthread_cond_init(&capacity_changed, &condition_attributes) : clock_status;
    (void)pthread_condattr_destroy(&condition_attributes);
    if (condition_status != 0) return;
    if (pthread_attr_init(&capacity_attributes) != 0) {
        (void)pthread_cond_destroy(&capacity_changed);
        return;
    }
    if (pthread_attr_setdetachstate(&capacity_attributes,
                                    PTHREAD_CREATE_DETACHED) != 0) {
        (void)pthread_attr_destroy(&capacity_attributes);
        (void)pthread_cond_destroy(&capacity_changed);
        return;
    }
    capacity_ready = true;
}

static bool potentially_remote(const LsmFilesystemInfo *item)
{
    static const char *const remote_types[] = {
        "nfs", "nfs4", "cifs", "smb3", "sshfs", "9p", "ceph",
        "afs", "autofs", "davfs", "fuse", "fuseblk"
    };
    if (lsm_string_starts_with(item->filesystem, "fuse.") ||
        lsm_string_starts_with(item->source, "//"))
        return true;
    for (size_t i = 0U; i < LSM_ARRAY_LENGTH(remote_types); i++)
        if (strcmp(item->filesystem, remote_types[i]) == 0) return true;
    return false;
}

static void *capacity_worker(void *argument)
{
    FilesystemCapacitySlot *slot = argument;
    LsmFilesystemInfo result = slot->item;
    collect_capacity(&result, slot->reader);
    (void)pthread_mutex_lock(&capacity_lock);
    if (slot->waiting) {
        slot->item = result;
        slot->finished = true;
    } else {
        memset(slot, 0, sizeof(*slot));
    }
    (void)pthread_cond_broadcast(&capacity_changed);
    (void)pthread_mutex_unlock(&capacity_lock);
    return NULL;
}

/* Called with capacity_lock held. In-flight mount identities are coalesced,
 * including abandoned requests that are still blocked inside the kernel. */
static FilesystemCapacitySlot *schedule_capacity(
    const LsmFilesystemInfo *item, LsmFilesystemCapacityReader reader,
    size_t begin, size_t end)
{
    FilesystemCapacitySlot *free_slot = NULL;
    for (size_t i = begin; i < end; i++) {
        FilesystemCapacitySlot *slot = &capacity_slots[i];
        if (!slot->occupied) {
            if (!free_slot) free_slot = slot;
            continue;
        }
        if (strcmp(slot->item.target, item->target) == 0 &&
            strcmp(slot->item.source, item->source) == 0 &&
            strcmp(slot->item.filesystem, item->filesystem) == 0)
            return NULL;
    }
    if (!free_slot) return NULL;
    free_slot->occupied = true;
    free_slot->waiting = true;
    free_slot->item = *item;
    free_slot->reader = reader;
    pthread_t thread;
    if (pthread_create(&thread, &capacity_attributes,
                       capacity_worker, free_slot) != 0) {
        memset(free_slot, 0, sizeof(*free_slot));
        return NULL;
    }
    return free_slot;
}

static bool before_deadline(const struct timespec *deadline)
{
    struct timespec now;
    return clock_gettime(CLOCK_MONOTONIC, &now) == 0 &&
        (now.tv_sec < deadline->tv_sec ||
         (now.tv_sec == deadline->tv_sec && now.tv_nsec < deadline->tv_nsec));
}

/* Each class has its own deadline and worker quota. No number of timed-out
 * network or userspace mounts can consume the reserved local worker slots. */
static void collect_capacity_group(LsmFilesystemInfo *items, size_t count,
                                   LsmFilesystemCapacityReader reader,
                                   bool remote)
{
    const size_t begin = remote ? FILESYSTEM_LOCAL_WORKERS : 0U;
    const size_t end = remote ? LSM_ARRAY_LENGTH(capacity_slots) :
        FILESYSTEM_LOCAL_WORKERS;
    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0) return;
    deadline.tv_nsec += FILESYSTEM_CAPACITY_WAIT_NS;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    size_t next = 0U;
    while (next < count && before_deadline(&deadline)) {
        FilesystemCapacitySlot *requests[FILESYSTEM_LOCAL_WORKERS] = {0};
        size_t indices[FILESYSTEM_LOCAL_WORKERS] = {0};
        size_t scheduled = 0U;
        (void)pthread_mutex_lock(&capacity_lock);
        while (next < count && scheduled < end - begin) {
            const size_t index = next++;
            if (potentially_remote(&items[index]) != remote) continue;
            FilesystemCapacitySlot *slot =
                schedule_capacity(&items[index], reader, begin, end);
            if (slot) {
                requests[scheduled] = slot;
                indices[scheduled++] = index;
            }
        }
        while (scheduled > 0U) {
            size_t pending = 0U;
            for (size_t i = 0U; i < scheduled; i++) {
                FilesystemCapacitySlot *slot = requests[i];
                if (!slot) continue;
                if (slot->finished) {
                    items[indices[i]] = slot->item;
                    memset(slot, 0, sizeof(*slot));
                    requests[i] = NULL;
                } else {
                    pending++;
                }
            }
            if (pending == 0U ||
                pthread_cond_timedwait(&capacity_changed, &capacity_lock,
                                       &deadline) != 0)
                break;
        }
        for (size_t i = 0U; i < scheduled; i++) {
            FilesystemCapacitySlot *slot = requests[i];
            if (!slot) continue;
            if (slot->finished) {
                items[indices[i]] = slot->item;
                memset(slot, 0, sizeof(*slot));
            } else {
                slot->waiting = false;
            }
        }
        (void)pthread_mutex_unlock(&capacity_lock);
    }
}

static bool append_mount(const LsmMountInfoEntry *entry, void *user_data)
{
    FilesystemCollector *collector = user_data;
    if (!collector_reserve(collector)) {
        collector->allocation_failed = true;
        return false;
    }

    LsmFilesystemInfo *item = &collector->items[collector->count++];
    memset(item, 0, sizeof(*item));
    lsm_copy_string(item->source, sizeof(item->source), entry->source);
    lsm_copy_string(item->target, sizeof(item->target), entry->target);
    lsm_copy_string(item->filesystem, sizeof(item->filesystem), entry->filesystem);
    item->normally_visible = filesystem_default_visible(entry);
    return true;
}

static int compare_filesystems(const void *left_value, const void *right_value)
{
    const LsmFilesystemInfo *left = left_value;
    const LsmFilesystemInfo *right = right_value;
    const int target_order = strcmp(left->target, right->target);
    return target_order != 0 ? target_order : strcmp(left->source, right->source);
}

bool lsm_filesystem_inventory_collect_with_reader(
    LsmFilesystemInfo **out_items, size_t *out_count,
    LsmFilesystemCapacityReader reader)
{
    if (!out_items || !out_count || !reader) return false;
    *out_items = NULL;
    *out_count = 0U;

    FilesystemCollector collector = {0};
    const char *root = getenv("LSM_PROCFS_ROOT");
    if (!root || !*root) root = "/proc";
    char path[LSM_PATH_LEN];
    if (!lsm_join_path(path, sizeof(path), root, "/self/mountinfo"))
        return false;

    size_t visited = 0U;
    const bool read_ok = lsm_mountinfo_visit_file_checked(
        path, append_mount, &collector, &visited);
    (void)visited;
    if (!read_ok || collector.allocation_failed) {
        free(collector.items);
        return false;
    }
    if (collector.count == 0U) {
        free(collector.items);
        return true;
    }

    (void)pthread_once(&capacity_once, initialise_capacity_workers);
    if (capacity_ready) {
        collect_capacity_group(collector.items, collector.count, reader, false);
        collect_capacity_group(collector.items, collector.count, reader, true);
    }
    qsort(collector.items, collector.count, sizeof(*collector.items),
          compare_filesystems);
    *out_items = collector.items;
    *out_count = collector.count;
    return true;
}

bool lsm_filesystem_inventory_collect(LsmFilesystemInfo **out_items,
                                      size_t *out_count)
{
    return lsm_filesystem_inventory_collect_with_reader(
        out_items, out_count, statvfs);
}

void lsm_filesystem_inventory_free(LsmFilesystemInfo *items)
{
    free(items);
}

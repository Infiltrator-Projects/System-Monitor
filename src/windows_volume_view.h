// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file windows_volume_view.h
 * @brief Failure-atomic, unique Windows physical-volume presentation.
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#ifndef SYSTEM_MONITOR_WINDOWS_VOLUME_VIEW_H
#define SYSTEM_MONITOR_WINDOWS_VOLUME_VIEW_H

#include "monitor_types.h"

/** Maximum unique volumes representable by the physical disk snapshot. */
#define LSM_WINDOWS_VOLUME_VIEW_MAX (LSM_MAX_DISKS * LSM_MAX_PARTITIONS)

/**
 * Project the completed native monitor snapshot into unique volume rows.
 *
 * Multiple physical extents may refer to the same volume. A known capacity
 * takes precedence over an unavailable duplicate; contradictory known
 * capacities are rejected. Returned records borrow the completed snapshot.
 * @param [in] monitor Completed native monitor snapshot.
 * @param [out] rows Caller-owned array of borrowed volume pointers.
 * @param [in] capacity Number of pointer slots in the output array.
 * @param [out] out_count Number of unique rows, zero on failure.
 * @return true on a complete, consistent projection, including an empty one.
 */
bool lsm_windows_volume_view(const LsmMonitor *monitor,
                             const LsmPartitionInfo **rows,
                             size_t capacity, size_t *out_count);

#endif

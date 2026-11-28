#pragma once

#include <abi/Snapshot.h>
#include <libsystem/Result.h>

Result session_snapshot_take(SnapshotInfo *out_info);

size_t session_snapshot_list(SnapshotInfo *out_list, size_t max_count);

Result session_snapshot_restore(int id);

Result session_snapshot_destroy(int id);

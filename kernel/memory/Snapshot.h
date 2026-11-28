#pragma once

#include <abi/Memory.h>
#include <libsystem/Common.h>
#include <libsystem/Result.h>
#include <libsystem/Time.h>

struct MemoryObject;
struct Task;

// One page's record within a Snapshot: which virtual address pointed at
// which physical frame at the moment the snapshot was taken, along with
// the page's original protection flags (before COW marking).
struct SnapshotPageEntry
{
    uintptr_t virtual_address;
    uintptr_t physical_address;
    MemoryFlags flags;
};

// Mirrors a Task's MemoryMapping entry at snapshot time so task->memory_mapping
// stays consistent with the restored page tables across alloc/free/restore.
struct SnapshotMappingEntry
{
    MemoryObject *object;
    uintptr_t address;
    size_t size;
};

struct Snapshot
{
    int id;
    TimeStamp taken_at;
    int task_id; // -1 if unbound (e.g., raw address-space self-test)
    void *address_space;
    SnapshotPageEntry *entries; // sorted in ascending virtual_address order
    size_t page_count;
    size_t page_capacity;
    SnapshotMappingEntry *mappings;
    size_t mapping_count;
};

// Marks every currently-writable, present page in address_space's user
// region as copy-on-write and records each present page's
// {virtual_address, physical_address, original_flags} tuple.
//
// Never returns nullptr; an address space with no present user pages yet
// produces a Snapshot with page_count == 0, which is valid.
Snapshot *snapshot_take(void *address_space);

// Task-bound variant of snapshot_take(): ties the snapshot to task->id
// and captures task->memory_mapping metadata alongside user pages.
Snapshot *snapshot_take_task(Task *task);

// Releases this snapshot's reference on every physical frame and
// MemoryObject it recorded and frees the Snapshot itself. Does not touch
// the live address space's mappings.
void snapshot_destroy(Snapshot *snapshot);

// Restores address_space's user memory (and task->memory_mapping if bound
// to a Task) to the state recorded in snapshot. Returns ERR_NO_SUCH_TASK
// if the bound task has exited or been invalidated.
//
// The snapshot is NOT consumed -- call snapshot_destroy() separately when
// it's genuinely no longer wanted.
Result snapshot_restore(Snapshot *snapshot);

// Releases pinned frames and MemoryObjects for any snapshots bound to
// task when task is destroyed, invalidating them safely without freeing
// the Snapshot shell before its owner calls snapshot_destroy().
void snapshot_on_task_destroy(Task *task);

// Marks every currently-writable, present page in address_space's user
// region as copy-on-write (MEMORY_READONLY | MEMORY_COW) and retains an
// extra physical reference. Kept for cow_self_test()'s isolated marking
// coverage; real callers should use snapshot_take() / snapshot_take_task().
size_t memory_mark_address_space_cow(void *address_space);

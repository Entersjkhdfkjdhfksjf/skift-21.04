#include <libsystem/Assert.h>
#include <libsystem/utils/List.h>

#include "archs/Architectures.h"
#include "archs/VirtualMemory.h"

#include "kernel/interrupts/Interupts.h"
#include "kernel/memory/Memory.h"
#include "kernel/memory/MemoryObject.h"
#include "kernel/memory/Physical.h"
#include "kernel/memory/Snapshot.h"
#include "kernel/tasking/Task-Memory.h"
#include "kernel/tasking/Task.h"

// Matches arch_virtual_alloc()'s own user-memory range (see
// archs/x86_32/kernel/VirtualMemory.cpp): page indices 256*1024 to
// 1024*1024, i.e. the upper 3GiB.
//
// The true exclusive end of that range is page index 1024*1024, which as
// an address is exactly 2^32 -- not representable in a 32-bit uintptr_t
// (it silently wraps to 0). Using 0xFFFFFFFF here instead of that
// unrepresentable value still walks the very last page correctly: the
// walker's own bounds check is virtual_address >= end, and the last
// valid page starts at 0xFFFFF000, which is still < 0xFFFFFFFF.
#define USER_MEMORY_START ((uintptr_t)256u * 1024u * ARCH_PAGE_SIZE)
#define USER_MEMORY_END ((uintptr_t)0xFFFFFFFF)

static int _next_snapshot_id = 1;
static List *_snapshots = nullptr;

static List *snapshots_registry()
{
    if (_snapshots == nullptr)
    {
        _snapshots = list_create();
    }

    return _snapshots;
}

static MemoryFlags restore_flags_for(MemoryFlags original_flags)
{
    if (original_flags & MEMORY_READONLY)
    {
        // Genuinely read-only mapping -- preserve as non-COW read-only.
        return original_flags & ~MEMORY_COW;
    }

    // Originally writable -- arm read-only + MEMORY_COW so the next write
    // triggers copy-on-write instead of mutating the snapshot's frame.
    return (original_flags & MEMORY_USER) | MEMORY_READONLY | MEMORY_COW;
}

// Shared by both memory_mark_address_space_cow() and snapshot_take*():
// retains a reference on this physical frame, arms COW protection if the
// page is writable, and returns the page's true original MemoryFlags
// (stripping transient MEMORY_READONLY | MEMORY_COW if already COW-marked).
static MemoryFlags mark_single_page_cow(
    void *address_space,
    uintptr_t virtual_address,
    uintptr_t physical_address,
    MemoryFlags flags)
{
    MemoryFlags original_flags = flags;

    if (flags & MEMORY_COW)
    {
        // Already COW-protected from an earlier snapshot: its underlying
        // logical permission was writable (MEMORY_READONLY was only set by
        // COW). No protection change needed, just another refcount.
        original_flags = flags & ~(MEMORY_READONLY | MEMORY_COW);
    }
    else if (!(flags & MEMORY_READONLY))
    {
        MemoryFlags cow_flags = (flags & MEMORY_USER) | MEMORY_READONLY | MEMORY_COW;
        Result result = arch_virtual_protect(address_space, virtual_address, cow_flags);
        assert(result == SUCCESS);
    }

    physical_page_retain(physical_address);

    return original_flags;
}

static void append_page_entry(
    SnapshotPageEntry **entries,
    size_t *count,
    size_t *capacity,
    SnapshotPageEntry entry)
{
    if (*count == *capacity)
    {
        size_t new_capacity = (*capacity == 0) ? 16 : (*capacity * 2);
        auto new_entries = reinterpret_cast<SnapshotPageEntry *>(
            realloc(*entries, new_capacity * sizeof(SnapshotPageEntry)));
        assert(new_entries != nullptr);

        *entries = new_entries;
        *capacity = new_capacity;
    }

    (*entries)[(*count)++] = entry;
}

/* --- memory_mark_address_space_cow() -------------------------------------- */

struct MarkCowContext
{
    void *address_space;
    size_t pages_marked;
};

static void mark_page_cow_callback(
    void *raw_context,
    uintptr_t virtual_address,
    uintptr_t physical_address,
    MemoryFlags flags)
{
    auto context = reinterpret_cast<MarkCowContext *>(raw_context);

    mark_single_page_cow(context->address_space, virtual_address, physical_address, flags);

    context->pages_marked++;
}

size_t memory_mark_address_space_cow(void *address_space)
{
    ASSERT_INTERRUPTS_RETAINED();

    MarkCowContext context{address_space, 0};

    arch_virtual_for_each_present_page(
        address_space,
        USER_MEMORY_START,
        USER_MEMORY_END,
        mark_page_cow_callback,
        &context);

    return context.pages_marked;
}

/* --- snapshot_take() / snapshot_destroy() --------------------------------- */

static void record_and_mark_page_callback(
    void *raw_context,
    uintptr_t virtual_address,
    uintptr_t physical_address,
    MemoryFlags flags)
{
    auto snapshot = reinterpret_cast<Snapshot *>(raw_context);

    MemoryFlags original_flags = mark_single_page_cow(
        snapshot->address_space,
        virtual_address,
        physical_address,
        flags);

    append_page_entry(
        &snapshot->entries,
        &snapshot->page_count,
        &snapshot->page_capacity,
        SnapshotPageEntry{virtual_address, physical_address, original_flags});
}

static Snapshot *snapshot_take_internal(void *address_space, Task *task)
{
    ASSERT_INTERRUPTS_RETAINED();

    auto snapshot = new Snapshot{};
    snapshot->id = _next_snapshot_id++;
    snapshot->taken_at = arch_get_time();
    snapshot->task_id = task ? task->id : -1;
    snapshot->address_space = address_space;

    arch_virtual_for_each_present_page(
        address_space,
        USER_MEMORY_START,
        USER_MEMORY_END,
        record_and_mark_page_callback,
        snapshot);

    if (task != nullptr && task->memory_mapping != nullptr && task->memory_mapping->count() > 0)
    {
        size_t count = static_cast<size_t>(task->memory_mapping->count());
        snapshot->mappings = reinterpret_cast<SnapshotMappingEntry *>(
            malloc(count * sizeof(SnapshotMappingEntry)));
        assert(snapshot->mappings != nullptr);

        size_t index = 0;
        list_foreach(MemoryMapping, mapping, task->memory_mapping)
        {
            snapshot->mappings[index++] = SnapshotMappingEntry{
                memory_object_ref(mapping->object),
                mapping->address,
                mapping->size,
            };
        }

        snapshot->mapping_count = count;
    }

    list_pushback(snapshots_registry(), snapshot);

    return snapshot;
}

Snapshot *snapshot_take(void *address_space)
{
    return snapshot_take_internal(address_space, nullptr);
}

Snapshot *snapshot_take_task(Task *task)
{
    assert(task != nullptr);
    return snapshot_take_internal(task->address_space, task);
}

static void snapshot_release_resources(Snapshot *snapshot)
{
    for (size_t i = 0; i < snapshot->page_count; i++)
    {
        physical_free(MemoryRange{snapshot->entries[i].physical_address, ARCH_PAGE_SIZE});
    }

    free(snapshot->entries);
    snapshot->entries = nullptr;
    snapshot->page_count = 0;
    snapshot->page_capacity = 0;

    for (size_t i = 0; i < snapshot->mapping_count; i++)
    {
        memory_object_deref(snapshot->mappings[i].object);
    }

    free(snapshot->mappings);
    snapshot->mappings = nullptr;
    snapshot->mapping_count = 0;

    snapshot->address_space = nullptr;
}

void snapshot_destroy(Snapshot *snapshot)
{
    if (snapshot == nullptr)
    {
        return;
    }

    if (_snapshots != nullptr)
    {
        list_remove(_snapshots, snapshot);
    }

    snapshot_release_resources(snapshot);

    delete snapshot;
}

void snapshot_on_task_destroy(Task *task)
{
    ASSERT_INTERRUPTS_RETAINED();

    if (task == nullptr || _snapshots == nullptr)
    {
        return;
    }

    list_foreach(Snapshot, snapshot, _snapshots)
    {
        if (snapshot->task_id == task->id && snapshot->address_space != nullptr)
        {
            snapshot_release_resources(snapshot);
        }
    }
}

/* --- snapshot_restore() --------------------------------------------------- */

struct LivePageArray
{
    SnapshotPageEntry *entries;
    size_t count;
    size_t capacity;
};

static void collect_live_page_callback(
    void *raw_context,
    uintptr_t virtual_address,
    uintptr_t physical_address,
    MemoryFlags flags)
{
    auto live = reinterpret_cast<LivePageArray *>(raw_context);

    append_page_entry(
        &live->entries,
        &live->count,
        &live->capacity,
        SnapshotPageEntry{virtual_address, physical_address, flags});
}

static void destroy_task_mapping_metadata(void *raw_mapping)
{
    auto mapping = reinterpret_cast<MemoryMapping *>(raw_mapping);
    memory_object_deref(mapping->object);
    free(mapping);
}

static void restore_live_page_from_snapshot(void *address_space, const SnapshotPageEntry &snap_entry, const SnapshotPageEntry *live_entry)
{
    MemoryFlags rflags = restore_flags_for(snap_entry.flags);

    if (live_entry != nullptr && live_entry->physical_address == snap_entry.physical_address)
    {
        // Never diverged -- still pointing at the snapshot's own frame.
        // Only the protection needs reasserting; no extra retain here.
        Result result = arch_virtual_protect(address_space, snap_entry.virtual_address, rflags);
        assert(result == SUCCESS);
        return;
    }

    if (live_entry != nullptr)
    {
        // Diverged: release the live mapping's reference on its private copy.
        physical_free(MemoryRange{live_entry->physical_address, ARCH_PAGE_SIZE});
    }

    MemoryRange restored_range{snap_entry.physical_address, ARCH_PAGE_SIZE};
    Result result = arch_virtual_map(address_space, restored_range, snap_entry.virtual_address, rflags);
    assert(result == SUCCESS);

    physical_page_retain(snap_entry.physical_address);
}

Result snapshot_restore(Snapshot *snapshot)
{
    ASSERT_INTERRUPTS_RETAINED();

    if (snapshot == nullptr)
    {
        return ERR_INVALID_ARGUMENT;
    }

    if (snapshot->address_space == nullptr)
    {
        return ERR_NO_SUCH_TASK;
    }

    Task *task = nullptr;
    if (snapshot->task_id >= 0)
    {
        task = task_by_id(snapshot->task_id);
        if (task == nullptr || task->state() == TASK_STATE_CANCELED || task->address_space != snapshot->address_space)
        {
            return ERR_NO_SUCH_TASK;
        }
    }

    void *address_space = snapshot->address_space;

    // Collect the live page set BEFORE mutating anything -- the walker
    // reads the same page tables we mutate below. Both live_pages and
    // snapshot->entries are strictly sorted by virtual_address.
    LivePageArray live_pages{nullptr, 0, 0};

    arch_virtual_for_each_present_page(
        address_space,
        USER_MEMORY_START,
        USER_MEMORY_END,
        collect_live_page_callback,
        &live_pages);

    size_t li = 0;
    size_t si = 0;

    while (li < live_pages.count && si < snapshot->page_count)
    {
        const SnapshotPageEntry &live_entry = live_pages.entries[li];
        const SnapshotPageEntry &snap_entry = snapshot->entries[si];

        if (live_entry.virtual_address < snap_entry.virtual_address)
        {
            // Allocated after the snapshot: drop it.
            arch_virtual_free(address_space, MemoryRange{live_entry.virtual_address, ARCH_PAGE_SIZE});
            physical_free(MemoryRange{live_entry.physical_address, ARCH_PAGE_SIZE});
            li++;
        }
        else if (snap_entry.virtual_address < live_entry.virtual_address)
        {
            // Unmapped since the snapshot: map it back.
            restore_live_page_from_snapshot(address_space, snap_entry, nullptr);
            si++;
        }
        else
        {
            restore_live_page_from_snapshot(address_space, snap_entry, &live_entry);
            li++;
            si++;
        }
    }

    while (li < live_pages.count)
    {
        const SnapshotPageEntry &live_entry = live_pages.entries[li++];
        arch_virtual_free(address_space, MemoryRange{live_entry.virtual_address, ARCH_PAGE_SIZE});
        physical_free(MemoryRange{live_entry.physical_address, ARCH_PAGE_SIZE});
    }

    while (si < snapshot->page_count)
    {
        restore_live_page_from_snapshot(address_space, snapshot->entries[si++], nullptr);
    }

    free(live_pages.entries);

    if (task != nullptr && task->memory_mapping != nullptr)
    {
        list_clear_with_callback(task->memory_mapping, destroy_task_mapping_metadata);

        for (size_t i = 0; i < snapshot->mapping_count; i++)
        {
            auto mapping = __create(MemoryMapping);
            mapping->object = memory_object_ref(snapshot->mappings[i].object);
            mapping->address = snapshot->mappings[i].address;
            mapping->size = snapshot->mappings[i].size;
            list_pushback(task->memory_mapping, mapping);
        }
    }

    return SUCCESS;
}

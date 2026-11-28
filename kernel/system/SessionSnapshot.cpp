#include <libsystem/Assert.h>
#include <libsystem/core/CString.h>
#include <libsystem/utils/List.h>

#include "archs/Architectures.h"

#include "kernel/interrupts/Interupts.h"
#include "kernel/memory/Snapshot.h"
#include "kernel/scheduling/Scheduler.h"
#include "kernel/system/SessionSnapshot.h"
#include "kernel/tasking/Task.h"

struct TaskSnapshotEntry
{
    int task_id;
    Snapshot *memory_snapshot;
    void *user_frame;
    char fpu_registers[512];
};

struct SessionSnapshot
{
    int id;
    TimeStamp taken_at;
    size_t pages_captured;
    TaskSnapshotEntry *tasks;
    size_t task_count;
};

struct TaskArray
{
    Task **items;
    size_t count;
    size_t capacity;
};

static int _next_session_snapshot_id = 1;
static List *_session_snapshots = nullptr;

static List *session_snapshots_registry()
{
    if (_session_snapshots == nullptr)
    {
        _session_snapshots = list_create();
    }

    return _session_snapshots;
}

static Iteration collect_user_task_callback(void *raw_target, Task *task)
{
    if (!task->user ||
        task->state() == TASK_STATE_NONE ||
        task->state() == TASK_STATE_CANCELED)
    {
        return Iteration::CONTINUE;
    }

    auto array = reinterpret_cast<TaskArray *>(raw_target);

    if (array->count == array->capacity)
    {
        size_t new_capacity = (array->capacity == 0) ? 16 : (array->capacity * 2);
        auto new_items = reinterpret_cast<Task **>(
            realloc(array->items, new_capacity * sizeof(Task *)));
        assert(new_items != nullptr);

        array->items = new_items;
        array->capacity = new_capacity;
    }

    array->items[array->count++] = task;
    return Iteration::CONTINUE;
}

static SessionSnapshot *find_session_snapshot_by_id(int id)
{
    list_foreach(SessionSnapshot, session, session_snapshots_registry())
    {
        if (session->id == id)
        {
            return session;
        }
    }

    return nullptr;
}

static bool session_contains_task(const SessionSnapshot *session, int task_id)
{
    for (size_t i = 0; i < session->task_count; i++)
    {
        if (session->tasks[i].task_id == task_id)
        {
            return true;
        }
    }

    return false;
}

Result session_snapshot_take(SnapshotInfo *out_info)
{
    InterruptsRetainer retainer;

    if (scheduler_running() != nullptr)
    {
        arch_save_context(scheduler_running());
    }

    TaskArray user_tasks{nullptr, 0, 0};
    task_iterate(&user_tasks, collect_user_task_callback);

    auto session = new SessionSnapshot{};
    session->id = _next_session_snapshot_id++;
    session->taken_at = arch_get_time();
    session->task_count = user_tasks.count;

    if (user_tasks.count > 0)
    {
        session->tasks = reinterpret_cast<TaskSnapshotEntry *>(
            calloc(user_tasks.count, sizeof(TaskSnapshotEntry)));
        assert(session->tasks != nullptr);
    }

    size_t frame_size = arch_user_context_size();

    for (size_t i = 0; i < user_tasks.count; i++)
    {
        Task *task = user_tasks.items[i];
        TaskSnapshotEntry &entry = session->tasks[i];

        entry.task_id = task->id;
        entry.memory_snapshot = snapshot_take_task(task);
        entry.user_frame = malloc(frame_size);
        assert(entry.user_frame != nullptr);

        arch_capture_user_context(task, entry.user_frame, task == scheduler_running());
        memcpy(entry.fpu_registers, task->fpu_registers, sizeof(entry.fpu_registers));

        session->pages_captured += entry.memory_snapshot->page_count;
    }

    free(user_tasks.items);

    list_pushback(session_snapshots_registry(), session);

    if (out_info != nullptr)
    {
        out_info->id = session->id;
        out_info->taken_at = session->taken_at;
        out_info->pages_captured = session->pages_captured;
        out_info->tasks_captured = session->task_count;
    }

    return SUCCESS;
}

size_t session_snapshot_list(SnapshotInfo *out_list, size_t max_count)
{
    InterruptsRetainer retainer;

    List *registry = session_snapshots_registry();
    size_t index = 0;

    list_foreach(SessionSnapshot, session, registry)
    {
        if (out_list != nullptr && index < max_count)
        {
            out_list[index] = SnapshotInfo{
                session->id,
                session->taken_at,
                session->pages_captured,
                session->task_count,
            };
        }

        index++;
    }

    return index;
}

Result session_snapshot_restore(int id)
{
    InterruptsRetainer retainer;

    SessionSnapshot *session = find_session_snapshot_by_id(id);
    if (session == nullptr)
    {
        return ERR_INVALID_ARGUMENT;
    }

    // Cancel any user tasks spawned after this snapshot was taken.
    TaskArray live_user_tasks{nullptr, 0, 0};
    task_iterate(&live_user_tasks, collect_user_task_callback);

    for (size_t i = 0; i < live_user_tasks.count; i++)
    {
        Task *task = live_user_tasks.items[i];
        if (task != scheduler_running() && !session_contains_task(session, task->id))
        {
            task->cancel(PROCESS_SUCCESS);
        }
    }

    free(live_user_tasks.items);

    // Restore memory and user context for every still-alive task in the snapshot.
    for (size_t i = 0; i < session->task_count; i++)
    {
        TaskSnapshotEntry &entry = session->tasks[i];
        Task *task = task_by_id(entry.task_id);

        if (task == nullptr || task->state() == TASK_STATE_CANCELED)
        {
            continue;
        }

        if (snapshot_restore(entry.memory_snapshot) == SUCCESS)
        {
            task_request_user_restore(task, entry.user_frame, entry.fpu_registers);
        }
    }

    return SUCCESS;
}

Result session_snapshot_destroy(int id)
{
    InterruptsRetainer retainer;

    SessionSnapshot *session = find_session_snapshot_by_id(id);
    if (session == nullptr)
    {
        return ERR_INVALID_ARGUMENT;
    }

    list_remove(session_snapshots_registry(), session);

    for (size_t i = 0; i < session->task_count; i++)
    {
        snapshot_destroy(session->tasks[i].memory_snapshot);
        free(session->tasks[i].user_frame);
    }

    free(session->tasks);
    delete session;

    return SUCCESS;
}

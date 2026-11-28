#pragma once

#include <libsystem/Common.h>
#include <libsystem/Time.h>

struct SnapshotInfo
{
    int id;
    TimeStamp taken_at;
    size_t pages_captured;
    size_t tasks_captured;
};

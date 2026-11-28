#pragma once

#include <abi/Snapshot.h>
#include <libsystem/eventloop/Timer.h>
#include <libutils/Vector.h>
#include <libwidget/Button.h>
#include <libwidget/Label.h>
#include <libwidget/Panel.h>
#include <libwidget/Window.h>

namespace panel
{

class DateAndTimeWindow : public Window
{
private:
    OwnPtr<Timer> _clock_timer;

    Label *_time_label = nullptr;
    Label *_date_label = nullptr;
    Panel *_snapshot_list = nullptr;

    Vector<SnapshotInfo> _snapshots{};

public:
    DateAndTimeWindow();

private:
    void build_snapshot_section(Widget *parent);

    void refresh_snapshot_list();

    void rebuild_snapshot_list();

    void update_window_bound();
};

} // namespace panel

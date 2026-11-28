#include <abi/Syscalls.h>
#include <libwidget/Container.h>
#include <libwidget/Panel.h>
#include <libwidget/Screen.h>
#include <libwidget/Separator.h>

#include "panel/windows/DateAndTimeWindow.h"
#include "panel/windows/PanelWindow.h"

namespace panel
{

DateAndTimeWindow::DateAndTimeWindow()
    : Window(WINDOW_ALWAYS_FOCUSED | WINDOW_AUTO_CLOSE | WINDOW_ACRYLIC)
{
    title("Date And Time");
    type(WINDOW_TYPE_POPOVER);
    opacity(0.85);

    on(Event::DISPLAY_SIZE_CHANGED, [this](auto) {
        update_window_bound();
    });

    on(Event::GOT_FOCUS, [this](auto) {
        refresh_snapshot_list();
    });

    root()->layout(VFLOW(8));
    root()->insets(Insetsi(12));

    /* --- Clock ------------------------------------------------------------- */

    _time_label = new Label(root(), "", Anchor::CENTER);
    _date_label = new Label(root(), "", Anchor::CENTER);

    _clock_timer = own<Timer>(1000, [this]() {
        TimeStamp timestamp = timestamp_now();
        DateTime datetime = timestamp_to_datetime(timestamp);

        char time_buffer[16];
        snprintf(time_buffer, sizeof(time_buffer), "%02d:%02d:%02d", datetime.hour, datetime.minute, datetime.second);
        _time_label->text(time_buffer);

        char date_buffer[32];
        snprintf(date_buffer, sizeof(date_buffer), "%04d-%02d-%02d", datetime.year, datetime.month, datetime.day);
        _date_label->text(date_buffer);
    });

    _clock_timer->start();
    _clock_timer->trigger(); // show the correct time immediately, not one second late

    new Separator(root());

    /* --- Snapshots ("Time Travel") ------------------------------------------ */

    build_snapshot_section(root());
    refresh_snapshot_list();

    update_window_bound();
}

void DateAndTimeWindow::update_window_bound()
{
    bound(Rect{320, root()->compute_size().y()}.centered_within(Screen::bound()).with_y(PanelWindow::HEIGHT));
}

void DateAndTimeWindow::build_snapshot_section(Widget *parent)
{
    new Label(parent, "Time Travel");

    auto take_snapshot_button = new Button(parent, Button::OUTLINE, "Take Snapshot");
    take_snapshot_button->on(Event::ACTION, [this](auto) {
        SnapshotInfo info{};
        if (hj_snapshot_take(&info) == SUCCESS)
        {
            refresh_snapshot_list();
        }
    });

    _snapshot_list = new Panel(parent);
    _snapshot_list->layout(VFLOW(4));
    _snapshot_list->insets(Insetsi(8));
}

void DateAndTimeWindow::refresh_snapshot_list()
{
    _snapshots.clear();

    size_t count = 0;
    if (hj_snapshot_list(nullptr, 0, &count) == SUCCESS && count > 0)
    {
        auto buffer = new SnapshotInfo[count];
        size_t actual_count = 0;

        if (hj_snapshot_list(buffer, count, &actual_count) == SUCCESS)
        {
            size_t limit = actual_count < count ? actual_count : count;
            for (size_t i = 0; i < limit; i++)
            {
                _snapshots.push_back(buffer[i]);
            }
        }

        delete[] buffer;
    }

    rebuild_snapshot_list();
}

void DateAndTimeWindow::rebuild_snapshot_list()
{
    if (_snapshot_list == nullptr)
    {
        return;
    }

    _snapshot_list->clear_children();

    if (_snapshots.count() == 0)
    {
        new Label(_snapshot_list, "No snapshots yet.", Anchor::CENTER);
    }
    else
    {
        for (size_t i = 0; i < _snapshots.count(); i++)
        {
            auto &snapshot = _snapshots[i];

            auto row = new Container(_snapshot_list);
            row->layout(HFLOW(4));

            DateTime taken_at = timestamp_to_datetime(snapshot.taken_at);
            char label_buffer[48];
            snprintf(
                label_buffer,
                sizeof(label_buffer),
                "#%d %02d:%02d:%02d (%u p)",
                snapshot.id,
                taken_at.hour,
                taken_at.minute,
                taken_at.second,
                static_cast<unsigned int>(snapshot.pages_captured));

            auto label = new Label(row, label_buffer);
            label->flags(Widget::FILL);

            auto restore_button = new Button(row, Button::TEXT, "Restore");
            restore_button->on(Event::ACTION, [this, id = snapshot.id](auto) {
                if (hj_snapshot_restore(id) == SUCCESS)
                {
                    refresh_snapshot_list();
                }
            });

            auto delete_button = new Button(row, Button::TEXT, "Delete");
            delete_button->on(Event::ACTION, [this, id = snapshot.id](auto) {
                if (hj_snapshot_destroy(id) == SUCCESS)
                {
                    refresh_snapshot_list();
                }
            });
        }
    }

    _snapshot_list->should_relayout();
    update_window_bound();
}

} // namespace panel

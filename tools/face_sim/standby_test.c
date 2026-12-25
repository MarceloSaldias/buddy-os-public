// Host checks for the battery-only work timeout and the panel-off wake policy.
#include <assert.h>
#include <stdio.h>
#include "buddy_standby.h"

int main(void)
{
    assert(PEBBLE_WORK_DIM_S == 60.0f);
    assert(!buddy_work_off_due(true, true, true, false, 179.9f));
    assert(buddy_work_off_due(true, true, true, false, 180.0f));
    assert(!buddy_work_off_due(true, false, true, false, 300.0f)); // USB
    assert(!buddy_work_off_due(false, true, true, false, 300.0f)); // question
    assert(!buddy_work_off_due(true, true, true, true, 300.0f)); // finger down
    assert(!buddy_work_off_due(true, true, false, false, 300.0f)); // awake
    uint16_t seen = 2;
    assert(!buddy_work_wakes_panel(&seen, true, 2, 0, false));
    assert(!buddy_work_wakes_panel(&seen, false, 0, 0, false));
    assert(!buddy_work_wakes_panel(&seen, true, 2, 0, false));
    assert(buddy_work_wakes_panel(&seen, true, 2, 1, false)); // question
    assert(buddy_work_wakes_panel(&seen, true, 2, 0, true)); // notify
    assert(buddy_work_wakes_panel(&seen, true, 3, 0, false)); // new run
    assert(buddy_work_wakes_panel(&seen, true, 1, 0, true)); // done
    assert(!buddy_work_wakes_panel(&seen, true, 0, 0, false));
    assert(buddy_work_wakes_panel(&seen, true, 1, 0, false));
    puts("standby: OK");
}

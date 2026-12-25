#pragma once
#include <stdbool.h>
#include "coach_types.h"   // cut from main/ui/buddy_ui_pebble.h by run.sh
void buddy_ui_pebble_set_coach(buddy_pebble_coach_cb_t cb);
void buddy_ui_pebble_wake(bool greet);

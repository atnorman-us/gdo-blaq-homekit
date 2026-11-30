// Copyright 2023 Brandon Matthews <thenewwazoo@optimaltour.us>
// All rights reserved. GPLv3 License

void homekit_task_entry(void* ctx);

void notify_homekit_obstruction(gdo_obstruction_state_t obstructed);
void notify_homekit_current_lock(gdo_lock_state_t lock);
void notify_homekit_motion(gdo_motion_state_t motion);
void notify_homekit_learn(gdo_learn_state_t learn);

// Watchdog reconciliation variants: skip reverting during the brief grace
// period right after a user write from HomeKit, then revert if the opener
// never confirmed the change.
void homekit_reconcile_light(gdo_light_state_t light);
void homekit_reconcile_lock(gdo_lock_state_t lock);
void homekit_reconcile_learn(gdo_learn_state_t learn);
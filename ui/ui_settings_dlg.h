#ifndef OCTANS_UI_SETTINGS_DLG_H
#define OCTANS_UI_SETTINGS_DLG_H

#include "ui_internal.h"

namespace octans_ui {

/* Show the native borderless Settings window (General toggles + Interface Language).
 * Returns true if the caller menu and flyout panel should also dismiss (e.g. switching
 * from taskbar capsule back to tray-only mode so no stale window remains on another screen). */
bool ShowSettingsDialog(HWND owner);

/* Monitor captured when the user opens a ticket, or null if none is pending. */
HMONITOR ConsumePendingFeedbackMonitor();

} /* namespace octans_ui */

#endif /* OCTANS_UI_SETTINGS_DLG_H */

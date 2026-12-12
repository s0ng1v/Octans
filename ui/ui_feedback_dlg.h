#ifndef OCTANS_UI_FEEDBACK_DLG_H
#define OCTANS_UI_FEEDBACK_DLG_H

#include "ui_internal.h"

namespace octans_ui {

/* Opens the non-modal feedback form on the given monitor (nullptr = cursor monitor).
 * The caller remains responsive while it is open; repeated calls focus the live window. */
void ShowFeedbackWindow(HMONITOR hint_monitor);

/* Backend worker result routed through the UI thread by ui_api.cpp. */
void FeedbackOnDiagnosticsReady(int status, const char *utf8_report, size_t len);

/* Destroy resources if the user quits the app while the feedback window is open. */
void FeedbackShutdown();

/* Demo/debug builds: show the direct route and write payloads to %TEMP%\Octans. */
void FeedbackSetDryRun(bool enabled);

/* Live system theme update forwarded by ui_api.cpp (host WM_APP_THEME_CHANGED). */
void FeedbackOnThemeChanged(bool dark);

} /* namespace octans_ui */

#endif

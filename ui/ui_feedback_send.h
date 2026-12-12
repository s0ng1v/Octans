#ifndef OCTANS_UI_FEEDBACK_SEND_H
#define OCTANS_UI_FEEDBACK_SEND_H

#include "ui_internal.h"

namespace octans_ui {

/* Feedback window -> sender worker result message. LPARAM is FbSendResult*. */
static constexpr UINT WM_FB_SEND_DONE = WM_APP + 41;

enum FbSendStatus : int {
    FB_SEND_OK = 0,
    FB_SEND_NET,
    FB_SEND_RATE,
    FB_SEND_OFF,
    FB_SEND_CRED,
    FB_SEND_BROWSER,
    FB_SEND_TEXT_TOO_LONG,
    FB_SEND_CLIPBOARD,
    FB_SEND_GITHUB_URL
};

struct FbForm {
    int kind;   /* 0 adaptation, 1 bug, 2 suggestion */
    int conn;   /* 1 2.4G, 2 Bluetooth, 3 Wired, 0 unset */
    bool official_battery_visible = false;
    wchar_t brand[48] = {};
    wchar_t model[64] = {};
    wchar_t title[81] = {};
    wchar_t desc[1001] = {};
    wchar_t contact[64] = {};
};

struct FbSendResult {
    int status;
    char ticket[16];
};

/* True when the compiled build has a webhook credential (or demo dry-run is on). */
bool FeedbackDirectAvailable();

/* Demo/debug hook: show the direct route and write payloads under %TEMP%\Octans. */
void FeedbackSetDryRun(bool enabled);

void FeedbackBuildTicket(char out[16]);
bool FeedbackRateLimitedNow();
void FeedbackNoteAttemptNow();

/* Copies the form and report into a worker-owned job and starts sending. */
bool FeedbackStartSend(HWND hwnd, const FbForm &form, const char *report, size_t report_len);

/* Status receives 0 on success, -1 on build failure, or -2 on URL length overflow. */
bool FeedbackBuildGithubUrl(const FbForm &form, char *url, size_t cap, int *status);
bool FeedbackOpenGithub(const char *url);
bool FeedbackCopyUtf8(HWND hwnd, const char *utf8);
bool FeedbackCopyText(HWND hwnd, const wchar_t *text);

} /* namespace octans_ui */

#endif /* OCTANS_UI_FEEDBACK_SEND_H */

#include "ui_feedback_send.h"
#include "ui_updater.h"
#include "octans_version.h"
#include "octans_fb_fmt.h"
#include "octans_fb_hmac_win.h"

#include <shellapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#if defined(__has_include)
#  if __has_include("octans_fb_blob.h")
#    include "octans_fb_blob.h"
#  endif
#endif

#ifndef OCTANS_FB_BLOB_GENERATED
static const unsigned char kFbBlob[] = { 0 };
static const unsigned int kFbBlobLen = 0;
static const unsigned char kFbBlobKey = 0;
#endif

namespace octans_ui {

static bool g_dry_run = false;
static bool g_remote_off = false;
static bool g_cred_tried = false;
static char g_token[512] = {};
static char g_secret[256] = {};

static void EnsureCredentials() {
    if (g_cred_tried) return;
    g_cred_tried = true;
    g_token[0] = '\0';
    g_secret[0] = '\0';
    if (kFbBlobLen == 0 || kFbBlobLen >= 700u) return;

    char raw[700];
    for (unsigned int i = 0; i < kFbBlobLen; ++i) {
        unsigned char b = kFbBlob[i];
        b = (unsigned char)(((b >> 3) | (b << 5)) & 0xFFu);
        raw[i] = (char)(b ^ kFbBlobKey);
    }
    raw[kFbBlobLen] = '\0';
    char *bar = strchr(raw, '|');
    if (!bar) return;
    *bar = '\0';
    strncpy(g_token, raw, sizeof(g_token) - 1);
    g_token[sizeof(g_token) - 1] = '\0';
    strncpy(g_secret, bar + 1, sizeof(g_secret) - 1);
    g_secret[sizeof(g_secret) - 1] = '\0';
}

bool FeedbackDirectAvailable() {
    EnsureCredentials();
    if (g_remote_off) return false;
    if (g_dry_run) return true;
    return g_token[0] != '\0';
}

void FeedbackSetDryRun(bool enabled) {
    g_dry_run = enabled;
}

static void GetFeedbackIni(wchar_t out[MAX_PATH]) {
    wchar_t appdata[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
    if (n > 0 && n < MAX_PATH - 32) {
        _snwprintf(out, MAX_PATH - 1, L"%ls\\Octans\\config.ini", appdata);
        out[MAX_PATH - 1] = L'\0';
    } else {
        wcscpy(out, L"octans.ini");
    }
}

static uint32_t TodayKey() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    return (uint32_t)st.wYear * 10000u + (uint32_t)st.wMonth * 100u + (uint32_t)st.wDay;
}

void FeedbackBuildTicket(char out[16]) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    uint8_t rnd[4] = { 0, 0, 0, 0 };
    bool ok = false;

    HMODULE bc = LoadLibraryW(L"bcrypt.dll");
    if (bc) {
        typedef LONG (WINAPI *gen_random_fn)(void *, unsigned char *, unsigned long, unsigned long);
        gen_random_fn fn = (gen_random_fn)GetProcAddress(bc, "BCryptGenRandom");
        if (fn && fn(NULL, rnd, 4, 0x00000002ul) >= 0) ok = true;
        FreeLibrary(bc);
    }
    if (!ok) {
        LARGE_INTEGER qpc = {};
        QueryPerformanceCounter(&qpc);
        uint64_t v = (uint64_t)qpc.QuadPart ^ ((uint64_t)GetTickCount64() << 17) ^
                     ((uint64_t)GetCurrentProcessId() << 7);
        rnd[0] = (uint8_t)(v >> 24);
        rnd[1] = (uint8_t)(v >> 16);
        rnd[2] = (uint8_t)(v >> 8);
        rnd[3] = (uint8_t)v;
    }
    fb_ticket_format(st.wYear, st.wMonth, st.wDay, rnd, out);
}

bool FeedbackRateLimitedNow() {
    wchar_t ini[MAX_PATH] = {};
    GetFeedbackIni(ini);
    wchar_t buf[32] = {};
    GetPrivateProfileStringW(L"Feedback", L"Last", L"0", buf, 32, ini);
    uint64_t last = _wcstoui64(buf, NULL, 10);
    GetPrivateProfileStringW(L"Feedback", L"Day", L"0", buf, 32, ini);
    uint32_t day = (uint32_t)_wtoi(buf);
    int count = GetPrivateProfileIntW(L"Feedback", L"Count", 0, ini);
    return fb_rate_limited(last, count, day, TodayKey(), GetCurrentUnixTimeSec()) != 0;
}

void FeedbackNoteAttemptNow() {
    wchar_t ini[MAX_PATH] = {};
    GetFeedbackIni(ini);
    uint32_t today = TodayKey();
    wchar_t buf[32] = {};
    GetPrivateProfileStringW(L"Feedback", L"Day", L"0", buf, 32, ini);
    uint32_t day = (uint32_t)_wtoi(buf);
    int count = GetPrivateProfileIntW(L"Feedback", L"Count", 0, ini);
    if (day != today) count = 0;
    if (count < 0) count = 0;
    ++count;

    wchar_t num[32] = {};
    _snwprintf(num, 31, L"%llu", (unsigned long long)GetCurrentUnixTimeSec());
    num[31] = L'\0';
    WritePrivateProfileStringW(L"Feedback", L"Last", num, ini);
    _snwprintf(num, 31, L"%u", today);
    num[31] = L'\0';
    WritePrivateProfileStringW(L"Feedback", L"Day", num, ini);
    _snwprintf(num, 31, L"%d", count);
    num[31] = L'\0';
    WritePrivateProfileStringW(L"Feedback", L"Count", num, ini);
}

static bool FeishuSign(uint64_t timestamp, char out[64]) {
    EnsureCredentials();
    if (!g_secret[0]) return false;
    char ts[24];
    snprintf(ts, sizeof(ts), "%llu", (unsigned long long)timestamp);
    char key[320];
    int kn = snprintf(key, sizeof(key), "%s\n%s", ts, g_secret);
    if (kn <= 0 || (size_t)kn >= sizeof(key)) return false;

    unsigned char mac[32] = {};
    if (!octans_hmac_sha256(key, (size_t)kn, (const unsigned char *)"", 0, mac)) return false;
    fb_base64_encode(mac, sizeof(mac), out, 64);
    return out[0] != '\0';
}

static void WideToUtf8(const wchar_t *in, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!in || !in[0]) return;
    WideCharToMultiByte(CP_UTF8, 0, in, -1, out, (int)cap, NULL, NULL);
    out[cap - 1] = '\0';
}

static void OsShortUtf8(char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    unsigned long major = 0, minor = 0, build = 0;
    HMODULE mod = LoadLibraryW(L"ntdll.dll");
    if (mod) {
        typedef LONG (WINAPI *rtl_get_version_fn)(void *);
        rtl_get_version_fn fn = (rtl_get_version_fn)GetProcAddress(mod, "RtlGetVersion");
        struct { ULONG size; ULONG major; ULONG minor; ULONG build; ULONG platform; wchar_t csd[128]; } info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        if (fn && fn(&info) == 0) {
            major = info.major; minor = info.minor; build = info.build;
        }
        FreeLibrary(mod);
    }
    (void)major;
    (void)minor;
    snprintf(out, cap, "Windows %s %lu",
             build >= 22000ul ? "11" : "10", build);
    out[cap - 1] = '\0';
}

static void ExtractRecognized(const char *report, char *out, size_t cap) {
    if (!out || cap == 0) return;
    strncpy(out, "\xE6\x9C\xAA\xE8\xAF\x86\xE5\x88\xAB", cap - 1); /* 未识别 */
    out[cap - 1] = '\0';
    const char *sec = report ? strstr(report, "[recognized]\n") : NULL;
    if (!sec) return;
    const char *line = sec + strlen("[recognized]\n");
    if (line[0] != '#') return;
    const char *line_end = strchr(line, '\n');
    if (!line_end) line_end = line + strlen(line);
    const char *name = strstr(line, "name=\"");
    if (!name || name > line_end) return;
    name += 6;
    const char *name_end = strchr(name, '"');
    if (!name_end || name_end > line_end) return;
    char display[160] = {};
    size_t nlen = (size_t)(name_end - name);
    if (nlen >= sizeof(display)) nlen = sizeof(display) - 1;
    memcpy(display, name, nlen);
    display[nlen] = '\0';

    const char *batt = strstr(line, " batt=");
    int pct = -1;
    if (batt && batt < line_end) pct = atoi(batt + 6);
    if (pct >= 0) snprintf(out, cap, "%s %d%%", display, pct);
    else snprintf(out, cap, "%s", display);
    out[cap - 1] = '\0';
}

struct JsonWriter {
    char *buf;
    size_t cap;
    size_t len;
};

static void JwPut(JsonWriter &w, const char *s, size_t n) {
    if (!s) return;
    if (!w.buf || w.cap == 0) return;
    if (w.len + n >= w.cap) n = (w.len < w.cap) ? (w.cap - 1u - w.len) : 0;
    if (n > 0 && s) {
        memcpy(w.buf + w.len, s, n);
        w.len += n;
    }
    w.buf[w.len] = '\0';
}

static void JwStr(JsonWriter &w, const char *s) {
    if (!s) return;
    static const char kHex[] = "0123456789abcdef";
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            char t[2] = { '\\', (char)c };
            JwPut(w, t, 2);
        } else if (c == '\n') {
            JwPut(w, "\\n", 2);
        } else if (c == '\r') {
            JwPut(w, "\\r", 2);
        } else if (c == '\t') {
            JwPut(w, "\\t", 2);
        } else if (c < 0x20u) {
            char t[6] = { '\\', 'u', '0', '0', kHex[(c >> 4) & 15], kHex[c & 15] };
            JwPut(w, t, 6);
        } else {
            JwPut(w, (const char *)&c, 1);
        }
    }
}

static int BuildPostBody(char *out, size_t cap, const char *timestamp, const char *sign,
                         const char *title, const char *text) {
    JsonWriter w = { out, cap, 0 };
    if (!out || cap == 0) return -1;
    out[0] = '\0';
    JwPut(w, "{\"timestamp\":\"", strlen("{\"timestamp\":\""));
    JwStr(w, timestamp);
    JwPut(w, "\",\"sign\":\"", strlen("\",\"sign\":\""));
    JwStr(w, sign);
    JwPut(w, "\",\"msg_type\":\"post\",\"content\":{\"post\":{\"zh_cn\":{\"title\":\"",
          strlen("\",\"msg_type\":\"post\",\"content\":{\"post\":{\"zh_cn\":{\"title\":\""));
    JwStr(w, title);
    JwPut(w, "\",\"content\":[[{\"tag\":\"text\",\"text\":\"",
          strlen("\",\"content\":[[{\"tag\":\"text\",\"text\":\""));
    JwStr(w, text);
    JwPut(w, "\"}]]}}}}", strlen("\"}]]}}}}"));
    return (int)w.len;
}

static int BuildTextBody(char *out, size_t cap, const char *timestamp, const char *sign,
                         const char *text) {
    JsonWriter w = { out, cap, 0 };
    if (!out || cap == 0) return -1;
    out[0] = '\0';
    JwPut(w, "{\"timestamp\":\"", strlen("{\"timestamp\":\""));
    JwStr(w, timestamp);
    JwPut(w, "\",\"sign\":\"", strlen("\",\"sign\":\""));
    JwStr(w, sign);
    JwPut(w, "\",\"msg_type\":\"text\",\"content\":{\"text\":\"",
          strlen("\",\"msg_type\":\"text\",\"content\":{\"text\":\""));
    JwStr(w, text);
    JwPut(w, "\"}}", strlen("\"}}"));
    return (int)w.len;
}

static int ClassifyResponse(int http_status, const char *resp) {
    if (http_status <= 0) return FB_SEND_NET;
    if (http_status == 429) return FB_SEND_RATE;
    if (http_status < 200 || http_status >= 300) {
        if (http_status == 400 || http_status == 401 || http_status == 403) return FB_SEND_CRED;
        return FB_SEND_NET;
    }
    const char *code = strstr(resp ? resp : "", "\"code\"");
    if (code) {
        const char *colon = strchr(code, ':');
        if (colon) {
            int v = atoi(colon + 1);
            if (v == 0) return FB_SEND_OK;
            if (v == 11232) return FB_SEND_RATE;
            return FB_SEND_CRED;
        }
    }
    const char *legacy = strstr(resp ? resp : "", "\"StatusCode\"");
    if (legacy) {
        const char *colon = strchr(legacy, ':');
        if (colon) {
            int v = atoi(colon + 1);
            if (v == 0) return FB_SEND_OK;
            if (v == 11232) return FB_SEND_RATE;
            return FB_SEND_CRED;
        }
    }
    return FB_SEND_NET;
}

static int PostFeishu(const char *body, size_t len) {
    EnsureCredentials();
    if (!g_token[0]) return FB_SEND_OFF;
    wchar_t url[640] = {};
    _snwprintf(url, 639, L"https://open.feishu.cn/open-apis/bot/v2/hook/%hs", g_token);
    url[639] = L'\0';
    char resp[4096] = {};
    size_t rlen = 0;
    int http = HttpPostJsonSync(url, body, len, resp, sizeof(resp), &rlen);
    return ClassifyResponse(http, resp);
}

static bool JsonIntAfter(const char *json, const char *key, int *out) {
    if (!json || !key || !out) return false;
    const char *p = strstr(json, key);
    if (!p) return false;
    p = strchr(p, ':');
    if (!p) return false;
    ++p;
    while (*p == ' ' || *p == '\t') ++p;
    *out = atoi(p);
    return true;
}

static bool JsonStringAfter(const char *json, const char *key, char *out, size_t cap) {
    if (!json || !key || !out || cap == 0) return false;
    out[0] = '\0';
    const char *p = strstr(json, key);
    if (!p) return false;
    p = strchr(p, ':');
    if (!p) return false;
    p = strchr(p, '"');
    if (!p) return false;
    ++p;
    const char *end = strchr(p, '"');
    if (!end) return false;
    size_t n = (size_t)(end - p);
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = '\0';
    return true;
}

static bool RefreshRemoteCredentials() {
    static const wchar_t *kUrls[2] = {
        L"https://raw.atomgit.com/gcw_dkdsv0bD/Octans/raw/main/latest.json",
        L"https://raw.githubusercontent.com/s0ng1v/Octans/main/latest.json"
    };
    char *json = (char *)HeapAlloc(GetProcessHeap(), 0, 32768);
    if (!json) return false;
    bool updated = false;
    for (int i = 0; i < 2 && !updated; ++i) {
        size_t len = 0;
        if (!UpdaterHttpGetToBuffer(kUrls[i], json, 32768, &len) || len < 4) continue;
        int off = 0;
        if (JsonIntAfter(json, "\"fb_off\"", &off) && off == 1) {
            g_remote_off = true;
            break;
        }
        char b64[1024] = {};
        if (!JsonStringAfter(json, "\"fb\"", b64, sizeof(b64))) continue;
        unsigned char raw[600] = {};
        int n = fb_base64_decode(b64, strlen(b64), raw, sizeof(raw) - 1);
        if (n <= 0) continue;
        raw[n] = 0;
        char *bar = strchr((char *)raw, '|');
        if (!bar) continue;
        *bar = 0;
        if (!raw[0] || !bar[1]) continue;
        strncpy(g_token, (char *)raw, sizeof(g_token) - 1);
        g_token[sizeof(g_token) - 1] = '\0';
        strncpy(g_secret, bar + 1, sizeof(g_secret) - 1);
        g_secret[sizeof(g_secret) - 1] = '\0';
        updated = true;
    }
    HeapFree(GetProcessHeap(), 0, json);
    return updated;
}

static void DryRunWrite(int index, const char *body, size_t len) {
    wchar_t temp[MAX_PATH] = {};
    DWORD n = GetTempPathW(MAX_PATH, temp);
    if (n == 0 || n >= MAX_PATH) return;
    wchar_t dir[MAX_PATH] = {};
    _snwprintf(dir, MAX_PATH - 1, L"%lsOctans", temp);
    dir[MAX_PATH - 1] = L'\0';
    CreateDirectoryW(dir, nullptr);
    wchar_t path[MAX_PATH] = {};
    _snwprintf(path, MAX_PATH - 1, L"%ls\\fb-dryrun-%d.json", dir, index);
    path[MAX_PATH - 1] = L'\0';
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(h, body, (DWORD)len, &written, nullptr);
    CloseHandle(h);
}

struct FbJob {
    FbForm form;
    HWND hwnd;
    char *report;
    size_t report_len;
    bool dry_run;
};

static int SendAll(FbJob *job, char ticket[16]) {
    FeedbackBuildTicket(ticket);
    if (!job->dry_run) {
        EnsureCredentials();
        if (g_remote_off) return FB_SEND_OFF;
        if (!g_token[0]) return FB_SEND_OFF;
        if (FeedbackRateLimitedNow()) return FB_SEND_RATE;
        FeedbackNoteAttemptNow();
    }

    /* Split the diagnostic into at most four line-aligned chunks. */
    const size_t kPartCap = 19000u;
    const size_t kMaxParts = 4u;
    char *parts = (char *)HeapAlloc(GetProcessHeap(), 0, kPartCap * kMaxParts);
    if (!parts) return FB_SEND_NET;
    size_t lens[kMaxParts] = {};
    int split_trunc = 0;
    size_t chunk_n = 0;
    if (job->report && job->report_len > 0) {
        chunk_n = fb_split_lines(job->report, job->report_len, 17800u, parts, kPartCap,
                                 kMaxParts, lens, &split_trunc);
    }

    char brand[256], model[512], desc[4096], contact[512];
    WideToUtf8(job->form.brand, brand, sizeof(brand));
    WideToUtf8(job->form.model, model, sizeof(model));
    WideToUtf8(job->form.desc, desc, sizeof(desc));
    WideToUtf8(job->form.contact, contact, sizeof(contact));

    const char *kind_label = (job->form.kind == 1) ? "Bug" :
                             (job->form.kind == 2 ? "建议" : "适配");
    const char *conn_label = (job->form.conn == 2) ? "蓝牙" :
                             (job->form.conn == 3 ? "有线" : "2.4G 接收器");

    char recognized[256] = {};
    ExtractRecognized(job->report, recognized, sizeof(recognized));
    char os_short[64] = {};
    OsShortUtf8(os_short, sizeof(os_short));

    char summary_title[320];
    if (job->form.kind == 2) {
        char title[3 * _countof(job->form.title)];
        WideToUtf8(job->form.title, title, sizeof(title));
        snprintf(summary_title, sizeof(summary_title), "[建议] %s", title);
    } else {
        snprintf(summary_title, sizeof(summary_title), "[%s] %s %s · %s",
                 kind_label, brand, model, conn_label);
    }
    summary_title[sizeof(summary_title) - 1] = '\0';

    char contact_line[600] = {};
    if (contact[0]) snprintf(contact_line, sizeof(contact_line), "联系方式：%s\n", contact);

    char summary_text[16384];
    double kb = (double)(job->report_len) / 1024.0;
    if (job->form.kind == 2) {
        snprintf(summary_text, sizeof(summary_text), "工单 %s · v%s · %s\n%s建议：%s",
                 ticket, OCTANS_VERSION_STR, os_short, contact_line, desc);
    } else {
        snprintf(summary_text, sizeof(summary_text),
             "工单 %s · v%s · %s\n"
             "官方驱动显示电量：是\n"
             "识别：%s\n"
             "%s"
             "描述：%s\n"
             "诊断：%s",
             ticket, OCTANS_VERSION_STR, os_short, recognized, contact_line, desc,
             job->report_len > 0 ? "" : "无");
    }
    if (job->report_len > 0) {
        snprintf(summary_text + strlen(summary_text), sizeof(summary_text) - strlen(summary_text),
                 "%.1f KB，见后续 %zu 条", kb, chunk_n);
    }
    summary_text[sizeof(summary_text) - 1] = '\0';

    char timestamp[24];
    uint64_t now = GetCurrentUnixTimeSec();
    snprintf(timestamp, sizeof(timestamp), "%llu", (unsigned long long)now);

    char *body = (char *)HeapAlloc(GetProcessHeap(), 0, 22000);
    if (!body) {
        HeapFree(GetProcessHeap(), 0, parts);
        return FB_SEND_NET;
    }

    int final_status = FB_SEND_OK;
    int refreshed = 0;
    for (int pass = 0; pass < 2; ++pass) {
        char sign[64] = {};
        if (!job->dry_run && !FeishuSign(now, sign)) {
            final_status = FB_SEND_CRED;
            break;
        }

        int idx = 0;
        int total_msgs = 1 + (int)chunk_n;
        final_status = FB_SEND_OK;
        for (int m = 0; m < total_msgs; ++m) {
            int blen;
            if (m == 0) {
                blen = BuildPostBody(body, 22000, timestamp, sign, summary_title, summary_text);
            } else {
                size_t ci = (size_t)(m - 1);
                char chunk_text[19400];
                const char *mark = (split_trunc && ci + 1u == chunk_n) ? "\n…[truncated]" : "";
                snprintf(chunk_text, sizeof(chunk_text), "%s 诊断 (%zu/%zu)\n%.*s%s",
                         ticket, ci + 1u, chunk_n, (int)lens[ci], parts + ci * kPartCap, mark);
                chunk_text[sizeof(chunk_text) - 1] = '\0';
                blen = BuildTextBody(body, 22000, timestamp, sign, chunk_text);
            }
            if (blen <= 0 || (size_t)blen > 19000u) {
                final_status = FB_SEND_NET;
                break;
            }
            if (job->dry_run) {
                DryRunWrite(idx, body, (size_t)blen);
                ++idx;
                continue;
            }
            final_status = PostFeishu(body, (size_t)blen);
            ++idx;
            if (final_status != FB_SEND_OK) break;
            if (m + 1 < total_msgs) Sleep(300);
        }
        if (final_status == FB_SEND_OK) break;
        if (final_status == FB_SEND_CRED && !job->dry_run && !refreshed) {
            refreshed = 1;
            if (RefreshRemoteCredentials()) continue;
            if (g_remote_off) final_status = FB_SEND_OFF;
        }
        break;
    }

    HeapFree(GetProcessHeap(), 0, body);
    HeapFree(GetProcessHeap(), 0, parts);
    return final_status;
}

static DWORD WINAPI SendWorkerProc(LPVOID param) {
    FbJob *job = (FbJob *)param;
    if (!job) return 0;
    FbSendResult *res = (FbSendResult *)HeapAlloc(GetProcessHeap(), 0, sizeof(FbSendResult));
    if (res) {
        memset(res, 0, sizeof(*res));
        res->status = SendAll(job, res->ticket);
        if (!PostMessageW(job->hwnd, WM_FB_SEND_DONE, 0, (LPARAM)res)) {
            HeapFree(GetProcessHeap(), 0, res);
        }
    }
    if (job->report) HeapFree(GetProcessHeap(), 0, job->report);
    HeapFree(GetProcessHeap(), 0, job);
    return 0;
}

bool FeedbackStartSend(HWND hwnd, const FbForm &form, const char *report, size_t report_len) {
    FbJob *job = (FbJob *)HeapAlloc(GetProcessHeap(), 0, sizeof(FbJob));
    if (!job) return false;
    if (form.kind == 2) report_len = 0; /* Never attach a previous device report to an idea. */
    if (report_len > 96u * 1024u) report_len = 96u * 1024u;
    job->form = form;
    job->hwnd = hwnd;
    job->report = nullptr;
    job->report_len = 0;
    job->dry_run = g_dry_run;
    if (report_len > 0) {
        job->report = (char *)HeapAlloc(GetProcessHeap(), 0, report_len + 1u);
        if (!job->report) {
            HeapFree(GetProcessHeap(), 0, job);
            return false;
        }
        memcpy(job->report, report, report_len);
        job->report[report_len] = '\0';
        job->report_len = report_len;
    }

    HANDLE thread = CreateThread(nullptr, 0, SendWorkerProc, job, 0, nullptr);
    if (!thread) {
        if (job->report) HeapFree(GetProcessHeap(), 0, job->report);
        HeapFree(GetProcessHeap(), 0, job);
        return false;
    }
    CloseHandle(thread);
    return true;
}

bool FeedbackCopyText(HWND hwnd, const wchar_t *text) {
    if (!text) return false;
    size_t chars = wcslen(text);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (chars + 1u) * sizeof(wchar_t));
    if (!mem) return false;
    wchar_t *dst = (wchar_t *)GlobalLock(mem);
    if (!dst) { GlobalFree(mem); return false; }
    memcpy(dst, text, (chars + 1u) * sizeof(wchar_t));
    GlobalUnlock(mem);
    if (OpenClipboard(hwnd)) {
        EmptyClipboard();
        bool copied = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
        CloseClipboard();
        if (!copied) GlobalFree(mem);
        return copied;
    } else {
        GlobalFree(mem);
        return false;
    }
}

bool FeedbackCopyUtf8(HWND hwnd, const char *utf8) {
    if (!utf8) return false;
    int chars = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (chars <= 0) return false;
    wchar_t *wide = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, (size_t)chars * sizeof(wchar_t));
    if (!wide) return false;
    bool copied = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide, chars) != 0 &&
                  FeedbackCopyText(hwnd, wide);
    HeapFree(GetProcessHeap(), 0, wide);
    return copied;
}

bool FeedbackBuildGithubUrl(const FbForm &form, char *url, size_t cap, int *status) {
    if (status) *status = -1;
    if (!url || cap == 0) return false;
    url[0] = '\0';
    char brand[3 * _countof(form.brand)], model[3 * _countof(form.model)];
    char desc[3 * _countof(form.desc)], title[3 * _countof(form.title)];
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, form.title, -1,
                             title, sizeof(title), nullptr, nullptr) ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, form.brand, -1,
                             brand, sizeof(brand), nullptr, nullptr) ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, form.model, -1,
                             model, sizeof(model), nullptr, nullptr) ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, form.desc, -1,
                             desc, sizeof(desc), nullptr, nullptr)) return false;
    char os_short[64] = {};
    OsShortUtf8(os_short, sizeof(os_short));
    char env[160];
    snprintf(env, sizeof(env), "Octans v%s / %s", OCTANS_VERSION_STR, os_short);

    int rc = fb_build_github_url(form.kind, brand, model, fb_github_connection_label(form.conn),
                                 form.official_battery_visible, title, desc, env, url, cap);
    if (status) *status = rc;
    return rc == 0;
}

bool FeedbackOpenGithub(const char *url) {
    if (!url || !url[0]) return false;
    wchar_t wurl[FB_GITHUB_URL_MAX + 1u];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, url, -1, wurl, _countof(wurl))) {
        return false;
    }
    HINSTANCE inst = ShellExecuteW(nullptr, L"open", wurl, nullptr, nullptr, SW_SHOWNORMAL);
    return (INT_PTR)inst > 32;
}

} /* namespace octans_ui */

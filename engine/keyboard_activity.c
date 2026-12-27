/* #239. Only watch while a guarded receiver is present. Only RAWINPUT headers
 * are read for their device handle; key and mouse payloads are never parsed. */
#include "keyboard_activity.h"
#include "family_request.h"
#include "../core/hotplug.h"
#include <string.h>

typedef struct {
    uint64_t path, last_ms;
    char group[64];
} keyboard_source_t;

/* Keyboard, mouse and gamepad collections all report user input. */
static const struct {
    USHORT page, usage;
} watched_usages[] = {{1, 6}, {1, 2}, {1, 5}};

static HWND host;
static SRWLOCK lock = SRWLOCK_INIT;
static keyboard_source_t sources[16];
static size_t used;
static int registered;

void octans_kbd_activity_attach(HWND window) { host = window; }

static int watched_input(const octans_hid_info_t *info) {
    if (info->usage_page != 1) return 0;
    return info->usage == 6 || info->usage == 5 || info->usage == 4 || info->usage == 2;
}

/* Composite receivers split the gamepad collection into its own interface
 * group (&ig_00). Activity still belongs to the one receiver with that VID/PID. */
static int same_receiver(const octans_hid_info_t *all, size_t count,
                         const octans_hid_info_t *rx, const octans_hid_info_t *in) {
    if (rx->vid != in->vid || rx->pid != in->pid) return 0;
    if (!strcmp(rx->group_key, in->group_key)) return 1;
    size_t receivers = 0;
    for (size_t i = 0; i < count; ++i)
        if (all[i].vid == rx->vid && all[i].pid == rx->pid &&
            octans_proto_is_idle_cache_receiver(&all[i])) ++receivers;
    return receivers == 1;
}

void octans_kbd_activity_sync(const octans_hid_info_t *all, size_t count, const uint8_t *added) {
    keyboard_source_t next[ARRAYSIZE(sources)];
    size_t n = 0;
    for (size_t i = 0; i < count; ++i) {
        const octans_hid_info_t *rx = &all[i];
        if (!octans_proto_is_idle_cache_receiver(rx) || !*rx->group_key) continue;
        /* #61 also has MI_04 FF59:0061. A generic name alone is ambiguous. */
        size_t j = 0;
        for (; rx->vid == 0x05AC && j < count; ++j) {
            const octans_hid_info_t *aux = all + j;
            if (aux->interface_num == 4 && aux->usage_page == 0xFF59 && aux->usage == 0x61 &&
                aux->input_len == 65 && aux->output_len == 65 &&
                !strcmp(rx->group_key, aux->group_key)) break;
        }
        if (j == count) continue;
        for (size_t k = 0; k < count && n < ARRAYSIZE(next); ++k) {
            const octans_hid_info_t *in = &all[k];
            if (!watched_input(in) || !in->path[0] ||
                !same_receiver(all, count, rx, in)) continue;
            next[n].path = octans_hotplug_path_key(in->path);
            next[n].last_ms = added && added[i] ? UINT64_MAX : 0;
            strcpy(next[n++].group, rx->group_key);
        }
    }
    if (!n && !used && !registered) return;
    AcquireSRWLockExclusive(&lock);
    for (size_t i = 0; i < n; ++i) {
        if (next[i].last_ms) {
            next[i].last_ms = 0;
            continue;
        }
        for (size_t k = 0; k < used; ++k)
            if (sources[k].path == next[i].path && !strcmp(sources[k].group, next[i].group))
                next[i].last_ms = sources[k].last_ms;
    }
    used = n;
    memcpy(sources, next, n * sizeof(*next));
    ReleaseSRWLockExclusive(&lock);
    if (host && registered != (n != 0)) {
        int ok = 1;
        for (size_t k = 0; k < ARRAYSIZE(watched_usages); ++k) {
            RAWINPUTDEVICE rid = {watched_usages[k].page, watched_usages[k].usage,
                                  n ? RIDEV_INPUTSINK | RIDEV_DEVNOTIFY : RIDEV_REMOVE,
                                  n ? host : NULL};
            if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) ok = 0;
        }
        if (ok) registered = n != 0;
    }
}

void octans_kbd_activity_note(uint64_t path_key, uint64_t now_ms) {
    AcquireSRWLockExclusive(&lock);
    for (size_t i = 0; i < used; ++i)
        if (sources[i].path == path_key) sources[i].last_ms = now_ms;
    ReleaseSRWLockExclusive(&lock);
}

int octans_kbd_activity_quiet(const char *group, uint64_t now_ms) {
    int quiet = 0;
    AcquireSRWLockShared(&lock);
    for (size_t i = 0; i < used; ++i) {
        uint64_t last = sources[i].last_ms;
        if (strcmp(group, sources[i].group)) continue;
        quiet = !last || (now_ms >= last && now_ms - last >= OCTANS_KBD_IDLE_MS);
        if (!quiet) break;
    }
    ReleaseSRWLockShared(&lock);
    return quiet;
}

/* These values belong exclusively to the window thread. */
static HANDLE last_device;
static uint64_t last_key, last_note_ms;

void octans_kbd_activity_forget_handle(void) {
    last_device = NULL;
    last_note_ms = 0;
}

void octans_kbd_activity_input(HRAWINPUT input) {
    RAWINPUTHEADER header;
    UINT size = sizeof(header);
    if (GetRawInputData(input, RID_HEADER, &header, &size, sizeof(header)) != sizeof(header) ||
        (header.dwType != RIM_TYPEKEYBOARD && header.dwType != RIM_TYPEMOUSE &&
         header.dwType != RIM_TYPEHID) ||
        !header.hDevice) return;
    uint64_t now = GetTickCount64();
    /* A gaming mouse reports thousands of times per second; the idle window
     * only needs a fresh timestamp, so throttle the shared lock. */
    if (header.hDevice == last_device && now - last_note_ms < 500u) return;
    if (header.hDevice != last_device) {
        wchar_t name[512];
        UINT chars = ARRAYSIZE(name);
        UINT n = GetRawInputDeviceInfoW(header.hDevice, RIDI_DEVICENAME, name, &chars);
        if (!n || n >= ARRAYSIZE(name)) return;
        name[n] = 0;
        last_key = octans_hotplug_path_key(name);
        last_device = header.hDevice;
    }
    last_note_ms = now;
    octans_kbd_activity_note(last_key, now);
}

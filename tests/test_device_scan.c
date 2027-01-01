/* Hardware-free replay of the production scan loop. Each restart creates
 * a new engine; only the test profile survives between launches. */
#include <windows.h>
#include <hidsdi.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "octans_core.h"
#include "../engine/device_history.h"
#include "../engine/family_request.h"
#include "../engine/broad_scan.h"
#include "../engine/user_rules.h"
#include "../engine/merge.h"
#include "../engine/keyboard_activity.h"
#include "../core/bluetooth.h"
#include "../core/rose.h"
#include "../core/xinput.h"
#include "../core/hotplug.h"

static int checks, failures;
#define CHECK(expr) do { ++checks; if (!(expr)) { \
    fprintf(stderr, "FAIL scan:%d %s\n", __LINE__, #expr); ++failures; } } while (0)

/* Two candidate collections of one FA09 and an unrelated wired X23. */
static octans_hid_info_t devices[] = {
    {.vid=0x04F3, .pid=0x026E, .usage_page=10, .input_len=32, .interface_num=1,
     .path=L"mouse", .group_key="mouse", .product=L"EWEADN X23 Pro"},
    {.vid=0x3554, .pid=0xFA09, .usage_page=0xFF02, .usage=2, .interface_num=1,
     .input_len=20, .output_len=20, .path=L"first", .group_key="keyboard"},
    {.vid=0x3554, .pid=0xFA09, .usage_page=0xFF04, .interface_num=1,
     .input_len=20, .output_len=20, .path=L"second", .group_key="keyboard"}
};
static int mouse, first, second, cached, paused, partial, topology_changed, enumerations;
static size_t present = ARRAYSIZE(devices);
static int g435_level;
static int by_query, by_writes, by_reply, g87_aux;
static int g87_answer, g87_denied, g87_writer_opens, g87_writer_closes, g87_pending_event;
static uint8_t by_event, by_value, by_flags;
static int rose_online, rose_success, rose_queries;
static octans_engine_t *invalidate;
static char keyboard_id[64];
static char events[64];
static size_t used, final_count, preview_count;
static HANDLE stop;

/* Only the scan-test binary wraps merge time. Exercise precise debounce
 * and retention boundaries without delaying or changing the worker clock. */
static uint64_t merge_time;
uint64_t scan_time; /* tests/scan_engine.c, zero outside the timed replay */
extern const wchar_t *scan_mutex_name;
void __real_octans_merge_apply(octans_merge_state_t *, const octans_proto_reading_t *, size_t, uint64_t);
void __wrap_octans_merge_apply(octans_merge_state_t *m, const octans_proto_reading_t *r,
                               size_t count, uint64_t now) {
    __real_octans_merge_apply(m, r, count, merge_time ? merge_time : now);
}

static void record(char event) {
    if (used + 1 < sizeof(events)) events[used++] = event;
    events[used] = 0;
}

int __wrap_octans_hotplug_changed(octans_hotplug_snapshot_t *prev) {
    int changed = topology_changed || !prev->initialized;
    prev->initialized = 1;
    topology_changed = 0;
    return changed;
}

size_t __wrap_octans_hid_enumerate_checked(octans_hid_info_t *out, size_t cap, int *complete) {
    ++enumerations;
    *complete = !partial;
    if (cap < ARRAYSIZE(devices)) return 0;
    memcpy(out, devices, sizeof(devices));
    return present;
}

/* Exercise the actual request loops for #208 and #180. Only their
 * transports are mocked. A scan must not touch the host's real HID bus. */
static int qy_level, qy_queries;
static int replay, opens, closes, identities, heartbeats, queues, packets, command;
static int f87_writes, f87_level, f87_pending;
enum { K98_PRO, OTHER_MODEL, BAD_SUM, BAD_LENGTH, NO_REPLY };
static int scenario;
enum { ROSE_INTR_OK, ROSE_CONTROL_OK, ROSE_BOTH_FAIL, ROSE_SILENT, ROSE_PUSH, ROSE_STATUS_ONLY,
       ROSE_OTHER_SEQUENCE, ROSE_BAD_SUM, ROSE_PREFER_CURRENT };
/* #245: real Puck MI02 frames. Only 43 reports contain the percentage. */
static const uint8_t puck_data[][54] = {
    {0x42,0x4C,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x02,0x01,
        0xD4,0x00,0x44,0x00,0x8B,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0xD5,0x94,0xDD,0x7C,0xBF,0xF3,
        0xF8,0x06,0x1A,0x3E,0x02,0x00,0x15,0x00,0x14,0x00,0x87,0x60,
        0x33,0xFD,0x21,0x0E,0xCF,0x52},
    {0x7B,0xF7,0x01,0x83,0x00,0x00,0x00,0x05,0x00,0xDA,0x00,0x06,
        0x02,0x00,0xB6,0x00,0x2E,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0xD5,0x94,0xDD,0x7C,0xBF,0xF3,
        0xF8,0x06,0x1A,0x3E,0x02,0x00,0x15,0x00,0x14,0x00,0x87,0x60,
        0x33,0xFD,0x21,0x0E,0xCF,0x52},
    {0x43,0x01,0x5F,0x12,0x10,0x64,0x0F,0x00,0x00,0x00,0x00,0x00,
        0x00,0x9F,0x7E,0x00,0x5D,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0xD5,0x94,0xDD,0x7C,0xBF,0xF3,
        0xF8,0x06,0x1A,0x3E,0x02,0x00,0x15,0x00,0x14,0x00,0x87,0x60,
        0x33,0xFD,0x21,0x0E,0xCF,0x52}
};
static int puck_packet, puck_index;
static int switch_state[2];
static int switch_writes, switch_request, made_event, made_offline;

enum { ML7_LATE, ML7_EARLY, ML7_SILENT, ML7_UNPLUG, MIXED_LATE, MIXED_SILENT, MIXED_KB, FIXED_F1 };
static int shared_case, shared_writes, shared_wait;
static int rose_writes, rose_controls, rose_reads;
static uint8_t rose_query[64];
enum { ZG4_LATE, ZG4_BUSY, ZG4_SILENT, ZG4_STALE, ZG4_UNPLUG };
static int zg4_writes, zg4_reads;
static uint8_t zg4_seq;
static int hub_reports, hub_checks, hub_drains, hub_live_feature;

/* Keep the real report check and replace only the Windows descriptor parser. */
NTSTATUS NTAPI __wrap_HidP_InitializeReportForID(HIDP_REPORT_TYPE type, UCHAR id,
                                                 PHIDP_PREPARSED_DATA data, PCHAR buf, ULONG len) {
    CHECK((void *)data == &hub_reports && len == 64 && buf);
    CHECK(!_wcsicmp(devices[0].product, L"DaiLing G4"));
    CHECK(!hub_drains && !zg4_writes && !zg4_reads);
    CHECK(hub_checks == 0 ? (type == HidP_Input && id == 0xCE)
                          : (type == HidP_Output && id == 0xCD));
    ++hub_checks;
    memset(buf, 0xAB, len);
    return hub_checks <= hub_reports ? HIDP_STATUS_SUCCESS : HIDP_STATUS_REPORT_DOES_NOT_EXIST;
}
static int cetra_mask, model_reads;
static int identity_result, identity_reads, identity_k1;
static int bykc_reads, bykc_drop, vendor_writes, vendor_silent;
static int viper_case, viper_tx, viper_cmd;
enum { HX_REPLY=1, HX_CHARGING, HX_NO_CHARGE, HX_PUSH, HX_DISCONNECT, HX_SILENT,
       HX_UNPLUG, HX_ZERO_REPLY, HX_NOISE, HX_FLIGHT, HX_FLIGHT_SILENT };
static int hx_case;
static int aimpoint_case;
static int compx_case;
static const struct falcon_reply { uint8_t request, len, data[64]; } *falcon_rx;
static int sim25_mode, sim25_writes, sim25_wait, sim25_reply_pct, sim25_reply_wired;
static uint8_t sim25_last_wr[8][8];
static size_t sim25_last_len[8];
static int sim25_pulse[2];
static uint8_t sim25_pulse_raw[2];

int __wrap_octans_hid_set_feature(octans_hid_dev_t *dev, const uint8_t *b, size_t n) {
    if (scan_mutex_name && dev->feature_len == 65) {
        CHECK(n == 65 && b[0] == 0x11 && b[1] == 0xF9);
        return 0;
    }
    if (!viper_case || n != 91 || dev->feature_len != 91) return -1;
    CHECK(!b[0] && b[2]<31 && b[6]==2 && b[7]==7 && b[8]==(vendor_writes==1 ? 0x80 : 0x84));
    if (vendor_writes) CHECK(b[2]==(viper_tx+1)%31);
    ++vendor_writes;
    viper_tx=b[2];
    viper_cmd=b[8];
    return 0;
}

int __wrap_octans_hid_get_feature(octans_hid_dev_t *dev, uint8_t id, uint8_t *b, size_t n) {
    if (scan_mutex_name && dev->feature_len == 65 && id == 0x11 && n == 65) {
        /* #120: the live 98% came from FF01, after both HID4D attempts missed. */
        const uint8_t a5[65] = {0x11,0xF9,0x1B,0xBE,0xFE,0xEE,0xF9,0xFD,0xFE,0xFE,0xF6,
            0x9D,0xFF,0x9B,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
        memcpy(b, a5, n);
        return 65;
    }
    if (viper_case && n==91) {
        CHECK(id==0 && vendor_writes && dev->feature_len==91);
        memset(b,0,n);
        b[1]=2; b[2]=(uint8_t)viper_tx; b[6]=2; b[7]=7; b[8]=(uint8_t)viper_cmd;
        if (viper_cmd==0x80) {
            b[10]=249;
            if (viper_case==8) b[9]=1;
        } else if (vendor_writes==1 || viper_case==7) {
            const uint8_t statuses[]={0,0,3,4,5,2,2,3,4};
            b[1]=statuses[viper_case];
            b[10]=viper_case==6 ? 2 : 0;
        } else b[10]=1;
        b[89]=b[6]^b[7]^b[8]^b[9]^b[10];
        return (int)n;
    }
    if (!identity_result) return -1;
    CHECK(!dev->can_write && id == 6 && n == 8);
    ++identity_reads;
    memset(b, 0, n);
    b[0] = 6;
    b[2] = 2;
    if (identity_k1) {
        memcpy(b,(uint8_t[]){6,0,2,0,0xE2,0,0x91,0x4F},8);
        return 8;
    }
    return identity_result;
}

int __wrap_octans_hid_write_output(octans_hid_dev_t *dev, const uint8_t *b, size_t n) {
    if (scan_mutex_name && dev->feature_len) return -1;
    if (sim25_mode) {
        if (sim25_writes < 8) {
            size_t cp = n < 8 ? n : 8;
            memset(sim25_last_wr[sim25_writes], 0, 8);
            memcpy(sim25_last_wr[sim25_writes], b, cp);
            sim25_last_len[sim25_writes] = n;
        }
        ++sim25_writes;
        return 0;
    }
    if (devices[0].pid==0xD019) {
        CHECK(dev->can_write && n==17 && b[0]==8 && b[1]==4);
        command=b[1];
        return 0;
    }
    CHECK(dev->can_write && devices[0].vid == 0x32C2 && n == 16 && b[0] == 14);
    command = b[1];
    CHECK(command == 0x20 || command == 0x61);
    if (command == 0x61) ++bykc_reads;
    return 0;
}

int __wrap_octans_hid_open(const wchar_t *path, int wr, int rd, octans_hid_dev_t *dev) {
    memset(dev, 0, sizeof(*dev));
    if (scan_mutex_name && (!wcscmp(path, L"a5-61") || !wcscmp(path, L"a5-65"))) {
        dev->input_len = dev->output_len = dev->feature_len = !wcscmp(path, L"a5-61") ? 61 : 65;
        dev->can_read = rd;
        dev->can_write = wr;
        return 0;
    }
    if (viper_case && !wcscmp(path,L"viper")) {
        CHECK(!wr && !rd);
        dev->feature_len=91;
        ++opens;
        return 0;
    }
    if (by_query == 2 && !wcscmp(path,L"g87-ff04")) {
        CHECK(wr != rd);
        if (wr) {
            if (g87_denied) return -1;
            ++g87_writer_opens;
            dev->can_write=1;
            dev->last_error=88;
            dev->input_len=dev->output_len=20;
            return 0;
        }
        CHECK(rd && !wr);
        dev->can_read=1;
        dev->input_len=dev->output_len=20;
        dev->last_error=87;
        ++opens;
        return 0;
    }
    if (by_query && !wcscmp(path,L"hid#dev#one&0001#x")) {
        CHECK(rd && wr==(by_query==1));
        dev->can_read=1; dev->can_write=wr;
        dev->input_len=dev->output_len=20;
        ++opens;
        return 0;
    }
    if (identity_result && !wcscmp(path,L"hid#dev#one&0002#x")) {
        CHECK(!wr && !rd);
        return 0;
    }
    if (!replay || (!wr && !rd)) return -1; /* No standard battery feature in this fixture. */
    size_t i = 0;
    while (i < present && wcscmp(path, devices[i].path)) ++i;
    if (i == present) { CHECK(0); return -1; }
    if (aimpoint_case) {
        CHECK(wr && rd && devices[i].interface_num == 0 && devices[i].usage_page == 0xFF01);
        *dev = (octans_hid_dev_t){.can_read=1,.can_write=1,.input_len=65,
            .output_len=aimpoint_case==5 ? 64 : 65,.last_error=(DWORD)i};
        ++opens;
        return 0;
    }
    if (devices[i].vid==0x057E) {
        CHECK((!wr && rd) || (wr && !rd && switch_request));
        dev->can_read=rd;
        dev->can_write=wr;
        dev->output_len=49;
        dev->input_len=362;
        dev->last_error=100+(path[wcslen(path)-1]==L'B');
        if (rd) ++opens;
        return 0;
    }
    if (devices[i].vid==0x3854) {
        CHECK(!wr && rd);
        dev->can_read=1;
        dev->input_len=65;
        ++opens;
        return 0;
    }
    if (sim25_mode) {
        if (sim25_mode == 1) CHECK(!wr && rd); /* Lingbao: strictly read-only passive open */
        int slot_idx = (!wcscmp(path, L"lb_usb") || !wcscmp(path, L"lt_usb")) ? 1 : 0;
        *dev = (octans_hid_dev_t){.can_read=rd, .can_write=wr, .input_len=devices[i].input_len,
                                  .output_len=devices[i].output_len, .feature_len=devices[i].feature_len,
                                  .last_error=slot_idx};
        ++opens;
        return 0;
    }
    if (!wcscmp(path, L"vt7s") || !wcscmp(path, L"puck") || !wcscmp(path, L"hid#dev#one&0001#x")) {
        CHECK(!wr && rd);
        dev->can_read = 1;
        dev->input_len = devices[i].input_len;
        dev->output_len = devices[i].output_len;
        ++opens;
        return 0;
    }
    if (devices[i].vid==0x391D) command=0;
    CHECK(wr && rd && (!wcscmp(path, L"vendor") || !wcscmp(path, L"k98") || !wcscmp(path, L"dw3") || !wcscmp(path, L"rose") ||
          !wcscmp(path,L"hid#dev&mi_01&col01#x") || !wcscmp(path,L"hid#cable&mi_01&col01#x") || !wcscmp(path, L"shared")));
    *dev = (octans_hid_dev_t){.can_read=1, .can_write=1, .input_len=devices[i].input_len,
                              .output_len=devices[i].output_len};
    if (devices[i].vid == 0x3654 && devices[i].pid == 0x5055) {
        dev->preparsed = &hub_reports;
        dev->feature_len = (uint16_t)hub_live_feature;
    }
    ++opens;
    return 0;
}
void __wrap_octans_hid_set_input_buffers(octans_hid_dev_t *dev, unsigned count) {
    CHECK(dev->can_read && dev->input_len == 32 && count == 64);
    ++queues;
}
void __wrap_octans_hid_close(octans_hid_dev_t *dev) {
    if (by_query==2 && dev->last_error==88) ++g87_writer_closes;
    if (dev->can_read || (viper_case && dev->feature_len==91)) ++closes;
    memset(dev, 0, sizeof(*dev));
}
void __wrap_octans_hid_drain(octans_hid_dev_t *dev, int count) {
    if (dev->preparsed == &hub_reports) {
        CHECK(count == 32 && !hub_drains && !zg4_writes);
        if (!_wcsicmp(devices[0].product, L"DaiLing G4"))
            CHECK(hub_checks == 2 && hub_reports == 2 && !dev->feature_len);
        ++hub_drains;
    }
}

int __wrap_octans_hid_write_output_intr(octans_hid_dev_t *dev, const uint8_t *b, size_t len) {
    if (scan_mutex_name && dev->feature_len) return -1;
    if (compx_case) {
        CHECK(len==20 && !memcmp(b,(uint8_t[20]){0x13,0x4A,1,[19]=0x5E},20));
        ++vendor_writes;
        return 0;
    }
    if (devices[0].vid == 0x17EF && devices[0].pid == 0x60E6) {
        CHECK(len == 65 && b[0] == 0 && b[1] == 0x0B && !memcmp(b+2, (uint8_t[63]){0}, 63));
        ++vendor_writes;
        return 0;
    }
    if (hx_case) {
        int flight=hx_case>=HX_FLIGHT;
        CHECK(len==(flight ? 64u : 62u) && dev->output_len==len);
        CHECK(b[0]==(flight ? 0x50 : 0x66) && b[1]==(flight ? 2 : vendor_writes ? 0x8A : 0x89));
        CHECK(!memcmp(b+2,(uint8_t[64]){0},len-2));
        ++vendor_writes;
        return 0;
    }
    if (devices[0].vid == 0x03F0) {
        int alpha = devices[0].pid == 0x08BE;
        CHECK(len == dev->output_len && b[0] == (alpha ? 0x50 : 0x66) && b[1] == (alpha ? 2 : 0x89));
        CHECK(!memcmp(b + 2, (uint8_t[64]){0}, len - 2));
        ++vendor_writes;
        return 0;
    }
    if (sim25_mode) {
        if (sim25_writes < 8) {
            size_t cp = len < 8 ? len : 8;
            memset(sim25_last_wr[sim25_writes], 0, 8);
            memcpy(sim25_last_wr[sim25_writes], b, cp);
            sim25_last_len[sim25_writes] = len;
        }
        ++sim25_writes;
        return 0;
    }
    if (devices[0].vid==0x391D || devices[0].vid==0x369B) {
        CHECK(len==devices[0].output_len && b[0]==0xA0);
        if (devices[0].vid==0x391D) {
            CHECK((len==33 || len==64) && b[1]==2 && (b[2]==0x25 || b[2]==0xB4));
            CHECK(!memcmp(b+3,(uint8_t[61]){0},len-3));
            command=b[2];
        } else {
            CHECK(b[1]==0x50);
            command=b[1];
        }
        ++vendor_writes;
        return 0;
    }
    if (devices[0].pid == 0x1CAC) {
        CHECK(len==64 && b[0]==0xCC && b[1]==0x12 && (b[2]==0x12 || b[2]==0x11));
        command=b[2];
        return 0;
    }
    if (devices[0].pid == 0x11D9) {
        CHECK(len==17 && b[0]==8 && b[1]==4);
        command=b[1];
        return 0;
    }
    if (dev->output_len == 65 || dev->output_len == 8) {
        command = len == 65 ? b[5] : b[1];
        CHECK(command == 0x0E || command == 5);
        ++shared_writes;
        return 0;
    }
    CHECK(dev->output_len == 20 && len == 20 && b[0] == 0x13 && b[1] == 0x4A);
    command = b[1];
    return 0;
}
int __wrap_octans_hid_write_output_intr_timed(octans_hid_dev_t *dev, const uint8_t *b, size_t len, uint32_t ms) {
    if (dev->output_len == 64) {
        CHECK(len == 64 && ms == 100 && b[0] == 0xFF && b[3] == 0xFA);
        if ((scenario == ROSE_STATUS_ONLY && rose_writes > 0) ||
            (scenario == ROSE_SILENT && rose_writes == 1)) {
            uint8_t sum = 0;
            for (int i = 0; i < 33; ++i) sum += b[i];
            CHECK(b[2] == 30 && b[4] == 1 && b[8] == 0x0C && b[32] == 0x49 &&
                  b[33] == sum && b[34] == 0xAA);
        } else {
            CHECK(b[2] == 2 && b[4] == 12);
        }
        memcpy(rose_query, b, 64);
        ++rose_writes;
        return scenario == ROSE_CONTROL_OK || scenario == ROSE_BOTH_FAIL ? -1 : 0;
    }
    const uint8_t expected[20] = {0x13, 5, 1, 0, 6, [19]=0x1F};
    CHECK(dev->output_len == 20 && len == 20 && !memcmp(expected, b, len) && ms && ms <= 100);
    ++identities;
    packets = 0;
    command = b[1];
    return 0;
}
int __wrap_octans_hid_set_output_timed(octans_hid_dev_t *dev, const uint8_t *b, size_t len, uint32_t ms) {
    CHECK(dev->output_len == 64 && len == 64 && ms == 150 && !memcmp(b, rose_query, 64));
    ++rose_controls;
    return scenario == ROSE_CONTROL_OK ? 0 : -1;
}
int __wrap_octans_hid_write_output_intr_only(octans_hid_dev_t *dev, const uint8_t *b, size_t len) {
    if (f87_level) {
        unsigned block = f87_writes++ % 3;
        uint8_t req[33] = {0, 0xAA, 0x10, block == 2 ? 8 : 24, block * 24, 0, 0, block == 2};
        CHECK(dev->input_len == 33 && len == 33 && !memcmp(b, req, 33));
        f87_pending = 1;
        return 0;
    }
    if (aimpoint_case) {
        CHECK(len == 65 && !memcmp(b, (uint8_t[65]){0,0x12,7}, 65));
        ++vendor_writes;
        packets = 0;
        return aimpoint_case == 4 ? -1 : 0;
    }
    if (dev->input_len==362) {
        const uint8_t req[49]={1,0,0,1,64,64,0,1,64,64,3,48};
        CHECK(switch_request && dev->can_write && !dev->can_read);
        CHECK(len==49 && !memcmp(b,req,49));
        ++switch_writes;
        if (switch_request < 0) return -1;
        switch_state[dev->last_error-100]=0x21;
        return 0;
    }
    if (devices[0].vid==0x391D) {
        CHECK(dev->can_read && dev->can_write && len==64);
        int rc=__wrap_octans_hid_write_output_intr(dev,b,len);
        return vendor_silent<0 ? -1 : rc;
    }
    if (by_query==2) {
        const uint8_t expected[20]={0x13,0x4A,1,[19]=0x5E};
        CHECK(dev->last_error==88 && dev->can_write && !dev->can_read);
        CHECK(len==20 && !memcmp(b,expected,20));
        ++by_writes;
        if (g87_answer<0) return -1;
        g87_aux=g87_answer;
        if (g87_pending_event) {
            by_event=(uint8_t)g87_pending_event;
            by_value=by_event==2 ? 0 : 97;
            by_flags=0;
        }
        return 0;
    }
    if (by_query) {
        CHECK(by_query==1 && dev->can_write && len==20 && b[0]==19 &&
              b[1]==(by_writes ? 74 : 5) && b[19]==(by_writes ? 94 : 25));
        ++by_writes;
        by_reply=b[1];
        return 0;
    }
    if (devices[0].vid == 0x3654) {
        const uint8_t expected[64] = {0xCD,0xEE,0x80,0,6,0,0xFF,b[7],2,0xFE,7,0xAA};
        CHECK(len == 64 && b[7] && !memcmp(b, expected, sizeof(expected)));
        zg4_seq = b[7];
        ++zg4_writes;
        return 0;
    }
    if (devices[0].pid == 0x11D9) {
        CHECK(len==17 && b[0]==8 && b[1]==0x10);
        command=b[1];
        ++model_reads;
        return 0;
    }
    if (dev->output_len == 65 || dev->output_len == 8) {
        command = len == 65 ? b[7] : b[1];
        ++shared_writes;
        packets = 0;
        if (len == 65) {
            CHECK(b[1] == 0x2B && b[6] == 3);
            int initial = shared_case == MIXED_LATE || shared_case == MIXED_SILENT ? 2 : 1;
            CHECK(command == (shared_writes == initial ? 0xBC : 4));
        } else CHECK(command == 1 || command == 0x20);
        return 0;
    }
    const uint8_t expected[32] = {5, 0xEC};
    CHECK(dev->output_len == 32 && len == 32 && !memcmp(expected, b, len));
    CHECK(queues == heartbeats + 1);
    ++heartbeats;
    packets = 0;
    command = b[1];
    return 0;
}

int __wrap_octans_hid_read_input(octans_hid_dev_t *dev, uint8_t *b, size_t cap, uint32_t ms) {
    if (f87_level) {
        if (!f87_pending || f87_level < 0) return 0;
        f87_pending = 0;
        unsigned block = (f87_writes - 1) % 3;
        uint8_t rep[33] = {0, 0x55, 0x10, block == 2 ? 8 : 24, block * 24, 0, 0, block == 2};
        if (!block) { rep[26] = (uint8_t)f87_level; rep[27] = 2; }
        CHECK(cap >= sizeof(rep));
        if (cap < sizeof(rep)) return -1;
        memcpy(b, rep, sizeof(rep));
        return sizeof(rep);
    }
    if (scan_mutex_name && dev->feature_len) return 0;
    if (compx_case) {
        CHECK(cap>=20 && ms==200);
        ++packets;
        if (compx_case==14 && packets>1 && packets<5) return 0;
        if (compx_case!=14 && packets>2) return 0;
        uint8_t f[20]={0x13,10,1,0,4,5,63,16};
        if (packets==2 || packets==5 || compx_case>=15) {
            if (compx_case==2 || compx_case>=14) {
                f[1]=0x4A; f[4]=compx_case==15?3:2; f[5]=61; f[6]=f[7]=0;
            }
            else if (compx_case==3) { f[5]=2; f[6]=f[7]=0; }
            else if (compx_case==4) return -1;
            else if (compx_case==5) f[6]=62;
            else return 0;
        }
        if (compx_case==6) { f[5]=2; f[6]=1; }
        if (compx_case==7) f[6]=101;
        if (compx_case==8) f[7]=0x80;
        if (compx_case==9) f[4]=3;
        if (compx_case==10) f[5]=1;
        for (int i=0;i<19;++i) f[19]+=f[i];
        if (compx_case==11) ++f[19];
        if (compx_case==16) f[19]=0;
        memcpy(b,f,20);
        return compx_case==12 ? 19 : 20;
    }
    if (aimpoint_case) {
        CHECK(cap >= 65 && ms <= 200);
        const octans_hid_info_t *h = devices + dev->last_error;
        int cable = h->pid == 0x1A66 || h->pid == 0x1A70;
        ++packets;
        if (aimpoint_case == 3 || (aimpoint_case == 6 && !cable) ||
            (aimpoint_case == 8 && h->path[0] == L'A')) return 0;
        memset(b,0,65);
        if (aimpoint_case == 2) { b[1]=0xFF; b[2]=0xAA; return 65; }
        b[1]=0x12;
        b[2]=packets == 1 ? 1 : 7; /* Unrelated status before the actual reply. */
        b[5]=cable ? 47 : h->path[0]==L'B' ? 28 : 3;
        b[10]=(uint8_t)cable;
        return 65;
    }
    if (devices[0].vid == 0x17EF && devices[0].pid == 0x60E6) {
        CHECK(cap >= 65 && ms == 200 && vendor_writes);
        if (vendor_silent == 1) return 0;
        memset(b, 0, 65);
        b[1] = vendor_silent == 2 ? 0x0E : 0x0B;
        if (!vendor_silent) { b[3] = 0x20; b[4] = 0x0F; b[5] = 73; }
        return 65;
    }
    if (hx_case) {
        CHECK(vendor_writes && ms && ms <= (vendor_writes==2 ? 120u : 480u) && cap>=dev->input_len);
        ++packets;
        memset(b,0,dev->input_len);
        if (hx_case==HX_SILENT || hx_case==HX_FLIGHT_SILENT) return 0;
        if (hx_case==HX_UNPLUG) return -1;
        if (hx_case==HX_FLIGHT) {
            if (packets==1) { b[0]=0x51; b[1]=2; } /* No voltage yet. */
            else if (packets==2) b[0]=0x53;
            else memcpy(b,(uint8_t[]){0x51,2,0x55,0,0x12,0,0xB8,0x0F,1,0xFF,10},11);
            return 64;
        }
        b[0]=0x66;
        if (hx_case==HX_ZERO_REPLY) b[1]=0x89;
        else if (hx_case==HX_NOISE || packets==1) b[1]=0x84;
        else if (hx_case==HX_DISCONNECT) b[1]=0x0D;
        else if (hx_case==HX_PUSH && packets==2) { b[1]=0x0C; b[2]=1; }
        else if (vendor_writes==1) {
            b[1]=hx_case==HX_PUSH ? 0x0D : 0x89;
            b[2]=0x0F; b[3]=0x5C; b[4]=0x4B;
        } else if (hx_case==HX_NO_CHARGE) return 0;
        else { b[1]=0x8A; b[2]=hx_case==HX_CHARGING; }
        return 62;
    }
    if (dev->input_len==65 && devices[0].vid==0x3854) {
        CHECK(!dev->can_write && cap>=65);
        if (!made_event) return 0;
        const uint8_t data[65]={0,8,8,19,0,1,0,0xF3,0x55,1,10,88,0xD4,15,23,0xBF,255,0,0,100};
        memcpy(b,data,65);
        if (made_event < 0) b[9]=0;
        b[11]=(uint8_t)made_event;
        made_event=made_offline ? -1 : 0;
        made_offline=0;
        return 65;
    }
    if (dev->input_len==362 && (dev->last_error==100 || dev->last_error==101)) {
        int state=switch_state[dev->last_error-100];
        if (switch_request && state < 0) { Sleep(1); return 0; }
        if (state<0) return -1;
        CHECK(cap>=362 && !dev->can_write);
        memset(b,0,362);
        if (state==0x21) {
            b[0]=0x21; b[14]=3;
            switch_state[dev->last_error-100]=0x60;
            return 362;
        }
        b[0]=state==0x3F ? 0x3F : 0x30;
        if (state==0x3F) switch_state[dev->last_error-100]=-1; /* One simple report, then silence. */
        b[2]=(uint8_t)state;
        return 362;
    }
    if (by_query) {
        if (dev->last_error==87) {
            CHECK(cap>=20 && !dev->can_write && ms>=1 && ms<=500);
            int sample=g87_aux;
            g87_aux=0;
            if (sample<=0) return sample;
            uint8_t reply[20]={19,74,1,0,2,(uint8_t)sample,1};
            for (int j=0;j<19;++j) reply[19]+=reply[j];
            if (sample==77) ++reply[19];
            memcpy(b,reply,20);
            return sample==78 ? 19 : 20;
        }
        if (!by_reply && !by_event) return 0;
        CHECK(cap>=20 && ms<=500);
        uint8_t msg[20]={19,(uint8_t)by_reply,1,0,2,94};
        if (by_reply==5) { msg[4]=6; msg[5]=10; msg[10]=24; }
        if (!by_reply) {
            msg[1]=10; msg[4]=4; msg[5]=by_event; msg[6]=by_value; msg[7]=by_flags;
            by_event=0;
        }
        for (int j=0;j<19;++j) msg[19]+=msg[j];
        memcpy(b,msg,20);
        by_reply=0;
        return 20;
    }
    if (devices[0].vid == 0x03F0) {
        if (!vendor_writes) return 0;
        CHECK((devices[0].pid == 0x08BE ? ms == 120u : ms > 0 && ms <= 480u) && cap >= dev->input_len);
        ++packets;
        if (vendor_silent == 1) return 0;
        if (vendor_silent == 3) return -1;
        memset(b, 0, dev->input_len);
        if (vendor_silent == 2 && packets <= 8) {
            b[0]=0x66;
            b[1]=packets & 1 ? 0x89 : 0x80; /* echo / unrelated event */
            return dev->input_len;
        }
        if (devices[0].pid == 0x08BE) memcpy(b, (uint8_t[]){0x51,2,48,0,0,0,0x80}, 7);
        else memcpy(b, (uint8_t[]){0x66,0x89,0x0E,0xD7,48}, 5);
        return dev->input_len;
    }
    if (devices[0].vid == 0x3654) {
        if (!zg4_writes) return 0;
        CHECK(cap >= 64 && ms >= 360 && ms <= 450);
        ++zg4_reads;
        if (scenario == ZG4_SILENT) return 0;
        if (scenario == ZG4_UNPLUG) return -1;
        /* #284: 11 other ZHub properties precede the matching ACK and level.
         * Even a well-formed battery report must not be used for another seq. */
        int pos = zg4_reads - (scenario == ZG4_BUSY ? 11 : 0);
        if (pos == 1) {
            const uint8_t ack[64] = {0xCE,0xEA,0x80,0,5,0,0xFF,zg4_seq,1,0xFC,0xAA};
            memcpy(b, ack, sizeof(ack));
        } else {
            uint8_t seq = (uint8_t)(zg4_seq + (pos != 2 || scenario == ZG4_STALE));
            const uint8_t level[64] = {0xCE,0xEA,0x80,0,8,0,0xFF,seq,4,7,hub_reports ? 0xC9 : 100,0,0,0xAA};
            memcpy(b, level, sizeof(level));
        }
        return 64;
    }
    if (sim25_mode) {
        int slot = dev->last_error;
        sim25_wait += (int)ms;
        if (sim25_mode == 1) {
            if (slot >= 0 && slot < 2 && sim25_pulse[slot]) {
                sim25_pulse[slot] = 0;
                CHECK(cap >= 33u);
                memset(b, 0, 33u);
                b[0] = 0x09u;
                b[1] = sim25_pulse_raw[slot];
                b[2] = 0x23u;
                return 33;
            }
            return 0;
        }
        if (sim25_mode == 2 && sim25_reply_pct > 0 && sim25_writes > 0) {
            const uint8_t *wr = sim25_last_wr[sim25_writes - 1];
            size_t olen = sim25_last_len[sim25_writes - 1];
            size_t off = (olen == 33u || olen == 65u) ? 1u : 0u;
            if (wr[off] == 0xAAu && wr[off + 1u] == 0x10u) {
                CHECK(cap >= olen);
                memset(b, 0, olen);
                b[off] = 0x55u;
                b[off + 1u] = 0x10u;
                b[off + 2u] = wr[off + 2u];
                b[off + 3u] = wr[off + 3u];
                b[off + 6u] = wr[off + 6u];
                if (wr[off + 3u] == 0u) {
                    int pct = (slot == 1 && sim25_reply_wired > 0) ? sim25_reply_wired : sim25_reply_pct;
                    b[off + 8u + 17u] = (uint8_t)pct;
                    b[off + 8u + 18u] = 1u; /* Must NOT be decoded as charging for Langtu T87 */
                }
                return (int)olen;
            }
        }
        if (sim25_mode == 3 && sim25_reply_pct > 0 && sim25_writes > 0) {
            const uint8_t *wr = sim25_last_wr[sim25_writes - 1];
            size_t olen = sim25_last_len[sim25_writes - 1];
            size_t off = (olen == 65u && wr[0] == 0x00u) ? 1u : 0u;
            if (wr[off] == 0x55u && wr[off + 1u] == 0x65u && wr[off + 2u] == 0x01u) {
                if (olen == 65u && off == 0u) return 0; /* Only answer leading-00 65B format */
                CHECK(cap >= olen);
                memset(b, 0, olen);
                b[off] = 0x55u;
                b[off + 1u] = 0x65u;
                b[off + 2u] = (uint8_t)sim25_reply_pct;
                b[off + 3u] = 0x02u;
                return (int)olen;
            }
        }
        return 0;
    }
    if (devices[0].vid==0x391D || devices[0].vid==0x369B) {
        CHECK(cap>=64);
        if (vendor_silent) return 0;
        if (!command && (!falcon_rx || falcon_rx->request || !falcon_rx->len)) return 0;
        if (falcon_rx) {
            CHECK(falcon_rx->request==command);
            if (!falcon_rx->request && !falcon_rx->len) return 0;
            if (command) CHECK(ms && ms<=500);
            memcpy(b,falcon_rx->data,falcon_rx->len);
            return (falcon_rx++)->len;
        }
        const uint8_t cable[64]={0xA1,0x50,2,3,13,2,4,0x25,0xBC,0x44,3,3,2,6,4,1,0,0x37};
        const uint8_t falcon[64]={dev->input_len==33 ? 0xA0 : 0xA1,2,command,command==0x25 ? 95 : 1};
        memcpy(b,devices[0].vid==0x369B ? cable : falcon,dev->input_len);
        return dev->input_len;
    }
    if (devices[0].vid == 0x32C2) {
        CHECK(cap >= 32);
        if (command == 0x61 && bykc_drop) return 0;
        const uint8_t power[32] = {14,32,0,19,0,7,26,0,50,138};
        const uint8_t model[32] = {14,97,[15]=0x71,3,0x72};
        memcpy(b, command == 0x61 ? model : power, 32);
        return 32;
    }
    if (devices[0].pid == 0x1CAC) {
        CHECK(cap>=64);
        if (command==0x11 && cetra_mask<0) return 0;
        memset(b,0,64);
        b[0]=0xCC; b[1]=0x12; b[2]=command;
        b[5]=command==0x12 ? 75 : (uint8_t)cetra_mask;
        b[6]=command==0x12 ? 75 : 1; /* case alone must not light the icon */
        b[7]=99;
        return 64;
    }
    if (devices[0].pid == 0x11D9 || devices[0].pid == 0xD019) {
        CHECK(cap>=17 && (command==4 || (command==0x10 && ms==45)));
        memset(b,0,17);
        b[0]=8; b[1]=command;
        b[6]=command==4 ? 68 : 1;
        b[7]=command==4 ? 0 : 8;
        b[16]=octans_crc_compx(b);
        return 17;
    }
    if (dev->input_len == 20 && !dev->can_write) {
        CHECK(cap >= 20 && ms == 5);
        if (devices[0].version == 0x3001) {
            static const uint8_t events[][20] = {
                {19,10,1,0,4,5,97,16,[19]=0x98}, {19,10,1,0,4,5,50,16,[19]=0x69},
                {19,10,1,0,4,2,0,[19]=36}, {19,10,1,0,4,2,1,[19]=37}
            };
            if (packets >= 8 || packets++ % 2) return 0;
            memcpy(b, events[packets/2],20);
            return 20;
        }
        if (++packets != 2) return 0;
        const uint8_t event[20] = {0x13,0x0A,1,0,4,5,99,1,[19]=0x8B};
        memcpy(b,event,20);
        return 20;
    }
    if (dev->input_len == 65) {
        ++packets;
        shared_wait += ms;
        if (shared_case == ML7_UNPLUG) return -1;
        if (shared_case == ML7_SILENT || shared_case == MIXED_SILENT) return 0;
        if ((shared_case == ML7_LATE || shared_case == MIXED_LATE) &&
            (command != 4 || packets < 3)) return 0;
        CHECK(cap >= 65);
        uint8_t reply[65] = {0,0xAA,0x55,0xCC,0x33,0xFD,81,1};
        if (shared_case == MIXED_KB) reply[5] = 0x0E;
        memcpy(b,reply,65);
        return 65;
    }
    if (dev->input_len == 8 && shared_case == FIXED_F1) {
        if (command == 1) return 0;
        memcpy(b, command == 5 ? (uint8_t[]){0xB5,5,0x94,4,1,4,17,15} :
                                 (uint8_t[]){0xB5,0x20,4,67,67,7,0,0x68}, 8);
        return 8;
    }
    if (dev->input_len == 54) {
        if (cap < 54 || !ms) return -1;
        if (puck_packet < 0 || puck_index > (puck_packet == 3 ? 2 : 0)) return -1;
        int frame = puck_packet == 3 ? puck_index : puck_packet;
        ++puck_index;
        memcpy(b, puck_data[frame == 4 ? 2 : frame], 54);
        if (frame == 4) { b[1] = 2; b[2] = 72; }
        return 54;
    }
    if (dev->input_len == 19) {
        CHECK(cap >= 19 && ms == (packets ? 2u : 800u));
        /* The first scan was silent. A status event arrived between polls. */
        if (++packets != 2) return 0;
        const uint8_t frame[19] = {7,0,0,0x20,3,0x20,3,1,80,[13]=0x59,0x46};
        memcpy(b, frame, sizeof(frame));
        if (devices[0].pid != 0x1459) {
            b[13] = (uint8_t)devices[0].pid;
            b[14] = devices[0].pid == 0x1B06 ? 0x4B : 0x46;
        }
        return 19;
    }
    if (cap < dev->input_len || !ms || ms > 500) return -1;
    if (dev->input_len == 64) {
        if (!rose_writes) return 0;
        ++rose_reads;
        if (scenario == ROSE_SILENT) return 0;
        if (scenario >= ROSE_OTHER_SEQUENCE && scenario <= ROSE_PREFER_CURRENT) {
            if (rose_reads > 1 && (scenario != ROSE_PREFER_CURRENT || rose_reads > 2)) return 0;
            const uint8_t data[64]={0xDD,(uint8_t)(rose_query[1]+(rose_reads==1)),
                4,12,0,0,rose_reads==1 ? 97 : 73,0,0xAA};
            memcpy(b,data,64);
            b[7]=octans_crc_sum_range(b,0,6)^(scenario==ROSE_BAD_SUM);
            return 64;
        }
        if (scenario == ROSE_PUSH || scenario == ROSE_STATUS_ONLY) {
            /* #273: the original scan ended before this 80% status. */
            CHECK(ms == (scenario == ROSE_STATUS_ONLY || rose_writes == 1 ? 200u : 60u));
            if (rose_reads != (scenario == ROSE_PUSH ? 5 : 11)) return 0;
            const uint8_t delayed[64] = {
                0xDD,0x00,0x04,0x0D,0x05,0x01,0x02,0x04,0x0C,0x00,0x00,0x50,0x02,0x2A,0x04,0x02,
                0x0E,0x00,0x02,0x32,0x00,0x15,0x01,0x01,0x03,0x02,0x00,0x03,0x00,0x04,0x00,0x05,
                0x00,0x11,0x02,0x12,0x00,0x13,0x00,0x14,0x00,0x15,0x00,0x02,0x07,0x00,0x02,0x2F,
                0x00,0x04,0x3F,0x03,0x00,0x05,0x02,0x2E,0x03,0x2E,0xAA,0x00,0x00,0x00,0x00,0x00,
            };
            memcpy(b, delayed, sizeof(delayed));
            return 64;
        }
        /* Reject a stale sequence before the synthetic matching battery reply. */
        const uint8_t frame[64] = {0xDD, (uint8_t)(rose_query[1] + (rose_reads == 1)),
                                   4, 0x0C, 80, 75, 90, 0, 0xAA};
        memcpy(b, frame, 64);
        b[7] = octans_crc_sum_range(b, 0, 6);
        return 64;
    }
    if (command == 0x4A) {
        const uint8_t power[20] = {0x13,0x4A,1,0,2,98,[19]=0xC2}; /* #208 capture */
        memcpy(b, power, sizeof(power));
        return 20;
    }
    if (command == 5) {
        if (scenario == NO_REPLY || ++packets > 2) return 0;
        uint8_t model[20] = {0x13,0x85,1,0,6,0x0A,[10]=2,[19]=0xAB};
        if (packets == 1) model[1] = 0x0A; /* unrelated event */
        if (scenario == OTHER_MODEL) { model[10] = 0x2D; model[19] += 0x2B; }
        if (scenario == BAD_SUM) model[19]++;
        if (scenario == BAD_LENGTH) { model[4]--; model[19]--; }
        memcpy(b, model, sizeof(model));
        return 20;
    }
    if (command != 0xEC) return -1;
    if (++packets <= 240) {
        const uint8_t stream[32] = {4,0xFE,0x66,[13]=1,[16]=1,127,0,127,0,127,127,[29]=2};
        memcpy(b, stream, sizeof(stream));
        return 32;
    }
    if (scenario == NO_REPLY) return 0;
    /* Synthetic heartbeat after more than three old 64-packet windows. */
    const uint8_t ack[32] = {4,0xFF,0xF0,0x5F,[11]=4,2,0,0,0xEC};
    memcpy(b, ack, sizeof(ack));
    return 32;
}

int __real_octans_proto_query_iface_ex(const proto_entry_t *, const octans_hid_info_t *,
                                      const octans_hid_info_t *, size_t, uint32_t, int, octans_proto_reading_t *);
int __wrap_octans_proto_query_iface_ex(const proto_entry_t *p, const octans_hid_info_t *h,
                                       const octans_hid_info_t *all, size_t n,
                                       uint32_t timeout, int debug, octans_proto_reading_t *out) {
    if (replay) return __real_octans_proto_query_iface_ex(p, h, all, n, timeout, debug, out);
    (void)n; (void)timeout; (void)debug;
    size_t i = (size_t)(h - all);
    record("MAB"[i]);
    int percent = i == 0 ? mouse : i == 1 ? first : second;
    if (percent == -1) return 0;
    octans_proto_init_reading_from_entry(p, h, out);
    if (percent == -2) {
        out->offline = 1;
        return 1;
    }
    out->valid = 1;
    out->battery_percent = (int8_t)percent;
    out->power_state = OCTANS_PWR_DISCHARGING;
    out->cached_reading = cached;
    return 1;
}

void scan_misiom_fixture(unsigned count, int failed);
int scan_misiom_io_ok(void);
void scan_misiom_errors(int parent, int read);
void scan_misiom_reverse(int enabled);
size_t __wrap_octans_airpods_poll(octans_proto_reading_t *r, size_t n, uint64_t now) {
    (void)r; (void)n; (void)now; return 0;
}
static int mock_xinput;
size_t __wrap_octans_xinput_enumerate_except(octans_xinput_battery_t *r, size_t n, unsigned skip,
                                              unsigned *disconnected) {
    *disconnected = mock_xinput == -1 && !(skip & 2u) ? 2u : 0;
    if (mock_xinput != 1 || !n || (skip & 2u)) return 0;
    r[0] = (octans_xinput_battery_t){.slot=1, .battery_percent=65};
    return 1;
}
int __wrap_octans_rose_query(uint64_t address, octans_rose_levels_t *out) {
    ++rose_queries;
    CHECK(address == 0x001122334455ULL && rose_online);
    if (!rose_success) return 0;
    *out = (octans_rose_levels_t){99,-1,-1,99};
    return 1;
}
size_t __wrap_octans_bt_enumerate(octans_bt_battery_t *out, size_t n) {
    if (rose_online && n) {
        out[0] = (octans_bt_battery_t){.name=L"ROSE BudsFeel MK2", .mac="001122334455",
            .battery_percent=90, .has_audio_service=1, .is_connected=1, .has_property=1,
            .rose_address=0x001122334455ULL};
        return 1;
    }
    if (g435_level && n) {
        out[0] = (octans_bt_battery_t){.name=L"G435 Bluetooth Gaming Headset",
            .mac="001122334455", .battery_percent=(int8_t)g435_level, .has_audio_service=1,
            .is_connected=1, .has_property=1, .is_handsfree=1, .class_of_device=0x240404};
        return 1;
    }
    record('T');
    if (paused) SetEvent(stop);
    if (invalidate) octans_engine_invalidate_scan(invalidate);
    return 0;
}
size_t __wrap_octans_broad_scan_unknowns(const octans_hid_info_t *h, size_t n, int *hit,
                                        octans_broad_cache_t *cache, octans_broad_pending_t *path, int debug,
                                        octans_proto_reading_t *out, size_t cap) {
    (void)h; (void)n; (void)hit; (void)cache; (void)path; (void)debug; (void)out; (void)cap;
    if (qy_level && n == 3 && !hit[0] && cap) {
        ++qy_queries;
        if (qy_level < 0) return 0;
        octans_reading_init(out);
        out->valid = 1;
        out->vid = h[0].vid;
        out->pid = h[0].pid;
        out->kind = OCTANS_DEV_KEYBOARD;
        out->conn = OCTANS_CONN_DONGLE_24G;
        out->battery_percent = (int8_t)qy_level;
        out->power_state = OCTANS_PWR_DISCHARGING;
        strcpy(out->poll_group, h[0].group_key);
        wcscpy(out->name, h[0].product);
        return 1;
    }
    record('D');
    return 0;
}

static void receive(const octans_device_view_t *views, size_t count) {
    if (count && (views[0].startup_preview == OCTANS_PREVIEW_CLEAR_STARTUP ||
                  views[0].startup_preview == OCTANS_PREVIEW_CLEAR_ARRIVAL)) {
        record('R');
    } else if (count && views[0].startup_preview) {
        record('P');
        if (!preview_count) preview_count = count;
        for (size_t i = 0; i < count; ++i)
            CHECK(views[i].startup_preview && views[i].battery_percent >= 0);
    } else {
        record('F');
        final_count = count;
        for (size_t i = 0; i < count; ++i)
            if (views[i].vid == 0x3554) strcpy(keyboard_id, views[i].id);
    }
}

static void scan(int manual, const char *expected, size_t total) {
    octans_config_t cfg = {.ui_notify=receive};
    octans_engine_t *eng = octans_engine_create(&cfg);
    used = preview_count = final_count = 0;
    events[0] = 0;
    int rc = manual ? octans_engine_poll(eng, 1) : octans_engine_poll_background(eng, 1);
    CHECK(rc == (paused ? OCTANS_ERR_IO : OCTANS_OK));
    if (strcmp(events, expected)) fprintf(stderr, "expected %s, got %s\n", expected, events);
    CHECK(!strcmp(events, expected));
    CHECK(final_count == total && octans_engine_get_devices(eng, NULL, 0) == total);
    octans_engine_destroy(eng);
    ResetEvent(stop);
}

static void test_dispatch(const wchar_t *ini) {
    mouse = first = -1;
    second = 71;
    scan(0, "MABPTDF", 1); /* Only B replied. */
    octans_device_history_t history;
    octans_history_load(&history, ini);
    /* Pin the RoutesV1 format independently of subsequent table insertions. */
    CHECK(history.entries[0].device == 0x623b83201766ef78ULL);
    CHECK(history.entries[0].route == 0xb0381fb521549d7aULL);
    CHECK(!history.entries[1].device);
    first = 15;
    mouse = 48;
    scan(0, "BPMPTDF", 2); /* Even if A now answers, B wins before mouse and BT. */
    CHECK(preview_count == 1);
    second = -1;
    scan(0, "MPBAPTDF", 2); /* Preview M before slow B. B fails once, A still gets its turn. */
    second = 56;
    scan(0, "MPBPTDF", 2); /* One timeout never replaces B. */
    CHECK(keyboard_id[0]);
    wchar_t key[64];
    MultiByteToWideChar(CP_UTF8, 0, keyboard_id, -1, key, 64);
    CHECK(WritePrivateProfileStringW(L"UI", L"PinnedIds", key, ini));
    scan(0, "BPMPTDF", 2);
    CHECK(WritePrivateProfileStringW(L"UI", L"PinnedIds", NULL, ini));
    first = -1;
    scan(1, "MABTDF", 2); /* Manual rediscovery bypasses preferences. */
    first = 37;
    mouse = second = -1;
    paused = 1;
    scan(0, "MBAPTR", 0); /* Suspend after preview must not commit A. */
    paused = 0;
    cached = 1;
    scan(0, "MBATDF", 1); /* No preview or learning from replayed data. */
    cached = 0;
    second = -2;
    scan(0, "MBTDF", 0); /* Explicit offline is authoritative, no A fallback. */
    second = 53;
    scan(0, "MBPTDF", 1);
    devices[1].version++;
    scan(0, "MAPTDF", 1); /* Changed sibling invalidates the group. */
    devices[1].version--;
    first = second = -1;
    scan(0, "MBATDF", 0); /* No ghost when the receiver is silent. */
    CHECK(WritePrivateProfileStringW(L"DeviceProtection", L"RoutesV2", L"broken", ini));
    second = 51;
    scan(0, "MABPTDF", 1);

    /* Only the first scan publishes progress, even on a forced hotplug rescan. */
    octans_config_t cfg = {.ui_notify=receive};
    octans_engine_t *eng = octans_engine_create(&cfg);
    used = 0;
    CHECK(octans_engine_poll_background(eng, 1) == OCTANS_OK);
    CHECK(octans_engine_poll_background(eng, 1) == OCTANS_OK);
    CHECK(!strcmp(events, "BPMTDFBMTDF"));
    octans_engine_destroy(eng);
}

static void test_xinput_disconnect(void) {
    octans_config_t cfg = {0};
    size_t old = present;
    present = 0;
    octans_engine_t *eng = octans_engine_create(&cfg);
    octans_device_view_t v;
    const int replies[] = {1, 0, -1, 1}; /* connected, call failed, disconnected, reconnected */
    for (size_t i = 0; i < ARRAYSIZE(replies); ++i) {
        used = 0;
        mock_xinput = replies[i];
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && !strcmp(v.id, "xinput:slot1"));
        CHECK(v.source_removed == (mock_xinput == -1));
    }
    mock_xinput = 0;
    present = old;
    used = 0;
    octans_engine_destroy(eng);
}

static void test_discovery(const wchar_t *ini) {
    octans_config_t cfg = {.ui_notify=receive};
    mouse = 65;
    first = -1;
    second = 52;
    present = 1;
    CHECK(WritePrivateProfileStringW(L"DevicePoll", L"dev:04f3:eweadnx23pro", L"300", ini));
    octans_engine_t *eng = octans_engine_create(&cfg);
    CHECK(octans_engine_reload_intervals(eng, GetTickCount64()));
    CHECK(!octans_engine_poll_background(eng, 1));
    uint64_t due = octans_engine_next_poll(eng, GetTickCount64()+300000);
    CHECK(due <= GetTickCount64()+15000);
    int old = enumerations;
    used = 0;
    CHECK(!octans_engine_discover(eng, 1));
    CHECK(!used && old == enumerations);
    present = 3;
    topology_changed = 1;
    CHECK(!octans_engine_discover(eng, 1));
    CHECK(!strcmp(events, "BTDF"));
    CHECK(final_count == 2 && octans_engine_next_poll(eng, 0) == due);
    used = 0;
    CHECK(!octans_engine_discover(eng, 0));
    CHECK(!strcmp(events, "TDF"));
    partial = 1;
    present = 1;
    CHECK(!octans_engine_discover(eng, 0));
    octans_device_view_t v[2];
    CHECK(octans_engine_get_devices(eng, v, 2) == 2);
    CHECK(v[0].power_state != OCTANS_PWR_SLEEPING && v[1].power_state != OCTANS_PWR_SLEEPING);
    CHECK(!v[0].source_removed && !v[1].source_removed);
    partial = 0;
    CHECK(!octans_engine_poll(eng, 1));
    CHECK(octans_engine_get_devices(eng, v, 2) == 2);
    CHECK(v[0].source_removed == (v[0].kind == OCTANS_DEV_KEYBOARD));
    CHECK(v[1].source_removed == (v[1].kind == OCTANS_DEV_KEYBOARD));
    CHECK(v[0].source_removed != v[1].source_removed);
    present = 3;
    old = enumerations;
    CHECK(!octans_engine_discover(eng, 1) && old == enumerations);
    second = -1;
    CHECK(!octans_engine_discover(eng, 0) && old + 1 == enumerations);
    CHECK(octans_engine_get_devices(eng, v, 2) == 2 && v[0].source_removed != v[1].source_removed);
    second = 52;
    CHECK(!octans_engine_poll(eng, 1));
    CHECK(octans_engine_get_devices(eng, v, 2) == 2);
    CHECK(!v[0].source_removed && !v[1].source_removed);
    octans_engine_destroy(eng);
    CHECK(WritePrivateProfileStringW(L"DevicePoll", NULL, NULL, ini));

    eng = octans_engine_create(&cfg);
    invalidate = eng;
    used = 0;
    CHECK(octans_engine_poll_background(eng, 1) == OCTANS_ERR_IO);
    CHECK(events[used-1] == 'R' && !octans_engine_get_devices(eng, NULL, 0));
    invalidate = NULL;
    CHECK(!octans_engine_poll_background(eng, 1));
    CHECK(final_count == 2);
    first = 46;
    second = -1;
    CHECK(!octans_engine_poll_background(eng, 1));
    used = 0;
    CHECK(!octans_engine_poll_background(eng, 1));
    CHECK(!strcmp(events, "MBATDF"));
    used = 0;
    CHECK(!octans_engine_poll_background(eng, 1));
    CHECK(!strcmp(events, "MATDF"));
    octans_engine_destroy(eng);
}

static void test_routes(void) {
    octans_device_history_t history = {0};
    const octans_hid_info_t *h = devices+2;
    proto_entry_t table[] = {
        OCTANS_PROTO("New", "New", 0x3554, 0xFA09, 0xFF04, 0, -1, OCTANS_DEV_KEYBOARD,
                     OCTANS_CONN_DONGLE_24G, FAM_KEYBOARD, VAR_KB_MCHOSE_BY, TX_OUTPUT_INTR,
                     0x13, 20, 0x4A, CURVE_NONE, 0),
        OCTANS_PROTO("Old", "Old", 0x3554, 0xFA09, 0xFF04, 0, -1, OCTANS_DEV_KEYBOARD,
                     OCTANS_CONN_DONGLE_24G, FAM_KEYBOARD, VAR_KB_MCHOSE_BY, TX_OUTPUT_INTR,
                     0x13, 20, 0x4A, CURVE_NONE, PROTO_F_DRAIN_FIRST)
    };
    CHECK(octans_history_learn(&history, h, 1, 0, table+1, 0));
    CHECK(!octans_history_learn(&history, h, 1, 0, table+1, 0));
    CHECK(octans_history_preferred(&history, h, 1, 0, table+1, 1) == 1);
    CHECK(octans_history_preferred(&history, h, 1, 0, table, 2) == 2);
    CHECK(!octans_history_preferred(&history, h, 1, 0, table, 1));
    /* A listener or stop-on-timeout implementation promoted above an
     * ordinary candidate could suppress it entirely on silence. */
    proto_entry_t terminal = table[1];
    terminal.tx = TX_LISTEN;
    octans_device_history_t passive = {0};
    CHECK(octans_history_learn(&passive, h, 1, 0, &terminal, 0));
    proto_entry_t overlapping[] = {table[0], terminal};
    CHECK(!octans_history_preferred(&passive, h, 1, 0, overlapping, 2));
    table[0].tx = TX_LISTEN;
    CHECK(!octans_history_preferred(&history, h, 1, 0, table, 2));
    table[0].tx = TX_FEATURE;
    CHECK(!octans_history_preferred(&history, h, 1, 0, table, 2));
    octans_hid_info_t other = *h;
    wcscpy(other.path, L"second-unit");
    CHECK(!octans_history_preferred(&history, &other, 1, 0, table+1, 1));
    other = *h;
    other.open_error = 5;
    CHECK(!octans_history_learn(&history, &other, 1, 0, table, 0));
    other = *h;
    other.input_len++;
    CHECK(!octans_history_preferred(&history, &other, 1, 0, table+1, 1));
    octans_hid_info_t reversed[] = {devices[2], devices[1]};
    CHECK(octans_history_learn(&history, devices, 3, 2, table+1, 0));
    CHECK(octans_history_preferred(&history, reversed, 2, 0, table+1, 1) == 1);
    other = *h;
    wcscpy(other.serial, L"ZAPJ9238T");
    other.unique_usb_id = 1;
    CHECK(octans_history_learn(&history, &other, 1, 0, table+1, 123));
    wcscpy(other.path, L"moved");
    strcpy(other.group_key, "another-port");
    CHECK(octans_history_preferred(&history, &other, 1, 0, table+1, 1) == 1);
    CHECK(octans_history_lookup(&history, &other, 1, 0) == 123);
    octans_hid_info_t duplicate[2] = {other, other};
    strcpy(duplicate[1].group_key, "second-device");
    CHECK(!octans_history_preferred(&history, duplicate, 2, 0, table+1, 1));
    other.version++;
    CHECK(!octans_history_preferred(&history, &other, 1, 0, table+1, 1));
    other.version--;
    other.unique_usb_id = 0;
    CHECK(!octans_history_preferred(&history, &other, 1, 0, table+1, 1));

    /* A failed or cached round breaks the substitution streak. */
    CHECK(!octans_history_learn(&history, h, 1, 0, table, 0));
    CHECK(!octans_history_learn(&history, h, 1, 0, NULL, 0));
    CHECK(!octans_history_learn(&history, h, 1, 0, table, 0));
    CHECK(octans_history_learn(&history, h, 1, 0, table, 0));
    CHECK(octans_history_preferred(&history, h, 1, 0, table, 2) == 1);

    /* Fill all slots. Retain the oldest if still attached, evict an absent one. */
    memset(&history, 0, sizeof(history));
    other = *h;
    for (int i = 0; i < 64; ++i) {
        other.version = (uint16_t)i;
        CHECK(octans_history_learn(&history, &other, 1, 0, table+1, 10+i));
    }
    CHECK(!octans_history_learn(&history, devices, 3, 0, table, 0));
    octans_history_begin(&history, h, 1);
    CHECK(octans_history_learn(&history, devices, 3, 0, table, 0));
    CHECK(octans_history_lookup(&history, h, 1, 0) == 10);
    other.version = 1;
    CHECK(!octans_history_lookup(&history, &other, 1, 0));
    octans_proto_reading_t r = {.valid=1, .battery_percent=0};
    CHECK(octans_reading_is_live(&r));
    r.offline = 1;
    CHECK(!octans_reading_is_live(&r));
    r.offline = 0;
    r.asleep = 1;
    CHECK(!octans_reading_is_live(&r));
    r.asleep = 0;
    r.battery_percent = -1;
    CHECK(!octans_reading_is_live(&r));
}

static void test_late_device(void) {
    octans_config_t cfg = {.ui_notify=receive};
    octans_engine_t *eng = octans_engine_create(&cfg);
    mouse = -1;
    first = 45;
    second = 70;
    CHECK(!octans_engine_poll_background(eng, 1));
    CHECK(final_count == 1);
    used = 0;
    mouse = 64;
    CHECK(!octans_engine_discover(eng, 1));
    CHECK(!strcmp(events, "MTDF") && final_count == 2);
    used = 0;
    CHECK(!octans_engine_discover(eng, 1));
    CHECK(!used);
    octans_engine_destroy(eng);

    /* A second identical mouse plugged in mid-interval must not be
     * discarded as a duplicate of the sleeping/deferred first slot. */
    octans_hid_info_t saved = devices[1];
    present = 1;
    eng = octans_engine_create(&cfg);
    CHECK(!octans_engine_poll_background(eng, 1));
    devices[1] = devices[0];
    strcpy(devices[1].group_key, "second-mouse");
    wcscpy(devices[1].path, L"another-mouse");
    present = 2;
    used = 0;
    CHECK(!octans_engine_discover(eng, 0));
    CHECK(!strcmp(events, "ATDF"));
    octans_device_view_t v[2];
    CHECK(octans_engine_get_devices(eng, v, 2) == 2);
    CHECK(strcmp(v[0].id, v[1].id) && v[0].battery_percent + v[1].battery_percent == 109);
    CHECK(!octans_engine_poll(eng, 1) && final_count == 2);
    octans_engine_destroy(eng);
    /* A partial snapshot must not associate the second unit with the
     * first one's alias or pinned ID while the other reading is pending. */
    octans_engine_t *both = octans_engine_create(&cfg);
    used = preview_count = 0;
    CHECK(!octans_engine_poll_background(both, 1));
    CHECK(final_count == 2 && preview_count != 1);
    octans_engine_destroy(both);
    devices[1] = saved;
    present = 3;
}

static void test_reconnect(const wchar_t *ini) {
    octans_config_t cfg = {.ui_notify=receive};
    const wchar_t *id = L"dev:04f3:eweadnx23pro";
    CHECK(WritePrivateProfileStringW(L"DevicePoll", id, L"300", ini));
    present = 1;
    mouse = 61;
    octans_engine_t *eng = octans_engine_create(&cfg);
    CHECK(octans_engine_reload_intervals(eng, GetTickCount64()));
    CHECK(!octans_engine_poll_background(eng, 1));
    present = 0;
    CHECK(!octans_engine_discover(eng, 0));
    present = 1;
    mouse = 83;
    used = 0;
    CHECK(!octans_engine_discover(eng, 0));
    CHECK(!strcmp(events, "MTDF"));
    octans_device_view_t v[2];
    CHECK(octans_engine_get_devices(eng, v, 2) == 1 && v[0].battery_percent == 83 &&
          v[0].power_state == OCTANS_PWR_DISCHARGING);

    /* Remove + reinsert within the debounce window, no net path change. */
    mouse = 84;
    used = 0;
    octans_engine_note_arrival(eng, L"MOUSE");
    octans_engine_note_arrival(eng, L"mouse");
    CHECK(!octans_engine_discover(eng, 0));
    CHECK(!strcmp(events, "MTDF"));
    CHECK(octans_engine_get_devices(eng, v, 2) == 1 && v[0].battery_percent == 84);
    used = 0;
    CHECK(!octans_engine_discover(eng, 0) && !strcmp(events, "TDF"));

    /* A newly attached interface may be listed before Windows permits
     * querying its capabilities. Its path need not change when it is ready. */
    present = 3;
    first = second = -1;
    devices[1].open_error = ERROR_ACCESS_DENIED;
    devices[1].usage_page = 0;
    CHECK(!octans_engine_discover(eng, 0));
    devices[1].open_error = 0;
    devices[1].usage_page = 0xFF02;
    first = 77;
    used = 0;
    CHECK(!octans_engine_poll_background(eng, 0));
    CHECK(strchr(events, 'A') && !strchr(events, 'M') && final_count == 2);
    octans_engine_destroy(eng);
    CHECK(WritePrivateProfileStringW(L"DevicePoll", id, NULL, ini));

    /* An unrelated device change during startup must not cancel the one
     * pending recheck for a remembered, temporarily silent receiver. */
    eng = octans_engine_create(&cfg);
    mouse = -1;
    CHECK(!octans_engine_poll_background(eng, 1));
    CHECK(final_count == 1);
    mouse = 49;
    used = 0;
    CHECK(!octans_engine_discover(eng, 0));
    CHECK(!octans_engine_discover(eng, 1));
    CHECK(strchr(events, 'M') && final_count == 2);
    octans_engine_destroy(eng);
}

static void test_auto(const wchar_t *dir) {
    octans_hid_info_t h[2] = {
        {.vid=0x7777, .pid=0x1111, .usage_page=0xff02, .usage=2, .input_len=17, .output_len=17,
         .path=L"port1", .group_key="group1", .interface_num=2, .product=L"Test Mouse"}
    };
    h[1] = h[0];
    wcscpy(h[1].path, L"port2");
    strcpy(h[1].group_key, "group2");
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%ls\\devices.ini", dir);
    octans_user_rule_t rules[4];
    octans_broad_pending_t pending = {.count=2, .hits={
        {0, OCTANS_DEV_MOUSE, VAR_COMPX_A_OUTPUT}, {1, OCTANS_DEV_MOUSE, VAR_COMPX_A_OUTPUT}}};
    CHECK(octans_broad_save(path, h, &pending, 2));
    CHECK(octans_user_rules_load_file(path, rules, 4) == 2);
    CHECK(strcmp(rules[0].section, rules[1].section));
    CHECK(octans_broad_rule_allowed(rules, h, 2, 0));
    CHECK(!octans_broad_rule_allowed(rules, h, 2, 1));
    h[0].input_len++;
    CHECK(!octans_broad_rule_allowed(rules, h, 2, 0));
    h[0].input_len--;
    wchar_t section[64];
    MultiByteToWideChar(CP_UTF8, 0, rules[0].section, -1, section, 64);
    CHECK(WritePrivateProfileStringW(section, L"auto", L"0", path));
    CHECK(!octans_broad_save(path, h, &pending, 2));
    CHECK(!GetPrivateProfileIntW(section, L"auto", 1, path));
    strcpy(rules[0].section, "Auto_7777_1111");
    CHECK(!octans_broad_rule_allowed(rules, h, 2, 0));
    CHECK(octans_broad_rule_allowed(rules, h, 1, 0));
    h[0].is_system_exclusive = 1;
    CHECK(!octans_broad_rule_allowed(rules, h, 1, 0));
    CHECK(octans_user_rules_parse_text(L"[auto]\nvid=7777\nproto=compx_a\nauto=1\n"
                                       L"[user]\nvid=7777\nproto=compx_b\n", rules, 1) == 1);
    CHECK(!strcmp(rules[0].section, "user"));
    DeleteFileW(path);
}

static void test_a7_dock(void) {
    /* Reproduce the ordering in the 3837:1018 capture: the dock enumerates
     * first, then a non-battery collection, then the actual receiver. */
    devices[0] = (octans_hid_info_t){.vid=0x3837, .pid=0x1012, .usage_page=0xFF00, .usage=1,
        .input_len=65, .output_len=65, .interface_num=-1, .product=L"MCHOSE MagDock",
        .path=L"dock", .group_key="dock"};
    devices[1] = (octans_hid_info_t){.vid=0x3837, .pid=0x1018, .version=6,
        .usage_page=0xFF0B, .usage=0xC4, .input_len=61, .output_len=61, .feature_len=61,
        .interface_num=2, .product=L"MCHOSE A7 V3 Ultra+", .path=L"aux", .group_key="a7"};
    devices[2] = devices[1];
    devices[2].usage_page = 0xFF01;
    devices[2].usage = 1;
    devices[2].input_len = devices[2].output_len = devices[2].feature_len = 64;
    wcscpy(devices[2].path, L"battery");
    present = 3;
    mouse = first = -1;
    second = 39;
    scan(0, "BPTDF", 1);
    octans_config_t cfg = {.ui_notify=receive};
    octans_engine_t *eng = octans_engine_create(&cfg);
    present = 0;
    CHECK(!octans_engine_poll_background(eng, 1));
    present = 3;
    used = preview_count = 0;
    invalidate = eng;
    CHECK(octans_engine_discover(eng, 0) == OCTANS_ERR_IO);
    invalidate = NULL;
    CHECK(!strcmp(events, "BPTR") && !octans_engine_get_devices(eng, NULL, 0));
    used = preview_count = 0;
    CHECK(!octans_engine_discover(eng, 0));
    CHECK(!strcmp(events, "BPTDF") && preview_count == 1);
    octans_device_view_t v[2];
    CHECK(octans_engine_get_devices(eng, v, 2) == 1 && v[0].battery_percent == 39);
    used = 0;
    second = 42;
    invalidate = eng;
    octans_engine_note_arrival(eng, L"battery");
    CHECK(octans_engine_discover(eng, 0) == OCTANS_ERR_IO);
    invalidate = NULL;
    CHECK(!strcmp(events, "BPTP"));
    CHECK(octans_engine_get_devices(eng, v, 2) == 1 && v[0].battery_percent == 39);
    octans_engine_destroy(eng);
}

static void test_rose_budsfeel(void) {
    octans_config_t cfg = {0};
    octans_engine_t *eng = octans_engine_create(&cfg);
    octans_device_view_t v;
    present = 0;
    rose_online = rose_success = 1;
    CHECK(!octans_engine_poll(eng,1) && octans_engine_get_devices(eng,&v,1)==1);
    CHECK(!strcmp(v.id,"bt:001122334455") && v.kind==OCTANS_DEV_EARBUDS && v.battery_percent==99);
    CHECK(v.battery_parts && v.battery_left==99 && v.battery_right==-1 && v.battery_case==-1);
    uint64_t at = v.updated_ms;
    CHECK(!octans_engine_poll_background(eng,1) && octans_engine_get_devices(eng,&v,1)==1);
    CHECK(rose_queries==1 && v.cached_reading && v.updated_ms==at && v.battery_percent==99);
    rose_success = 0;
    CHECK(!octans_engine_poll(eng,1) && octans_engine_get_devices(eng,&v,1)==1);
    CHECK(rose_queries==2 && v.cached_reading && v.updated_ms==at && v.battery_percent==99);
    rose_online = 0;
    CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,&v,1));
    rose_online = 1;
    CHECK(!octans_engine_poll(eng,1) && octans_engine_get_devices(eng,&v,1)==1);
    CHECK(rose_queries==3 && v.battery_percent==90 && !v.battery_parts && !v.is_low_battery);
    SetEvent(stop);
    CHECK(octans_engine_poll(eng,1)==OCTANS_ERR_IO && rose_queries==3);
    ResetEvent(stop);
    rose_success = 1;
    CHECK(!octans_engine_poll(eng,1) && octans_engine_get_devices(eng,&v,1)==1);
    CHECK(rose_queries==4 && v.battery_percent==99 && v.battery_parts && !v.cached_reading);
    rose_online = 0;
    octans_engine_destroy(eng);
}

static void test_g435(void) {
    CHECK(octans_proto_skip_generic(0x046D, 0x0ACB));
    CHECK(!octans_proto_skip_generic(0x046D, 0x0ADF));
    octans_config_t cfg = {.ui_notify=receive};
    octans_engine_t *eng = octans_engine_create(&cfg);
    present = 0;
    const int levels[] = {60, 60, 80, 80};
    for (size_t i = 0; i < ARRAYSIZE(levels); ++i) {
        g435_level = levels[i];
        CHECK(octans_engine_poll(eng, 1) == OCTANS_OK);
        octans_device_view_t v[2] = {0};
        CHECK(octans_engine_get_devices(eng, v, 2) == 1);
        CHECK(v[0].conn == OCTANS_CONN_BLUETOOTH && v[0].kind == OCTANS_DEV_HEADSET);
        CHECK(v[0].battery_percent == g435_level && v[0].power_state != OCTANS_PWR_CHARGING);
    }
    g435_level = 0;
    octans_engine_destroy(eng);
}

static void test_receiver_io(void) {
    octans_config_t cfg = {0};
    octans_device_view_t v[2] = {0};
    replay = 1;
    present = 1;
    devices[0] = (octans_hid_info_t){.vid=0x258A, .pid=0x01BB, .version=0x0112,
        .usage_page=0xFF02, .usage=2, .interface_num=1, .input_len=20, .output_len=20,
        .path=L"k98", .group_key="k98", .manufacturer=L"SINOWEALTH", .product=L"2.4G Wireless Receiver"};
    for (scenario = K98_PRO; scenario <= NO_REPLY; ++scenario) {
        octans_engine_t *eng = octans_engine_create(&cfg);
        identities = 0;
        for (int poll = 0; poll < 2; ++poll) {
            CHECK(!octans_engine_poll(eng, !poll));
            CHECK(octans_engine_get_devices(eng, v, 2) == 1);
            CHECK(v[0].battery_percent == 98 && !strcmp(v[0].id, "dev:258a:24gwirelessreceiver"));
            CHECK(!wcscmp(v[0].name, scenario == K98_PRO ? L"KZZI K98 Pro" : devices[0].product));
            CHECK(identities == 1);
        }
        if (scenario == K98_PRO) {
            scenario = OTHER_MODEL;
            CHECK(!octans_engine_poll(eng, 1));
            CHECK(octans_engine_get_devices(eng, v, 2) == 1 && identities == 2);
            CHECK(!wcscmp(v[0].name, devices[0].product));
            scenario = K98_PRO;
        }
        octans_engine_destroy(eng);
    }
    /* #294: suppress both the battery and the extra identity request,
     * even after re-enumerating the shared 01BB receiver. */
    octans_hid_info_t saved = devices[1];
    devices[1]=(octans_hid_info_t){.vid=0x258A,.pid=0x01BB,.usage_page=1,.usage=6,
        .path=L"keys",.group_key="k98",.is_system_exclusive=1};
    present=2;
    scenario=K98_PRO;
    identities=0;
    octans_engine_t *kb=octans_engine_create(&cfg);
    CHECK(!octans_engine_poll_background(kb,1) && identities==1);
    CHECK(octans_engine_get_devices(kb,v,2)==1 && v[0].battery_percent==98);
    uint64_t kb_stamp=v[0].updated_ms;
    int before_opens=opens;
    CHECK(!octans_engine_poll_background(kb,1) && opens==before_opens);
    CHECK(octans_engine_get_devices(kb,v,2)==1 && v[0].cached_reading &&
          v[0].updated_ms==kb_stamp && v[0].battery_percent==98);
    octans_kbd_activity_note(octans_hotplug_path_key(L"keys"),GetTickCount64());
    CHECK(!octans_engine_poll_background(kb,1) && opens>before_opens);
    CHECK(octans_engine_get_devices(kb,v,2)==1 && !v[0].cached_reading);
    octans_engine_destroy(kb);
    octans_kbd_activity_sync(NULL,0,NULL);
    devices[1]=saved;
    present=1;
    int prior_ids=identities;
    devices[0].version++;
    CHECK(!octans_proto_is_k98_pro(&devices[0]));
    devices[0].version--;
    devices[0].is_system_exclusive = 1;
    CHECK(!octans_proto_is_k98_pro(&devices[0]) && identities == prior_ids);

    devices[0] = (octans_hid_info_t){.vid=0x04B4, .pid=0x2412, .version=0x0100,
        .usage_page=0xFFA0, .usage=1, .interface_num=2, .input_len=32, .output_len=32,
        .path=L"dw3", .group_key="dw3", .manufacturer=L"Flydigi", .product=L"Flydigi Direwolf 3"};
    CHECK(!queues);
    const octans_hid_info_t ctl = devices[0];
    octans_hid_info_t vendor = ctl;
    vendor.usage_page = 0xFFEE;
    vendor.interface_num = 3;
    vendor.usage = 0;
    vendor.input_len = vendor.output_len = vendor.feature_len = 64;
    wcscpy(vendor.path, L"vendor");
    devices[1] = ctl;
    devices[1].interface_num = 0;
    devices[1].usage_page = 1;
    devices[1].usage = 5;
    devices[1].input_len = 10;
    devices[1].output_len = 0;
    wcscpy(devices[1].path, L"gamepad");
    present = 3;
    for (int order = 0; order < 2; ++order)
    for (int silent = 0; silent <= 1; ++silent) {
        devices[order * 2] = ctl;
        devices[2 - order * 2] = vendor;
        octans_engine_t *eng = octans_engine_create(&cfg);
        scenario = silent ? NO_REPLY : 0;
        queues = heartbeats = 0;
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(queues == 1 && heartbeats == 1 && packets == 241);
        CHECK(octans_engine_get_devices(eng, v, 2) == (size_t)!silent);
        if (!silent) CHECK(v[0].battery_percent == 80 && v[0].conn == OCTANS_CONN_DONGLE_24G);
        octans_engine_destroy(eng);
    }
    present = 1;
    devices[0] = vendor;
    octans_engine_t *eng = octans_engine_create(&cfg);
    queues = heartbeats = 0;
    CHECK(!octans_engine_poll(eng, 1) && !heartbeats && !queues);
    CHECK(opens == closes);
    octans_engine_destroy(eng);
    replay = 0;
}

static void check_delayed_status(uint16_t pid, const wchar_t *ini) {
    const octans_hid_info_t original = devices[0];
    present = replay = 1;
    devices[0] = (octans_hid_info_t){.vid=0x24AE,.pid=pid,.usage_page=0xFF00,.usage=2,
        .input_len=19,.output_len=19,.path=L"vt7s",.group_key="vt7s",.product=L"Vt7s V2"};
    opens = closes = packets = 0;
    octans_engine_t *eng = octans_engine_create(NULL);
    octans_device_view_t v;
    CHECK(!octans_engine_poll(eng, 1));
    CHECK(octans_engine_get_devices(eng, &v, 1) == 0 && opens == 1 && !closes);
    CHECK(!octans_engine_poll_background(eng, 0) && packets == 1 && !closes);
    CHECK(!octans_engine_poll_background(eng, 1));
    CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == 80);
    CHECK(!octans_engine_poll_background(eng, 1));
    CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.power_state == OCTANS_PWR_DISCHARGING);
    CHECK(opens == 1 && !closes && packets == 4);
    wchar_t key[64];
    CHECK(v.query_selectable && MultiByteToWideChar(CP_UTF8,0,v.id,-1,key,64));
    CHECK(WritePrivateProfileStringW(L"DeviceQuery",key,L"1",ini));
    octans_engine_reload_intervals(eng,GetTickCount64());
    uint64_t sample = v.updated_ms;
    merge_time = sample + 119999;
    CHECK(!octans_engine_poll_background(eng,1) && packets==5);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.power_state==OCTANS_PWR_DISCHARGING);
    merge_time = sample + 120000;
    CHECK(!octans_engine_poll_background(eng,1) && packets==6);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.power_state==OCTANS_PWR_SLEEPING &&
          v.updated_ms==sample);
    CHECK(WritePrivateProfileStringW(L"DeviceQuery",key,L"2",ini));
    octans_engine_reload_intervals(eng,GetTickCount64());
    merge_time = sample + OCTANS_ASLEEP_KEEP_MS;
    CHECK(!octans_engine_poll_background(eng,1) && packets==6);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.cached_reading && v.battery_percent==80);
    ++merge_time;
    CHECK(!octans_engine_poll_background(eng,1) && packets==6);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.power_state==OCTANS_PWR_UNKNOWN &&
          v.battery_percent==-1 && v.updated_ms==sample && v.query_selectable);
    present=0;
    CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,&v,1));
    present=1;
    merge_time=0;
    CHECK(WritePrivateProfileStringW(L"DeviceQuery",NULL,NULL,ini));
    octans_engine_destroy(eng);
    CHECK(closes == 1);
    replay = 0;
    devices[0] = original;
}

/* Age the sample instead of waiting five minutes. These paths use the
 * same real 42/43 frames and HID mocks as the full engine replay below. */
static void test_puck_expiry(const octans_hid_info_t *info) {
    const proto_entry_t *entry = NULL;
    for (size_t i=0; i<g_protocols_count; ++i)
        if (g_protocols[i].variant == VAR_INDEP_STEAM_2025 &&
            octans_proto_matches_iface(&g_protocols[i],info)) entry = &g_protocols[i];
    CHECK(entry != NULL);
    if (!entry) return;
    octans_proto_reading_t cache = {0}, out;
    uint64_t stamp = 0;
    puck_packet=2; puck_index=0;
    CHECK(octans_proto_poll_puck(entry,info,250,&cache,&stamp,&out));
    CHECK(cache.valid && out.battery_percent==95 && !out.cached_reading);
    stamp -= 30000;
    uint64_t sample = stamp;
    puck_packet=puck_index=0;
    CHECK(octans_proto_poll_puck(entry,info,250,&cache,&stamp,&out));
    CHECK(out.cached_reading && stamp==sample && out.battery_percent==95);
    stamp = GetTickCount64() - OCTANS_ASLEEP_KEEP_MS - 1;
    puck_index=0;
    CHECK(!octans_proto_poll_puck(entry,info,250,&cache,&stamp,&out));
    CHECK(!cache.valid && !out.valid && out.battery_percent < 0);
    /* A charging report before power-off must not leak into the next wake. */
    puck_packet=4; puck_index=0;
    CHECK(octans_proto_poll_puck(entry,info,250,&cache,&stamp,&out));
    CHECK(out.power_state == OCTANS_PWR_CHARGING && out.battery_percent == 72);
    stamp = GetTickCount64() - 7200000ULL;
    puck_packet=1; puck_index=0;
    CHECK(!octans_proto_poll_puck(entry,info,250,&cache,&stamp,&out));
    puck_packet=puck_index=0;
    CHECK(!octans_proto_poll_puck(entry,info,250,&cache,&stamp,&out));
    CHECK(!cache.valid && !out.valid && out.battery_percent < 0 &&
          out.power_state != OCTANS_PWR_CHARGING);
    puck_packet=2; puck_index=0;
    CHECK(octans_proto_poll_puck(entry,info,250,&cache,&stamp,&out));
    CHECK(!out.cached_reading && out.battery_percent==95 && out.power_state==OCTANS_PWR_DISCHARGING);
}

static void test_puck_activity(void) {
    octans_hid_info_t old = devices[0];
    present = replay = 1;
    devices[0] = (octans_hid_info_t){.vid=0x28DE,.pid=0x1304,.interface_num=2,
        .usage_page=0xFF00,.usage=1,.input_len=54,.output_len=64,.feature_len=64,
        .group_key="puck",.path=L"puck",.product=L"Steam Controller Puck"};
    octans_engine_t *eng = octans_engine_create(NULL);
    octans_device_view_t v;
    test_puck_expiry(&devices[0]);
    opens = closes = puck_index = puck_packet = 0;
    CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,&v,1));
    puck_packet=3; puck_index=0;
    CHECK(!octans_engine_poll(eng,1) && puck_index==3);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.battery_percent==95 && !v.cached_reading);
    CHECK(!v.query_selectable); /* Puck MI2..5 share a single receiver and channel. */
    uint64_t stamp=v.updated_ms;
    puck_packet=0; puck_index=0;
    CHECK(!octans_engine_poll_background(eng,1));
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.battery_percent==95 &&
          v.power_state==OCTANS_PWR_DISCHARGING && v.cached_reading && v.updated_ms==stamp);
    puck_packet=1; puck_index=0;
    CHECK(!octans_engine_poll_background(eng,1));
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.power_state==OCTANS_PWR_SLEEPING);
    puck_packet=0; puck_index=0;
    CHECK(!octans_engine_poll_background(eng,1));
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.cached_reading &&
          v.power_state==OCTANS_PWR_DISCHARGING && v.updated_ms==stamp);
    puck_packet=2; puck_index=0;
    CHECK(!octans_engine_poll_background(eng,1));
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && !v.cached_reading && v.battery_percent==95);
    CHECK(!v.query_selectable);
    present=0;
    CHECK(!octans_engine_poll_background(eng,1));
    present=1; puck_packet=puck_index=0;
    CHECK(!octans_engine_poll_background(eng,1));
    CHECK(!octans_engine_get_devices(eng,&v,1) || v.power_state==OCTANS_PWR_SLEEPING);
    octans_engine_destroy(eng);
    CHECK(opens==closes);
    devices[0]=old; replay=0;
}

static int property_reads, property_pct;
int __wrap_octans_usb_battery(const octans_hid_info_t *info) {
    CHECK(info->vid == 0x1EA7 || info->vid == 0x0D8C || octans_ths319pro(info) ||
          octans_ganss_b5_receiver(info) || octans_gm55_receiver(info));
    ++property_reads;
    return property_pct;
}

static void test_windows_battery(void) {
    octans_hid_info_t original = devices[0];
    int old_mouse = mouse;
    mouse = -1;
    present = 1;
    for (int headset=0; headset<3; ++headset) {
        devices[0] = headset==2 ? (octans_hid_info_t){.vid=0x4C4A,.pid=0x4455,.version=0x0100,
            .interface_num=3,.usage_page=0xFF02,.usage=2,.input_len=65,.output_len=65,
            .group_key="ths",.path=L"headset",.manufacturer=L"THI Headphone",.product=L"THS-319PRO"} :
            headset ? (octans_hid_info_t){.vid=0x0D8C,.pid=0x0334,.version=0x0100,
            .interface_num=3,.usage_page=0xFF02,.usage=2,.input_len=64,.output_len=64,
            .group_key="v11",.path=L"headset",.product=L"iKF-V11 Max"} :
            (octans_hid_info_t){.vid=0x1EA7,.pid=0x0907,.version=0x0300,.interface_num=1,
            .usage_page=0xFF00,.usage=0x50,.input_len=65,.output_len=65,.group_key="gk",
            .path=L"keyboard",.manufacturer=L"SEMITE",.product=L"USB-HID Gaming Keyboar"};
        octans_engine_t *eng=octans_engine_create(NULL);
        octans_device_view_t v;
        property_reads=0;
        property_pct=-1;
        CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,&v,1));
        property_pct=255;
        CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,&v,1));
        property_pct=62;
        CHECK(!octans_engine_poll(eng,1) && octans_engine_get_devices(eng,&v,1)==1);
        CHECK(v.battery_percent==62 && v.kind==(headset ? OCTANS_DEV_HEADSET : OCTANS_DEV_KEYBOARD));
        if (headset==2) {
            CHECK(!wcscmp(v.name,L"THS-319PRO") && v.power_state==OCTANS_PWR_UNKNOWN);
            CHECK(octans_proto_skip_generic_iface(devices));
            octans_hid_info_t other = devices[0];
            wcscpy(other.product,L"THS-319MAX");
            CHECK(!octans_ths319pro(&other));
            other = devices[0];
            other.is_bluetooth=1;
            CHECK(!octans_ths319pro(&other));
            other = devices[0];
            other.is_system_exclusive=1;
            CHECK(!octans_ths319pro(&other));
        }
        devices[0].interface_num++;
        CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,&v,1));
        CHECK(property_reads==3);
        octans_engine_destroy(eng);
    }
    devices[0]=original;
    mouse=old_mouse;
}

static void test_windows_only_receivers(void) {
    octans_hid_info_t saved = devices[0];
    present = replay = 1;
    for (int epz=0; epz<2; ++epz) {
        devices[0] = epz ? (octans_hid_info_t){.vid=0x1024,.pid=0x8087,.version=0x0100,
            .interface_num=3,.usage_page=0x008C,.usage=1,.input_len=64,.output_len=64,
            .group_key="epz",.path=L"audio",.manufacturer=L"Generic",.product=L"EPZ GM55"} :
            (octans_hid_info_t){.vid=0x05AC,.pid=0x024F,.version=0x0200,.interface_num=2,
            .usage_page=0xFFB5,.usage=1,.input_len=8,.output_len=8,
            .group_key="b5",.path=L"keyboard",.product=L"USB Dongle"};
        CHECK(octans_proto_skip_generic_iface(devices));
        octans_engine_t *eng=octans_engine_create(NULL);
        octans_device_view_t v;
        property_reads=opens=closes=vendor_writes=0;
        const int values[]={-1,0,255,101,1,100};
        for (size_t n=0; n<ARRAYSIZE(values); ++n) {
            property_pct=values[n];
            CHECK(!octans_engine_poll(eng,1));
            CHECK(octans_engine_get_devices(eng,&v,1)==(n>=4));
            if (n>=4) {
                CHECK(v.battery_percent==property_pct && v.power_state==OCTANS_PWR_UNKNOWN);
                CHECK(v.kind==(epz ? OCTANS_DEV_HEADSET : OCTANS_DEV_KEYBOARD));
                CHECK(!wcscmp(v.name,devices[0].product));
            }
        }
        property_pct=-1;
        CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,&v,1));
        property_pct=80;
        devices[0].product[0]=L'X';
        CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,&v,1));
        CHECK(property_reads==7 && !opens && !vendor_writes);
        octans_engine_destroy(eng);
    }
    devices[0]=saved;
    replay=0;
}

/* #310/#312/#313. No system battery was established for these receivers.
 * Even a positive mock must not create a card or enable generic probes. */
static void test_unmatched_audio_receivers(void) {
    static const octans_hid_info_t samples[] = {
        {.vid=0x3654,.pid=0x4255,.version=0x0100,.interface_num=3,
            .usage_page=0xFF02,.usage=2,.input_len=64,.output_len=64,
            .group_key="g3",.path=L"audio",.manufacturer=L"Jieli Technology",.product=L"DaiLing G3"},
        {.vid=0x0D8C,.pid=0x035B,.version=0x0100,.interface_num=3,
            .usage_page=0xFF02,.usage=2,.input_len=65,.output_len=65,
            .group_key="ths",.path=L"audio",.manufacturer=L"THI Headphone",.product=L"THS326"},
        {.vid=0x35BB,.pid=0xA209,.version=0x0100,.interface_num=3,
            .usage_page=0xFF02,.usage=2,.input_len=64,.output_len=64,
            .group_key="g2",.path=L"audio",.manufacturer=L"Jieli Technology",.product=L"HECATE G2无线版"}
    };
    octans_hid_info_t saved=devices[0];
    int old_pct=property_pct;
    present=replay=1;
    for (size_t i=0; i<ARRAYSIZE(samples); ++i) {
        devices[0]=samples[i];
        CHECK(octans_proto_skip_generic_iface(devices));
        int matches=0;
        for (size_t j=0;j<g_protocols_count;++j)
            matches+=octans_proto_matches_iface(g_protocols+j,devices);
        CHECK(!matches);
        octans_user_rule_t auto_rule={.vid=devices[0].vid,.pid=devices[0].pid,
            .usage_page=0xFF02,.usage=2,.interface_num=3,.template_variant=VAR_JIELI_TLV,.is_auto=1};
        CHECK(!octans_broad_rule_allowed(&auto_rule,devices,1,0));
        octans_hid_info_t other=devices[0];
        other.product[0]=L'X';
        CHECK(!octans_proto_skip_generic_iface(&other));
        other=devices[0]; other.version++;
        CHECK(!octans_proto_skip_generic_iface(&other));
        other=devices[0]; other.interface_num++;
        CHECK(!octans_proto_skip_generic_iface(&other));
        other=devices[0]; other.manufacturer[0]=L'X';
        CHECK(!octans_proto_skip_generic_iface(&other));

        octans_engine_t *eng=octans_engine_create(NULL);
        octans_device_view_t v;
        property_reads=opens=vendor_writes=0;
        property_pct=77;
        CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,&v,1));
        CHECK(!property_reads && !opens && !vendor_writes);
        octans_engine_destroy(eng);
    }
    property_pct=old_pct;
    devices[0]=saved;
    replay=0;
}

static void test_vendor_identity(void) {
    octans_hid_info_t old=devices[0];
    size_t saved=present;
    replay=present=1;
    opens=closes=0;
    for (int atk=0;atk<2;++atk) {
        devices[0]=(octans_hid_info_t){.vid=atk?0x373B:0x0B05,.pid=atk?0x11D9:0x1CAC,
            .interface_num=atk?1:3,.usage_page=atk?0xFF04:0xFF00,.usage=atk?2:1,
            .input_len=atk?17:64,.output_len=atk?17:64,.group_key="vendor",.path=L"vendor"};
        const proto_entry_t *e=NULL;
        for (size_t j=0;j<g_protocols_count;++j)
            if (octans_proto_matches_iface(&g_protocols[j],devices)) { e=&g_protocols[j]; break; }
        CHECK(e!=NULL);
        int16_t cache=0;
        for (cetra_mask=-1;e && cetra_mask<=3;++cetra_mask) {
            octans_proto_reading_t r;
            CHECK(octans_proto_query_iface_cached(e,devices,devices,1,0,0,&cache,&r));
            if (atk) {
                CHECK(model_reads==1 && r.merge_by_stable_id && r.battery_percent==68);
                CHECK(!wcscmp(r.name,L"ATK F1 Ultimate 2.0"));
            } else {
                CHECK(r.battery_percent==75 && r.battery_case==99);
                CHECK(r.power_state==(cetra_mask<0 ? OCTANS_PWR_UNKNOWN :
                      cetra_mask==3 ? OCTANS_PWR_CHARGING : OCTANS_PWR_DISCHARGING));
            }
        }
    }
    CHECK(opens==10 && opens==closes);
    devices[0]=old;
    present=saved;
    replay=0;
}

static void test_cx_missing_identity(void) {
    octans_hid_info_t h[3] = {
        {.vid=0x3554,.pid=0xFA09,.interface_num=1,.usage_page=0xFF02,.usage=2,
         .input_len=20,.output_len=20,.group_key="same",.path=L"hid#dev#one&0001#x",
         .manufacturer=L"CX",.product=L"2.4G Wireless Receiver"},
        {.vid=0x3554,.pid=0xFA09,.interface_num=1,.usage_page=0xFF04,.usage=2,
         .feature_len=8,.group_key="same",.path=L"hid#dev#one&0002#x"}
    };
    h[2]=h[0];
    wcscpy(h[2].path,L"hid#dev#two&0001#x");
    wcscpy(h[2].manufacturer,L"Compx");
    uint8_t policy[3];
    octans_proto_classify_fa09(h,1,policy);
    CHECK(policy[0] == FA09_K98);
    const int replies[] = {-1, 7, 8};
    for (int i=0; i<3; ++i) {
        identity_result = replies[i];
        octans_proto_classify_fa09(h,3,policy);
        CHECK(policy[0] == FA09_K98 && policy[1] == FA09_SKIP && policy[2] == FA09_DEFAULT);
    }
    CHECK(identity_reads == 3);
    h[0].version = 0x0102;
    identity_result = 8;
    identity_k1 = 1;
    octans_proto_classify_fa09(h,3,policy);
    CHECK(policy[0] == FA09_DEFAULT && policy[2] == FA09_DEFAULT);
    h[0].version = 0;
    octans_proto_classify_fa09(h,3,policy);
    CHECK(policy[0] == FA09_K98 && policy[2] == FA09_DEFAULT);
    identity_result = identity_k1 = 0;
    devices[0]=h[0];
    wcscpy(h[0].path,L"bad");
    octans_proto_classify_fa09(h,3,policy);
    CHECK(policy[0] == FA09_K98 && policy[1] == FA09_SKIP && policy[2] == FA09_DEFAULT);
    present=replay=1;
    packets=opens=closes=0;
    octans_engine_t *eng=octans_engine_create(NULL);
    CHECK(!octans_engine_poll(eng,1));
    CHECK(!octans_engine_poll_background(eng,1));
    CHECK(!octans_engine_poll(eng,1));
    octans_engine_destroy(eng);
    CHECK(opens && opens==closes);
    replay=0;
}

static void test_mchose_silent_keyboard(int g98) {
    devices[0]=(octans_hid_info_t){
        .vid=0x41E4,.pid=g98 ? 0x2004 : 0x2001,.version=0x0114,
        .interface_num=1,.usage_page=0xFF02,.usage=2,.input_len=20,.output_len=20,
        .group_key="by",.path=L"hid#dev#one&0001#x",
        .manufacturer=L"SINOWEALTH",.product=L"MCHOSE 2.4G Wireless"};
    replay=present=1;
    opens=closes=by_writes=by_reply=0;
    by_query=g98 ? 1 : 2;
    octans_engine_t *eng=octans_engine_create(NULL);
    octans_device_view_t v;
    const uint64_t old=GetTickCount64()-OCTANS_ASLEEP_KEEP_MS-1000;
    merge_time=old;
    by_event=g98 ? 0 : 5; by_value=94; by_flags=0;
    CHECK(!octans_engine_poll_background(eng,1));
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.battery_percent==94 &&
          v.updated_ms==old && !v.query_selectable);
    merge_time=0;
    for (int i=0;i<3;++i) {
        CHECK(!octans_engine_poll_background(eng,i!=0));
        /* An immediate non-forced tick may be deferred by the scheduler. */
        CHECK(octans_engine_get_devices(eng,&v,1)==1 && (!i || v.cached_reading) &&
              v.battery_percent==94 && v.updated_ms==old && v.power_state==OCTANS_PWR_DISCHARGING);
    }
    /* An expired sleep is not shown. An online-only event can still restore it. */
    merge_time=old;
    by_event=2; by_value=0;
    CHECK(!octans_engine_poll_background(eng,1));
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.power_state==OCTANS_PWR_SLEEPING);
    merge_time=0;
    CHECK(!octans_engine_poll_background(eng,1) && !octans_engine_get_devices(eng,&v,1));
    by_event=2; by_value=1;
    CHECK(!octans_engine_poll_background(eng,1));
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.battery_percent==94 &&
          v.power_state==OCTANS_PWR_DISCHARGING);
    merge_time=old;
    by_event=5; by_value=95; by_flags=16;
    CHECK(!octans_engine_poll_background(eng,1));
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.power_state==OCTANS_PWR_CHARGING);
    merge_time=0;
    CHECK(!octans_engine_poll_background(eng,1) && !octans_engine_get_devices(eng,&v,1));
    by_event=5; by_flags=0;
    CHECK(!octans_engine_poll_background(eng,1));
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.battery_percent==95);
    CHECK(by_writes==(g98 ? 2 : 0));
    CHECK(!octans_engine_poll(eng,1) && by_writes==(g98 ? 3 : 0));
    present=0;
    CHECK(!octans_engine_poll_background(eng,1) && !octans_engine_get_devices(eng,&v,1));
    CHECK(opens && opens==closes);
    octans_engine_destroy(eng);
    by_query=replay=0;
}

static void test_g87_composite(void) {
    const octans_hid_info_t event={.vid=0x41E4,.pid=0x2001,.interface_num=1,
        .usage_page=0xFF02,.usage=2,.input_len=20,.output_len=20,
        .path=L"hid#dev#one&0001#x",.group_key="g87"};
    for (int first=0;first<2;++first) {
        devices[first]=event;
        devices[1-first]=event;
        devices[1-first].usage_page=0xFF04;
        wcscpy(devices[1-first].path,L"g87-ff04");
        present=by_query=2;
        replay=1;
        by_writes=by_event=by_reply=opens=closes=0;
        octans_engine_t *eng=octans_engine_create(NULL);
        octans_device_view_t v[2];
        const proto_entry_t *active=NULL;
        for (size_t j=0;j<g_protocols_count;++j)
            if (octans_proto_matches_iface(g_protocols+j,devices+1-first) &&
                g_protocols[j].variant==VAR_KB_MCHOSE_BY) active=g_protocols+j;
        octans_proto_reading_t out;
        CHECK(active && !octans_proto_query_iface_ex(active,devices+1-first,devices,2,1,0,&out) && !opens);
        /* Silence, bad checksum, truncated reply and impossible percentage. */
        int invalid[]={0,77,78,101};
        for (int k=0;k<4;++k) {
            g87_aux=invalid[k];
            CHECK(!octans_engine_poll_background(eng,1) && !octans_engine_get_devices(eng,v,2));
        }
        CHECK(by_writes==1); /* Silent initial poll only, never a periodic retry. */
        g87_aux=96;
        CHECK(!octans_engine_poll_background(eng,1));
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==96 &&
              v->power_state==OCTANS_PWR_DISCHARGING && !v->query_selectable);
        by_reply=0x4A;
        CHECK(!octans_engine_poll(eng,1));
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==94);
        g87_aux=93;
        by_event=5; by_value=97; by_flags=1;
        CHECK(!octans_engine_poll_background(eng,1));
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==97);
        by_event=2; by_value=0; by_flags=0;
        CHECK(!octans_engine_poll_background(eng,1));
        g87_aux=96;
        CHECK(!octans_engine_poll(eng,1));
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->power_state==OCTANS_PWR_SLEEPING &&
              v->battery_percent==97 && opens==2);
        by_event=2; by_value=1; g87_aux=-1;
        CHECK(!octans_engine_poll_background(eng,1));
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==97 &&
              v->power_state==OCTANS_PWR_DISCHARGING && closes==1);
        present=0;
        CHECK(!octans_engine_poll_background(eng,1) && !octans_engine_get_devices(eng,v,2));
        CHECK(opens==closes && by_writes==1);
        present=2;
        devices[1-first].is_system_exclusive=1;
        CHECK(!octans_engine_poll_background(eng,1) && !octans_engine_get_devices(eng,v,2));
        CHECK(opens==3 && by_writes==1);
        octans_engine_destroy(eng);
        CHECK(opens==closes);
        devices[1-first].is_system_exclusive=0;
        eng=octans_engine_create(NULL);
        by_writes=0;
        g87_answer=96;
        /* No push events: FF04 produces nothing until it sees getBattery. */
        CHECK(!octans_engine_poll_background(eng,1) && by_writes==1);
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==96);
        for (int k=0;k<5;++k)
            CHECK(!octans_engine_poll_background(eng,1) && by_writes==1);
        g87_answer=92;
        CHECK(!octans_engine_poll(eng,1) && by_writes==2);
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==92);
        g87_pending_event=5;
        CHECK(!octans_engine_poll(eng,1) && by_writes==3);
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==97);
        g87_pending_event=2;
        CHECK(!octans_engine_poll(eng,1) && by_writes==4);
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->power_state==OCTANS_PWR_SLEEPING);
        g87_pending_event=0;
        CHECK(!octans_engine_poll(eng,1) && by_writes==4);
        present=0;
        CHECK(!octans_engine_poll_background(eng,1) && !octans_engine_get_devices(eng,v,2));
        present=2;
        g87_answer=88;
        CHECK(!octans_engine_poll_background(eng,1) && by_writes==5);
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==88);
        octans_engine_destroy(eng);

        /* No percentage before sleep. Do not query until an actual wake. */
        eng=octans_engine_create(NULL);
        by_event=2; by_value=0;
        CHECK(!octans_engine_poll_background(eng,1) && by_writes==5);
        CHECK(!octans_engine_poll(eng,1) && by_writes==5);
        by_event=2; by_value=1;
        CHECK(!octans_engine_poll_background(eng,1) && by_writes==6);
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==88);
        octans_engine_destroy(eng);

        eng=octans_engine_create(NULL);
        g87_denied=1;
        CHECK(!octans_engine_poll_background(eng,1) && by_writes==6);
        CHECK(!octans_engine_get_devices(eng,v,2));
        g87_denied=0; g87_answer=-1;
        CHECK(!octans_engine_poll(eng,1) && by_writes==7);
        CHECK(!octans_engine_poll_background(eng,1) && by_writes==7);
        by_event=5; by_value=91; by_flags=1;
        CHECK(!octans_engine_poll(eng,1) && by_writes==7);
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==91);
        octans_engine_destroy(eng);
        CHECK(opens==closes && g87_writer_opens==g87_writer_closes);
        /* No query on partial enumeration or ambiguous FF04 collections. */
        eng=octans_engine_create(NULL);
        partial=1;
        CHECK(!octans_engine_poll_background(eng,1) && by_writes==7);
        partial=0;
        g87_answer=86;
        CHECK(!octans_engine_poll_background(eng,1) && by_writes==8);
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==86);
        octans_engine_destroy(eng);
        devices[2]=devices[1-first];
        wcscpy(devices[2].path,L"extra-ff04");
        present=3;
        eng=octans_engine_create(NULL);
        CHECK(!octans_engine_poll(eng,1) && by_writes==8);
        by_event=5; by_value=97; by_flags=1;
        CHECK(!octans_engine_poll_background(eng,1) && by_writes==8);
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==97);
        octans_engine_destroy(eng);
        present=2;
        eng=octans_engine_create(NULL);
        /* A queued event on the first poll wins without opening a writer. */
        by_event=5; by_value=93;
        CHECK(!octans_engine_poll_background(eng,1) && by_writes==8);
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==93);
        CHECK(!octans_engine_poll_background(eng,1) && by_writes==8);
        octans_engine_destroy(eng);
        CHECK(opens==closes && g87_writer_opens==g87_writer_closes);
        g87_answer=by_query=replay=0;
    }
}

static void test_gt98(void) {
    octans_hid_info_t h[3] = {
        {.vid=0x3554,.pid=0xFA09,.interface_num=1,.usage_page=0xFF02,.usage=2,
         .input_len=20,.output_len=20,.group_key="same",.path=L"hid#dev#one&0001#x"},
        {.vid=0x3554,.pid=0xFA09,.interface_num=1,.usage_page=0xFF04,.usage=2,
         .feature_len=8,.group_key="same",.path=L"hid#dev#one&0002#x",.product=L"GT98 Keyboard"}
    };
    h[2]=h[0];
    wcscpy(h[2].path,L"hid#dev#two&0001#x");
    uint8_t policy[3];
    octans_proto_classify_fa09(h,3,policy);
    CHECK(policy[0]==FA09_GT98 && policy[1]==FA09_SKIP && policy[2]==FA09_DEFAULT);
    for (size_t i=0; i<3; ++i) {
        const wchar_t *other[] = {L"GT87 Keyboard", L"A98 Keyboard", L"GT98 Pro"};
        wcscpy(h[1].product,other[i]);
        octans_proto_classify_fa09(h,3,policy);
        CHECK(policy[0]==FA09_DEFAULT && policy[1]==FA09_DEFAULT);
    }
    /* Only the sibling has a name. Opening the anonymous control for
     * writing would fail the transport assertion above. */
    wcscpy(h[1].product,L"GT98 Keyboard");
    devices[0]=h[0];
    devices[1]=h[1];
    present=2;
    replay=1;
    packets=opens=closes=0;
    octans_engine_t *eng=octans_engine_create(NULL);
    octans_device_view_t v;
    CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,&v,1));
    CHECK(!octans_engine_poll_background(eng,0) && packets==1);
    CHECK(!octans_engine_poll_background(eng,1) && packets==3);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.kind==OCTANS_DEV_KEYBOARD && v.battery_percent==99);
    CHECK(!wcscmp(v.name,L"HP GT98") && !wcscmp(v.brand,L"HP"));
    CHECK(!octans_engine_poll(eng,1) && opens>0);
    octans_engine_destroy(eng);
    CHECK(opens==closes);
    devices[0]=h[0];
    wcscpy(devices[0].manufacturer,L"SIN");
    wcscpy(devices[0].product,L"2.4");
    devices[0].version=0x3001;
    present=1;
    packets=opens=closes=0;
    eng=octans_engine_create(NULL);
    CHECK(!octans_engine_poll(eng,1));
    for (int k=0;k<4;++k) {
        CHECK(!octans_engine_poll_background(eng,k!=0));
        CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.battery_percent==97);
        CHECK(!wcscmp(v.name,L"iLovbee B98"));
        CHECK(v.power_state==(k<2 ? OCTANS_PWR_CHARGING :
                            k==2 ? OCTANS_PWR_SLEEPING : OCTANS_PWR_DISCHARGING));
        if (k==1) CHECK(v.cached_reading);
    }
    octans_engine_destroy(eng);
    CHECK(opens && opens==closes);
    /* G87, 41E4:2001. Sibling protection must not affect FF04-only
     * keyboards on another receiver. Manual refresh remains read-only. */
    devices[0]=h[0]; devices[0].vid=0x41E4; devices[0].pid=0x2001;
    devices[0].version=0x3001; /* replay the same BY sleep/wake sequence */
    devices[1]=devices[0]; devices[1].usage_page=0xFF04;
    devices[2]=devices[1]; strcpy(devices[2].group_key,"other");
    octans_proto_classify_fa09(devices,3,policy);
    CHECK(policy[0]==FA09_G87 && policy[1]==FA09_SKIP && policy[2]==FA09_DEFAULT);
    CHECK(octans_proto_skip_generic_iface(devices));
    devices[0].is_bluetooth=1;
    octans_proto_classify_fa09(devices,3,policy);
    CHECK(policy[0]==FA09_DEFAULT && policy[1]==FA09_DEFAULT);
    devices[0].is_bluetooth=0;
    present=2;
    packets=opens=closes=0;
    eng=octans_engine_create(NULL);
    CHECK(!octans_engine_poll(eng,1));
    for (int k=0;k<4;++k) {
        CHECK(!octans_engine_poll_background(eng,k!=0));
        CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.battery_percent==97);
        CHECK(v.power_state==(k<2 ? OCTANS_PWR_CHARGING :
                            k==2 ? OCTANS_PWR_SLEEPING : OCTANS_PWR_DISCHARGING));
    }
    octans_engine_destroy(eng);
    CHECK(opens && opens==closes);
    present=1;
    /* Shared G98 V2 receiver, manual passive refresh: the open mock
     * above rejects write access, and no query may be submitted. */
    devices[0].vid=0x41E4;
    devices[0].pid=0x2004;
    devices[0].version=0x0114;
    wcscpy(devices[0].manufacturer,L"SINOWEALTH");
    wcscpy(devices[0].product,L"MCHOSE 2.4G Wireless");
    packets=opens=closes=0;
    octans_hid_dev_t passive={0};
    octans_proto_reading_t last={0};
    int initialized=0;
    const proto_entry_t *entry=NULL;
    for (size_t i=0;i<g_protocols_count;++i)
        if (octans_proto_matches_iface(g_protocols+i,devices)) { entry=g_protocols+i; break; }
    CHECK(entry && entry->variant==VAR_KB_MCHOSE_BY);
    CHECK(!octans_proto_poll_by_fa09(entry,devices,&passive,&last,&initialized,1,1,0,NULL));
    CHECK(octans_proto_poll_by_fa09(entry,devices,&passive,&last,&initialized,1,1,0,NULL));
    CHECK(last.battery_percent==99 && !passive.can_write && opens==1);
    octans_hid_close(&passive);
    CHECK(opens==closes);
    /* Automatic boot queries only this receiver. No background writes,
     * no model re-query on manual refresh, no manual writes in passive mode. */
    by_query=1; by_writes=by_reply=initialized=0;
    CHECK(octans_proto_poll_by_fa09(entry,devices,&passive,&last,&initialized,0,1,1,NULL));
    CHECK(by_writes==2 && last.battery_percent==94 && !wcscmp(last.name,L"MCHOSE G98 V2"));
    CHECK(octans_proto_poll_by_fa09(entry,devices,&passive,&last,&initialized,0,1,1,NULL));
    CHECK(by_writes==2 && last.cached_reading);
    CHECK(octans_proto_poll_by_fa09(entry,devices,&passive,&last,&initialized,1,1,1,NULL));
    CHECK(by_writes==3 && !last.cached_reading);
    by_query=2;
    CHECK(!octans_proto_poll_by_fa09(entry,devices,&passive,&last,&initialized,1,1,0,NULL));
    CHECK(!passive.can_write && by_writes==3);
    octans_hid_close(&passive);
    CHECK(opens==closes);
    by_query=0;
    h[0].vid=0x258A;
    h[0].pid=0x010C;
    wcscpy(h[0].product,L"A98 Keyboard");
    CHECK(!octans_proto_no_power_group(h,h,1));
    wcscpy(h[0].product,L"HP GT98");
    CHECK(octans_proto_no_power_group(h,h,1));
    h[0].is_bluetooth=1;
    CHECK(!octans_proto_no_power_group(h,h,1));
    replay=0;
}

/* Make just this slot due. A forced scan would discard the enumeration cache. */
static void poll_due(octans_engine_t *eng, const wchar_t *ini, const char *id) {
    wchar_t key[128];
    CHECK(MultiByteToWideChar(CP_UTF8,0,id,-1,key,128));
    CHECK(WritePrivateProfileStringW(L"DevicePoll",key,L"30",ini));
    octans_engine_reload_intervals(eng,1);
    CHECK(!octans_engine_poll_background(eng,0));
    CHECK(WritePrivateProfileStringW(L"DevicePoll",key,NULL,ini));
    octans_engine_reload_intervals(eng,1);
}

static void test_rule_template(void) {
    devices[0]=(octans_hid_info_t){.vid=0x35BB,.pid=0xD019,.interface_num=1,
        .usage_page=0xFF02,.usage=2,.input_len=17,.output_len=17,.path=L"vendor",.group_key="template"};
    present=replay=1;
    opens=closes=0;
    octans_user_rule_t rule={.template_variant=VAR_COMPX_A_OUTPUT,.kind=OCTANS_DEV_MOUSE,
        .conn=OCTANS_CONN_DONGLE_24G};
    octans_proto_reading_t reading;
    CHECK(octans_user_rule_query_iface(&rule,devices,10,&reading,NULL,0,NULL)==1);
    CHECK(reading.valid && reading.battery_percent==68 && opens==1 && closes==1);
    devices[0].is_system_exclusive=1;
    CHECK(!octans_user_rule_query_iface(&rule,devices,10,&reading,NULL,0,NULL) && opens==1);
    devices[0]=(octans_hid_info_t){.vid=0x24AE,.pid=0x14A9,.usage_page=0xFF00,.usage=14,
        .input_len=33,.output_len=33,.path=L"vendor"};
    rule=(octans_user_rule_t){.vid=0x24AE,.pid=0x14A9,.interface_num=-1,.tx=TX_OUTPUT_INTR};
    CHECK(!octans_user_rule_matches_iface(&rule,devices));
    CHECK(!octans_user_rule_query_iface(&rule,devices,10,&reading,NULL,0,NULL) && opens==1);
    rule.tx=TX_LISTEN;
    CHECK(!octans_user_rule_matches_iface(&rule,devices));
    devices[0].usage=2;
    devices[0].input_len=devices[0].output_len=19;
    CHECK(octans_user_rule_matches_iface(&rule,devices));
    rule.tx=TX_OUTPUT_INTR;
    CHECK(!octans_user_rule_query_iface(&rule,devices,10,&reading,NULL,0,NULL) && opens==1);
    replay=0;
}

static void test_falcon3_extreme(void) {
    /* 391D:1A2A rev 0125. Captured 26%, not charging, sleep, then 25%.
     * Interleave malformed frames and simulate the missing charging reply. */
    static const struct falcon_reply replies[] = {
        {0x25,64,{0xA0,2,0x25,95}}, {0x25,33,{0xA1,2,0x25,95}},
        {0x25,64,{0xA1,2,0x25,0}}, {0x25,64,{0xA1,2,0x25,0xFF}},
        {0x25,64,{0xA1,2,0x25,0x1A}}, {0xB4,64,{0xA1,2,0xB4,0}},
        {0x25,64,{0xA1,0x50,0,0}},
        {0x25,64,{0xA1,2,0x25,0x19}}, {0xB4,0,{0}},
        {0x25,64,{0xA1,2,0x25,0x1A}}, {0xB4,64,{0xA1,0x50,0,0}},
        {0}
    };
    devices[0]=(octans_hid_info_t){.vid=0x391D,.pid=0x1A2A,.version=0x0125,.interface_num=0,
        .usage_page=0xFFA0,.usage=2,.input_len=64,.output_len=64,
        .path=L"vendor",.group_key="falcon",.product=L"Falcon 3 Extreme"};
    present=replay=1;
    opens=closes=vendor_writes=vendor_silent=0;
    falcon_rx=replies;
    octans_engine_t *eng=octans_engine_create(NULL);
    octans_device_view_t v[2];
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==2);
    CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==26 &&
          v->power_state==OCTANS_PWR_DISCHARGING && v->conn==OCTANS_CONN_DONGLE_24G &&
          v->kind==OCTANS_DEV_MOUSE && !wcscmp(v->name,L"VGN Falcon 3 Extreme"));
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==3);
    CHECK(octans_engine_get_devices(eng,v,2)==1 && v->power_state==OCTANS_PWR_SLEEPING);
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==5);
    CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==25 &&
          v->power_state==OCTANS_PWR_UNKNOWN);
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==7);
    CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==25 &&
          v->power_state==OCTANS_PWR_SLEEPING);
    CHECK(!falcon_rx->request);
    falcon_rx=NULL;
    /* Simulate simultaneous USB charging, then removing the receiver. */
    devices[1]=devices[0]; devices[1].pid=0x102E; devices[1].interface_num=1;
    wcscpy(devices[1].path,L"hid#cable&mi_01&col01#x");
    strcpy(devices[1].group_key,"cable");
    present=2;
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==11);
    CHECK(octans_engine_get_devices(eng,v,2)==1 && v->pid==0x1A2A &&
          v->conn==OCTANS_CONN_DONGLE_24G && v->power_state==OCTANS_PWR_CHARGING);
    octans_hid_info_t radio=devices[0];
    devices[0]=devices[1]; devices[1]=radio; present=1;
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==13);
    CHECK(octans_engine_get_devices(eng,v,2)==1 && v->pid==0x102E && v->conn==OCTANS_CONN_WIRED);
    present=2;
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==17);
    CHECK(octans_engine_get_devices(eng,v,2)==1 && v->pid==0x1A2A &&
          v->conn==OCTANS_CONN_DONGLE_24G && v->power_state==OCTANS_PWR_CHARGING);
    devices[0]=radio; present=1;
    vendor_silent=-1; /* Failed interrupt write must not fall back to control. */
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==18);
    /* A missing charging cable and a missed query must not hide the radio. */
    CHECK(octans_engine_get_devices(eng,v,2)==1 && !v->source_removed);
    present=0;
    CHECK(!octans_engine_discover(eng,0) && vendor_writes==18);
    CHECK(octans_engine_get_devices(eng,v,2)==1 && v->source_removed);
    present=1;
    vendor_silent=0;
    octans_engine_destroy(eng);
    CHECK(opens==closes);

    /* VHUB home screen: the 19,938 ms notification itself carries both
     * fields. Ignore old command replies in the queue before a fresh write. */
    static const struct falcon_reply status[] = {
        {0,64,{0xA1,2,0x25,98}},
        {0,64,{0xA1,0x50,0,0}},
        {0,64,{0xA1,0x50,1,8,0x25,2,4,0x25,26,0x44,3,1,2,6,4,0,1,0,0x25,2,4,
            0xFB,1,2,4,0x41,4,2,4,0xFC,0,2,7,0xB3,3,1,2,3,2,4,0xB4,0}},
        {0}
    };
    static const struct falcon_reply next[] = {
        {0,64,{0xA1,0x50,1,8,0x25,2,4,0x25,31,[38]=2,4,0xB4,1}},
        {0,64,{0xA1,0x50,0,0}},
        {0x25,64,{0xA1,0x50,1,8,0x25,2,4,0x25,89}}, /* no B4 field */
        {0x25,64,{0xA1,0x50,1,8,0x25,2,4,0x25,101,[38]=2,4,0xB4,0}},
        {0x25,64,{0xA1,0x50,1,8,0x25,2,4,0x25,0,[38]=2,4,0xB4,0}},
        {0x25,64,{0xA1,0x50,1,8,0x25,2,4,0x25,90,[38]=2,4,0xB4,2}},
        {0x25,64,{0xA1,2,0xB4,1}}, {0x25,64,{0xA1,2,0x10,0x2E}},
        {0x25,64,{0xA1,0x50,1,8,0x25,2,4,0x25,32,[38]=2,4,0xB4,1}},
        {0x25,64,{0xA1,2,0x25,33}}, {0xB4,64,{0xA1,2,0xB4,2}}, {0xB4,64,{0xA1,2,0xB4,1}},
        {0}
    };
    falcon_rx=status;
    vendor_writes=0;
    eng=octans_engine_create(NULL);
    CHECK(!octans_engine_poll(eng,1) && !vendor_writes);
    CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==26 &&
          v->power_state==OCTANS_PWR_DISCHARGING);
    CHECK(falcon_rx==status+ARRAYSIZE(status)-1);
    falcon_rx=next;
    CHECK(!octans_engine_poll(eng,1) && !vendor_writes);
    CHECK(octans_engine_get_devices(eng,v,2)==1 && v->power_state==OCTANS_PWR_SLEEPING);
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==1);
    CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==32 &&
          v->power_state==OCTANS_PWR_CHARGING);
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==3);
    CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==33 &&
          v->power_state==OCTANS_PWR_CHARGING);
    CHECK(falcon_rx==next+ARRAYSIZE(next)-1);
    falcon_rx=NULL;
    octans_engine_destroy(eng);
    CHECK(opens==closes);
    replay=0;
}

static void test_falcon3_plus(void) {
    for (int layout=0;layout<3;++layout) {
        devices[0]=(octans_hid_info_t){.vid=0x391D,.pid=0x1A29,.interface_num=1,
            .usage_page=0xFFA0,.usage=2,.input_len=layout==2 ? 33 : 64,.output_len=layout ? 33 : 64,
            .path=L"hid#dev&mi_01&col01#x",.group_key="falcon-plus"};
        present=replay=1;
        opens=closes=vendor_writes=vendor_silent=0;
        octans_engine_t *eng=octans_engine_create(NULL);
        octans_device_view_t v[2];
        CHECK(!octans_engine_poll(eng,1) && vendor_writes==2);
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->battery_percent==95 &&
              v->conn==OCTANS_CONN_DONGLE_24G && v->power_state==OCTANS_PWR_CHARGING);
        devices[1]=devices[0]; devices[1].pid=0x1037;
        wcscpy(devices[1].path,L"hid#cable&mi_01&col01#x");
        strcpy(devices[1].group_key,"cable");
        present=2;
        CHECK(!octans_engine_poll(eng,1) && vendor_writes==6);
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->conn==OCTANS_CONN_DONGLE_24G &&
              v->power_state==OCTANS_PWR_CHARGING);
        octans_engine_destroy(eng);
        CHECK(opens==closes);
    }
    replay=0;
}

static void test_expired_receiver(const wchar_t *ini) {
    const wchar_t *id = L"dev:391d:vgnfalcon3extreme+";
    octans_hid_info_t saved[ARRAYSIZE(devices)];
    memcpy(saved,devices,sizeof(devices));
    size_t old_count = present;
    enum { TIMELINE, OFF_PHASE, MANUAL, FAST_REPLUG, UNPLUG, USB, TWIN, REMOVE_OVERRIDE,
           PARTIAL, REORDER, OTHER_RADIO, OTHER_USB, MISSING_SIBLING, MISSING_CONTROL, CONTROL_DUE,
           DENIED_CONTROL, DENIED_DUE, DENIED_SIBLING, DUPLICATE_ID, CHANGE_INTERVAL, SCENARIOS };
    for (int scenario=0; scenario<SCENARIOS; ++scenario) {
        devices[0]=(octans_hid_info_t){.vid=0x391D,.pid=0x1A29,.interface_num=1,
            .usage_page=0xFFA0,.usage=2,.input_len=64,.output_len=64,
            .path=L"hid#dev&mi_01&col01#x",.group_key="falcon-plus"};
        scan_time=1000000;
        present=replay=1;
        if (scenario>=MISSING_SIBLING && scenario<=DENIED_SIBLING) {
            devices[1]=devices[0];
            devices[1].usage_page=0xFF15;
            wcscpy(devices[1].path,L"sibling");
            present=2;
        }
        opens=closes=vendor_writes=vendor_silent=0;
        CHECK(WritePrivateProfileStringW(L"DevicePoll",id,scenario==TIMELINE ? L"60" : L"300",ini));
        if (scenario==DUPLICATE_ID)
            CHECK(WritePrivateProfileSectionW(L"DevicePoll",
                  L"dev:391d:vgnfalcon3extreme+=300\0dev:391d:vgnfalcon3extreme+=60\0",ini));
        octans_engine_t *eng=octans_engine_create(NULL);
        CHECK(octans_engine_reload_intervals(eng,scan_time));
        CHECK(!octans_engine_poll_background(eng,1) && vendor_writes==2);
        octans_device_view_t v={0};
        CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.query_selectable);
        vendor_silent=1;
        if (scenario==TIMELINE) {
            for (int i=1;i<=40;++i) {
                scan_time+=15000;
                if (i==20) {
                    --scan_time;
                    CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==6);
                    CHECK(octans_engine_get_devices(eng,&v,1)==1);
                    ++scan_time;
                }
                CHECK(!octans_engine_poll_background(eng,0));
                CHECK(vendor_writes==2+i/4);
                CHECK(octans_engine_get_devices(eng,&v,1)==(size_t)(i<24));
            }
            vendor_silent=0;
            scan_time+=60000;
            CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==14);
        } else {
            /* First miss just beyond retention. The next discovery ticks
             * need not be in phase with the independent device deadline. */
            scan_time+=300001;
            CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==3);
            CHECK(!octans_engine_get_devices(eng,NULL,0));
            CHECK(!octans_engine_reload_intervals(eng,scan_time));
            scan_time+=16000;
            CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==3);
            vendor_silent=0;
            switch (scenario) {
            case OFF_PHASE:
                scan_time+=283999;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==3);
                CHECK(octans_engine_next_poll(eng,scan_time+15000)==scan_time+1);
                ++scan_time;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==5);
                break;
            case MANUAL:
                vendor_silent=1;
                CHECK(!octans_engine_poll(eng,1) && vendor_writes==4);
                vendor_silent=0;
                scan_time+=15000;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==4);
                CHECK(!octans_engine_poll(eng,1) && vendor_writes==6);
                break;
            case FAST_REPLUG:
                CHECK(!octans_engine_discover(eng,0) && vendor_writes==3);
                octans_engine_note_arrival(eng,devices[0].path);
                CHECK(!octans_engine_discover(eng,0) && vendor_writes==5);
                break;
            case UNPLUG:
                present=0;
                CHECK(!octans_engine_discover(eng,0) && vendor_writes==3);
                present=1;
                CHECK(!octans_engine_discover(eng,0) && vendor_writes==5);
                break;
            case USB:
            case TWIN:
            case OTHER_RADIO:
            case OTHER_USB:
                devices[1]=devices[0];
                strcpy(devices[1].group_key,"second");
                wcscpy(devices[1].path,L"hid#cable&mi_01&col01#x");
                if (scenario==USB) devices[1].pid=0x1037;
                if (scenario==OTHER_RADIO) devices[1].pid=0x1A2A;
                if (scenario==OTHER_USB) devices[1].pid=0x102E;
                present=2;
                CHECK(!octans_engine_discover(eng,0));
                CHECK(vendor_writes==(scenario==USB ? 7 : 5));
                if (scenario==TWIN) {
                    scan_time+=15000;
                    CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==5);
                }
                break;
            case REMOVE_OVERRIDE:
                CHECK(WritePrivateProfileStringW(L"DevicePoll",id,NULL,ini));
                CHECK(octans_engine_reload_intervals(eng,scan_time));
                scan_time+=15000;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==5);
                break;
            case PARTIAL: {
                octans_hid_info_t radio=devices[0];
                devices[0]=(octans_hid_info_t){.usage_page=1,.path=L"other",.group_key="other"};
                partial=1;
                CHECK(!octans_engine_discover(eng,0) && vendor_writes==3);
                scan_time+=284000;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==3);
                CHECK(octans_engine_next_poll(eng,0)>scan_time);
                partial=0;
                devices[0]=radio;
                scan_time+=15000;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==5);
                break;
            }
            case CHANGE_INTERVAL:
                CHECK(WritePrivateProfileStringW(L"DevicePoll",id,L"60",ini));
                CHECK(octans_engine_reload_intervals(eng,scan_time));
                scan_time+=15000;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==3);
                scan_time+=44999;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==3);
                CHECK(octans_engine_next_poll(eng,0)==scan_time+1);
                ++scan_time;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==5);
                break;
            case DUPLICATE_ID:
                /* As for a live card, the first setting wins. A second
                 * expired deadline must not keep the worker awake. */
                scan_time+=44000;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==3);
                CHECK(octans_engine_next_poll(eng,0)>scan_time);
                scan_time+=240000;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==5);
                CHECK(WritePrivateProfileStringW(L"DevicePoll",NULL,NULL,ini));
                break;
            case DENIED_CONTROL:
            case DENIED_DUE:
            case DENIED_SIBLING: {
                /* SetupDi can finish while one collection's metadata cannot
                 * be read. Restoring it must not look like a replug. */
                size_t i=scenario==DENIED_SIBLING ? 1 : 0;
                octans_hid_info_t healthy=devices[i];
                devices[i].usage_page=devices[i].usage=0;
                devices[i].open_error=5;
                if (scenario==DENIED_DUE) scan_time+=284000;
                CHECK(!octans_engine_discover(eng,0) && vendor_writes==3);
                CHECK(octans_engine_next_poll(eng,0)>scan_time);
                devices[i]=healthy;
                scan_time+=15000;
                if (scenario==DENIED_DUE) {
                    CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==5);
                    break;
                }
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==3);
                scan_time+=269000;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==5);
                break;
            }
            case MISSING_SIBLING:
            case CONTROL_DUE:
            case MISSING_CONTROL: {
                /* A partial snapshot can change the group signature without
                 * an arrival. Only an actual arrival overrides the deadline. */
                octans_hid_info_t control=devices[0];
                if (scenario!=MISSING_SIBLING) devices[0]=devices[1];
                partial=1;
                present=1;
                CHECK(!octans_engine_discover(eng,0) && vendor_writes==3);
                scan_time+=scenario==CONTROL_DUE ? 284000 : 15000;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==3);
                CHECK(octans_engine_next_poll(eng,0)>scan_time);
                devices[0]=control;
                present=2;
                partial=0;
                scan_time+=15000;
                if (scenario==CONTROL_DUE) {
                    CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==5);
                    break;
                }
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==3);
                present=1;
                partial=1;
                octans_engine_note_arrival(eng,devices[0].path);
                CHECK(!octans_engine_discover(eng,0) && vendor_writes==5);
                partial=0;
                break;
            }
            case REORDER:
                CHECK(WritePrivateProfileStringW(L"DevicePoll",id,NULL,ini));
                CHECK(WritePrivateProfileStringW(L"DevicePoll",L"other",L"120",ini));
                CHECK(WritePrivateProfileStringW(L"DevicePoll",id,L"300",ini));
                CHECK(octans_engine_reload_intervals(eng,scan_time));
                scan_time+=15000;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==3);
                CHECK(octans_engine_set_poll_interval_ms(eng,300000)==OCTANS_OK);
                scan_time+=300000;
                CHECK(!octans_engine_poll_background(eng,0) && vendor_writes==5);
                CHECK(WritePrivateProfileStringW(L"DevicePoll",L"other",NULL,ini));
                break;
            }
        }
        CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.battery_percent==95 &&
              v.conn==(scenario==OTHER_USB ? OCTANS_CONN_WIRED : OCTANS_CONN_DONGLE_24G) &&
              v.power_state==OCTANS_PWR_CHARGING);
        octans_engine_destroy(eng);
        CHECK(opens==closes);
    }
    scan_time=0;
    CHECK(WritePrivateProfileStringW(L"DevicePoll",id,NULL,ini));
    replay=vendor_silent=0;
    present=old_count;
    memcpy(devices,saved,sizeof(devices));
}

static void test_expired_cable(const wchar_t *ini) {
    /* Protocol names may distinguish USB and radio even when the HID
     * product and the resulting card are identical. */
    static const struct {
        uint16_t vid, rx, usb, page, usage, len, feature;
        const wchar_t *product;
    } pairs[] = {
        {0x248A,0x5B2F,0x5B2E,0xFF00,1,33,33,L"Delux M800 Pro"},
        {0x36F9,0xAA20,0xAA10,0xFF0A,1,65,0,L"CROCIRIS X7"},
        {0x1B1C,0x0A40,0x0A3D,0xFF42,1,64,0,L"Corsair Virtuoso RGB SE"},
        {0x3554,0xF5F4,0xF5F6,0xFF02,2,17,0,L"Scyrox"}
    };
    octans_hid_info_t saved[ARRAYSIZE(devices)];
    memcpy(saved,devices,sizeof(devices));
    size_t old_count=present;
    int old_mouse=mouse, old_first=first;
    for (size_t k=0; k<ARRAYSIZE(pairs); ++k) {
        scan_time=1000000;
        devices[0]=(octans_hid_info_t){.vid=pairs[k].vid,.pid=pairs[k].rx,.interface_num=1,
            .usage_page=pairs[k].page,.usage=pairs[k].usage,.input_len=pairs[k].len,
            .output_len=pairs[k].len,.feature_len=pairs[k].feature,.path=L"radio",.group_key="rx"};
        wcscpy(devices[0].product,pairs[k].product);
        devices[1]=devices[0];
        devices[1].pid=pairs[k].usb;
        wcscpy(devices[1].path,L"cable");
        strcpy(devices[1].group_key,"usb");
        present=1;
        mouse=45;
        octans_engine_t *eng=octans_engine_create(NULL);
        octans_device_view_t v[2]={0};
        CHECK(!octans_engine_poll_background(eng,1));
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->query_selectable);
        wchar_t id[64]={0};
        CHECK(MultiByteToWideChar(CP_UTF8,0,v->id,-1,id,64));
        CHECK(WritePrivateProfileStringW(L"DevicePoll",id,L"300",ini));
        CHECK(octans_engine_reload_intervals(eng,scan_time));
        mouse=-1;
        scan_time+=300001;
        CHECK(!octans_engine_poll_background(eng,0) && !octans_engine_get_devices(eng,NULL,0));
        present=2;
        mouse=48;
        first=79;
        scan_time+=16000;
        CHECK(!octans_engine_discover(eng,0));
        CHECK(octans_engine_get_devices(eng,v,2)==1 && v->conn==OCTANS_CONN_DONGLE_24G);
        CHECK(WritePrivateProfileStringW(L"DevicePoll",id,NULL,ini));
        octans_engine_destroy(eng);
    }
    scan_time=0;
    present=old_count;
    mouse=old_mouse;
    first=old_first;
    memcpy(devices,saved,sizeof(devices));
}

/* When the cable was the only responding path, a newly awake receiver
 * must not wait for the cable's long interval to show a fresh reading. */
static void test_falcon_wake_on_cable(const wchar_t *ini) {
    octans_hid_info_t saved[ARRAYSIZE(devices)];
    memcpy(saved,devices,sizeof(devices));
    size_t old_count=present;
    int old_mouse=mouse, old_first=first, old_second=second;
    const wchar_t *id=L"dev:391d:vgnfalcon3extreme";
    CHECK(WritePrivateProfileStringW(L"DevicePoll",id,L"300",ini));
    enum { WAKE, AMBIGUOUS, PARTIAL, CACHED, OFFLINE, PASSIVE, CASES };
    for (int scenario=0; scenario<CASES; ++scenario) {
        devices[0]=(octans_hid_info_t){.vid=0x391D,.pid=0x1A2A,.version=0x0125,
            .usage_page=0xFFA0,.usage=2,.input_len=64,.output_len=64,
            .path=L"vendor",.group_key="rx",.product=L"Falcon 3 Extreme"};
        devices[1]=devices[0];
        devices[1].pid=0x102E;
        devices[1].interface_num=1;
        wcscpy(devices[1].path,L"hid#cable&mi_01&col01#x");
        strcpy(devices[1].group_key,"usb");
        devices[2]=devices[0];
        wcscpy(devices[2].path,L"twin");
        strcpy(devices[2].group_key,"other");
        present=scenario==AMBIGUOUS ? 3 : 2;
        mouse=second=-1;
        first=49;
        scan_time=1000000;
        octans_engine_t *eng=octans_engine_create(NULL);
        octans_engine_reload_intervals(eng,scan_time);
        octans_device_view_t v[3];
        CHECK(!octans_engine_poll_background(eng,1));
        CHECK(octans_engine_get_devices(eng,v,3)==1 && v->pid==0x102E);
        if (scenario==PASSIVE) {
            CHECK(WritePrivateProfileStringW(L"DeviceQuery",id,L"1",ini));
            CHECK(octans_engine_reload_intervals(eng,scan_time));
            CHECK(!octans_engine_poll_background(eng,0));
        }
        scan_time+=15000;
        mouse=scenario==OFFLINE ? -2 : 53;
        cached=scenario==CACHED;
        partial=topology_changed=scenario==PARTIAL;
        CHECK(!octans_engine_poll_background(eng,0));
        CHECK(octans_engine_get_devices(eng,v,3)==1);
        if (scenario==WAKE) {
            CHECK(v->pid==0x1A2A && v->battery_percent==53 && v->conn==OCTANS_CONN_DONGLE_24G);
            used=0;
            scan_time+=15000;
            CHECK(!octans_engine_poll_background(eng,0) && !strchr(events,'M'));
            present=1;
            mouse=52;
            CHECK(!octans_engine_discover(eng,0));
            CHECK(octans_engine_get_devices(eng,v,3)==1 && v->pid==0x1A2A && v->battery_percent==52);
        } else CHECK(v->pid==0x102E && v->battery_percent==49);
        if (scenario==PASSIVE) {
            used=0;
            scan_time+=15000;
            CHECK(!octans_engine_poll_background(eng,0) && !strchr(events,'M') && !strchr(events,'A'));
            CHECK(WritePrivateProfileStringW(L"DeviceQuery",id,NULL,ini));
            CHECK(octans_engine_reload_intervals(eng,scan_time));
            CHECK(!octans_engine_poll_background(eng,0));
            CHECK(octans_engine_get_devices(eng,v,3)==1 && v->pid==0x1A2A &&
                  v->conn==OCTANS_CONN_DONGLE_24G);
        }
        partial=cached=0;
        octans_engine_destroy(eng);
    }
    CHECK(WritePrivateProfileStringW(L"DevicePoll",id,NULL,ini));
    scan_time=0;
    present=old_count;
    mouse=old_mouse;
    first=old_first;
    second=old_second;
    memcpy(devices,saved,sizeof(devices));
}

/* The 30-second keyboard activity window must survive a missed read at
 * expiry. A quiet tick neither writes to the device nor blocks its wake. */
static void test_expired_keyboard(const wchar_t *ini) {
    octans_hid_info_t saved[ARRAYSIZE(devices)];
    memcpy(saved,devices,sizeof(devices));
    size_t old_count=present;
    int old_mouse=mouse;
    devices[0]=(octans_hid_info_t){.vid=0x6D66,.pid=0x8572,.usage_page=0xFF60,.usage=0x61,
        .input_len=33,.output_len=33,.path=L"neos",.group_key="neos",.product=L"AULA-Neos75 dongle"};
    devices[1]=(octans_hid_info_t){.vid=0x6D66,.pid=0x8572,.usage_page=1,.usage=6,
        .path=L"keys",.group_key="neos",.is_system_exclusive=1};
    present=2;
    mouse=70;
    scan_time=1000000;
    octans_engine_t *eng=octans_engine_create(NULL);
    CHECK(!octans_engine_poll_background(eng,1));
    octans_device_view_t v={0};
    wchar_t id[64]={0};
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.query_selectable && v.battery_percent==70);
    CHECK(MultiByteToWideChar(CP_UTF8,0,v.id,-1,id,64));
    CHECK(WritePrivateProfileStringW(L"DevicePoll",id,L"300",ini));
    CHECK(octans_engine_reload_intervals(eng,scan_time));
    scan_time+=300001;
    mouse=-1;
    octans_kbd_activity_note(octans_hotplug_path_key(L"keys"),scan_time);
    CHECK(!octans_engine_poll_background(eng,0) && !octans_engine_get_devices(eng,NULL,0));
    scan_time+=30000;
    mouse=62;
    used=0;
    CHECK(!octans_engine_poll_background(eng,0) && !strchr(events,'M'));
    scan_time+=15000;
    octans_kbd_activity_note(octans_hotplug_path_key(L"keys"),scan_time);
    CHECK(!octans_engine_poll_background(eng,0));
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.battery_percent==62 && v.updated_ms==scan_time);
    CHECK(WritePrivateProfileStringW(L"DevicePoll",id,NULL,ini));
    octans_engine_destroy(eng);
    octans_kbd_activity_sync(NULL,0,NULL);
    scan_time=0;
    mouse=old_mouse;
    present=old_count;
    memcpy(devices,saved,sizeof(devices));
}

static void test_vendor_routes(void) {
    devices[0]=(octans_hid_info_t){.vid=0x391D,.pid=0x1A2A,.interface_num=1,
        .usage_page=0xFFA0,.usage=2,.input_len=64,.output_len=64,
        .path=L"hid#dev&mi_01&col01#x",.group_key="falcon"};
    present=replay=vendor_silent=1;
    opens=closes=vendor_writes=0;
    octans_engine_t *eng=octans_engine_create(NULL);
    octans_device_view_t v;
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==1);
    CHECK(!octans_engine_get_devices(eng,&v,1));
    vendor_silent=0;
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==3);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.battery_percent==95 &&
          v.power_state==OCTANS_PWR_CHARGING);
    devices[0].interface_num=4;
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==3);
    octans_engine_destroy(eng);

    /* Same Falcon commands, shorter output report. Do not pad to input size. */
    devices[0].interface_num=1;
    devices[0].output_len=33;
    vendor_writes=0;
    eng=octans_engine_create(NULL);
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==2);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.battery_percent==95 &&
          v.power_state==OCTANS_PWR_CHARGING && v.conn==OCTANS_CONN_DONGLE_24G);
    devices[0].output_len=32;
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==2);
    octans_engine_destroy(eng);
    CHECK(opens==closes);

    devices[0]=(octans_hid_info_t){.vid=0x369B,.pid=0x0043,.interface_num=-1,
        .usage_page=0xFFA0,.usage=2,.input_len=64,.output_len=64,.path=L"vendor",.group_key="wire"};
    vendor_writes=0;
    eng=octans_engine_create(NULL);
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==1);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.conn==OCTANS_CONN_WIRED &&
          v.power_state==OCTANS_PWR_CHARGING);
    present=0;
    CHECK(!octans_engine_poll(eng,1) && vendor_writes==1);
    CHECK(!octans_engine_get_devices(eng,&v,1));
    octans_engine_destroy(eng);
    CHECK(opens==closes);
    replay=0;
}

static void test_bykc_cache(const wchar_t *ini) {
    devices[0]=(octans_hid_info_t){.vid=0x32C2,.pid=0x27,.interface_num=2,
        .usage_page=0xFF0F,.usage=1,.input_len=32,.output_len=16,.path=L"vendor",
        .manufacturer=L"HS6219",.product=L"2.4G Wireless Receiver",.group_key="bykc"};
    present=replay=bykc_drop=1;
    opens=closes=bykc_reads=0;
    octans_engine_t *eng=octans_engine_create(NULL);
    octans_device_view_t v;
    CHECK(!octans_engine_poll(eng,1) && bykc_reads==1);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.battery_percent==50 &&
          !wcscmp(v.name,L"BYKC Wireless Receiver"));
    octans_device_view_t first=v;
    bykc_drop=0;
    poll_due(eng,ini,v.id);
    CHECK(bykc_reads==2);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && !wcscmp(v.name,L"Inphic IN7 Pro") &&
          !strcmp(first.id,v.id));
    bykc_drop=1;
    poll_due(eng,ini,v.id);
    CHECK(bykc_reads==2);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && !wcscmp(v.name,L"Inphic IN7 Pro") &&
          !wcscmp(v.brand,L"Inphic"));
    CHECK(!octans_engine_poll(eng,1) && bykc_reads==3);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && !wcscmp(v.name,L"Inphic IN7 Pro") &&
          !wcscmp(v.brand,L"Inphic"));
    octans_engine_destroy(eng);
    wcscpy(devices[0].manufacturer,L"OM6239");
    eng=octans_engine_create(NULL);
    CHECK(!octans_engine_poll(eng,1) && bykc_reads==3);
    CHECK(octans_engine_get_devices(eng,&v,1)==1 && !wcscmp(v.name,L"Fenglingdu A7S (2.4G)"));
    octans_engine_destroy(eng);
    CHECK(opens==closes);
    replay=bykc_drop=0;
}

static void test_viper_dock(void) {
    const octans_hid_info_t h={.vid=0x1532,.pid=0x007B,.version=0x0200,.interface_num=0,
        .usage_page=1,.usage=2,.input_len=9,.feature_len=91,.is_system_exclusive=1,.path=L"viper"};
    const proto_entry_t *p=NULL;
    for (size_t i=0; i<g_protocols_count; ++i)
        if (octans_proto_matches_iface(g_protocols+i,&h)) { p=g_protocols+i; break; }
    CHECK(p);
    if (!p) return;
    /* #278: new, failed and timeout can be retried once after a valid
     * level. Unsupported, unplugged and charging fault are conclusive. */
    for (viper_case=1; viper_case<=8; ++viper_case) {
        octans_proto_reading_t r={0};
        opens = closes = vendor_writes = 0;
        int ok=__real_octans_proto_query_iface_ex(p,&h,&h,1,0,0,&r);
        CHECK(opens==1 && closes==1);
        CHECK(vendor_writes==2+(viper_case<=3 || viper_case==7));
        if (viper_case==8) { CHECK(!ok && !r.valid); continue; }
        CHECK(ok && r.valid && r.battery_percent==97);
        CHECK(r.power_state==(viper_case<=3 ? OCTANS_PWR_CHARGING :
                              viper_case==5 ? OCTANS_PWR_DISCHARGING : OCTANS_PWR_UNKNOWN));
    }
    viper_case=0;
}

static void test_m600_startup(const wchar_t *ini) {
    present = replay = 1;
    octans_config_t cfg = {.ui_notify=receive};
    /* #303: no history, no replug. A timeout is different from either form
     * of explicit offline reply. A second timeout must not arm a third poll. */
    for (int mode=0; mode<6; ++mode) {
        CHECK(WritePrivateProfileStringW(L"DeviceProtection", L"RoutesV2", NULL, ini));
        devices[0] = (octans_hid_info_t){.vid=0x17EF,.pid=0x60E6,.version=mode==5?0x73:0x72,
            .interface_num=2,.usage_page=1,.input_len=65,.output_len=65,
            .path=L"vendor",.group_key="m600",.product=L"Lenovo Legion M600 Wireless Gaming Mouse"};
        octans_engine_t *eng = octans_engine_create(&cfg);
        vendor_silent = mode>=4 ? 1 : mode;
        vendor_writes = opens = closes = used = 0;
        CHECK(!octans_engine_poll_background(eng, 1));
        CHECK(vendor_writes == 1);
        vendor_silent = mode==4;
        for (int i=0; i<3; ++i) CHECK(!octans_engine_discover(eng, 1));
        CHECK(vendor_writes == 1 + (mode == 1 || mode == 4) && opens == closes);
        octans_device_view_t v = {0};
        size_t count = octans_engine_get_devices(eng, &v, 1);
        if (mode <= 1) CHECK(count == 1 && v.battery_percent == 73);
        else CHECK(!count || v.battery_percent < 0);
        octans_engine_destroy(eng);
    }
    vendor_silent = replay = 0;
}

/* A good first reading from an unrelated device sends logon down the
 * incremental discovery path, even if the M600 vendor interface is late. */
static void test_m600_late_interface(const wchar_t *ini) {
    octans_config_t cfg = {.ui_notify=receive};
    for (int mode=0; mode<8; ++mode) {
        CHECK(WritePrivateProfileStringW(L"DeviceProtection", L"RoutesV2", NULL, ini));
        devices[0] = (octans_hid_info_t){.vid=0x17EF,.pid=0x60E6,.version=mode==3?0x73:0x72,
            .interface_num=0,.usage_page=1,.usage=2,.input_len=8,.is_system_exclusive=1,
            .is_bluetooth=mode==4,.path=L"pointer",.group_key="m600"};
        devices[1] = (octans_hid_info_t){.vid=0x04F3,.pid=0x026E,.usage_page=10,.input_len=32,
            .interface_num=1,.path=L"mouse",.group_key="mouse",.product=L"EWEADN X23 Pro"};
        devices[2] = (octans_hid_info_t){.vid=0x17EF,.pid=0x60E6,.version=0x72,
            .interface_num=2,.usage_page=1,.input_len=65,.output_len=mode==1?0:65,
            .path=L"vendor",.group_key="m600",.product=L"Lenovo Legion M600 Wireless Gaming Mouse"};
        present = mode==1 ? 3 : 2;
        first = 81;
        replay = used = opens = closes = vendor_silent = vendor_writes = 0;
        octans_engine_t *eng = octans_engine_create(&cfg);
        CHECK(!octans_engine_poll_background(eng, 1));
        CHECK(octans_engine_get_devices(eng,NULL,0)==1 && strchr(events,'A') && !vendor_writes);
        int before = enumerations;
        used = 0;
        replay = 1;
        devices[2].output_len = 65;
        for (int i=0; i<3; ++i) {
            vendor_silent = mode==7 || (mode==6 && !i);
            if (mode!=5 && (mode!=2 || i==2)) present = 3;
            CHECK(!octans_engine_discover(eng, 1));
        }
        CHECK(enumerations-before == (mode==5 || mode==2 ? 3 : mode==3 || mode==4 ? 0 : 1));
        CHECK(vendor_writes == (mode>=6 ? 2 : mode<=2) && opens==closes && opens==vendor_writes);
        octans_device_view_t v[2] = {0};
        int found=mode<=2 || mode==6;
        CHECK(octans_engine_get_devices(eng,v,2)==(found ? 2u : 1u));
        CHECK(v[0].battery_percent + (found ? v[1].battery_percent : 0) == 81 + (found ? 73 : 0));
        int after = enumerations;
        CHECK(!octans_engine_poll_background(eng, 0) && enumerations==after);
        octans_engine_destroy(eng);
    }
    replay = vendor_silent = 0;
    present = 1;
}

static void test_rk_r75_pro_rejected_battery(void) {
    octans_hid_info_t rk = {.vid=0x342D, .pid=0xE487, .version=0x2004, .interface_num=2,
        .usage_page=0xFF60, .usage=0x61, .input_len=33, .output_len=33,
        .product=L"RK2.4G Dongle", .manufacturer=L"Hangsheng", .path=L"vendor", .group_key="rk"};
    const proto_entry_t *via = NULL;
    for (size_t i=0; i<g_protocols_count; ++i)
        if (g_protocols[i].variant == VAR_KB_VIA_RAW &&
            octans_dec16(g_protocols[i].pid, 2u) == 0xFFFF) via = &g_protocols[i];
    CHECK(via && octans_proto_skip_generic_iface(&rk) && !octans_proto_matches_iface(via, &rk));
    octans_hid_info_t other = rk;
    other.version++;
    CHECK(octans_proto_matches_iface(via, &other));
    other = rk;
    wcscpy(other.product, L"Other keyboard");
    CHECK(octans_proto_matches_iface(via, &other));
    other = rk;
    other.interface_num = 3;
    CHECK(octans_proto_matches_iface(via, &other));
    devices[0] = rk;
    present = replay = 1;
    vendor_writes = opens = closes = 0;
    octans_engine_t *eng = octans_engine_create(NULL);
    octans_proto_reading_t b = {0};
    CHECK(!octans_proto_query_iface(via, devices, 0, 0, &b));
    for (int i=0; i<3; ++i) CHECK(!octans_engine_poll(eng, i!=1));
    octans_device_view_t v = {0};
    CHECK(!opens && !vendor_writes && !octans_engine_get_devices(eng, &v, 1));
    octans_engine_destroy(eng);
    replay = 0;
}

static void test_compx_fa09(void) {
    replay=1;
    present=1;
    devices[0]=(octans_hid_info_t){.vid=0x3554,.pid=0xFA09,.interface_num=1,
        .usage_page=0xFF02,.usage=2,.input_len=20,.output_len=20,.group_key="receiver",
        .manufacturer=L"Compx",.product=L"2.4G Wireless Receiver",.path=L"vendor"};
    for (compx_case=1; compx_case<=16; ++compx_case) {
        wcscpy(devices[0].manufacturer,compx_case==13 ? L"Other" : L"Compx");
        opens=closes=packets=vendor_writes=0;
        octans_engine_t *eng=octans_engine_create(NULL);
        CHECK(!octans_engine_poll(eng,1));
        octans_device_view_t v={0};
        int pct=compx_case==1?63:compx_case==5?62:
                compx_case==2 || compx_case==14 || compx_case==15 ? 61 : 0;
        CHECK(octans_engine_get_devices(eng,&v,1)==(size_t)(pct!=0));
        if (pct) {
            CHECK(v.battery_percent==pct && v.kind==OCTANS_DEV_KEYBOARD);
            CHECK(v.power_state==(pct==61?OCTANS_PWR_DISCHARGING:OCTANS_PWR_CHARGING));
        }
        CHECK(opens==closes && vendor_writes==1 && packets<=5);
        octans_engine_destroy(eng);
    }
    compx_case=replay=0;
}

static void test_rog_aimpoint(void) {
    replay=1;
    for (int model=0; model<2; ++model) {
        octans_hid_info_t radio={.vid=0x0B05,.pid=model?0x1A72:0x1A68,.version=0x0305,
            .interface_num=0,.usage_page=0xFF01,.usage=1,.input_len=65,.output_len=65,
            .path=L"A",.group_key="radio"};
        octans_hid_info_t cable=radio;
        cable.pid-=2;
        wcscpy(cable.path,L"C"); strcpy(cable.group_key,"usb");
        for (int scenario=1; scenario<=7; ++scenario) {
            aimpoint_case=scenario;
            for (int order=0; order<2; ++order) {
                devices[order]=radio;
                devices[1-order]=cable;
                devices[2]=radio;
                devices[2].interface_num=2; devices[2].usage_page=0xFFC1;
                devices[2].input_len=21; devices[2].output_len=0;
                wcscpy(devices[2].path,L"status");
                if (scenario==7) {
                    devices[2]=radio;
                    wcscpy(devices[2].path,L"B"); strcpy(devices[2].group_key,"other");
                }
                present=3;
                opens=closes=packets=vendor_writes=0;
                octans_engine_t *eng=octans_engine_create(NULL);
                CHECK(!octans_engine_poll(eng,1));
                CHECK(opens==(scenario==7?3:2) && opens==closes);
                CHECK(vendor_writes==(scenario==5?0:opens));
                octans_device_view_t v[3]={0};
                size_t n=octans_engine_get_devices(eng,v,3);
                if (scenario==1 || scenario==6) {
                    CHECK(n==1 && v[0].kind==OCTANS_DEV_MOUSE && v[0].power_state==OCTANS_PWR_CHARGING);
                    CHECK(v[0].conn==(scenario==1 ? OCTANS_CONN_DONGLE_24G : OCTANS_CONN_WIRED));
                    CHECK(v[0].pid==(scenario==1 ? radio.pid : cable.pid));
                    CHECK(v[0].battery_percent==47);
                    if (scenario==1) {
                        CHECK(!strcmp(v[0].id,"0b05:radio"));
                        /* Multi-poll transitions: reversed bus order, unplug cable, switch to wired, re-plug dongle, unplug cable again. */
                        devices[0]=order ? radio : cable;
                        devices[1]=order ? cable : radio;
                        CHECK(!octans_engine_poll(eng,1));
                        CHECK(octans_engine_get_devices(eng,v,3)==1 && v[0].conn==OCTANS_CONN_DONGLE_24G &&
                              v[0].pid==radio.pid && v[0].power_state==OCTANS_PWR_CHARGING && v[0].battery_percent==47);
                        devices[0]=radio; present=1;
                        CHECK(!octans_engine_poll(eng,1));
                        CHECK(octans_engine_get_devices(eng,v,3)==1 && v[0].conn==OCTANS_CONN_DONGLE_24G &&
                              v[0].pid==radio.pid && v[0].power_state==OCTANS_PWR_DISCHARGING && v[0].battery_percent==3);
                        devices[0]=cable; present=1;
                        CHECK(!octans_engine_poll(eng,1));
                        CHECK(octans_engine_get_devices(eng,v,3)==1 && v[0].conn==OCTANS_CONN_WIRED &&
                              v[0].pid==cable.pid && v[0].power_state==OCTANS_PWR_CHARGING && v[0].battery_percent==47);
                        devices[0]=cable; devices[1]=radio; present=2;
                        CHECK(!octans_engine_poll(eng,1));
                        CHECK(octans_engine_get_devices(eng,v,3)==1 && v[0].conn==OCTANS_CONN_DONGLE_24G &&
                              v[0].pid==radio.pid && v[0].power_state==OCTANS_PWR_CHARGING && v[0].battery_percent==47);
                        devices[0]=radio; present=1;
                        CHECK(!octans_engine_poll(eng,1));
                        CHECK(octans_engine_get_devices(eng,v,3)==1 && v[0].conn==OCTANS_CONN_DONGLE_24G &&
                              v[0].pid==radio.pid && v[0].power_state==OCTANS_PWR_DISCHARGING && v[0].battery_percent==3);
                    }
                } else if (scenario==7) {
                    CHECK(n==2 && v[0].battery_percent+v[1].battery_percent==31);
                    CHECK(v[0].conn==OCTANS_CONN_DONGLE_24G && v[1].conn==OCTANS_CONN_DONGLE_24G);
                    /* Only B answers. Do not charge A or override B by bus order. */
                    aimpoint_case=8;
                    if (order) { devices[0]=devices[2]; devices[2]=cable; }
                    CHECK(!octans_engine_poll(eng,1));
                    CHECK(octans_engine_get_devices(eng,v,3)==2);
                    int a=!strcmp(v[0].id,"0b05:radio") ? 0 : 1;
                    CHECK(!strcmp(v[a].id,"0b05:radio") && v[a].battery_percent==3 &&
                          v[a].power_state==OCTANS_PWR_SLEEPING);
                    CHECK(!strcmp(v[1-a].id,"0b05:other") && v[1-a].battery_percent==28 &&
                          v[1-a].power_state==OCTANS_PWR_DISCHARGING);
                    aimpoint_case=7;
                    CHECK(!octans_engine_poll(eng,1));
                    CHECK(octans_engine_get_devices(eng,v,3)==2 &&
                          v[0].battery_percent+v[1].battery_percent==31);
                } else {
                    CHECK(!n && packets==(scenario<=3 ? 1 : 0));
                }
                octans_engine_destroy(eng);
            }
        }
    }
    aimpoint_case=replay=0; present=1;
}

static void test_hyperx_dual_interface(void) {
    present=2; replay=1;
    for (hx_case=HX_REPLY;hx_case<=HX_FLIGHT_SILENT;++hx_case) {
        int flight=hx_case>=HX_FLIGHT;
        devices[0]=(octans_hid_info_t){.vid=0x03F0,.pid=flight?0x0AC1:0x0FCC,.interface_num=3,
            .usage_page=flight?0xFF90:0xFF13,.usage=flight?0xFF00:1,.input_len=flight?64:62,
            .output_len=flight?64:62,.path=L"vendor",.group_key="wireless"};
        devices[1]=(octans_hid_info_t){.vid=0x03F0,.pid=flight?0x0AC1:0x01CD,.interface_num=flight?3:-1,
            .usage_page=0xFF13,.usage=1,.input_len=62,.output_len=62,.path=L"other",.group_key="other"};
        if (flight) strcpy(devices[1].group_key,"wireless");
        for (int order=0; order<2; ++order) {
            octans_hid_info_t tmp=devices[0]; devices[0]=devices[1]; devices[1]=tmp;
            vendor_writes=packets=opens=closes=0;
            octans_engine_t *eng=octans_engine_create(NULL);
            CHECK(!octans_engine_poll(eng,1));
            CHECK(opens==1 && closes==1 && vendor_writes==(hx_case<=HX_NO_CHARGE?2:1));
            if (hx_case==HX_NOISE) CHECK(packets==32);
            if (hx_case==HX_ZERO_REPLY) CHECK(packets==1);
            if (hx_case==HX_FLIGHT) CHECK(packets==3);
            octans_device_view_t v={0};
            int valid=hx_case<=HX_PUSH || hx_case==HX_FLIGHT;
            CHECK(octans_engine_get_devices(eng,&v,1)==(size_t)valid);
            if (valid) {
                CHECK(v.kind==OCTANS_DEV_HEADSET && v.battery_percent==(flight?85:75));
                CHECK(v.power_state==(hx_case==HX_NO_CHARGE ? OCTANS_PWR_UNKNOWN :
                      hx_case==HX_CHARGING || hx_case==HX_PUSH ? OCTANS_PWR_CHARGING : OCTANS_PWR_DISCHARGING));
            }
            octans_engine_destroy(eng);
        }
    }
    hx_case=0; replay=0; present=1;
}

static void test_hyperx_transport(void) {
    const uint16_t pids[] = {0x05B7, 0x0C9D, 0x08BE};
    present = replay = 1;
    for (size_t i = 0; i < ARRAYSIZE(pids); ++i) {
        int alpha = pids[i] == 0x08BE;
        devices[0] = (octans_hid_info_t){.vid=0x03F0,.pid=pids[i],.interface_num=3,
            .usage_page=0xFF13,.usage=alpha ? 0xFF00 : 1,.input_len=alpha ? 64 : 62,
            .output_len=alpha ? 64 : 62,.path=L"vendor",.group_key="hx"};
        for (vendor_silent = 0; vendor_silent <= (alpha ? 1 : 3); ++vendor_silent) {
            vendor_writes = packets = opens = closes = 0;
            octans_engine_t *eng = octans_engine_create(NULL);
            CHECK(!octans_engine_poll(eng, 1));
            CHECK(opens == 1 && closes == 1 && vendor_writes == 1);
            CHECK(packets == (vendor_silent == 2 ? 9 : alpha && vendor_silent ? 4 : 1));
            octans_device_view_t v = {0};
            int online = vendor_silent == 0 || vendor_silent == 2;
            CHECK(octans_engine_get_devices(eng, &v, 1) == (size_t)online);
            if (online) CHECK(v.battery_percent == 48 && v.kind == OCTANS_DEV_HEADSET);
            octans_engine_destroy(eng);
        }
    }
    replay = vendor_silent = 0;
}

static void test_hub_replies(int dailing) {
    present = 1;
    replay = 1;
    devices[0] = (octans_hid_info_t){.vid=0x3654,.pid=0x5055,.interface_num=4,
        .usage_page=0xFF05,.usage=1,.input_len=64,.output_len=64,.path=L"vendor",
        .group_key="zg4",.product=L"ZhuAudio ZG4",.manufacturer=L"Jieli Technology"};
    if (dailing) wcscpy(devices[0].product, L"DaiLing G4");
    hub_reports=2*dailing;
    for (scenario = ZG4_LATE; scenario <= ZG4_UNPLUG; ++scenario) {
        zg4_writes = zg4_reads = opens = closes = hub_checks = hub_drains = 0;
        octans_engine_t *eng = octans_engine_create(NULL);
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(opens == 1 && closes == 1 && zg4_writes == 1);
        CHECK(hub_checks == 2*dailing && hub_drains == 1);
        octans_device_view_t v = {0};
        if (scenario == ZG4_LATE || scenario == ZG4_BUSY) {
            CHECK(zg4_reads == (scenario == ZG4_LATE ? 2 : 13));
            CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == (dailing ? 73 : 100));
            CHECK(!wcscmp(v.name,devices[0].product) && !wcscmp(v.brand,dailing ? L"DAILING" : L"ZhuAudio"));
            CHECK(v.power_state == (dailing ? OCTANS_PWR_CHARGING : OCTANS_PWR_DISCHARGING));
        } else {
            CHECK(zg4_reads == (scenario == ZG4_STALE ? 16 : 1));
            CHECK(octans_engine_get_devices(eng, &v, 1) == 0);
        }
        octans_engine_destroy(eng);
    }
    hub_reports=0;
    if (dailing) {
        const octans_hid_info_t sample=devices[0];
        for (int wrong=0; wrong<12; ++wrong) {
            devices[0]=sample;
            if (wrong==1) devices[0].manufacturer[0]=L'X';
            if (wrong==2) wcscpy(devices[0].product,L"DaiLing G3");
            if (wrong==3) devices[0].is_bluetooth=1;
            if (wrong==4) devices[0].interface_num=3;
            if (wrong==5) devices[0].usage_page=0xFF02;
            if (wrong==6) devices[0].output_len=65;
            if (wrong==7) devices[0].open_error=ERROR_ACCESS_DENIED;
            if (wrong==8) devices[0].feature_len=1;
            if (wrong==9) devices[0].usage=2;
            hub_reports=wrong==10 ? 1 : wrong==11 ? 2 : 0;
            hub_live_feature=wrong==11;
            zg4_writes=zg4_reads=opens=closes=hub_checks=hub_drains=0;
            octans_engine_t *eng=octans_engine_create(NULL);
            octans_device_view_t v;
            CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,&v,1));
            CHECK(hub_checks==(wrong==0 ? 1 : wrong==10 ? 2 : 0));
            CHECK(opens==(wrong==0 || wrong>=10) && closes==opens);
            CHECK(!hub_drains && !zg4_writes && !zg4_reads);
            octans_engine_destroy(eng);
        }
        devices[0]=sample;
        hub_reports=hub_live_feature=0;
    }
    replay = 0;
}

static void test_rose_output(const wchar_t *ini) {
    /* #120, 38FF:0001. Same descriptor as the user's 68 s capture. */
    present = 1;
    replay = 1;
    devices[0] = (octans_hid_info_t){.vid=0x38FF,.pid=1,.interface_num=3,
        .usage_page=0xFF66,.usage=1,.input_len=64,.output_len=64,.path=L"rose",
        .group_key="rose",.product=L"ROSE FIRST ANGEL"};
    for (scenario = ROSE_INTR_OK; scenario <= ROSE_PUSH; ++scenario) {
        rose_writes = rose_controls = rose_reads = opens = closes = 0;
        octans_engine_t *eng = octans_engine_create(NULL);
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(opens == 1 && closes == 1 && rose_writes == 1);
        CHECK(rose_controls == (scenario == ROSE_CONTROL_OK || scenario == ROSE_BOTH_FAIL));
        octans_device_view_t v = {0};
        if (scenario <= ROSE_CONTROL_OK) {
            CHECK(rose_reads == 2 && octans_engine_get_devices(eng, &v, 1) == 1);
            CHECK(v.battery_percent == 75 && v.battery_left == 80 && v.battery_case == 90);
            CHECK(v.query_selectable);
            wchar_t key[64];
            CHECK(MultiByteToWideChar(CP_UTF8,0,v.id,-1,key,64));
            CHECK(WritePrivateProfileStringW(L"DeviceQuery",L"other-device",L"1",ini));
            octans_engine_reload_intervals(eng,GetTickCount64());
            CHECK(!octans_engine_poll_background(eng,1) && rose_writes==2);
            CHECK(octans_engine_get_devices(eng,&v,1)==1);
            uint64_t sample = v.updated_ms;
            CHECK(WritePrivateProfileStringW(L"DeviceQuery",key,L"1",ini));
            octans_engine_reload_intervals(eng,GetTickCount64());
            CHECK(!octans_engine_poll_background(eng,1) && rose_writes==2);
            CHECK(!octans_engine_poll(eng,1) && rose_writes==2);
            CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.cached_reading &&
                  v.updated_ms==sample && v.battery_percent==75);
            CHECK(WritePrivateProfileStringW(L"DeviceQuery",key,L"2",ini));
            octans_engine_reload_intervals(eng,GetTickCount64());
            CHECK(!octans_engine_poll(eng,1) && rose_writes==3);
            CHECK(octans_engine_get_devices(eng,&v,1)==1 && !v.cached_reading);
            /* An allowed, silent route must keep its normal sleep/removal policy. */
            int saved_scenario = scenario;
            scenario = ROSE_SILENT;
            CHECK(!octans_engine_poll_background(eng,1) && rose_writes==4);
            CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.power_state==OCTANS_PWR_SLEEPING);
            present=0;
            CHECK(!octans_engine_poll(eng,1) && octans_engine_get_devices(eng,&v,1)==1 &&
                  v.power_state==OCTANS_PWR_SLEEPING);
            present=1;
            scenario=saved_scenario;
            CHECK(WritePrivateProfileStringW(L"DeviceQuery",key,L"1bad",ini));
            octans_engine_reload_intervals(eng,GetTickCount64());
            CHECK(!octans_engine_poll(eng,1) && rose_writes==5);
            CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.battery_percent==75);
            sample = v.updated_ms;
            CHECK(WritePrivateProfileStringW(L"DeviceQuery",key,L"1",ini));
            octans_engine_reload_intervals(eng,GetTickCount64());
            merge_time = sample + OCTANS_ASLEEP_KEEP_MS + 1;
            CHECK(!octans_engine_poll_background(eng,1) && rose_writes==5);
            CHECK(octans_engine_get_devices(eng,&v,1)==1 && v.cached_reading &&
                  v.battery_percent==-1 && !v.battery_parts && v.updated_ms==sample);
            present=0;
            partial=1;
            CHECK(octans_engine_poll(eng,1)==OCTANS_ERR_IO && octans_engine_get_devices(eng,&v,1)==1);
            partial=0;
            CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,&v,1));
            merge_time=0;
            present=1;
            CHECK(WritePrivateProfileStringW(L"DeviceQuery",NULL,NULL,ini));
        } else if (scenario == ROSE_PUSH) {
            CHECK(rose_reads == 5 && octans_engine_get_devices(eng,&v,1) == 1);
            CHECK(v.kind == OCTANS_DEV_HEADSET && v.battery_percent == 80 && !v.battery_parts);
            poll_due(eng,ini,v.id);
            CHECK(rose_writes == 2 && rose_reads == 11);
        } else {
            CHECK(!octans_engine_get_devices(eng, &v, 1));
            CHECK(rose_reads == (scenario == ROSE_SILENT ? 6 : 0));
        }
        octans_engine_destroy(eng);
    }
    /* #273: three separate scheduled transactions on the same enumeration.
     * A silent short query gets a single try with RoseLink's complete list.
     * Keep it only if it actually returned a valid battery. */
    const proto_entry_t *entry = NULL;
    for (size_t i = 0; i < g_protocols_count; ++i)
        if (g_protocols[i].variant == VAR_INDEP_ROSE_FIRST_ANGEL) entry = &g_protocols[i];
    CHECK(entry && octans_proto_matches_iface(entry, devices));
    for (int silent = 0; silent <= 1; ++silent) {
        scenario = silent ? ROSE_SILENT : ROSE_STATUS_ONLY;
        rose_writes = rose_controls = rose_reads = opens = closes = 0;
        int16_t cache = 0;
        for (int poll = 1; poll <= 3; ++poll) {
            octans_proto_reading_t r = {0};
            int ok = octans_proto_query_iface_cached(entry, devices, devices, 1, 250, 0, &cache, &r);
            CHECK(!!ok == (!silent && poll == 2));
            if (ok) CHECK(r.kind == OCTANS_DEV_HEADSET && r.battery_percent == 80);
            CHECK(rose_writes == poll && !rose_controls && opens == poll && closes == poll);
        }
        CHECK(rose_reads == (silent ? 18 : 17));
    }
    for (scenario=ROSE_OTHER_SEQUENCE; scenario<=ROSE_PREFER_CURRENT; ++scenario) {
        rose_writes=rose_controls=rose_reads=opens=closes=0;
        octans_proto_reading_t r={0};
        int ok=octans_proto_query_iface(entry, devices, 0, 0, &r);
        CHECK(!!ok==(scenario!=ROSE_BAD_SUM));
        if (ok) CHECK(r.battery_percent==(scenario==ROSE_OTHER_SEQUENCE ? 97 : 73));
        CHECK(rose_writes==1 && !rose_controls && opens==1 && closes==1);
    }
    replay = 0;
}

static void test_f87v2c_collections(void) {
    /* Both vendor collections from the #180 inventory. Give the other
     * interface a plausible but different reply to expose ordering bugs. */
    octans_hid_info_t saved[2] = {devices[0], devices[1]};
    size_t old_present = present;
    octans_hid_info_t control = {.vid=0x0C45, .pid=0xFEFC, .interface_num=2,
        .usage_page=0xFF80, .usage=1, .input_len=33, .output_len=33,
        .manufacturer=L"HFD", .product=L"AULA F87ProV2C Dongle", .path=L"v2c", .group_key="v2c"};
    octans_hid_info_t aux = control;
    aux.interface_num = 3;
    aux.usage_page = 0xFF70;
    aux.usage = 0x71;
    aux.input_len = aux.output_len = 65;
    wcscpy(aux.path, L"lt_usb"); /* slot 1 of the shared AA mock */
    sim25_mode = 2;
    sim25_reply_pct = 67;
    sim25_reply_wired = 99;
    replay = 1;
    for (int first = 0; first < 2; ++first) {
        devices[first] = control;
        devices[1-first] = aux;
        present = 2;
        opens = closes = sim25_writes = 0;
        octans_engine_t *eng = octans_engine_create(NULL);
        octans_device_view_t v = {0};
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == 67);
        CHECK(opens == 1 && closes == 1 && sim25_writes == 1 && sim25_last_len[0] == 33);
        octans_engine_destroy(eng);
    }
    present = 1;
    devices[0] = aux;
    opens = sim25_writes = 0;
    octans_engine_t *eng = octans_engine_create(NULL);
    CHECK(!octans_engine_poll(eng, 1) && !opens && !sim25_writes);
    CHECK(octans_proto_skip_generic_iface(&aux));
    const proto_entry_t *entry = NULL;
    for (size_t i = 0; i < g_protocols_count; ++i)
        if (g_protocols[i].variant == VAR_INDEP_AULA_KBD_AA &&
            octans_proto_matches_iface(g_protocols+i, &control)) { entry = g_protocols+i; break; }
    octans_proto_reading_t r = {0};
    CHECK(entry && !octans_proto_matches_iface(entry, &aux));
    CHECK(entry && !octans_proto_query_iface(entry, &aux, 0, 0, &r) && !opens && !sim25_writes);
    wcscpy(aux.product, L"AULA NOVA98 Dongle");
    CHECK(!octans_proto_skip_generic_iface(&aux) && octans_proto_matches_iface(entry, &aux));
    octans_engine_destroy(eng);
    sim25_mode = sim25_reply_pct = sim25_reply_wired = replay = 0;
    memcpy(devices, saved, sizeof(saved));
    present = old_present;
}

static void test_manual_f87(void) {
    /* #39: writing anything can turn the backlight on. A scheduled skip
     * must not manufacture a sleep event or refresh the last sample. */
    octans_hid_info_t saved = devices[0];
    size_t old_present = present;
    for (int two_spaces = 0; two_spaces <= 1; ++two_spaces) {
        devices[0] = (octans_hid_info_t){.vid=0x0C45, .pid=0xFEFE, .interface_num=3,
            .usage_page=0xFF60, .usage=0x61, .input_len=33, .output_len=33,
            .path=L"vendor", .product=L"AULA F87ProV2D Dongle", .group_key="manual87"};
        if (two_spaces) wcscpy(devices[0].product, L"AULA F87ProV2D  Dongle");
        present = replay = 1;
        scan_time = 1000000;
        f87_pending = f87_writes = 0;
        f87_level = 88;
        octans_engine_t *eng = octans_engine_create(NULL);
        octans_device_view_t v = {0};
        CHECK(octans_engine_poll_background(eng, 1) == OCTANS_OK);
        CHECK(!octans_engine_get_devices(eng, &v, 1) && !f87_writes);
        CHECK(octans_engine_poll(eng, 1) == OCTANS_OK && f87_writes == 3);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == 88);
        uint64_t at = v.updated_ms;
        CHECK(at == scan_time && !v.cached_reading);
        scan_time += 15000;
        CHECK(octans_engine_poll_background(eng, 0) == OCTANS_OK);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == 88);
        CHECK(v.cached_reading && v.updated_ms == at && v.power_state == OCTANS_PWR_CHARGING);
        f87_level = -1;
        CHECK(octans_engine_poll(eng, 1) == OCTANS_OK && f87_writes == 4);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == 88);
        CHECK(v.cached_reading && v.updated_ms == at && v.power_state == OCTANS_PWR_CHARGING);
        scan_time = at + OCTANS_ASLEEP_KEEP_MS + 1;
        CHECK(octans_engine_poll_background(eng, 1) == OCTANS_OK && f87_writes == 4);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == -1);
        f87_writes = f87_pending = 0;
        CHECK(octans_engine_poll(eng, 1) == OCTANS_OK && f87_writes == 1);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == -1);
        CHECK(v.cached_reading && v.updated_ms == at && v.power_state == OCTANS_PWR_UNKNOWN);
        f87_writes = f87_pending = 0;
        f87_level = 73;
        CHECK(octans_engine_poll(eng, 1) == OCTANS_OK && f87_writes == 3);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == 73);
        CHECK(v.updated_ms == scan_time && !v.cached_reading);
        present = 0;
        CHECK(octans_engine_poll_background(eng, 1) == OCTANS_OK && f87_writes == 3);
        CHECK(!octans_engine_get_devices(eng, &v, 1));
        /* A receiver alone is not a reading, even after a successful
         * session on the same port. */
        present = 1;
        f87_level = -1;
        CHECK(octans_engine_poll(eng, 1) == OCTANS_OK && f87_writes == 4);
        CHECK(!octans_engine_get_devices(eng, &v, 1));
        CHECK(octans_engine_poll_background(eng, 1) == OCTANS_OK && f87_writes == 4);
        CHECK(!octans_engine_get_devices(eng, &v, 1));
        octans_engine_destroy(eng);
    }
    /* Re-enumeration may lose the descriptor or the USB parent temporarily.
     * An unrelated receiver on a different parent must never inherit a card. */
    for (int loss = 0; loss < 3; ++loss) {
        devices[0] = (octans_hid_info_t){.vid=0x0C45,.pid=0xFEFE,.interface_num=3,
            .usage_page=0xFF60,.usage=0x61,.input_len=33,.output_len=33,
            .path=L"vendor",.product=L"AULA F87ProV2D Dongle",.group_key="f87@22222222"};
        if (loss == 2) strcpy(devices[0].group_key, "f87");
        scan_time = 1000000;
        f87_writes = f87_pending = 0;
        f87_level = 88;
        octans_engine_t *eng = octans_engine_create(NULL);
        octans_device_view_t v = {0};
        CHECK(!octans_engine_poll(eng, 1) && f87_writes == 3);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == 88);
        uint64_t at = v.updated_ms;
        if (!loss) {
            devices[0].open_error = ERROR_ACCESS_DENIED;
            devices[0].usage_page = devices[0].usage = 0;
            devices[0].input_len = devices[0].output_len = 0;
            devices[0].product[0] = 0;
        } else {
            strcpy(devices[0].group_key, loss == 1 ? "f87" : "f87@22222222");
        }
        scan_time += 15000;
        CHECK(!octans_engine_poll_background(eng, 1) && f87_writes == 3);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == 88);
        CHECK(v.power_state == OCTANS_PWR_CHARGING && v.cached_reading && v.updated_ms == at);
        scan_time = at + OCTANS_ASLEEP_KEEP_MS + 1;
        CHECK(!octans_engine_poll_background(eng, 1) && f87_writes == 3);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == -1);
        CHECK(v.power_state == OCTANS_PWR_UNKNOWN && v.cached_reading && v.updated_ms == at);
        if (loss == 2) present = 0;
        else strcpy(devices[0].group_key, "f87@33333333");
        CHECK(!octans_engine_poll_background(eng, 1) && f87_writes == 3);
        CHECK(!octans_engine_get_devices(eng, &v, 1));
        octans_engine_destroy(eng);
    }
    present = 1;
    for (int wrong = 0; wrong < 5; ++wrong) {
        devices[0] = (octans_hid_info_t){.vid=0x0C45,.pid=0xFEFE,.interface_num=3,
            .usage_page=0xFF60,.usage=0x61,.input_len=33,.output_len=33,
            .path=L"vendor",.product=L"AULA F87ProV2D Dongle",.group_key="aux87"};
        if (wrong == 0) devices[0].interface_num = 4;
        if (wrong == 1) devices[0].usage_page = 0xFF68;
        if (wrong == 2) devices[0].usage = 2;
        if (wrong == 3) devices[0].input_len = devices[0].output_len = 65;
        if (wrong == 4) devices[0].feature_len = 1;
        f87_writes = f87_pending = opens = 0;
        f87_level = 0;
        octans_engine_t *eng = octans_engine_create(NULL);
        octans_device_view_t v;
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(!opens && !f87_writes && !octans_engine_get_devices(eng, &v, 1));
        octans_engine_destroy(eng);
    }
    scan_time = f87_level = replay = 0;
    devices[0] = saved;
    present = old_present;
}

static void test_poll_mutex_recovery(void) {
    /* #120: losing the shared lock must block all I/O, but only while unavailable. */
    wchar_t name[80];
    swprintf(name, ARRAYSIZE(name), L"Local\\OctansScanTest-%lu", GetCurrentProcessId());
    octans_hid_info_t saved[ARRAYSIZE(devices)];
    memcpy(saved, devices, sizeof(saved));
    size_t old_present = present;
    devices[0] = (octans_hid_info_t){.vid=0x41E4,.pid=0x1102,.version=0x141F,.interface_num=2,
        .usage_page=0xFF0B,.usage=0x104,.input_len=61,.output_len=61,.feature_len=61,
        .path=L"a5-61",.product=L"MCHOSE A5 V2 Ultra",.group_key="a5"};
    devices[1] = devices[0];
    devices[1].usage_page = 0xFF01;
    devices[1].usage = 1;
    devices[1].input_len = devices[1].output_len = devices[1].feature_len = 65;
    wcscpy(devices[1].path, L"a5-65");
    devices[2] = (octans_hid_info_t){.vid=0x38FF,.pid=1,.interface_num=3,.usage_page=0xFF66,
        .usage=1,.input_len=64,.output_len=64,.path=L"rose",.group_key="rose",.product=L"ROSE FIRST ANGEL"};
    present = 3;
    replay = 1;
    scan_mutex_name = name;
    for (int manual = 0; manual <= 1; ++manual) {
        HANDLE conflict = CreateEventW(NULL, TRUE, FALSE, name);
        CHECK(conflict != NULL);
        octans_engine_t *eng = octans_engine_create(NULL);
        scenario = ROSE_OTHER_SEQUENCE;
        rose_reads = rose_writes = 0;
        int before = enumerations;
        CHECK(octans_engine_poll_background(eng, 1) == OCTANS_ERR_IO);
        CHECK(octans_engine_poll(eng, 1) == OCTANS_ERR_IO);
        CHECK(enumerations == before && !rose_writes);
        CloseHandle(conflict);
        CHECK((manual ? octans_engine_poll(eng, 1) : octans_engine_poll_background(eng, 0)) == OCTANS_OK);
        octans_device_view_t v[2] = {0};
        CHECK(octans_engine_get_devices(eng, v, 2) == 2 && rose_writes == 1);
        int mouse_index = v[0].vid == 0x41E4 ? 0 : 1;
        CHECK(v[mouse_index].vid == 0x41E4 && v[mouse_index].battery_percent == 98);
        CHECK(v[1-mouse_index].vid == 0x38FF && v[1-mouse_index].battery_percent == 97);
        HANDLE lock = OpenMutexW(SYNCHRONIZE, FALSE, name);
        CHECK(lock != NULL);
        if (lock) CloseHandle(lock);
        octans_engine_destroy(eng);
    }
    scan_mutex_name = NULL;
    replay = 0;
    present = old_present;
    memcpy(devices, saved, sizeof(saved));
}

static void test_keyboard_safety_33(void) {
    octans_hid_info_t g[3];
    for (int j=0; j<3; ++j)
        g[j]=(octans_hid_info_t){.vid=0x258A,.pid=0x010C,.interface_num=1,.version=0x1401,
            .manufacturer=L"BY Tech",.product=L"Gaming Keyboard",.group_key="f99",
            .usage_page=0xFF00,.usage=1,.input_len=8,.feature_len=520};
    g[1].input_len=0; g[1].feature_len=6;
    g[2].input_len=4; g[2].feature_len=0;
    for (unsigned a=0;a<3;++a) for (unsigned b=0;b<3;++b) if (a!=b) {
        octans_hid_info_t h[3]={g[a],g[b],g[3-a-b]};
        for (size_t i=0;i<3;++i) {
            CHECK(octans_f99_route(h+i,h,3)==(h[i].feature_len==520 ? F99_QUERY : F99_HOLD));
            CHECK(octans_proto_no_power_group(h+i,h,3));
        }
    }
    for (size_t n=1;n<3;++n) CHECK(octans_f99_route(g,g,n)==F99_HOLD);
    for (int j=0;j<7;++j) {
        octans_hid_info_t h[3]={g[0],g[1],g[2]};
        if (j==0) wcscpy(h[1].product,L"MCHOSE G75");
        if (j==1) h[1].feature_len=520;
        if (j==2) h[1].output_len=20;
        if (j==3) h[2].open_error=5;
        if (j==4) h[0].is_system_exclusive=1;
        if (j==5) h[0].version=0x0200;
        if (j==6) h[2].group_key[0]=0;
        CHECK(octans_f99_route(h,h,3)==F99_HOLD);
    }
    /* The shared ID and a different revision do not opt into this path. */
    for (int i=0;i<3;++i) g[i].version=0x0200;
    CHECK(octans_f99_route(g,g,3)==F99_OTHER);
    octans_hid_info_t save=devices[0];
    size_t original=present;
    devices[0]=(octans_hid_info_t){.vid=0x3854,.pid=0x0303,.version=0x0103,.interface_num=2,
        .usage_page=0xFF60,.usage=0x61,.input_len=65,.output_len=65,.path=L"made",
        .group_key="made",.manufacturer=L"MelGeek",.product=L"MADE90 PW-2.4G"};
    present=1; replay=1; opens=closes=0;
    made_event=88; made_offline=1;
    octans_engine_t *eng=octans_engine_create(NULL);
    octans_device_view_t card;
    CHECK(!octans_engine_poll_background(eng,1));
    CHECK(!octans_engine_get_devices(eng,&card,1));
    made_event=88;
    CHECK(!octans_engine_poll_background(eng,1));
    CHECK(octans_engine_get_devices(eng,&card,1)==1 && card.battery_percent==88);
    CHECK(card.kind==OCTANS_DEV_KEYBOARD && card.power_state==OCTANS_PWR_UNKNOWN);
    made_event=73;
    CHECK(!octans_engine_poll(eng,1));
    CHECK(octans_engine_get_devices(eng,&card,1)==1 && card.battery_percent==73);
    octans_engine_destroy(eng);
    CHECK(opens==closes);
    devices[0]=save;
    present=original; replay=0;
}

static void test_switch_pro(void) {
    octans_hid_info_t saved[2];
    memcpy(saved,devices,sizeof(saved));
    octans_hid_info_t h={.vid=0x057E,.pid=0x2009,.usage_page=1,.usage=5,.is_bluetooth=1,
        .interface_num=-1,.input_len=362,.output_len=49,.product=L"Wireless Gamepad",
        .manufacturer=L"Nintendo",.path=L"hid#vid&0002057e_pid&2009#A"};
    CHECK(octans_hid_group_switch_pro(&h));
    devices[0]=h;
    h.path[0]=L'H';
    CHECK(octans_hid_group_switch_pro(&h) && !strcmp(h.group_key,devices[0].group_key));
    h.path[wcslen(h.path)-1]=L'B';
    CHECK(octans_hid_group_switch_pro(&h) && strcmp(h.group_key,devices[0].group_key));
    devices[1]=h;
    h.is_bluetooth=0;
    CHECK(!octans_hid_group_switch_pro(&h));
    h.is_bluetooth=1;
    h.pid=0x2006;
    CHECK(!octans_hid_group_switch_pro(&h));
    octans_proto_reading_t r={.vid=0x057E,.pid=0x2009,.conn=OCTANS_CONN_BLUETOOTH};
    uint8_t packet[49]={0x3f,0,0x60};
    CHECK(!octans_proto_parse_indep(packet,49,VAR_INDEP_SWITCH_PRO,&r));
    packet[0]=0x30;
    CHECK(!octans_proto_parse_indep(packet,48,VAR_INDEP_SWITCH_PRO,&r));
    packet[2]=0xa1;
    CHECK(!octans_proto_parse_indep(packet,49,VAR_INDEP_SWITCH_PRO,&r));
    r.pid=0x2006;
    packet[2]=0x91;
    CHECK(octans_proto_parse_indep(packet,3,VAR_INDEP_SWITCH_PRO,&r) && r.battery_percent==100);
    replay=1;
    present=2;
    switch_state[0]=0x60;
    switch_state[1]=0x91;
    const proto_entry_t *pro=NULL;
    for (size_t i=0;i<g_protocols_count;++i)
        if (g_protocols[i].variant==VAR_INDEP_SWITCH_PRO && octans_proto_matches_iface(g_protocols+i,devices))
            pro=g_protocols+i;
    CHECK(pro != NULL);
    switch_request=1;
    switch_writes=0;
    CHECK(octans_switch_manual(pro,devices,5,&r) && r.battery_percent==75 && !switch_writes);
    switch_state[0]=0x3F;
    CHECK(octans_switch_manual(pro,devices,5,&r) && r.battery_percent==75 && switch_writes==1);
    switch_state[0]=0x3F;
    switch_request=-1;
    CHECK(!octans_switch_manual(pro,devices,5,&r) && switch_writes==2);
    CHECK(!octans_switch_manual(pro,devices,5,&r) && switch_writes==2);
    switch_state[0]=0x3F;
    CHECK(!octans_proto_query_iface(pro,devices,5,0,&r) && switch_writes==2);
    octans_hid_info_t other=devices[0];
    other.product[0]=0;
    CHECK(!octans_switch_manual(pro,&other,5,&r) && switch_writes==2);
    switch_request=0;
    switch_state[0]=0x60;
    octans_config_t cfg={0};
    octans_engine_t *eng=octans_engine_create(&cfg);
    octans_device_view_t v[2]={0};
    CHECK(!octans_engine_poll(eng,1));
    CHECK(octans_engine_get_devices(eng,v,2)==2 && strcmp(v[0].id,v[1].id));
    int a=v[0].battery_percent==75 ? 0 : 1;
    CHECK(v[a].battery_percent==75 && v[a].is_estimated && v[a].power_state==OCTANS_PWR_DISCHARGING);
    CHECK(v[1-a].battery_percent==-1 && !v[1-a].is_low_battery && v[1-a].power_state==OCTANS_PWR_CHARGING);
    char id[sizeof(v[0].id)];
    strcpy(id,v[1-a].id);
    devices[0]=devices[1];
    present=1;
    switch_state[1]=0x40;
    CHECK(!octans_engine_poll(eng,1));
    CHECK(octans_engine_get_devices(eng,v,2)==1 && !strcmp(id,v[0].id) && v[0].battery_percent==50);
    scan_time=v[0].updated_ms;
    for (int i=0; i<3; ++i) {
        uint64_t previous=v[0].updated_ms;
        scan_time+=16000;
        switch_state[1]=i==0 ? 0x3F : -1;
        if (i==2) {
            devices[0].open_error=ERROR_ACCESS_DENIED;
            strcpy(devices[0].group_key,"057e:2009");
        }
        CHECK(!octans_engine_poll_background(eng,i==2));
        CHECK(octans_engine_get_devices(eng,v,2)==1 && !strcmp(id,v[0].id) &&
              v[0].updated_ms==previous && v[0].battery_percent==50 &&
              v[0].power_state==OCTANS_PWR_SLEEPING && !v[0].source_removed);
        scan_time+=16000;
        devices[0]=devices[1];
        switch_state[1]=0x40;
        CHECK(!octans_engine_poll_background(eng,i==2));
        CHECK(octans_engine_get_devices(eng,v,2)==1 && !strcmp(id,v[0].id) &&
              v[0].updated_ms==scan_time && v[0].power_state==OCTANS_PWR_DISCHARGING);
    }
    switch_state[1]=-1;
    scan_time+=300001;
    CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,v,2));
    switch_state[1]=0x40;
    CHECK(!octans_engine_poll(eng,1) && octans_engine_get_devices(eng,v,2)==1 &&
          !strcmp(id,v[0].id) && v[0].updated_ms==scan_time);
    devices[0]=saved[0];
    partial=1;
    CHECK(!octans_engine_poll(eng,1) && octans_engine_get_devices(eng,v,2)==1 &&
          !strcmp(id,v[0].id) && !v[0].source_removed);
    partial=0;
    present=0;
    CHECK(!octans_engine_poll(eng,1) && !octans_engine_get_devices(eng,v,2));
    scan_time=0;
    octans_engine_destroy(eng);
    memcpy(devices,saved,sizeof(saved));
    replay=0;
}

static void test_parent_tag_loss(void) {
    octans_hid_info_t saved = devices[0];
    size_t old_count = present;
    int old_mouse = mouse;
    octans_config_t cfg = {0};
    octans_engine_t *eng = octans_engine_create(&cfg);
    octans_device_view_t v;
    present = 1;
    mouse = 44;
    devices[0] = (octans_hid_info_t){.vid=0x04F3,.pid=0x026E,.usage_page=10,.input_len=32,
                                    .interface_num=1,.path=L"mouse",.product=L"EWEADN X23 Pro",
                                    .group_key="vid_04f3&pid_026e@22222222"};
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, &v, 1) == 1);
    mouse = -1;
    devices[0].open_error = ERROR_ACCESS_DENIED;
    devices[0].usage_page = devices[0].input_len = 0;
    strcpy(devices[0].group_key, "vid_04f3&pid_026e");
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, &v, 1) == 1 &&
          !v.source_removed && v.battery_percent == 44);
    strcpy(devices[0].group_key, "vid_04f3&pid_026e@11111111");
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, &v, 1) == 1 && v.source_removed);
    octans_engine_destroy(eng);
    eng = octans_engine_create(&cfg);
    devices[0].open_error = 0;
    devices[0].usage_page = 10;
    devices[0].input_len = 32;
    mouse = 44;
    strcpy(devices[0].group_key, "vid_04f3&pid_026e");
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, &v, 1) == 1);
    mouse = -1;
    devices[0].open_error = ERROR_ACCESS_DENIED;
    strcpy(devices[0].group_key, "vid_04f3&pid_026e@22222222");
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, &v, 1) == 1 &&
          !v.source_removed && v.battery_percent == 44);
    mouse = old_mouse;
    devices[0] = saved;
    present = old_count;
    octans_engine_destroy(eng);
}

static void test_misiom_presence(void) {
    octans_hid_info_t saved[2];
    memcpy(saved, devices, sizeof(saved));
    size_t old_count = present;
    octans_config_t cfg = {0};
    octans_engine_t *eng = octans_engine_create(&cfg);
    octans_device_view_t v[2] = {0};
    scan_time = 1000000;
    present = 0;
    scan_misiom_fixture(1, 0);
    CHECK(!octans_engine_poll_background(eng, 1));
    CHECK(octans_engine_get_devices(eng, v, 2) == 1 && v[0].battery_percent == 83 &&
          !v[0].source_removed);
    char first[64];
    strcpy(first, v[0].id);
    /* The same control path cannot create a second card when its parent
     * tag disappears while the current reading is still deferred. */
    scan_misiom_errors(1, 0);
    scan_time += 1000;
    CHECK(!octans_engine_discover(eng, 0));
    CHECK(octans_engine_get_devices(eng, v, 2) == 1 && !v[0].source_removed &&
          v[0].updated_ms == 1000000);
    scan_misiom_errors(1, 1);
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, v, 2) == 1 &&
          !v[0].source_removed && !strcmp(v[0].id, first) && v[0].updated_ms == 1000000);
    scan_misiom_errors(0, 0);
    scan_misiom_fixture(0, 1);
    CHECK(!octans_engine_discover(eng, 0) && octans_engine_get_devices(eng, v, 2) == 1 &&
          !v[0].source_removed);
    scan_misiom_fixture(0, 0);
    int before = enumerations;
    scan_time += 16000;
    CHECK(!octans_engine_poll_background(eng, 0) && octans_engine_get_devices(eng, v, 2) == 1 &&
          before == enumerations && v[0].source_removed);
    scan_misiom_fixture(2, 0);
    present = 2;
    devices[0] = (octans_hid_info_t){.vid=0x39A5,.pid=0x3D21,.group_key="aries@11111111",
                                     .path=L"aaaa-hid",.feature_len=32};
    devices[1] = (octans_hid_info_t){.vid=0x39A5,.pid=0x3D21,.group_key="aries@22222222",
                                     .path=L"bbbb-hid",.feature_len=32};
    CHECK(!octans_engine_poll(eng, 1));
    CHECK(octans_engine_get_devices(eng, v, 2) == 2 && !v[0].source_removed && !v[1].source_removed);
    int a = !strcmp(first, v[0].id) ? 0 : 1;
    CHECK(!strcmp(first, v[a].id) && v[a].battery_percent == 83 && v[1-a].battery_percent == 52);
    char other[64];
    strcpy(other, v[1-a].id);
    for (int lost = 1; lost >= 0; --lost) {
        scan_misiom_errors(lost, 0);
        scan_time += 16000;
        CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, v, 2) == 2);
        a = !strcmp(first, v[0].id) ? 0 : 1;
        CHECK(!strcmp(first, v[a].id) && !strcmp(other, v[1-a].id) &&
              !v[a].source_removed && !v[1-a].source_removed &&
              v[a].updated_ms == scan_time && v[1-a].updated_ms == scan_time);
    }
    present = 1;
    scan_misiom_fixture(1, 0);
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, v, 2) == 2);
    for (int i=0; i<2; ++i) CHECK(v[i].source_removed == (strcmp(v[i].id, first) != 0));
    /* Even with unavailable caps the known HID sibling is still present. */
    scan_misiom_fixture(0, 0);
    devices[0].open_error = ERROR_ACCESS_DENIED;
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, v, 2) == 2);
    a = !strcmp(first, v[0].id) ? 0 : 1;
    CHECK(!v[a].source_removed && v[1-a].source_removed);
    present = 0;
    CHECK(!octans_engine_discover(eng, 0) && octans_engine_get_devices(eng, v, 2) == 2 &&
          v[0].source_removed && v[1].source_removed);
    scan_misiom_fixture(1, 0);
    ++scan_time;
    CHECK(!octans_engine_discover(eng, 0) && octans_engine_get_devices(eng, v, 2) == 2);
    a = !strcmp(first, v[0].id) ? 0 : 1;
    CHECK(!v[a].source_removed && v[a].updated_ms == scan_time && v[1-a].source_removed);
    CHECK(scan_misiom_io_ok());
    octans_engine_destroy(eng);

    /* First sighting lacked a USB parent. Keep the learned association
     * even across consecutive scans with an inaccessible HID sibling. */
    eng = octans_engine_create(&cfg);
    scan_misiom_errors(1, 0);
    CHECK(!octans_engine_poll(eng, 1));
    scan_misiom_errors(0, 0);
    present = 1;
    devices[0].open_error = 0;
    CHECK(!octans_engine_poll(eng, 1));
    scan_misiom_fixture(0, 0);
    devices[0].open_error = ERROR_ACCESS_DENIED;
    for (int i=0; i<2; ++i) {
        CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, v, 2) == 1 &&
              !v[0].source_removed && v[0].battery_percent == 83);
    }
    octans_engine_destroy(eng);

    /* A starts alone with the old name-based key. B must not steal it
     * when only B is present at the next launch. */
    octans_backend_ops_t ops = {0};
    eng = octans_engine_create(&cfg);
    octans_engine_bind_ui(eng, &ops);
    scan_misiom_fixture(1, 0);
    present = 0;
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, v, 2) == 1 &&
          !strcmp(v[0].id, first));
    CHECK(!ops.set_device_alias(eng, first, L"Aries A"));
    devices[0] = devices[1];
    present = 1;
    scan_misiom_fixture(2, 0);
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, v, 2) == 2);
    CHECK(!ops.set_device_alias(eng, other, L"Aries B"));
    octans_engine_destroy(eng);
    eng = octans_engine_create(&cfg);
    octans_engine_bind_ui(eng, &ops);
    scan_misiom_reverse(1);
    scan_misiom_fixture(1, 0);
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, v, 2) == 1 &&
          !strcmp(v[0].id, other) && !wcscmp(v[0].name, L"Aries B"));
    scan_misiom_fixture(2, 0);
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, v, 2) == 2);
    a = !strcmp(first, v[0].id) ? 0 : 1;
    CHECK(!wcscmp(v[a].name, L"Aries A") && !wcscmp(v[1-a].name, L"Aries B"));
    scan_misiom_reverse(0);
    octans_engine_destroy(eng);
    eng = octans_engine_create(&cfg);
    octans_engine_bind_ui(eng, &ops);
    present = 0;
    scan_misiom_fixture(1, 0);
    scan_misiom_errors(1, 0);
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, v, 2) == 1 &&
          !strcmp(v[0].id, first) && !wcscmp(v[0].name, L"Aries A"));
    scan_misiom_errors(0, 0);
    CHECK(!octans_engine_poll(eng, 1) && octans_engine_get_devices(eng, v, 2) == 1 &&
          !strcmp(v[0].id, first) && !wcscmp(v[0].name, L"Aries A"));
    scan_misiom_fixture(0, 0);
    scan_time = 0;
    present = old_count;
    memcpy(devices, saved, sizeof(saved));
    octans_engine_destroy(eng);
}

static void test_qingyu_idle(const wchar_t *product) {
    qy_queries = 0;
    octans_hid_info_t original[3];
    memcpy(original, devices, sizeof(devices));
    devices[0] = (octans_hid_info_t){.vid=0x05AC,.pid=0x024F,.interface_num=3,
        .usage_page=0xFF60,.usage=0x61,.input_len=33,.output_len=33,.path=L"qy",
        .group_key="qingyu"};
    wcscpy(devices[0].product,product);
    devices[1] = (octans_hid_info_t){.vid=0x05AC,.pid=0x024F,.usage_page=1,.usage=6,
        .path=L"\\\\?\\hid#vid_05ac&pid_024f&mi_02&col01#8&11112222&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}\\kbd",
        .group_key="qingyu",.is_system_exclusive=1};
    const wchar_t *raw = L"\\\\?\\HID#VID_05AC&PID_024F&MI_02&Col01#8&11112222&0&0000#{884b96c3-56ef-11d1-bc8c-00a0c91405dd}";
    const wchar_t *other = L"\\\\?\\HID#VID_05AC&PID_024F&MI_02&Col01#8&33334444&0&0000#{884b96c3-56ef-11d1-bc8c-00a0c91405dd}";
    devices[2] = (octans_hid_info_t){.vid=0x05AC,.pid=0x024F,.usage_page=0xFF59,.usage=0x61,
        .interface_num=4,.input_len=65,.output_len=65,.path=L"aux",.group_key="qingyu"};
    scan_time = 1000000;
    present = 3;
    replay = 0;
    mouse = first = second = -1;
    octans_engine_t *eng = octans_engine_create(NULL);
    octans_device_view_t v;
    qy_level = -1;
    CHECK(!octans_engine_poll_background(eng, 1) && qy_queries == 1);
    qy_level = 51;
    int local = !wcscmp(product, L"2.4G Wireless Receiver");
    if (local) {
        CHECK(!octans_engine_discover(eng, 1) && qy_queries == 2);
        CHECK(!octans_engine_discover(eng, 1) && qy_queries == 2);
    } else {
        CHECK(!octans_engine_poll_background(eng, 1) && qy_queries == 1);
        CHECK(!octans_engine_poll(eng, 1) && qy_queries == 2);
    }
    CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == 51);
    uint64_t stamp = v.updated_ms;
    qy_level = 42;
    octans_kbd_activity_note(octans_kbd_activity_path_key(other), scan_time);
    scan_time += 15000;
    CHECK(!octans_engine_poll_background(eng, 0) && qy_queries == 2);
    CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.cached_reading &&
          v.updated_ms == stamp && v.battery_percent == 51);
    octans_kbd_activity_note(octans_kbd_activity_path_key(raw), scan_time);
    scan_time += 15000;
    CHECK(!octans_engine_poll_background(eng, 0) && qy_queries == 3);
    CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && !v.cached_reading && v.battery_percent == 42);
    stamp = v.updated_ms;
    CHECK(stamp == scan_time);
    scan_time += 15000;
    qy_level = 39;
    CHECK(!octans_engine_poll_background(eng, 0) && qy_queries == 3);
    CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.cached_reading &&
          v.updated_ms == stamp && v.battery_percent == 42);
    CHECK(!octans_engine_poll(eng, 1) && qy_queries == 4);
    CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && !v.cached_reading && v.battery_percent == 39);
    present = 0;
    CHECK(!octans_engine_poll_background(eng, 1));
    present = 3;
    CHECK(!octans_engine_poll_background(eng, 1) && qy_queries == 5);
    CHECK(!octans_engine_poll_background(eng, 1) && qy_queries == 5);
    octans_engine_destroy(eng);
    if (local) {
        for (int miss = 0; miss <= 1; ++miss) {
            eng = octans_engine_create(NULL);
            qy_queries = 0;
            qy_level = miss ? -1 : 60;
            CHECK(!octans_engine_poll_background(eng, 1) && qy_queries == 1);
            CHECK(!octans_engine_poll_background(eng, 1) && qy_queries == 1 + miss);
            CHECK(!octans_engine_poll_background(eng, 1) && qy_queries == 1 + miss);
            CHECK(!octans_engine_discover(eng, 1) && qy_queries == 1 + miss);
            octans_engine_destroy(eng);
        }
    }
    octans_kbd_activity_sync(NULL, 0, NULL);
    scan_time = 0;
    qy_level = 0;
    memcpy(devices, original, sizeof(devices));
}

static void test_shared_receivers(void) {
    replay = 1;
    for (shared_case = ML7_LATE; shared_case <= FIXED_F1; ++shared_case) {
        shared_writes = shared_wait = packets = opens = closes = 0;
        devices[0] = (octans_hid_info_t){.vid=0x1A2C,.pid=0x8FFF,.interface_num=0,
            .usage_page=0xFF02,.usage=2,.input_len=65,.output_len=65,.path=L"shared",
            .group_key="shared",.product=L"USB Composite Device"};
        devices[1] = devices[2] = devices[0];
        devices[1].usage_page = devices[2].usage_page = 1;
        devices[1].is_system_exclusive = devices[2].is_system_exclusive = 1;
        devices[2].usage = 6;
        devices[2].interface_num = 1;
        present = shared_case == ML7_EARLY || shared_case == MIXED_KB ||
                  shared_case == MIXED_LATE || shared_case == MIXED_SILENT ? 3 : 2;
        if (shared_case == FIXED_F1) {
            present = 1;
            devices[0] = (octans_hid_info_t){.vid=0x1EA7,.pid=0x0064,.version=0x0200,.interface_num=-1,
                .usage_page=0xFFB5,.usage=1,.input_len=8,.output_len=8,.path=L"shared",
                .group_key="shared",.product=L"2.4G Mouse"};
        }
        octans_engine_t *eng = octans_engine_create(NULL);
        CHECK(!octans_engine_poll(eng,1));
        octans_device_view_t v = {0};
        size_t count = octans_engine_get_devices(eng,&v,1);
        if (shared_case == ML7_LATE || shared_case == ML7_EARLY ||
            shared_case == MIXED_LATE || shared_case == MIXED_KB) {
            CHECK(count == 1 && v.battery_percent == 81);
            CHECK(v.kind == (shared_case == MIXED_KB ? OCTANS_DEV_KEYBOARD : OCTANS_DEV_MOUSE));
            if (shared_case != MIXED_KB) CHECK(!wcscmp(v.name,L"ThundeRobot ML7"));
        } else CHECK(!count);
        if (shared_case == MIXED_LATE) CHECK(shared_writes == 3 && packets == 3 && shared_wait == 4800);
        if (shared_case == MIXED_SILENT) CHECK(shared_writes == 3 && shared_wait == 5700);
        if (shared_case == ML7_LATE) CHECK(shared_writes == 2 && packets == 3 && shared_wait == 1200);
        if (shared_case == ML7_SILENT) CHECK(shared_writes == 2 && shared_wait == 2100);
        if (shared_case == ML7_EARLY || shared_case == MIXED_KB || shared_case == ML7_UNPLUG)
            CHECK(shared_writes == 1);
        if (shared_case == FIXED_F1) CHECK(shared_writes == 3);
        CHECK(opens == closes);
        octans_engine_destroy(eng);
    }
    replay = 0;
}

static void test_round_20261225_scan(const wchar_t *ini) {
    octans_hid_info_t saved[ARRAYSIZE(devices)];
    memcpy(saved, devices, sizeof(devices));
    replay = 1;

    /* 1. Lingbao M9 / M9 Pro: all 6 PIDs run in live persistent passive scan, zero writes,
     *    brand="Lingbao", bounded <=150ms first-open wait, cached aging & 600s expiry. */
    sim25_mode = 1;
    const struct { uint16_t vid, pid, usage; int wired; const wchar_t *prod; } lb[] = {
        {0x379Au, 0x0CF0u, 1u, 0, L"Lingbao M9"},
        {0x379Au, 0x0CEFu, 1u, 1, L"Lingbao M9"},
        {0x248Au, 0x5B4Au, 1u, 0, L"Lingbao M9"},
        {0x248Au, 0x5B49u, 4u, 1, L"Lingbao M9"},
        {0x093Au, 0x522Cu, 1u, 0, L"LINGBAO M9"},
        {0x093Au, 0x522Cu, 4u, 0, L"LINGBAO M9"},
        {0x093Au, 0x622Cu, 1u, 1, L"LINGBAO M9"},
        {0x093Au, 0x622Cu, 4u, 1, L"LINGBAO M9"}
    };
    for (size_t k = 0; k < ARRAYSIZE(lb); ++k) {
        devices[0] = (octans_hid_info_t){
            .vid = lb[k].vid, .pid = lb[k].pid, .interface_num = 2,
            .usage_page = 0xFF05u, .usage = lb[k].usage,
            .input_len = 33u, .output_len = 33u, .feature_len = 9u,
            .path = L"lb0", .group_key = "lb0"
        };
        wcscpy(devices[0].product, lb[k].prod);
        present = 1;
        opens = closes = sim25_writes = sim25_wait = 0;
        sim25_pulse[0] = 1; sim25_pulse_raw[0] = 75u;
        octans_engine_t *eng = octans_engine_create(NULL);
        octans_device_view_t v = {0};
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(opens == 1 && sim25_writes == 0 && sim25_wait <= 151);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1);
        CHECK(wcscmp(v.brand, L"Lingbao") == 0 && v.battery_percent == 75 && !v.cached_reading);
        CHECK(v.conn == (lb[k].wired ? OCTANS_CONN_WIRED : OCTANS_CONN_DONGLE_24G));
        /* Silence at +60s: cached_reading=1, updated_ms stays frozen. */
        uint64_t sample = v.updated_ms;
        merge_time = sample + 60000ULL;
        poll_due(eng, ini, v.id);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.cached_reading &&
              v.battery_percent == 75 && v.updated_ms == sample);
        /* Silence at +600s: expired and removed; stays removed on next silent poll. */
        merge_time = sample + 600000ULL;
        poll_due(eng, ini, v.id);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 0);
        merge_time = sample + 615000ULL;
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(octans_engine_get_devices(eng, &v, 1) == 0);
        /* Wake up with a fresh push: persistent handle still open (no reopen), updates immediately. */
        sim25_pulse[0] = 1; sim25_pulse_raw[0] = (uint8_t)(0x80u | 68u);
        merge_time = sample + 630000ULL;
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(opens == 1 && sim25_writes == 0);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && !v.cached_reading &&
              v.battery_percent == 68 && v.power_state == OCTANS_PWR_CHARGING);
        merge_time = 0;
        octans_engine_destroy(eng);
        CHECK(opens == closes);
    }

    /* Lingbao no-initial-packet startup + late push + dual-mode wireless/wired merge & unplug. */
    {
        devices[0] = (octans_hid_info_t){
            .vid = 0x379Au, .pid = 0x0CF0u, .interface_num = 2,
            .usage_page = 0xFF05u, .usage = 1u, .input_len = 33u, .output_len = 33u, .feature_len = 9u,
            .path = L"lb_rx", .group_key = "lb_rx", .product = L"Lingbao M9"
        };
        devices[1] = (octans_hid_info_t){
            .vid = 0x379Au, .pid = 0x0CEFu, .interface_num = 2,
            .usage_page = 0xFF05u, .usage = 1u, .input_len = 33u, .output_len = 33u, .feature_len = 9u,
            .path = L"lb_usb", .group_key = "lb_usb", .product = L"Lingbao M9"
        };
        present = 1;
        opens = closes = sim25_writes = sim25_wait = 0;
        sim25_pulse[0] = sim25_pulse[1] = 0;
        octans_engine_t *eng = octans_engine_create(NULL);
        octans_device_view_t v[2];
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(opens == 1 && sim25_writes == 0 && sim25_wait == 150);
        CHECK(octans_engine_get_devices(eng, v, 2) == 0);
        /* Mouse wakes on next poll -> 1 ms read on open handle. */
        sim25_wait = 0; sim25_pulse[0] = 1; sim25_pulse_raw[0] = 74u;
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(opens == 1 && sim25_writes == 0 && sim25_wait <= 2);
        CHECK(octans_engine_get_devices(eng, v, 2) == 1 && v[0].battery_percent == 74 &&
              v[0].conn == OCTANS_CONN_DONGLE_24G);
        /* Plug USB cable while 2.4G stays connected -> merged into 1 card preferring 2.4G + CHARGING. */
        present = 2;
        sim25_pulse[0] = 1; sim25_pulse_raw[0] = 74u;
        sim25_pulse[1] = 1; sim25_pulse_raw[1] = (uint8_t)(0x80u | 76u);
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(sim25_writes == 0 && octans_engine_get_devices(eng, v, 2) == 1);
        CHECK(v[0].conn == OCTANS_CONN_DONGLE_24G && v[0].power_state == OCTANS_PWR_CHARGING);
        /* Unplug 2.4G receiver -> switches to WIRED (usb handle stays open); unplug cable -> drops. */
        devices[0] = devices[1]; present = 1;
        sim25_pulse[1] = 1; sim25_pulse_raw[1] = (uint8_t)(0x80u | 78u);
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(opens == 2 && closes == 1);
        CHECK(octans_engine_get_devices(eng, v, 2) == 1 && v[0].conn == OCTANS_CONN_WIRED &&
              v[0].battery_percent == 78);
        present = 0;
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(octans_engine_get_devices(eng, v, 2) == 0);
        octans_engine_destroy(eng);
        CHECK(opens == closes);
    }

    /* 2. Langtu T87 / T87 Ultra: exact sendReportSuper(16) chunking (24+8 / 56), strictly 1 write
     *    on silence, zero cross-protocol/BT/513B writes, charging unverified (OCTANS_PWR_UNKNOWN). */
    sim25_mode = 2;
    const struct {
        uint16_t pid, up, u; uint16_t len; int bt; const wchar_t *prod;
        int silent_wr; uint8_t exp_len_byte, exp_last;
        int live_wr; int expect_card; const wchar_t *expect_name;
    } lt[] = {
        {0xFEFCu, 0xFF80u, 0x0001u, 33u, 0, L"T87Ultra-2.4G",   1, 0x18u, 0u, 2, 1, L"LANGTU T87 Ultra"},
        {0xFEFCu, 0xFF80u, 0x0001u, 65u, 0, L"T87Ultra-2.4G",   1, 0x38u, 1u, 1, 1, L"LANGTU T87 Ultra"},
        {0xFEFCu, 0xFF80u, 0x0001u, 33u, 1, L"T87Ultra-2.4G",   0, 0x00u, 0u, 0, 0, L""},
        {0xFEFEu, 0xFF60u, 0x0061u, 33u, 0, L"Langtu T87-2.4G", 1, 0x18u, 0u, 2, 1, L"LANGTU T87"},
        {0x8006u, 0xFF68u, 0x0061u, 65u, 0, L"Langtu T87-USB",  1, 0x38u, 1u, 1, 1, L"LANGTU T87 (Wired)"},
        {0x8006u, 0xFF68u, 0x0061u, 65u, 1, L"Langtu T87-USB",  0, 0x00u, 0u, 0, 0, L""},
        {0x8006u, 0xFF80u, 0x0009u, 513u,0, L"Langtu T87-USB",  0, 0x00u, 0u, 0, 0, L""},
        {0x80A1u, 0xFF68u, 0x0061u, 65u, 0, L"T87Ultra-USB",    1, 0x38u, 1u, 1, 1, L"LANGTU T87 Ultra (Wired)"}
    };
    for (size_t k = 0; k < ARRAYSIZE(lt); ++k) {
        devices[0] = (octans_hid_info_t){
            .vid = 0x0C45u, .pid = lt[k].pid, .interface_num = 2,
            .usage_page = lt[k].up, .usage = lt[k].u,
            .input_len = lt[k].len, .output_len = lt[k].len, .is_bluetooth = lt[k].bt,
            .path = L"lt0", .group_key = "lt0"
        };
        wcscpy(devices[0].product, lt[k].prod);
        present = 1;
        /* Timeout case: strictly silent_wr writes and zero fallthrough. */
        opens = closes = sim25_writes = sim25_wait = sim25_reply_pct = sim25_reply_wired = 0;
        octans_engine_t *eng = octans_engine_create(NULL);
        octans_device_view_t v = {0};
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(sim25_writes == lt[k].silent_wr);
        if (lt[k].silent_wr) {
            CHECK(opens == 1 && sim25_wait <= 350);
            CHECK(sim25_last_wr[0][1] == 0xAAu && sim25_last_wr[0][2] == 0x10u &&
                  sim25_last_wr[0][3] == lt[k].exp_len_byte && sim25_last_wr[0][7] == lt[k].exp_last);
        } else {
            CHECK(opens == 0);
        }
        CHECK(octans_engine_get_devices(eng, &v, 1) == 0);
        octans_engine_destroy(eng);
        CHECK(opens == closes);

        if (!lt[k].expect_card) continue;
        /* Live reply case: verifies 24+8 chunk completion (33B) or single 56B (65B) & OCTANS_PWR_UNKNOWN. */
        opens = closes = sim25_writes = sim25_wait = 0;
        sim25_reply_pct = 82;
        eng = octans_engine_create(NULL);
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(opens == 1 && sim25_writes == lt[k].live_wr);
        if (lt[k].live_wr == 2) {
            CHECK(sim25_last_wr[1][1] == 0xAAu && sim25_last_wr[1][2] == 0x10u &&
                  sim25_last_wr[1][3] == 0x08u && sim25_last_wr[1][4] == 0x18u && sim25_last_wr[1][7] == 1u);
        }
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == 82 &&
              v.power_state == OCTANS_PWR_UNKNOWN && wcscmp(v.name, lt[k].expect_name) == 0);
        octans_engine_destroy(eng);
        CHECK(opens == closes);
    }
    /* Dual-mode T87 Ultra 2.4G + USB merges into 1 card preferring 2.4G. */
    {
        devices[0] = (octans_hid_info_t){
            .vid = 0x0C45u, .pid = 0xFEFCu, .interface_num = 2,
            .usage_page = 0xFF80u, .usage = 1u, .input_len = 33u, .output_len = 33u,
            .path = L"lt_rx", .group_key = "lt_rx", .product = L"T87Ultra-2.4G"
        };
        devices[1] = (octans_hid_info_t){
            .vid = 0x0C45u, .pid = 0x80A1u, .interface_num = 2,
            .usage_page = 0xFF68u, .usage = 0x0061u, .input_len = 65u, .output_len = 65u,
            .path = L"lt_usb", .group_key = "lt_usb", .product = L"T87Ultra-USB"
        };
        /* The matching "(Wired)" collection must bring the expired
         * receiver back into this same scan, not leave a wired-only card. */
        {
            octans_device_view_t v[2] = {0};
            scan_time = 1000000;
            octans_engine_t *eng = octans_engine_create(NULL);
            sim25_reply_pct = 80;
            present = 1;
            sim25_writes = 0;
            CHECK(!octans_engine_poll_background(eng, 1) && sim25_writes == 2);
            wchar_t id[64] = {0};
            CHECK(octans_engine_get_devices(eng, v, 2) == 1 && v[0].query_selectable);
            CHECK(MultiByteToWideChar(CP_UTF8, 0, v[0].id, -1, id, 64));
            CHECK(WritePrivateProfileStringW(L"DevicePoll", id, L"300", ini));
            CHECK(octans_engine_reload_intervals(eng, scan_time));
            scan_time += 300001;
            sim25_writes = sim25_reply_pct = 0;
            CHECK(!octans_engine_poll_background(eng, 0) && !octans_engine_get_devices(eng, NULL, 0));
            present = 2;
            sim25_reply_pct = 80;
            sim25_writes = 0;
            CHECK(!octans_engine_discover(eng, 0) && sim25_writes == 3);
            CHECK(octans_engine_get_devices(eng, v, 2) == 1 && v[0].conn == OCTANS_CONN_DONGLE_24G);
            CHECK(WritePrivateProfileStringW(L"DevicePoll", id, NULL, ini));
            octans_engine_destroy(eng);
            CHECK(opens == closes);
            scan_time = 0;
        }
        present = 2;
        opens = closes = sim25_writes = 0;
        sim25_reply_pct = 80; sim25_reply_wired = 84;
        octans_engine_t *eng = octans_engine_create(NULL);
        octans_device_view_t v[2];
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(octans_engine_get_devices(eng, v, 2) == 1 && v[0].conn == OCTANS_CONN_DONGLE_24G);
        devices[0] = devices[1]; present = 1;
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(octans_engine_get_devices(eng, v, 2) == 1 && v[0].conn == OCTANS_CONN_WIRED);
        octans_engine_destroy(eng);
        CHECK(opens == closes);
    }

    /* 3. MCHOSE 41E4: no XearONE 55 65 00 init, 65B still works, Bluetooth blocked with 0 writes. */
    sim25_mode = 3;
    {
        devices[0] = (octans_hid_info_t){
            .vid = 0x41E4u, .pid = 0x3402u, .interface_num = 2,
            .usage_page = 0xFF90u, .usage = 1u, .input_len = 64u, .output_len = 64u,
            .path = L"mc0", .group_key = "mc0", .product = L"MCHOSE S9 PRO"
        };
        present = 1;
        /* 64B silent: only 1 write [55 65 01], never [55 65 00]. */
        opens = closes = sim25_writes = sim25_reply_pct = 0;
        octans_engine_t *eng = octans_engine_create(NULL);
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(opens == 1 && sim25_writes == 1 &&
              sim25_last_wr[0][0] == 0x55u && sim25_last_wr[0][1] == 0x65u && sim25_last_wr[0][2] == 0x01u);
        octans_engine_destroy(eng);
        CHECK(opens == closes);

        /* Bluetooth FF90:0001: 0 opens, 0 writes. */
        devices[0].is_bluetooth = 1;
        opens = closes = sim25_writes = 0;
        eng = octans_engine_create(NULL);
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(opens == 0 && sim25_writes == 0);
        octans_engine_destroy(eng);

        /* 65B non-BT: retries leading-00 [00 55 65 01] (never 55 65 00) and parses reply. */
        devices[0].is_bluetooth = 0;
        devices[0].input_len = devices[0].output_len = 65u;
        opens = closes = sim25_writes = 0;
        sim25_reply_pct = 79;
        eng = octans_engine_create(NULL);
        octans_device_view_t v = {0};
        CHECK(!octans_engine_poll(eng, 1));
        CHECK(opens == 1 && sim25_writes == 2 &&
              sim25_last_wr[0][2] == 0x01u && sim25_last_wr[1][0] == 0x00u && sim25_last_wr[1][3] == 0x01u);
        CHECK(octans_engine_get_devices(eng, &v, 1) == 1 && v.battery_percent == 79);
        octans_engine_destroy(eng);
        CHECK(opens == closes);
    }

    sim25_mode = 0;
    replay = 0;
    memcpy(devices, saved, sizeof(devices));
    present = ARRAYSIZE(devices);
}

int main(void) {
    wchar_t tmp[MAX_PATH], root[MAX_PATH], dir[MAX_PATH], ini[MAX_PATH];
    DWORD len = GetTempPathW(MAX_PATH, tmp);
    if (!len || len > MAX_PATH-64 || !GetTempFileNameW(tmp, L"oct", 0, root) ||
        !DeleteFileW(root) || !CreateDirectoryW(root, NULL) ||
        !SetEnvironmentVariableW(L"APPDATA", root)) return 2;
    swprintf(dir, MAX_PATH, L"%ls\\Octans", root);
    swprintf(ini, MAX_PATH, L"%ls\\config.ini", dir);
    stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!stop) return 2;
    octans_hid_set_stop_event(stop);
    scan_misiom_fixture(0, 0);
    test_routes();
    test_dispatch(ini);
    test_xinput_disconnect();
    test_discovery(ini);
    test_late_device();
    test_reconnect(ini);
    test_auto(dir);
    test_g435();
    test_rose_budsfeel();
    test_a7_dock();
    test_receiver_io();
    test_switch_pro();
    test_keyboard_safety_33();
    test_misiom_presence();
    test_parent_tag_loss();
    test_qingyu_idle(L"2.4G Wireless Receiver");
    test_qingyu_idle(L"T88-2.4G");
    test_puck_activity();
    test_windows_battery();
    test_windows_only_receivers();
    test_unmatched_audio_receivers();
    test_rule_template();
    test_falcon3_extreme();
    test_falcon3_plus();
    test_expired_receiver(ini);
    test_expired_cable(ini);
    test_falcon_wake_on_cable(ini);
    test_expired_keyboard(ini);
    test_vendor_routes();
    test_bykc_cache(ini);
    test_hyperx_transport();
    test_viper_dock();
    test_m600_startup(ini);
    test_m600_late_interface(ini);
    test_rk_r75_pro_rejected_battery();
    test_hyperx_dual_interface();
    test_rog_aimpoint();
    test_compx_fa09();
    test_hub_replies(0);
    test_hub_replies(1);
    test_rose_output(ini);
    test_poll_mutex_recovery();
    test_manual_f87();
    test_f87v2c_collections();
    check_delayed_status(0x1411,ini);
    check_delayed_status(0x14A9,ini);
    check_delayed_status(0x1421,ini);
    check_delayed_status(0x1412,ini);
    check_delayed_status(0x146D,ini);
    check_delayed_status(0x14A5,ini);
    check_delayed_status(0x1460,ini);
    check_delayed_status(0x1459,ini);
    check_delayed_status(0x1462,ini);
    check_delayed_status(0x1417,ini);
    check_delayed_status(0x1B06,ini);
    test_shared_receivers();
    test_vendor_identity();
    test_cx_missing_identity();
    test_mchose_silent_keyboard(0);
    test_mchose_silent_keyboard(1);
    test_gt98();
    test_g87_composite();
    test_round_20261225_scan(ini);
    octans_hid_set_stop_event(NULL);
    CloseHandle(stop);
    DeleteFileW(ini);
    RemoveDirectoryW(dir);
    RemoveDirectoryW(root);
    printf("test_device_scan: %d/%d assertions passed\n", checks-failures, checks);
    return failures != 0;
}

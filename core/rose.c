#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2bth.h>
#include <windows.h>
#include <wchar.h>
#include "hid_dev.h"
#include "rose.h"

/* BudsFeel MK2. Match both the data service and the vendor/product IDs.
 * The Bluetooth enumerator matches its address to the live Classic root. */
int octans_rose_service(const wchar_t *instance) {
    static const wchar_t prefix[] =
        L"BTHENUM\\{0CF12D31-FAC3-4553-BD80-D6832E7B3931}_VID&000105D6_PID&000A\\";
    return instance && !_wcsnicmp(instance, prefix, ARRAYSIZE(prefix) - 1);
}

static int8_t percent(uint8_t raw) {
    int n = raw & 127;
    return n == 0 || n == 127 ? -1 : (int8_t)n;
}

/* A battery-only reply can follow an acknowledgement in the same stream.
 * An optional sequence of length-prefixed fields precedes the checksum.
 * Ignore an absent bud (00/7F/FF), never use the case for low-battery alerts. */
int octans_rose_decode(const uint8_t *bytes, size_t count, octans_rose_levels_t *levels) {
    if (!bytes || !levels || count > 1024) return 0;
    for (size_t i = 0; i + 9 <= count; ++i) {
        const uint8_t *p = bytes + i;
        if (p[0] != 0xdd || p[1] != 0 || p[2] != 4 || p[3] != 0x0c) continue;
        for (size_t j = 7; j + 2 <= count - i && j < 256; j += 1u + p[j]) {
            if (p[j + 1] != 0xaa) {
                if (!p[j]) break;
                continue;
            }
            uint8_t sum = 0;
            for (size_t k = 0; k < j; ++k) sum += p[k];
            if (sum != p[j]) {
                /* A TLV can start with AA just like the frame terminator. */
                if (!p[j]) break;
                continue;
            }
            int8_t l = percent(p[4]), r = percent(p[5]), b = percent(p[6]);
            if (l > 100 || r > 100 || b > 100 || (l < 0 && r < 0)) break;
            *levels = (octans_rose_levels_t){l, r, b, l < 0 || (r >= 0 && r < l) ? r : l};
            return 1;
        }
    }
    return 0;
}

/* Load Winsock only on PCs using this model. AF_BTH / RFCOMM only, with
 * a single nonblocking deadline for connection, request and response. */
#define ROSE_API(X) X(WSAStartup) X(WSACleanup) X(WSAGetLastError) X(socket) X(closesocket) \
    X(ioctlsocket) X(connect) X(select) X(getsockopt) X(send) X(recv)
typedef struct {
#define FIELD(f) __typeof__(&f) f;
    ROSE_API(FIELD)
#undef FIELD
} rose_io_t;

static int ready(const rose_io_t *io, SOCKET s, int writing, ULONGLONG end) {
    /* Respect the worker's shared suspend/stop event during a slow connection. */
    while (!octans_hid_paused()) {
        ULONGLONG now = GetTickCount64();
        if (now >= end) break;
        ULONGLONG ms = end - now;
        struct timeval timeout = {0, (long)(ms > 100 ? 100 : ms) * 1000};
        fd_set ok = {1, {s}}, errors = {1, {s}};
        int n = io->select(0, writing ? NULL : &ok, writing ? &ok : NULL, &errors, &timeout);
        if (n != 0) return n > 0 && ok.fd_count == 1 && !errors.fd_count && !octans_hid_paused();
    }
    return 0;
}

static int read_levels(const rose_io_t *io, SOCKET s, uint64_t address, octans_rose_levels_t *out) {
    static const uint8_t request[] = {0xff, 0x00, 0x02, 0xfa, 0x0c, 0x07, 0xaa};
    SOCKADDR_BTH addr = {.addressFamily = AF_BTH, .btAddr = address,
        .serviceClassId = {0x0cf12d31, 0xfac3, 0x4553, {0xbd,0x80,0xd6,0x83,0x2e,0x7b,0x39,0x31}}};
    u_long nonblocking = 1;
    if (io->ioctlsocket(s, FIONBIO, &nonblocking) || octans_hid_paused()) return 0;
    ULONGLONG end = GetTickCount64() + 2300;
    if (io->connect(s, (struct sockaddr *)&addr, sizeof(addr))) {
        if (io->WSAGetLastError() != WSAEWOULDBLOCK || !ready(io, s, 1, end)) return 0;
        int error = 0, len = sizeof(error);
        if (io->getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&error, &len) || error) return 0;
    }
    size_t sent = 0;
    while (sent < sizeof(request)) {
        if (!ready(io, s, 1, end)) return 0;
        int n = io->send(s, (const char *)request + sent, (int)(sizeof(request) - sent), 0);
        if (n == SOCKET_ERROR && io->WSAGetLastError() == WSAEWOULDBLOCK) continue;
        if (n <= 0) return 0;
        sent += n;
    }
    uint8_t buf[1024];
    size_t used = 0;
    while (used < sizeof(buf) && ready(io, s, 0, end)) {
        int n = io->recv(s, (char *)buf + used, (int)(sizeof(buf) - used), 0);
        if (n == SOCKET_ERROR && io->WSAGetLastError() == WSAEWOULDBLOCK) continue;
        if (n <= 0) break;
        used += n;
        if (octans_rose_decode(buf, used, out)) return 1;
    }
    return 0;
}

int octans_rose_query(uint64_t address, octans_rose_levels_t *levels) {
    if (!address || !levels || octans_hid_paused()) return 0;
    HMODULE dll = LoadLibraryExW(L"ws2_32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) return 0;
    rose_io_t io;
#define LOAD(f) if (!(io.f = (__typeof__(&f))(void *)GetProcAddress(dll, #f))) { FreeLibrary(dll); return 0; }
    ROSE_API(LOAD)
#undef LOAD
    int success = 0;
    WSADATA wsa;
    if (!io.WSAStartup(MAKEWORD(2, 2), &wsa)) {
        SOCKET s = io.socket(AF_BTH, SOCK_STREAM, BTHPROTO_RFCOMM);
        if (s != INVALID_SOCKET) {
            success = read_levels(&io, s, address, levels);
            io.closesocket(s);
        }
        io.WSACleanup();
    }
    FreeLibrary(dll);
    return success;
}

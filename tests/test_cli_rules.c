/* Run the shipping CLI in a private desktop and APPDATA. Never signal a real tray. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL CLI:%d %s (win32 %lu)\n", __LINE__, #expr, GetLastError()); \
    exit(1); } } while (0)

static wchar_t desktop[64];
static unsigned cases;

static void run(const wchar_t *args, DWORD expected, const char *text) {
    wchar_t cmd[1024];
    CHECK(swprintf(cmd, 1024, L"build\\octans-cli.exe %ls", args) > 0);
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
    HANDLE reader, writer;
    CHECK(CreatePipe(&reader, &writer, &sa, 4096));
    CHECK(SetHandleInformation(reader, HANDLE_FLAG_INHERIT, 0));
    STARTUPINFOW si = {.cb=sizeof(si), .lpDesktop=desktop, .dwFlags=STARTF_USESTDHANDLES,
                       .hStdOutput=writer, .hStdError=writer};
    PROCESS_INFORMATION pi;
    CHECK(CreateProcessW(L"build\\octans-cli.exe", cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                         NULL, NULL, &si, &pi));
    CloseHandle(writer);
    CHECK(WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0);
    DWORD code, n = 0;
    CHECK(GetExitCodeProcess(pi.hProcess, &code));
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    char output[4096] = {0};
    CHECK(ReadFile(reader, output, sizeof(output)-1, &n, NULL) || GetLastError()==ERROR_BROKEN_PIPE);
    CloseHandle(reader);
    if (code != expected || (text ? !strstr(output, text) : n != 0)) {
        fprintf(stderr, "CLI case %u returned %lu: %s\n", cases+1, code, output);
        exit(1);
    }
    ++cases;
}

static void save(const wchar_t *file, const void *data, size_t bytes) {
    FILE *fp = _wfopen(file, L"wb");
    CHECK(fp && fwrite(data, 1, bytes, fp)==bytes && !fclose(fp));
}

int main(void) {
    wchar_t temp[MAX_PATH], root[MAX_PATH], dir[MAX_PATH], file[MAX_PATH], args[512];
    DWORD len = GetTempPathW(MAX_PATH, temp);
    CHECK(len && len < MAX_PATH-64 && GetTempFileNameW(temp, L"oct", 0, root));
    CHECK(DeleteFileW(root) && CreateDirectoryW(root, NULL));
    CHECK(SetEnvironmentVariableW(L"APPDATA", root));
    CHECK(swprintf(dir, MAX_PATH, L"%ls\\Octans", root)>0);
    CHECK(swprintf(file, MAX_PATH, L"%ls\\\u4e2d\u6587 \u03a9.ini", root)>0);
    CHECK(swprintf(args, 512, L"list-rules \"%ls\"", file)>0);
    swprintf(desktop, 64, L"OctansRulesTest%lu", GetCurrentProcessId());
    HDESK original = GetThreadDesktop(GetCurrentThreadId());
    HDESK private = CreateDesktopW(desktop, NULL, NULL, 0, GENERIC_ALL, NULL);
    CHECK(private && SetThreadDesktop(private));

    run(L"list-rules", 0, NULL);
    CHECK(GetFileAttributesW(dir)==INVALID_FILE_ATTRIBUTES);
    run(args, 1, "Cannot read");
    run(L"list-rules \\\\.\\OctansInvalidDevice", 1, "Invalid rules file");
    run(L"list-rules a b", 2, "Usage");
    save(file, "", 0);
    run(args, 1, "no valid rules");
    save(file, "[bad]\nvid=0\n", 12);
    run(args, 1, "no valid rules");

    const wchar_t sample[] = L"\ufeff[demo]\nname=\u8033\u673a\nvid=FEEE\npid=1200\ninterface=1\n"
                             L"usage_page=FF02\nusage=0002\ntx=listen\nbatt_offset=3\n";
    const char *row = "demo\tFEEE:1200\t1\tFF02:0002\tmanual\tpassive\t\xe8\x80\xb3\xe6\x9c\xba";
    save(file, sample, sizeof(sample)-sizeof(wchar_t));
    run(args, 0, row);
    char encoded[512];
    int bytes = WideCharToMultiByte(CP_UTF8, 0, sample, -1, encoded, sizeof(encoded), NULL, NULL);
    CHECK(bytes > 4);
    save(file, encoded, bytes-1);
    run(args, 0, row);
    save(file, encoded+3, bytes-4);
    run(args, 0, row);
    bytes = WideCharToMultiByte(CP_ACP, 0, sample+1, -1, encoded, sizeof(encoded), NULL, NULL);
    CHECK(bytes>1);
    save(file, encoded, bytes-1);
    run(args, 0, "demo\tFEEE:1200\t1\tFF02:0002\tmanual\tpassive");
    CHECK(DeleteFileW(file) && CreateDirectoryW(dir, NULL));
    CHECK(swprintf(file, MAX_PATH, L"%ls\\devices.ini", dir)>0);
    save(file, "invalid", 7);
    run(L"list-rules", 1, "no valid rules");
    const char tpl[] = "[builtin]\nvid=24AE\npid=1234\nauto=1\ntemplate=rapoo_mouse\n";
    save(file, tpl, sizeof(tpl)-1);
    run(L"list-rules", 0, "\tauto\tpassive\t");
    CHECK(DeleteFileW(file) && RemoveDirectoryW(dir) && RemoveDirectoryW(root));

    run(L"reload-rules", 1, "Could not notify");
    WNDCLASSW wc = {.lpfnWndProc=DefWindowProcW, .hInstance=GetModuleHandleW(NULL),
                    .lpszClassName=L"OctansAppCtrlWnd"};
    CHECK(RegisterClassW(&wc));
    HWND tray = CreateWindowW(wc.lpszClassName, L"OctansCtrl", WS_POPUP,
                              0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL);
    UINT id = RegisterWindowMessageW(L"OctansReloadRulesMsg");
    MSG msg;
    CHECK(tray && id);
    run(L"reload-rules extra", 2, "Usage");
    CHECK(!PeekMessageW(&msg, tray, id, id, PM_REMOVE));
    run(L"reload-rules", 0, "request sent");
    CHECK(PeekMessageW(&msg, tray, id, id, PM_REMOVE) && msg.message==id &&
          msg.wParam==0 && msg.lParam==0);
    CHECK(!PeekMessageW(&msg, tray, id, id, PM_REMOVE));
    CHECK(DestroyWindow(tray) && UnregisterClassW(wc.lpszClassName, wc.hInstance));
    CHECK(SetThreadDesktop(original) && CloseDesktop(private));
    printf("test_cli_rules: %u/%u cases passed\n", cases, cases);
    return 0;
}

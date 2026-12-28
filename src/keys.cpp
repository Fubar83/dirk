// Win+E. Newer versions of Windows 11 start File Explorer on it whatever the registry says, and since Explorer has claimed the key, no
// other program can. So a part of Dirk without a window, "dirk --win-e", which Windows starts at sign-in, sees the keys before Explorer
// does and keeps this one. It only compares each key with E, and remembers and writes down nothing.
#include "files.h"
#include <windows.h>
#include <stdio.h>
using namespace haft;

static const wchar_t* const kRunAtStart = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr UINT kPressed = WM_APP + 1;
constexpr WORD kSpare = 0xE8;                   // a key that no keyboard has
static DWORD s_thread, s_at;
static bool s_held;

static LRESULT CALLBACK OnKey(int code, WPARAM wp, LPARAM lp) {      // every key on this PC waits for this
    const KBDLLHOOKSTRUCT& k = *(const KBDLLHOOKSTRUCT*)lp;
    if (code != HC_ACTION || k.vkCode != 'E') return CallNextHookEx(nullptr, code, wp, lp);
    auto down = [](int vk) { return GetAsyncKeyState(vk) < 0; };
    bool again = s_held && k.time - s_at < 1500;                    // longer than any pause of a key that repeats: it was let go where we couldn't see it
    s_held = false;
    if (k.flags & LLKHF_UP) { if (again) return 1; }
    else if (again || ((down(VK_LWIN) || down(VK_RWIN)) && !down(VK_CONTROL) && !down(VK_MENU) && !down(VK_SHIFT))) {
        s_held = true;
        s_at = k.time;
        if (!again) PostThreadMessageW(s_thread, kPressed, 0, 0);
        return 1;
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

// Presses a key that is ours by right. Without one between Win going down and up, the Start menu opens, and only a program that was
// given a key may bring a window to the front.
static void PressSpare() {
    INPUT in[4]{};
    int n = 0;
    auto key = [&](WORD vk, DWORD flags) { in[n].type = INPUT_KEYBOARD; in[n].ki.wVk = vk; in[n++].ki.dwFlags = flags; };
    bool held = GetAsyncKeyState(VK_LWIN) < 0 || GetAsyncKeyState(VK_RWIN) < 0;
    if (!held) key(VK_LWIN, 0);
    key(kSpare, 0);
    key(kSpare, KEYEVENTF_KEYUP);
    if (!held) key(VK_LWIN, KEYEVENTF_KEYUP);
    SendInput(n, in, sizeof *in);
}

static wchar_t s_args[kMaxPath + 32];           // after the program: --settings, while testing
static u32 s_id;
static bool StartSelf(const wchar_t* what, HANDLE* process = nullptr) {
    wchar_t own[kMaxPath], line[2 * kMaxPath + 64], dir[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, own, kMaxPath);
    if (!n || n >= kMaxPath || !GetSystemWindowsDirectoryW(dir, MAX_PATH)) return false;
    swprintf_s(line, L"\"%s\" %s%s", own, what, s_args);
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(own, line, nullptr, nullptr, FALSE, 0, nullptr, dir, &si, &pi)) return false;       // not in our folder: it could not be deleted
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    if (process) *process = pi.hProcess; else CloseHandle(pi.hProcess);
    return true;
}
static void Open() {                            // a new window; not on the thread that all keys wait for
    TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE, void*) { StartSelf(L"--open"); }, nullptr, nullptr);
}

static const wchar_t* Name(const wchar_t* what) { static wchar_t b[48]; swprintf_s(b, L"Local\\dirk-win-e-%s-%08x", what, s_id); return b; }
void WinEFor(u32 id, const wchar_t* settings) {
    s_id = id;
    if (settings[0]) swprintf_s(s_args, L" --settings \"%s\"", settings);
}
int WaitForWinE() {
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, Name(L"stop"));
    if (!stop || GetLastError() == ERROR_ALREADY_EXISTS) return 0;       // there is one already
    s_thread = GetCurrentThreadId();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    if (!SetWindowsHookExW(WH_KEYBOARD_LL, OnKey, GetModuleHandleW(nullptr), 0)) return 1;
    bool spare = RegisterHotKey(nullptr, 1, MOD_WIN | MOD_NOREPEAT, kSpare), wait = false;
    HANDLE ready = CreateEventW(nullptr, TRUE, TRUE, Name(L"on"));
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);       // what starting needed isn't needed again
    for (;;) {
        DWORD got = MsgWaitForMultipleObjects(1, &stop, FALSE, wait ? 200 : INFINITE, QS_ALLINPUT);
        if (got == WAIT_OBJECT_0 || got == WAIT_FAILED) return ready ? 0 : 1;
        if (got == WAIT_TIMEOUT) { wait = false; Open(); }          // the spare key went to somebody else
        for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) {
            if (m.message == kPressed) { PressSpare(); wait = spare; if (!spare) Open(); }
            if (m.message == WM_HOTKEY && wait) { wait = false; Open(); }
        }
    }
}

static bool Waiting() {
    HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, Name(L"on"));
    if (h) CloseHandle(h);
    return h != nullptr;
}
static bool AtStart(wchar_t (&exe)[kMaxPath]) {
    wchar_t line[2 * kMaxPath + 64];
    DWORD size = sizeof line;
    if (RegGetValueW(HKEY_CURRENT_USER, kRunAtStart, L"Dirk", RRF_RT_REG_SZ, nullptr, line, &size) || line[0] != '"') return false;
    wcsncpy_s(exe, line + 1, _TRUNCATE);
    if (wchar_t* q = wcschr(exe, '"')) *q = 0;
    return true;
}
static bool SetAtStart() {
    wchar_t own[kMaxPath], line[2 * kMaxPath + 64];
    DWORD n = GetModuleFileNameW(nullptr, own, kMaxPath);
    if (!n || n >= kMaxPath) return false;
    swprintf_s(line, L"\"%s\" --win-e%s", own, s_args);
    return !RegSetKeyValueW(HKEY_CURRENT_USER, kRunAtStart, L"Dirk", REG_SZ, line, (DWORD)((wcslen(line) + 1) * sizeof(wchar_t)));
}
WinE HasWinE() {
    wchar_t exe[kMaxPath];
    int n = AtStart(exe) + Waiting();
    return n == 2 ? WinE::On : n ? WinE::Half : WinE::Off;
}
static bool AsAdmin() {                         // and could also run without
    HANDLE t;
    TOKEN_ELEVATION_TYPE type = TokenElevationTypeDefault;
    DWORD n;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
    GetTokenInformation(t, TokenElevationType, &type, sizeof type, &n);
    CloseHandle(t);
    return type == TokenElevationTypeFull;
}
WinE SetWinE(bool on) {
    if (on) {
        if (!SetAtStart()) return WinE::Off;
        if (Waiting()) return WinE::On;
        HANDLE p = nullptr;
        if (AsAdmin() || !StartSelf(L"--win-e", &p)) return WinE::Half;      // what it opens would be administrator too, for as long as it runs
        for (int i = 0; i < 100 && !Waiting() && WaitForSingleObject(p, 20) == WAIT_TIMEOUT; i++) {}
        CloseHandle(p);
        return Waiting() ? WinE::On : WinE::Half;
    }
    LSTATUS s = RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunAtStart, L"Dirk");
    if (HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, Name(L"stop"))) { SetEvent(h); CloseHandle(h); }
    for (int i = 0; i < 50 && Waiting(); i++) Sleep(20);
    return (s && s != ERROR_FILE_NOT_FOUND) || Waiting() ? WinE::Half : WinE::Off;
}
void RepairWinE() {
    wchar_t exe[kMaxPath];
    if (AtStart(exe) && GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES && (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND)) SetWinE(true);
}

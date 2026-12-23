// The state of files in a git repository, from git itself, which runs in the background.
//
// Looking into a folder must not start programs that somebody else put there, and a repository's own settings can name
// some: a file system monitor, or filters that files go through before they are compared. So the monitor is turned off,
// nothing is fetched, submodules are not looked into, and git is not asked at all if those settings mention a filter or
// include another file. Settings of the user's own are fine.
#include "files.h"
#include <windows.h>
#include <stdio.h>

using namespace haft;

// ------------------------------------------------------------------- lookup
u64 GitKey(u64 h, Str path) {
    if (!h) h = 0xcbf29ce484222325ull;
    for (wchar_t c : path) h = (h ^ (c == '/' ? L'\\' : FoldCase(c))) * 0x100000001b3ull;
    return h;
}
GitState GitLookup(const GitMsg& m, u64 key) {
    int lo = 0, hi = m.items.n;
    while (lo < hi) { int k = (lo + hi) / 2; if (m.items[k].key < key) lo = k + 1; else hi = k; }
    return lo < m.items.n && m.items[lo].key == key ? m.items[lo].state : GitNone;
}

// ------------------------------------------------------------------ answers
static void AddState(GitMsg* m, const char* p, int n, GitState state) {
    wchar_t w[kMaxPath * 2];
    int wn = MultiByteToWideChar(CP_UTF8, 0, p, n, w, ARRAYSIZE(w));
    while (wn && w[wn - 1] == '/') wn--;        // a new folder: everything in it is new
    if (!wn) return;
    m->changes++;
    m->items.Push({GitKey(0, {w, (size_t)wn}), state});
    for (int i = 1; i < wn; i++) if (w[i] == '/') m->items.Push({GitKey(0, {w, (size_t)i}), state == GitConflict ? GitConflict : GitWithin});
}

// git status --porcelain=v2 -z --branch, without renames.
static void ReadStatus(GitMsg* m, const char* p, int size) {
    const char* end = p + size;
    while (p < end) {
        const char* z = (const char*)memchr(p, 0, end - p);
        if (!z) return;
        int n = int(z - p);
        auto after = [&](int spaces) { const char* q = p; while (spaces && q < z) if (*q++ == ' ') spaces--; return q; };
        if (!strncmp(p, "# branch.head ", 14)) MultiByteToWideChar(CP_UTF8, 0, p + 14, -1, m->branch, ARRAYSIZE(m->branch) - 1);
        else if (!strncmp(p, "# branch.ab ", 12)) sscanf_s(p + 12, "+%d -%d", &m->ahead, &m->behind);
        else if (n > 4 && *p == '1') {
            const char* path = after(8);
            m->deleted += p[3] == 'D' || (p[2] == 'D' && p[3] == '.');
            AddState(m, path, int(z - path), p[3] != '.' ? GitModified : p[2] == 'A' ? GitAdded : GitStaged);
        } else if (n > 4 && *p == 'u') { const char* path = after(10); AddState(m, path, int(z - path), GitConflict); }
        else if (n > 2 && *p == '?') AddState(m, p + 2, n - 2, GitNew);
        p = z + 1;
    }
}

static void Tidy(GitMsg* m) {       // the most telling state of each path
    static const u8 weight[] = {0, 3, 2, 4, 5, 6, 1};
    Sort(m->items.data, m->items.n, [](const GitItem& a, const GitItem& b) { return a.key != b.key ? a.key < b.key : weight[a.state] > weight[b.state]; });
    int keep = 0;
    for (int i = 0; i < m->items.n; i++) if (!keep || m->items[keep - 1].key != m->items[i].key) m->items[keep++] = m->items[i];
    m->items.n = keep;
}

// ------------------------------------------------------------------ running
// Not SearchPath or CreateProcess: those would look in the current folder as well.
static bool FindGit(wchar_t (&out)[MAX_PATH]) {
    static wchar_t path[32768];
    DWORD n = GetEnvironmentVariableW(L"PATH", path, ARRAYSIZE(path));
    if (n >= ARRAYSIZE(path)) n = 0;
    path[n] = 0;
    for (wchar_t* p = path; *p;) {
        wchar_t* e = p;
        while (*e && *e != ';') e++;
        int len = int(e - p);
        while (len && p[len - 1] == '\\') len--;
        wchar_t drive[] = {*p, ':', '\\', 0};     // a network drive may take seconds to answer
        if (len > 2 && p[1] == ':' && GetDriveTypeW(drive) != DRIVE_REMOTE && _snwprintf_s(out, _TRUNCATE, L"%.*s\\git.exe", len, p) > 0 && GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES) return true;
        p = *e ? e + 1 : e;
    }
    n = GetEnvironmentVariableW(L"ProgramFiles", path, MAX_PATH);
    return n && n < MAX_PATH && _snwprintf_s(out, _TRUNCATE, L"%s\\Git\\cmd\\git.exe", path) > 0 && GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES;
}

static wchar_t s_exe[MAX_PATH];
bool HasGit() {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, [](PINIT_ONCE, void*, void**) -> BOOL { if (!FindGit(s_exe)) s_exe[0] = 0; return TRUE; }, nullptr, nullptr);
    return s_exe[0];
}

static char* ReadSmall(const wchar_t* path, bool& there) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    there = h != INVALID_HANDLE_VALUE || (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    DWORD size = GetFileSize(h, nullptr), got = 0;
    char* p = size < (1 << 20) ? (char*)malloc(size + 1) : nullptr;
    if (p) {
        if (!ReadFile(h, p, size, &got, nullptr) || got != size) { free(p); p = nullptr; }
        else for (DWORD i = 0; i <= size; i++) p[i] = i == size ? 0 : !p[i] ? ' ' : p[i] >= 'A' && p[i] <= 'Z' ? char(p[i] + 32) : p[i];
    }
    CloseHandle(h);
    return p;
}
static bool FarPath(const char* p) {        // a setting that names a file on a server
    while ((p = strchr(p, '=')) != nullptr) {
        p++;
        while (*p == ' ' || *p == '\t' || *p == '"') p++;
        if ((*p == '/' || *p == '\\') && (p[1] == '/' || p[1] == '\\')) return true;
    }
    return false;
}
static bool Safe(const wchar_t* git, const wchar_t* common) {
    const wchar_t* at[][2] = {{common, L"config"}, {common, L"config.worktree"}, {git, L"config.worktree"}};
    for (auto& a : at) {
        wchar_t p[kMaxPath + 32];
        swprintf_s(p, L"%s\\%s", a[0], a[1]);
        bool there;
        char* text = ReadSmall(p, there);
        bool bad = there && (!text || strstr(text, "filter") || strstr(text, "include") || FarPath(text));
        free(text);
        if (bad) return false;
    }
    return true;
}

// This program's variables, except for those that would point git elsewhere, plus some of ours.
static wchar_t* MakeEnvironment(const wchar_t* top) {
    Arr<wchar_t> out;
    auto put = [&](const wchar_t* s) { int n = (int)wcslen(s) + 1; memcpy(out.Grow(n), s, n * sizeof(wchar_t)); };
    if (wchar_t* env = GetEnvironmentStringsW()) {
        for (wchar_t* p = env; *p; p += wcslen(p) + 1) if (_wcsnicmp(p, L"GIT_", 4)) put(p);
        FreeEnvironmentStringsW(env);
    }
    wchar_t up[kMaxPath + 32];
    swprintf_s(up, L"GIT_CEILING_DIRECTORIES=%s", top);
    if (wchar_t* s = wcsrchr(up, '\\')) *s = 0;
    put(up);
    put(L"GIT_NO_LAZY_FETCH=1");
    put(L"GIT_OPTIONAL_LOCKS=0");
    put(L"GIT_TERMINAL_PROMPT=0");
    out.Push(0);
    return out.data;
}

struct Repo {
    wchar_t top[kMaxPath], git[kMaxPath], common[kMaxPath];
    HANDLE watch;
    bool dirty, shown;
    ULONGLONG next;                 // not before
};
static SRWLOCK s_lock = SRWLOCK_INIT;       // guards the next three
static wchar_t s_shown[2][kMaxPath];
static bool s_again;
static volatile LONG s_round;
static HANDLE s_event;

static bool Wanted(const Repo& r) {      // is it still on screen?
    size_t n = wcslen(r.top);
    AcquireSRWLockShared(&s_lock);
    bool in = false;
    for (auto& s : s_shown) in |= !_wcsnicmp(s, r.top, n) && (!s[n] || s[n] == '\\');
    ReleaseSRWLockShared(&s_lock);
    return in;
}

// Null if git had no answer.
static char* RunGit(const wchar_t* exe, const Repo& r, int& size) {
    size = 0;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr, nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (nul == INVALID_HANDLE_VALUE || !CreatePipe(&rd, &wr, &sa, 1 << 16)) { if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul); return nullptr; }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE job = CreateJobObjectW(nullptr, nullptr);        // git goes when we go
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof limit);

    static wchar_t cmd[kMaxPath + 1024];
    size_t n = wcslen(r.top);
    // A slash at the end would escape the quote after it, and "C:" alone means something else.
    swprintf_s(cmd, L"\"%s\" --no-optional-locks -c core.fsmonitor=false -c safe.bareRepository=explicit -C \"%s%s\" status --porcelain=v2 -z --branch --no-renames "
               L"--untracked-files=normal --ignore-submodules=dirty", exe, r.top, n == 2 ? L"/" : L"");
    wchar_t dir[MAX_PATH];
    GetSystemDirectoryW(dir, MAX_PATH);
    wchar_t* env = MakeEnvironment(r.top);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = si.StartupInfo.hStdError = nul;
    si.StartupInfo.hStdOutput = wr;
    HANDLE inherit[] = {nul, wr};
    alignas(16) char list[256];
    SIZE_T list_n = sizeof list;
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)list;
    PROCESS_INFORMATION pi{};
    bool ok = InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &list_n) &&
              UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr) &&
              CreateProcessW(exe, cmd, nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT | BELOW_NORMAL_PRIORITY_CLASS,
                             env, dir, &si.StartupInfo, &pi);
    free(env);
    CloseHandle(wr);
    CloseHandle(nul);
    Arr<char> out;
    DWORD code = 1;
    if (ok) {
        AssignProcessToJobObject(job, pi.hProcess);
        ResumeThread(pi.hThread);
        ULONGLONG start = GetTickCount64();
        LONG round = s_round;
        for (;;) {
            DWORD there = 0, got = 0;
            if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &there, nullptr)) break;        // git has closed its end
            if (there) {
                int at = out.n;
                if (!ReadFile(rd, out.Grow((int)there), there, &got, nullptr)) break;
                out.n = at + (int)got;
                if (out.n > 64 << 20) { ok = false; break; }
                continue;
            }
            WaitForSingleObject(pi.hProcess, 5);
            if (GetTickCount64() - start > 60000) { ok = false; break; }
            if (round != s_round) {
                round = s_round;
                if (!Wanted(r)) { ok = false; break; }
            }
        }
        if (ok) { WaitForSingleObject(pi.hProcess, 5000); GetExitCodeProcess(pi.hProcess, &code); }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (job) CloseHandle(job);
    CloseHandle(rd);
    if (code) { out.Free(); return nullptr; }
    size = out.n;
    out.Push(0);
    return out.data;
}

static void Ask(Repo& r) {
    GitMsg* m = (GitMsg*)calloc(1, sizeof(GitMsg));
    if (!m) return;
    m->kind = MsgKind::Git;
    wcscpy_s(m->root, r.top);
    m->unsafe = !Safe(r.git, r.common);
    int size = 0;
    char* text = !m->unsafe ? RunGit(s_exe, r, size) : nullptr;
    if (!text && !m->unsafe && !Wanted(r)) { FreeMsg(m); return; }      // it was stopped; what is known of it stays
    if (text) { ReadStatus(m, text, size); Tidy(m); }
    else {
        m->off = true;
        wchar_t p[kMaxPath + 8];
        swprintf_s(p, L"%s\\HEAD", r.git);
        HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        char head[256];
        DWORD got = 0;
        if (h != INVALID_HANDLE_VALUE) { if (!ReadFile(h, head, sizeof head - 1, &got, nullptr)) got = 0; CloseHandle(h); }
        while (got && (u8)head[got - 1] <= ' ') got--;
        head[got] = 0;
        if (!strncmp(head, "ref: refs/heads/", 16)) MultiByteToWideChar(CP_UTF8, 0, head + 16, -1, m->branch, ARRAYSIZE(m->branch) - 1);
    }
    free(text);
    PostMsg(m);
}

static bool FindRepo(const wchar_t* path, Repo& r) {
    if (path[1] != ':') return false;       // not over the network: that takes far too long
    wchar_t drive[] = {path[0], ':', '\\', 0};
    if (GetDriveTypeW(drive) == DRIVE_REMOTE) return false;
    wcscpy_s(r.top, path);
    for (size_t n = wcslen(r.top);;) {
        while (n && r.top[n - 1] == '\\') r.top[--n] = 0;
        if (n < 2) return false;
        if (GitFolders(r.top, r.git, r.common)) {
            for (const wchar_t* c = r.top; *c; c++) if (*c == '"') return false;
            return true;
        }
        while (n && r.top[n - 1] != '\\') n--;
        r.top[n] = 0;
        if (n < 2) return false;
    }
}

static DWORD WINAPI GitThread(void*) {
    static Repo repos[2];
    for (;;) {
        HANDLE on[3] = {s_event};
        int which[3] = {}, n = 1;
        ULONGLONG now = GetTickCount64();
        DWORD wait = INFINITE;
        for (int i = 0; i < 2; i++) {
            if (repos[i].shown && repos[i].watch) { which[n] = i; on[n++] = repos[i].watch; }
            if (repos[i].shown && repos[i].dirty) wait = Min(wait, repos[i].next > now ? DWORD(repos[i].next - now) : 0);
        }
        DWORD got = WaitForMultipleObjects(n, on, FALSE, wait);
        now = GetTickCount64();
        if (got == WAIT_OBJECT_0) {
            static wchar_t shown[2][kMaxPath];
            static Repo fresh[2];
            AcquireSRWLockExclusive(&s_lock);
            memcpy(shown, s_shown, sizeof shown);
            bool again = s_again;
            s_again = false;
            ReleaseSRWLockExclusive(&s_lock);
            for (int i = 0; i < 2; i++) {
                memset(&fresh[i], 0, sizeof(Repo));
                fresh[i].shown = shown[i][0] && FindRepo(shown[i], fresh[i]) && !(i && fresh[0].shown && !_wcsicmp(fresh[0].top, fresh[1].top));
            }
            for (Repo& f : fresh) if (f.shown) {
                bool known = false;
                for (Repo& r : repos) if (r.shown && !_wcsicmp(r.top, f.top) && !_wcsicmp(r.git, f.git)) {
                    known = true;
                    f.watch = r.watch;
                    f.next = r.next;
                    f.dirty = r.dirty || again;
                    r.watch = nullptr;
                }
                if (known) continue;
                f.dirty = true;
                if (!IsLoose(f.git)) {
                    f.watch = FindFirstChangeNotificationW(f.git, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE);
                    if (f.watch == INVALID_HANDLE_VALUE) f.watch = nullptr;
                }
            }
            // Let go of the others at once: a watched folder can't be deleted.
            for (Repo& r : repos) if (r.watch) FindCloseChangeNotification(r.watch);
            memcpy(repos, fresh, sizeof repos);
            continue;
        }
        if (got > WAIT_OBJECT_0 && got < WAIT_OBJECT_0 + n) {
            Repo& r = repos[which[got - WAIT_OBJECT_0]];
            if (!FindNextChangeNotification(r.watch)) { FindCloseChangeNotification(r.watch); r.watch = nullptr; }
            r.next = Max(r.next, now + 200);        // git is probably still at it
            r.dirty = true;
            continue;
        }
        if (got != WAIT_TIMEOUT) { Sleep(1000); continue; }
        for (Repo& r : repos) if (r.shown && r.dirty && r.next <= now) {
            r.dirty = false;
            Ask(r);
            ULONGLONG took = GetTickCount64() - now;
            r.next = now + took + Max((ULONGLONG)300, took * 3);    // at most a quarter of the time
            break;
        }
    }
}

void GitShow(const wchar_t* const* folders, int n, bool again) {
    if (!HasGit()) return;
    static bool started;
    if (!started) {
        started = true;
        s_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (HANDLE t = CreateThread(nullptr, 0, GitThread, nullptr, 0, nullptr)) CloseHandle(t);
    }
    AcquireSRWLockExclusive(&s_lock);
    for (int i = 0; i < 2; i++) wcscpy_s(s_shown[i], i < n ? folders[i] : L"");
    s_again |= again;
    ReleaseSRWLockExclusive(&s_lock);
    InterlockedIncrement(&s_round);
    SetEvent(s_event);
}

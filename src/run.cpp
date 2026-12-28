// The user's own commands: from the line that was typed to the program that starts. Also finds the programs that Dirk itself needs.
#include "files.h"
#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <stdio.h>

using namespace haft;

// ---------------------------------------------------------- finding programs
// Windows would look in the folder that is shown first, and a downloaded folder may well hold a "wt.exe" of its own. So programs
// are only looked for where they are installed, and what is started is always a full path.
static bool Ending(const wchar_t* p) {
    const wchar_t *leaf = wcsrchr(p, L'\\'), *dot = wcsrchr(leaf ? leaf : p, L'.');
    for (const wchar_t* e : {L".exe", L".cmd", L".bat", L".com"}) if (dot && !Icmp(dot, e)) return true;
    return false;
}
// p is a program, or becomes one with one of the usual endings.
static bool Program(const wchar_t* p, wchar_t (&out)[kMaxPath]) {
    bool ended = Ending(p);
    for (const wchar_t* e : {L".com", L".exe", L".bat", L".cmd"}) {
        if (_snwprintf_s(out, _TRUNCATE, L"%s%s", p, ended ? L"" : e) < 0) return false;
        if (!(FileAttr(out) & FILE_ATTRIBUTE_DIRECTORY)) return true;
        if (ended) break;
    }
    return false;
}
bool InPath(const wchar_t* name, wchar_t (&out)[kMaxPath], bool network) {
    DWORD n = GetEnvironmentVariableW(L"PATH", nullptr, 0);
    wchar_t *path = (wchar_t*)calloc(n + 1, sizeof(wchar_t)), dir[kMaxPath];
    if (!path) abort();
    GetEnvironmentVariableW(L"PATH", path, n);
    bool found = false;
    for (int far_ones = 0; far_ones <= (int)network && !found; far_ones++) for (const wchar_t* p = path; *p && !found;) {      // those of servers last: they may take long to answer
        size_t len = wcscspn(p, L";"), next = len + (p[len] != 0);
        const wchar_t* s = p;
        while (len && (*s == '"' || *s == ' ')) { s++; len--; }
        while (len && (s[len - 1] == '"' || s[len - 1] == ' ' || s[len - 1] == '\\')) len--;
        p += next;
        if (len < 2 || !(s[1] == ':' || (s[0] == '\\' && s[1] == '\\'))) continue;       // "." and the like are wherever the user is
        if (_snwprintf_s(dir, _TRUNCATE, L"%.*s\\%s", (int)len, s, name) < 0 || (int)OnNetwork(dir) != far_ones) continue;
        found = Program(dir, out);
    }
    free(path);
    return found;
}
// Programs that said where they are, without being in the path.
static bool Registered(const wchar_t* name, wchar_t (&out)[kMaxPath]) {
    wchar_t key[kMaxPath + 80], v[MAX_PATH];
    swprintf_s(key, L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\%s%s", name, Ending(name) ? L"" : L".exe");
    for (HKEY at : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        DWORD n = sizeof v;
        if (RegGetValueW(at, key, nullptr, RRF_RT_REG_SZ, nullptr, v, &n)) continue;
        wchar_t* p = v;
        if (*p == '"') { p++; p[wcscspn(p, L"\"")] = 0; }
        if (p[0] && p[1] == ':' && Program(p, out)) return true;
    }
    return false;
}
bool FindProgram(const wchar_t* name, const wchar_t* here, wchar_t (&out)[kMaxPath]) {
    out[0] = 0;
    const wchar_t *colon = wcschr(name, L':'), *slash = wcspbrk(name, L"\\/");
    if (!*name) return false;
    int scheme = 0;
    while (IsCharAlphaNumericW(name[scheme]) || name[scheme] == '-' || name[scheme] == '+' || name[scheme] == '.') scheme++;
    if (scheme > 1 && name[scheme] == ':') { wcscpy_s(out, name); return true; }       // https://..., ms-settings:...
    if (!slash && !colon) return InPath(name, out, true) || Registered(name, out);
    // With a folder in it, it means exactly that file. One without a drive starts at the folder that is shown.
    wchar_t p[kMaxPath], full[kMaxPath];
    bool from_here = !colon && !(slash == name && (name[1] == '\\' || name[1] == '/'));
    if (_snwprintf_s(p, _TRUNCATE, L"%s%s%s", from_here ? here : L"", from_here ? L"\\" : L"", name) < 0) return false;
    DWORD n = GetFullPathNameW(p, kMaxPath, full, nullptr);
    if (!n || n >= kMaxPath) return false;
    if (Program(full, out)) return true;
    wcscpy_s(out, full);
    return FileAttr(full) != INVALID_FILE_ATTRIBUTES;       // a folder, or a file for the app that it belongs to
}

// ---------------------------------------------------------- filling in a line
static const wchar_t* kMarks[] = {L"{folder}", L"{file}", L"{files}", L"{name}", L"{other}"};
bool HasMark(const wchar_t* line, bool items) {
    for (int i = 0; i < (int)ARRAYSIZE(kMarks); i++) if ((!items || (i >= 1 && i <= 3)) && wcsstr(line, kMarks[i])) return true;
    return false;
}

// Copies the line with what the marks stand for. Paths get quotes, unless the line has them around the mark already. raw: for the
// program itself, which goes without.
static RunError Fill(const wchar_t* s, size_t n, const RunWith& w, bool raw, Arr<wchar_t>& out) {
    bool quoted = false;
    for (size_t i = 0; i < n;) {
        int m = 0;
        size_t len = 0;
        for (; m < (int)ARRAYSIZE(kMarks); m++) if (len = wcslen(kMarks[m]); len <= n - i && !wcsncmp(s + i, kMarks[m], len)) break;
        if (m == (int)ARRAYSIZE(kMarks)) {
            if (s[i] == '"') quoted = !quoted;
            out.Push(s[i++]);
            continue;
        }
        i += len;
        bool wrap = !raw && !quoted, closed = wrap || (quoted && i < n && s[i] == '"');
        const wchar_t* v = m == 0 ? w.folder : m == 4 ? w.other : m == 2 ? w.files : w.file;
        if (!v || !*v) return m == 4 ? RunError::NoOther : RunError::NoItem;
        if (m == 3) if (const wchar_t* slash = wcsrchr(v, L'\\')) v = slash + 1;
        for (bool first = true; *v; first = false) {
            size_t k = wcslen(v);
            if (!first) { if (quoted) out.Push('"'); out.Push(' '); if (quoted) out.Push('"'); }
            if (wrap) out.Push('"');
            memcpy(out.Grow((int)k), v, k * sizeof(wchar_t));
            if (closed && v[k - 1] == '\\') out.Push('\\');      // C:\ would take the quote after it for a letter
            if (wrap) out.Push('"');
            if (m != 2) break;
            v += k + 1;
        }
    }
    return RunError::None;
}

RunError FillRun(const wchar_t* line, const RunWith& w, wchar_t (&program)[kMaxPath], Arr<wchar_t>& args) {
    wchar_t text[4096];
    program[0] = 0;
    args.Clear();
    DWORD size = ExpandEnvironmentStringsW(line, text, ARRAYSIZE(text));        // before anything is filled in: a name may have % in it
    if (!size || size > ARRAYSIZE(text)) return RunError::Long;
    const wchar_t* s = text;
    while (*s == ' ') s++;
    size_t n = wcslen(s), end = 0;
    while (n && s[n - 1] == ' ') n--;
    Arr<wchar_t> p;
    auto take = [&](const wchar_t* from, size_t len) {
        p.Clear();
        RunError e = Fill(from, len, w, true, p);
        p.Push(0);
        if (e == RunError::None && p.n > kMaxPath) e = RunError::Long;
        if (e == RunError::None) wcscpy_s(program, p.data);
        return e;
    };
    RunError err = RunError::None;
    if (*s == '"') {
        size_t to = 1;
        while (to < n && s[to] != '"') to++;
        err = take(s + 1, to - 1);
        end = Min(to + 1, n);
    } else {
        // A path with spaces in it may come without quotes. All of the line is tried first, then as little of it as is there.
        wchar_t full[kMaxPath];
        if (n > 2 && (s[1] == ':' || (s[0] == '\\' && s[1] == '\\') || s[0] == '{')) for (size_t i = n;;) {
            if (take(s, i) == RunError::None && FindProgram(program, w.folder, full)) { end = i; break; }
            i = i == n ? 0 : i + 1;
            while (i < n && s[i] != ' ') i++;
            if (i >= n) break;
        }
        if (!end) {
            while (end < n && s[end] != ' ') end++;
            err = take(s, end);
        }
    }
    p.Free();
    while (end < n && s[end] == ' ') end++;
    if (err == RunError::None) err = Fill(s + end, n - end, w, false, args);
    args.Push(0);
    if (err == RunError::None && args.n > 32000) err = RunError::Long;
    return err;
}

// ------------------------------------------------------------------- running
static void CALLBACK RunWork(PTP_CALLBACK_INSTANCE inst, void* ctx) {
    CallbackMayRunLong(inst);
    RunJob* j = (RunJob*)ctx;
    RunMsg* m = (RunMsg*)calloc(1, sizeof(RunMsg));
    if (!m) abort();
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    m->kind = MsgKind::Run;
    m->gen = j->gen;
    wcscpy_s(m->name, j->name);
    Arr<wchar_t> args;
    wchar_t full[kMaxPath];
    m->err = FillRun(j->line, {j->folder, j->file, j->files.data, j->other}, m->program, args);
    if (m->err == RunError::None) {
        if (!FindProgram(m->program, j->folder, full)) m->err = RunError::NotFound;
        else {
            wcscpy_s(m->program, full);
            DWORD a = FileAttr(full);
            m->folder = a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY && args.n < 2;
            const wchar_t* dot = wcsrchr(full, L'.');
            if (dot && (!Icmp(dot, L".cmd") || !Icmp(dot, L".bat")) && args.n > 8000) m->err = RunError::Long;     // more than cmd.exe takes
        }
    }
    if (args.n) wcsncpy_s(m->args, args.data, _TRUNCATE);
    if (!j->gen && m->err == RunError::None && !m->folder) {
        SHELLEXECUTEINFOW x{sizeof x};
        x.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
        x.hwnd = (HWND)j->window;
        x.lpVerb = j->how == RunHow::Admin ? L"runas" : nullptr;
        x.lpFile = m->program;
        x.lpParameters = args.data;
        x.lpDirectory = j->folder;
        x.nShow = j->how == RunHow::Hidden ? SW_HIDE : SW_SHOWNORMAL;
        if (!ShellExecuteExW(&x)) m->code = GetLastError();
    }
    args.Free();
    if (SUCCEEDED(co)) CoUninitialize();
    j->files.Free();
    free(j);
    PostMsg(m);
}
void StartRun(RunJob* j) {
    if (TrySubmitThreadpoolCallback(RunWork, j, nullptr)) return;
    j->files.Free();
    free(j);
}

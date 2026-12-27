#include "copy.h"
#include <windows.h>
#include <winioctl.h>
#include <objbase.h>
#include <stdio.h>

using namespace haft;

// --------------------------------------------------------------------- paths
// Everything in here works on \\?\ paths, which have no length limit; steps for undo are written without the prefix.
static wchar_t* Glue(const wchar_t* a, const wchar_t* b, const wchar_t* c = L"") {
    size_t x = wcslen(a), y = wcslen(b), z = wcslen(c);
    wchar_t* p = (wchar_t*)malloc((x + y + z + 1) * sizeof(wchar_t));
    if (!p) abort();
    memcpy(p, a, x * sizeof(wchar_t));
    memcpy(p + x, b, y * sizeof(wchar_t));
    memcpy(p + x + y, c, (z + 1) * sizeof(wchar_t));
    return p;
}
static wchar_t* Under(const wchar_t* dir, const wchar_t* name) {
    size_t n = wcslen(dir);
    return Glue(dir, n && dir[n - 1] == '\\' ? L"" : L"\\", name);
}
wchar_t* Long(const wchar_t* p) {
    if (!wcsncmp(p, L"\\\\?\\", 4)) return _wcsdup(p);
    return p[0] == '\\' && p[1] == '\\' ? Glue(L"\\\\?\\UNC", p + 1) : Glue(L"\\\\?\\", p);
}
wchar_t* Plain(const wchar_t* p) {
    if (!Nicmp(p, L"\\\\?\\UNC\\", 8)) return Glue(L"\\", p + 7);
    return _wcsdup(!wcsncmp(p, L"\\\\?\\", 4) ? p + 4 : p);
}
// Either path as a prefix: the length matched, or 0.
static size_t Within(const wchar_t* dir, const wchar_t* p) {
    size_t n = wcslen(dir);
    while (n && dir[n - 1] == '\\') n--;
    return n && !Nicmp(dir, p, n) && (!p[n] || p[n] == '\\') ? n : 0;
}
u32 FileAttr(const wchar_t* path) {
    wchar_t* p = Long(path);
    DWORD a = GetFileAttributesW(p), err = GetLastError();
    free(p);
    SetLastError(err);
    return a;
}
static DWORD Attr(const wchar_t* p) { return GetFileAttributesW(p); }
static bool Taken(const wchar_t* p) { return Attr(p) != INVALID_FILE_ATTRIBUTES; }

static HANDLE OpenAt(const wchar_t* p, DWORD access, DWORD flags) {
    return CreateFileW(p, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | flags, nullptr);
}
// Where p really is, with links and substituted drives resolved. Falls back to p.
static wchar_t* Real(const wchar_t* p) {
    wchar_t b[kMaxPath * 2];
    HANDLE h = OpenAt(p, 0, 0);
    DWORD n = h == INVALID_HANDLE_VALUE ? 0 : GetFinalPathNameByHandleW(h, b, ARRAYSIZE(b), 0);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    return _wcsdup(n && n < ARRAYSIZE(b) ? b : p);
}
// The same, but only for the folder it is in, so a link stays itself.
static wchar_t* RealParent(const wchar_t* p) {
    wchar_t* dir = _wcsdup(p);
    wchar_t* slash = wcsrchr(dir, '\\');
    if (!slash) return dir;
    slash[1] = 0;
    wchar_t* real = Real(dir);
    wchar_t* out = Under(real, p + (slash - dir) + 1);
    free(dir);
    free(real);
    return out;
}

static bool Surrogate(DWORD attr, DWORD tag) { return attr & FILE_ATTRIBUTE_REPARSE_POINT && IsReparseTagNameSurrogate(tag); }
static bool Probe(const wchar_t* p, WIN32_FIND_DATAW& d) {
    HANDLE h = FindFirstFileExW(p, FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) return false;
    FindClose(h);
    return true;
}
static bool LinkAt(const wchar_t* p) {
    WIN32_FIND_DATAW d;
    DWORD a = Attr(p);
    return a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_REPARSE_POINT && Probe(p, d) && Surrogate(d.dwFileAttributes, d.dwReserved0);
}
static u64 Stamp(FILETIME t) { return (u64)t.dwHighDateTime << 32 | t.dwLowDateTime; }

template <class F> static bool Each(const wchar_t* dir, F f) {
    wchar_t* pattern = Under(dir, L"*");
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileExW(pattern, FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    free(pattern);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    bool more = true;
    while (more) {
        const wchar_t* s = d.cFileName;
        if (!(s[0] == '.' && (!s[1] || (s[1] == '.' && !s[2])))) f(d);
        more = FindNextFileW(h, &d);
    }
    bool ok = GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(h);
    return ok;
}

bool UniqueName(const wchar_t* path, bool copy, wchar_t (&out)[kMaxPath]) {
    const wchar_t* name = wcsrchr(path, '\\');
    const wchar_t* dot = name ? wcsrchr(name, '.') : nullptr;
    DWORD a = FileAttr(path);
    size_t stem = dot && dot > name + 1 && !(a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY) ? dot - path : wcslen(path);
    for (int i = 1; i < 10000; i++) {
        wchar_t n[16] = {};
        if (i > 1) swprintf_s(n, L" (%d)", i);
        else if (!copy) continue;
        if (_snwprintf_s(out, _TRUNCATE, L"%.*s%s%s%s", (int)stem, path, copy ? L" - Copy" : L"", n, path + stem) < 0) return false;
        if (FileAttr(out) == INVALID_FILE_ATTRIBUTES) return true;
    }
    return false;
}

// --------------------------------------------------------------------- links
struct Reparse {        // REPARSE_DATA_BUFFER, which only the driver kit declares
    DWORD tag;
    WORD size, unused;
    WORD sub_at, sub_len, print_at, print_len;
    union {
        wchar_t junction[1];
        struct { DWORD flags; wchar_t text[1]; } symlink;
        BYTE raw[MAXIMUM_REPARSE_DATA_BUFFER_SIZE - 16];
    };
};

static bool ReadLink(const wchar_t* p, Reparse& r) {
    HANDLE h = OpenAt(p, FILE_READ_ATTRIBUTES, FILE_FLAG_OPEN_REPARSE_POINT);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD n;
    bool ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, &r, sizeof r, &n, nullptr);
    CloseHandle(h);
    return ok;
}
static bool WriteLink(const wchar_t* p, Reparse& r) {
    HANDLE h = OpenAt(p, GENERIC_WRITE, FILE_FLAG_OPEN_REPARSE_POINT);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD n;
    bool ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, &r, r.size + 8, nullptr, 0, &n, nullptr);
    DWORD err = GetLastError();
    CloseHandle(h);
    SetLastError(err);
    return ok;
}
// Turns r into a junction to the plain path target.
static bool SetJunction(Reparse& r, const wchar_t* target) {
    size_t n = wcslen(target), sub = n + 4;
    if ((sub + n + 2) * sizeof(wchar_t) > sizeof r.raw) return false;
    r = {};
    r.tag = IO_REPARSE_TAG_MOUNT_POINT;
    memcpy(r.junction, L"\\??\\", 4 * sizeof(wchar_t));
    memcpy(r.junction + 4, target, (n + 1) * sizeof(wchar_t));
    memcpy(r.junction + sub + 1, target, (n + 1) * sizeof(wchar_t));
    r.sub_len = WORD(sub * sizeof(wchar_t));
    r.print_at = WORD(r.sub_len + sizeof(wchar_t));
    r.print_len = WORD(n * sizeof(wchar_t));
    r.size = WORD(8 + (sub + n + 2) * sizeof(wchar_t));
    return true;
}
// The target as a plain path; null for kinds of link that have none.
static wchar_t* Target(const Reparse& r, bool& relative) {
    relative = false;
    if (r.tag != IO_REPARSE_TAG_MOUNT_POINT && r.tag != IO_REPARSE_TAG_SYMLINK) return nullptr;
    const wchar_t* text = r.tag == IO_REPARSE_TAG_SYMLINK ? r.symlink.text : r.junction;
    relative = r.tag == IO_REPARSE_TAG_SYMLINK && r.symlink.flags & 1;
    size_t n = r.sub_len / sizeof(wchar_t);
    wchar_t* s = (wchar_t*)malloc((n + 1) * sizeof(wchar_t));
    if (!s) abort();
    memcpy(s, text + r.sub_at / sizeof(wchar_t), n * sizeof(wchar_t));
    s[n] = 0;
    if (wcsncmp(s, L"\\??\\", 4)) return s;
    wchar_t* p = !Nicmp(s, L"\\??\\UNC\\", 8) ? Glue(L"\\", s + 7) : _wcsdup(s + 4);
    free(s);
    return p;
}
// Where a target ends up if it is part of what is copied, else null.
static wchar_t* Mapped(const Copier& c, const wchar_t* target) {
    size_t best = 0;
    const wchar_t* to = nullptr;
    for (const CopyRoot& r : c.roots) {
        for (const wchar_t* was : {r.from, r.real}) if (size_t n = Within(was, target); n > best) { best = n; to = r.to; }
    }
    return to ? Glue(to, target + best) : nullptr;
}

// Makes the link again at to. In case of a relative one, its text only stays the same if it still leads to the right place.
static bool CopyLink(const Copier& c, const wchar_t* from, const wchar_t* to, bool folder) {
    Reparse r;
    if (!ReadLink(from, r)) return false;
    bool relative;
    wchar_t* target = Target(r, relative);
    if (!target) {      // some other kind, such as those of WSL: copied as it is
        HANDLE h = folder ? INVALID_HANDLE_VALUE : CreateFileW(to, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (folder ? !CreateDirectoryW(to, nullptr) : h == INVALID_HANDLE_VALUE) return false;
        if (WriteLink(to, r)) return true;
        DWORD err = GetLastError();
        if (folder) RemoveDirectoryW(to); else DeleteFileW(to);
        SetLastError(err);
        return false;
    }
    wchar_t* full = nullptr;
    bool same = false;
    if (relative) {
        wchar_t b[kMaxPath * 2];
        wchar_t* at = Plain(from);
        if (wchar_t* slash = wcsrchr(at, '\\')) slash[1] = 0;
        wchar_t* joined = target[0] == '\\' ? _wcsdup(target) : Glue(at, target);
        DWORD n = GetFullPathNameW(joined, ARRAYSIZE(b), b, nullptr);
        free(joined);
        free(at);
        full = _wcsdup(n && n < ARRAYSIZE(b) ? b : target);
        // Both ends move together if one item holds them.
        wchar_t* source = Plain(from);
        for (const CopyRoot& x : c.roots) same |= Within(x.from, source) && Within(x.from, full);
        free(source);
    } else full = _wcsdup(target);
    wchar_t* moved = Mapped(c, full);
    const wchar_t* real = moved ? moved : full;
    bool ok = false;
    if (r.tag == IO_REPARSE_TAG_SYMLINK) {
        ok = CreateSymbolicLinkW(to, same ? target : real, (folder ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0) | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE);
        // Without the right to make symbolic links, a junction or the file itself does the same job.
        if (!ok && GetLastError() == ERROR_PRIVILEGE_NOT_HELD) {
            if (!folder) ok = CopyFileExW(from, to, nullptr, nullptr, nullptr, COPY_FILE_FAIL_IF_EXISTS);
            else if (real[0] != '\\') r.tag = IO_REPARSE_TAG_MOUNT_POINT;
        }
    }
    if (r.tag == IO_REPARSE_TAG_MOUNT_POINT) {
        ok = CreateDirectoryW(to, nullptr);
        if (ok && !(SetJunction(r, real) && WriteLink(to, r))) {
            DWORD err = GetLastError();
            RemoveDirectoryW(to);
            SetLastError(err);
            ok = false;
        }
    }
    DWORD err = GetLastError();
    free(moved);
    free(full);
    free(target);
    SetLastError(err);
    return ok;
}

// Points a link that still leads to where its folder used to be at the new place.
static bool RepairLink(const Copier& c, const wchar_t* p, bool folder) {
    Reparse r;
    bool relative;
    if (!ReadLink(p, r)) return false;
    wchar_t* target = Target(r, relative);
    wchar_t* moved = target && !relative ? Mapped(c, target) : nullptr;
    bool ok = true;
    if (moved && r.tag == IO_REPARSE_TAG_MOUNT_POINT) ok = SetJunction(r, moved) && WriteLink(p, r);
    else if (moved) {
        // Make the new one first, so that a failure loses nothing.
        wchar_t* fresh = Glue(p, L".dirk-new");
        ok = CreateSymbolicLinkW(fresh, moved, (folder ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0) | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) &&
             (folder ? RemoveDirectoryW(p) : DeleteFileW(p)) && MoveFileExW(fresh, p, 0);
        free(fresh);
    }
    free(moved);
    free(target);
    return ok;
}

// ------------------------------------------------------------------- workers
static void Lock(Copier& c) { AcquireSRWLockExclusive((SRWLOCK*)&c.lock); }
static void Unlock(Copier& c) { ReleaseSRWLockExclusive((SRWLOCK*)&c.lock); }
// For the progress: this will take copying, or no longer if n is -1.
static void Expect(Copier& c, const CopyTask& t, int n = 1) {
    if (t.kind != CopyTask::File && t.kind != CopyTask::Fetch) return;
    InterlockedAdd64(&c.total, n * (LONG64)t.size);
    InterlockedAdd64(&c.of, n);
    if (t.away) InterlockedAdd64(&c.away, n * (LONG64)t.size);
}
void FreeTask(CopyTask& t) { free(t.from); free(t.to); }
static void Step(Copier& c, UndoStep::Kind kind, const wchar_t* from, const wchar_t* to) {
    wchar_t *a = Plain(from), *b = to ? Plain(to) : nullptr;
    Lock(c);
    if (wcslen(a) < kMaxPath && (!b || wcslen(b) < kMaxPath)) AddStep(c.set, kind, a, b);
    Unlock(c);
    free(a);
    free(b);
}
static bool Erase(const wchar_t* p, bool folder) {
    DWORD a = Attr(p);
    if (a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p, a & ~FILE_ATTRIBUTE_READONLY);
    return folder ? RemoveDirectoryW(p) : DeleteFileW(p);
}

// Something new is at t.to. A copy is reversed by recycling it; a move waits until all of it has arrived.
static void Made(Copier& c, CopyTask& t) {
    if (t.fresh) return;
    if (!c.move) { Step(c, UndoStep::Recycle, t.to, nullptr); return; }
    Lock(c);
    t.unit = c.units.n;
    c.units.Push({_wcsdup(t.from), _wcsdup(t.to)});
    Unlock(c);
}

// Takes over the paths of t.
static void Fail(Copier& c, CopyTask& t, DWORD err) {
    if (err == ERROR_DISK_FULL || err == ERROR_HANDLE_DISK_FULL) { c.hr = HRESULT_FROM_WIN32(ERROR_DISK_FULL); c.stop = 1; }
    t.err = (long)err;
    t.snag = Snag::None;
    Lock(c);
    bool keep = false;
    if (t.unit >= 0) { c.units[t.unit].failed++; c.units[t.unit].t.err = (long)err; }
    if (c.stop || t.kind == CopyTask::Fetch) {}
    else if (t.kind == CopyTask::Link) c.lost++;
    else if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) c.gone++;
    else if (c.move && (t.unit >= 0 || t.kind == CopyTask::Folder)) { if (t.unit < 0) c.kept++; }
    else { c.failed.Push(t); keep = true; }
    Unlock(c);
    if (!keep) FreeTask(t);
}
static void Clashes(Copier& c, CopyTask& t) { Lock(c); c.clash.Push(t); Unlock(c); }

struct Watch { Copier* c; LONG64 seen; };
static DWORD CALLBACK OnBytes(LARGE_INTEGER, LARGE_INTEGER done, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE, LPVOID ctx) {
    Watch* w = (Watch*)ctx;
    if (done.QuadPart > w->seen) { InterlockedAdd64(&w->c->bytes, done.QuadPart - w->seen); w->seen = done.QuadPart; }
    return w->c->stop ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
}
// Has a file that is only kept online brought here. Reading would do that as well, but it says nothing until all of the file has
// arrived, and can't be stopped. Something that isn't kept online after all is left alone.
static bool Fetch(Copier& c, const CopyTask& t) {
    using Ask = HRESULT(WINAPI*)(HANDLE, LARGE_INTEGER, LARGE_INTEGER, int, OVERLAPPED*);
    static Ask ask;
    if (!ask) ask = (Ask)CloudCall("CfHydratePlaceholder");
    LONG64 seen = 0;
    auto count = [&](LONG64 now) { if (now > seen) { InterlockedAdd64(&c.bytes, now - seen); InterlockedAdd64(&c.away, seen - now); seen = now; } };
    HRESULT hr = S_OK;
    // Opened for reading, it would come at once, for the virus scanner.
    HANDLE h = ask ? OpenAt(t.from, WRITE_DAC | SYNCHRONIZE, FILE_FLAG_OVERLAPPED | FILE_FLAG_OPEN_REPARSE_POINT) : INVALID_HANDLE_VALUE;
    if (ask && h == INVALID_HANDLE_VALUE) h = OpenAt(t.from, FILE_READ_DATA | SYNCHRONIZE, FILE_FLAG_OVERLAPPED | FILE_FLAG_OPEN_REPARSE_POINT);
    if (h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER start{}, all;
        all.QuadPart = -1;
        OVERLAPPED o{};
        o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        hr = ask(h, start, all, 0, &o);
        if (hr == HRESULT_FROM_WIN32(ERROR_IO_PENDING)) {
            while (WaitForSingleObject(o.hEvent, 60) == WAIT_TIMEOUT) {
                if (c.stop) CancelIoEx(h, &o);
                DWORD high, low = GetCompressedFileSizeW(t.from, &high);
                if (low != INVALID_FILE_SIZE) count(Min((LONG64)t.size, (LONG64)high << 32 | low));
            }
            DWORD n;
            hr = GetOverlappedResult(h, &o, &n, TRUE) ? S_OK : HRESULT_FROM_WIN32(GetLastError());
        }
        if (o.hEvent) CloseHandle(o.hEvent);
        CloseHandle(h);
    }
    count((LONG64)t.size);
    if (SUCCEEDED(hr) || hr == HRESULT_FROM_WIN32(ERROR_NOT_A_CLOUD_FILE)) return true;
    SetLastError(c.stop ? ERROR_REQUEST_ABORTED : HRESULT_CODE(hr));
    return false;
}

static bool CopyData(Copier& c, const CopyTask& t, const wchar_t* to) {
    if (t.away && !Fetch(c, t)) { InterlockedIncrement64(&c.files); return false; }
    Watch w{&c, t.away ? (LONG64)t.size : 0};       // that took the time, and has been counted
    bool ok = CopyFileExW(t.from, to, t.size > 1 << 20 ? OnBytes : nullptr, &w, nullptr, COPY_FILE_FAIL_IF_EXISTS);
    DWORD err = GetLastError();
    InterlockedAdd64(&c.bytes, (LONG64)t.size - w.seen);
    InterlockedIncrement64(&c.files);
    SetLastError(err);
    return ok;
}

void EndSlide(Slider& s) {
    if (s.open) CloseHandle(s.open);
    free(s.dir);
    s = {};
}
bool Slide(Slider& s, const wchar_t* from, const wchar_t* to, DWORD flags) {
    if (s.dir && Within(from, s.dir)) EndSlide(s);     // it can't move while it is open
    const wchar_t* leaf = wcsrchr(to, '\\');
    size_t n = leaf ? leaf - to + 1 : 0;
    if (!s.dir || Nicmp(s.dir, to, n) || s.dir[n]) {
        EndSlide(s);
        s.dir = _wcsdup(to);
        if (!s.dir) abort();
        s.dir[n] = 0;
    } else if (!s.open) {       // the second one
        s.open = CreateFileW(s.dir, FILE_ADD_FILE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (s.open == INVALID_HANDLE_VALUE) s.open = nullptr;
    }
    return MoveFileExW(from, to, flags);
}
// Whether a change of name can take something from a to where b is. The serial number alone doesn't say: two shares on one disk
// of a server have the same, and so does a disk that was cloned. So the device has to be the same as well, or the share.
static bool SameDrive(const wchar_t* a, const wchar_t* b) {
    DWORD serial[2];
    size_t len[2];
    wchar_t at[2][kMaxPath * 2];
    for (int i = 0; i < 2; i++) {
        BY_HANDLE_FILE_INFORMATION f;
        HANDLE h = OpenAt(i ? b : a, 0, FILE_FLAG_OPEN_REPARSE_POINT);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD n = GetFinalPathNameByHandleW(h, at[i], ARRAYSIZE(at[i]), VOLUME_NAME_NT);
        bool ok = GetFileInformationByHandle(h, &f) && n && n < ARRAYSIZE(at[i]);
        CloseHandle(h);
        if (!ok) return false;
        serial[i] = f.dwVolumeSerialNumber;
        // \Device\HarddiskVolume3\..., or \Device\Mup\server\share\...
        int parts = !Nicmp(at[i], L"\\Device\\Mup\\", 12) ? 5 : 3;
        for (len[i] = 0; at[i][len[i]]; len[i]++) if (at[i][len[i]] == '\\' && !--parts) break;
    }
    return serial[0] == serial[1] && len[0] == len[1] && !Nicmp(at[0], at[1], len[0]);
}

// --------------------------------------------------------------- permissions
// Moving something within a drive only changes its name, and Windows leaves what it says about who may open it the way the old
// folder had it: a file from a private folder stays locked in a shared one, and one from a shared folder stays open to all in a
// private one. So here, as in Explorer, what came from the old folder goes, and what the new one gives takes its place. What was
// set on the item itself stays, and one that was told to take nothing from above is left alone.
static PSECURITY_DESCRIPTOR ReadRights(HANDLE h) {
    constexpr SECURITY_INFORMATION all = OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    DWORD n = 1024;
    for (int i = 0; i < 2; i++) {
        PSECURITY_DESCRIPTOR s = malloc(n);
        if (!s) abort();
        if (GetKernelObjectSecurity(h, all, s, n, &n)) return s;
        free(s);
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) break;
    }
    return nullptr;
}
static PSECURITY_DESCRIPTOR RightsOf(const wchar_t* p) {
    HANDLE h = OpenAt(p, READ_CONTROL, 0);
    PSECURITY_DESCRIPTOR s = h == INVALID_HANDLE_VALUE ? nullptr : ReadRights(h);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    return s;
}
static ACL* ListOf(PSECURITY_DESCRIPTOR s) {        // null if everyone may do everything, as on drives without permissions
    BOOL there, usual;
    ACL* a = nullptr;
    return s && GetSecurityDescriptorDacl(s, &there, &a, &usual) && there ? a : nullptr;
}
// Whether two folders give the same to what is put into them.
static bool GiveSame(PSECURITY_DESCRIPTOR x, PSECURITY_DESCRIPTOR y) {
    ACL* l[] = {ListOf(x), ListOf(y)};
    if (!l[0] || !l[1]) return l[0] == l[1];
    for (DWORD at[2] = {};;) {
        ACE_HEADER* e[2] = {};
        for (int i = 0; i < 2; i++) while (!e[i] && at[i] < l[i]->AceCount) {
            if (!GetAce(l[i], at[i]++, (void**)&e[i])) return false;
            if (!(e[i]->AceFlags & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE))) e[i] = nullptr;
        }
        if (!e[0] || !e[1]) return e[0] == e[1];
        constexpr BYTE own = INHERITED_ACE | INHERIT_ONLY_ACE;      // that is about the folder itself
        if (e[0]->AceSize != e[1]->AceSize || e[0]->AceType != e[1]->AceType || (e[0]->AceFlags | own) != (e[1]->AceFlags | own) || memcmp(e[0] + 1, e[1] + 1, e[0]->AceSize - sizeof(ACE_HEADER))) return false;
    }
}
static bool GivesAny(PSECURITY_DESCRIPTOR x) {
    ACL* l = ListOf(x);
    ACE_HEADER* e;
    for (DWORD i = 0; l && GetAce(l, i, (void**)&e); i++) if (e->AceFlags & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE)) return true;
    return false;
}
// Works them out for one item, from those of the folder it is in. now: receives them, for what is inside. Returns 1, or 0 if it
// takes nothing from above, or -1 if they can't be changed.
static int TakeRights(const wchar_t* p, bool folder, const void* give, void** now) {
    HANDLE h = OpenAt(p, READ_CONTROL | WRITE_DAC, FILE_FLAG_OPEN_REPARSE_POINT);
    if (h == INVALID_HANDLE_VALUE) return -1;
    int done = -1;
    PSECURITY_DESCRIPTOR was = ReadRights(h), fresh = nullptr, whole = nullptr;
    SECURITY_DESCRIPTOR_CONTROL bits = 0;
    DWORD revision;
    ACL *old = ListOf(was), *own = old ? (ACL*)malloc(old->AclSize) : nullptr;
    if (was && GetSecurityDescriptorControl(was, &bits, &revision) && (bits & SE_DACL_PROTECTED || !old)) done = 0;
    else if (own && InitializeAcl(own, old->AclSize, old->AclRevision)) {
        bool ok = true;
        void* ace;
        for (DWORD i = 0; ok && GetAce(old, i, &ace); i++) if (!(((ACE_HEADER*)ace)->AceFlags & INHERITED_ACE)) ok = AddAce(own, old->AclRevision, MAXDWORD, ace, ((ACE_HEADER*)ace)->AceSize);
        SECURITY_DESCRIPTOR mine;
        PSID owner = nullptr, group = nullptr;
        BOOL usual;
        GetSecurityDescriptorOwner(was, &owner, &usual);
        GetSecurityDescriptorGroup(was, &group, &usual);
        InitializeSecurityDescriptor(&mine, SECURITY_DESCRIPTOR_REVISION);
        SetSecurityDescriptorOwner(&mine, owner, FALSE);
        SetSecurityDescriptorGroup(&mine, group, FALSE);
        SetSecurityDescriptorDacl(&mine, TRUE, own, FALSE);
        GENERIC_MAPPING map{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
        ok = ok && CreatePrivateObjectSecurityEx((PSECURITY_DESCRIPTOR)give, &mine, &fresh, nullptr, folder, SEF_DACL_AUTO_INHERIT | SEF_AVOID_OWNER_CHECK | SEF_AVOID_PRIVILEGE_CHECK, nullptr, &map);
        ACL* next = ok ? ListOf(fresh) : nullptr;
        if (next && next->AclSize == old->AclSize && !memcmp(next, old, old->AclSize)) done = 1;        // as it should be already
        else if (next) {
            constexpr SECURITY_DESCRIPTOR_CONTROL kept = SE_DACL_AUTO_INHERITED | SE_DACL_AUTO_INHERIT_REQ;
            SetSecurityDescriptorDacl(&mine, TRUE, next, FALSE);
            SetSecurityDescriptorControl(&mine, kept, kept);
            if (SetKernelObjectSecurity(h, DACL_SECURITY_INFORMATION, &mine)) done = 1;
        }
        if (done == 1 && now) *now = whole = ReadRights(h);
        if (done == 1 && now && !whole) done = -1;
    }
    if (fresh) DestroyPrivateObjectSecurity(&fresh);
    free(own);
    free(was);
    CloseHandle(h);
    return done;
}
static void EndHeir(Heir& h) {
    free(h.from);
    free(h.to);
    free(h.give);
    h = {};
}
static bool SameLetter(const wchar_t* a, const wchar_t* b) {
    if (!wcsncmp(a, L"\\\\?\\", 4)) a += 4;
    if (!wcsncmp(b, L"\\\\?\\", 4)) b += 4;
    return FoldCase(a[0]) == FoldCase(b[0]);
}
// The folders that a move is between, or null if it only gives another name.
static const Heir* Between(Copier& c, const wchar_t* from, const wchar_t* to) {
    Heir& h = c.heir;
    const wchar_t *a = wcsrchr(from, '\\'), *b = wcsrchr(to, '\\');
    size_t x = a ? a - from + 1 : 0, y = b ? b - to + 1 : 0;
    if (!x || !y || (x == y && !Nicmp(from, to, x))) return nullptr;
    if (!h.from || Nicmp(h.from, from, x) || h.from[x] || Nicmp(h.to, to, y) || h.to[y]) {
        EndHeir(h);
        h.from = _wcsdup(from);
        h.to = _wcsdup(to);
        if (!h.from || !h.to) abort();
        h.from[x] = h.to[y] = 0;
        PSECURITY_DESCRIPTOR was = RightsOf(h.from);
        h.give = RightsOf(h.to);
        // A folder that gives nothing would leave nobody who may open it.
        if (!GivesAny(h.give) || (was && GiveSame(was, h.give))) { free(h.give); h.give = nullptr; }
        free(was);
        long long root = CloudRoot(h.from);
        h.out = root && root != CloudRoot(h.to) && (SameLetter(from, to) || SameDrive(h.from, h.to));      // to another drive, it is copied anyway
        if (!Taken(h.to)) h.from[0] = 0;        // it is still to be made, so look again next time
    }
    return &h;
}
// Most moves are between folders that give the same, and then nothing has to be done, however much there is inside.
void Adopt(Copier& c, const wchar_t* from, const wchar_t* to) {
    const Heir* h = Between(c, from, to);
    if (h && h->give && !WalkTree(to, {false, &c.stop, nullptr, nullptr, h->give})) InterlockedIncrement((LONG*)&c.stale);
}
// Windows lets an ordinary folder go without fetching what is in it, and then nothing can read those files any more.
bool Leaves(Copier& c, const wchar_t* from, const wchar_t* to) {
    const Heir* h = Between(c, from, to);
    return h && h->out;
}

// The new one is complete before the old one goes. A link has no contents to lose, so it is replaced at once.
static void DoReplace(Copier& c, CopyTask& t) {
    bool link = t.kind == CopyTask::Link, slid = c.move && !link && !(t.away && CloudRoot(t.from) != CloudRoot(t.to)) && SameDrive(t.from, t.to), ok = slid;
    wchar_t* fresh = slid ? _wcsdup(t.from) : Glue(t.to, L".dirk-new");
    if (slid) { InterlockedAdd64(&c.bytes, (LONG64)t.size); InterlockedIncrement64(&c.files); }
    else ok = link ? CopyLink(c, t.from, fresh, t.folder) : CopyData(c, t, fresh);
    if (ok && !link) {
        Lock(c);
        c.swaps.Push({t, fresh, slid});
        Unlock(c);
        return;
    }
    if (ok) {
        ok = Erase(t.to, t.folder) && MoveFileExW(fresh, t.to, 0);
        DWORD err = GetLastError();
        if (!ok) Erase(fresh, t.folder);
        SetLastError(err);
    }
    DWORD err = GetLastError();
    free(fresh);
    if (!ok && err == ERROR_REQUEST_ABORTED) { FreeTask(t); return; }
    if (!ok) { Fail(c, t, err); return; }
    InterlockedIncrement((LONG*)&c.set->replaced);
    if (c.move && Erase(t.from, t.folder)) Step(c, UndoStep::Move, t.to, t.from);
    FreeTask(t);
}

// Everything new has arrived, so the old ones can go: to the Recycle Bin, all at once since that is much faster, and out of it on undo.
static void SwapAll(Copier& c) {
    auto drop = [](CopySwap& s) { if (!s.slid) Erase(s.fresh, false); };
    if (!c.stop && c.swaps.n) {
        c.swapping = 1;
        Arr<Binned> old;
        Arr<wchar_t*> plain;
        Arr<u8> done;       // 1: in place, 2: and the old one is in the bin
        for (CopySwap& s : c.swaps) { plain.Push(Plain(s.t.to)); old.Push({plain[plain.n - 1], nullptr, nullptr}); }
        if (c.recycle) c.recycle(old.data, old.n);
        memset(done.Grow(c.swaps.n), 0, c.swaps.n);
        Slider slide{};
        for (int i = 0; i < c.swaps.n; i++) {       // one at a time: several threads renaming in one folder take ten times as long
            CopySwap& s = c.swaps[i];
            DWORD a = Attr(s.t.to);
            bool still = a != INVALID_FILE_ATTRIBUTES;      // it would not go: then it is replaced the plain way
            if (still && a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(s.t.to, a & ~FILE_ATTRIBUTE_READONLY);
            bool ok = Slide(slide, s.fresh, s.t.to, still && !old[i].bin ? MOVEFILE_REPLACE_EXISTING : 0);
            DWORD err = GetLastError();
            done[i] = ok ? old[i].bin ? 2 : 1 : 0;
            if (ok) continue;
            if (still && a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(s.t.to, a);
            if (old[i].bin && MoveFileExW(old[i].bin, s.t.to, 0)) {     // back again, and its record goes
                wchar_t record[kMaxPath];
                if (BinRecord(old[i].bin, record)) DeleteFileW(record);
                CoTaskMemFree(old[i].id);
                old[i].id = nullptr;
                free(old[i].bin);
                old[i].bin = nullptr;
            }
            drop(s);
            Fail(c, s.t, err);
        }
        EndSlide(slide);
        // Undo goes from the last step to the first: the new ones leave before the old ones come back.
        for (int i = 0; i < old.n; i++) if (old[i].bin) {
            Lock(c);
            AddStep(c.set, UndoStep::Restore, old[i].bin, old[i].path, old[i].id);
            Unlock(c);
        }
        for (int i = 0; i < c.swaps.n; i++) {
            CopySwap& s = c.swaps[i];
            free(s.fresh);
            free(old[i].bin);
            if (!done[i]) continue;
            if (done[i] == 1) InterlockedIncrement((LONG*)&c.set->replaced);
            if (s.slid) Adopt(c, s.t.from, s.t.to);
            if (c.move && (s.slid || Erase(s.t.from, false))) Step(c, UndoStep::Move, s.t.to, s.t.from);
            else {
                if (c.move) c.kept++;
                if (done[i] == 2) Step(c, UndoStep::Recycle, s.t.to, nullptr);
            }
            FreeTask(s.t);
        }
        for (wchar_t* p : plain) free(p);
        plain.Free();
        old.Free();
        done.Free();
        c.swapping = 0;
    } else for (CopySwap& s : c.swaps) { drop(s); free(s.fresh); FreeTask(s.t); }
    c.swaps.Clear();
}

static void DoFile(Copier& c, CopyTask& t) {
    if (CopyData(c, t, t.to)) { Made(c, t); FreeTask(t); return; }
    DWORD err = GetLastError();
    if (err == ERROR_REQUEST_ABORTED) { FreeTask(t); return; }
    if (!t.fresh && Taken(t.to)) { Clashes(c, t); return; }
    Fail(c, t, err);
}

static void DoFetch(Copier& c, CopyTask& t) {
    bool ok = Fetch(c, t);
    DWORD err = GetLastError();
    InterlockedIncrement64(&c.files);
    if (ok && Attr(t.from) & kAway) { ok = false; err = ERROR_CLOUD_FILE_NOT_IN_SYNC; }      // or it is gone
    if (ok) FreeTask(t);
    else Fail(c, t, err);
}

static void DoLink(Copier& c, CopyTask& t) {
    bool ok = CopyLink(c, t.from, t.to, t.folder);
    DWORD err = GetLastError();
    if (ok) Made(c, t);
    else if (!t.fresh && Taken(t.to)) { Clashes(c, t); return; }
    else { Fail(c, t, err); return; }
    FreeTask(t);
}

static void DoFolder(Copier& c, CopyTask& t) {
    bool repair = t.kind == CopyTask::Relink;
    DWORD a = Attr(t.from);
    if (!repair) {
        if (CreateDirectoryW(t.to, nullptr)) {
            Made(c, t);
            t.fresh = true;
            if (a != INVALID_FILE_ATTRIBUTES && a & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_READONLY))
                SetFileAttributesW(t.to, a & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED));
        } else {
            DWORD err = GetLastError(), there = Attr(t.to);
            if (there == INVALID_FILE_ATTRIBUTES) { Fail(c, t, err); return; }
            // Never merge through a link: it may well lead back to the originals.
            if (!(there & FILE_ATTRIBUTE_DIRECTORY) || LinkAt(t.to)) { Clashes(c, t); return; }
            if (c.move) { Lock(c); c.emptied.Push(_wcsdup(t.from)); Unlock(c); }
        }
    }
    Arr<CopyTask> folders, work;
    bool ok = Each(t.from, [&](const WIN32_FIND_DATAW& d) {
        bool dir = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY, link = Surrogate(d.dwFileAttributes, d.dwReserved0);
        if (repair && !link && !dir) return;
        CopyTask k{link ? CopyTask::Link : dir ? t.kind : CopyTask::File, dir, false, t.fresh, t.unit, 0, Stamp(d.ftLastWriteTime), Under(t.from, d.cFileName), nullptr};
        if (repair) { if (link) { if (!RepairLink(c, k.from, dir)) InterlockedIncrement((LONG*)&c.lost); free(k.from); return; } }
        else {
            k.to = Under(t.to, d.cFileName);
            k.size = link || dir ? 0 : (u64)d.nFileSizeHigh << 32 | d.nFileSizeLow;
            k.away = k.kind == CopyTask::File && d.dwFileAttributes & kAway;
        }
        (k.kind == CopyTask::Folder || k.kind == CopyTask::Relink ? folders : work).Push(k);
    });
    DWORD err = GetLastError();
    CopyTask sum{CopyTask::File};
    LONG64 files = 0, away = 0;
    for (CopyTask& k : work) if (k.kind == CopyTask::File) { files++; sum.size += k.size; if (k.away) away += (LONG64)k.size; }
    InterlockedAdd64(&c.total, (LONG64)sum.size);
    InterlockedAdd64(&c.of, files);
    InterlockedAdd64(&c.away, away);
    Lock(c);
    if (folders.n) memcpy(c.folders.Grow(folders.n), folders.data, folders.n * sizeof(CopyTask));
    if (work.n) memcpy(c.work.Grow(work.n), work.data, work.n * sizeof(CopyTask));
    c.scanning += folders.n;
    Unlock(c);
    folders.Free();
    work.Free();
    if (!ok && !repair) Fail(c, t, err ? err : ERROR_ACCESS_DENIED);
    else FreeTask(t);
}

static DWORD WINAPI CopyThread(void* ctx) {
    Copier& c = *(Copier*)ctx;
    Lock(c);
    for (;;) {
        // Folders go first, so the total is known early, but only half of the threads look into them.
        bool list = c.folders.n && (c.listing < Max(1, c.threads / 2) || !c.work.n);
        if (c.stop) { if (!c.active) break; }
        if (!c.stop && (list || c.work.n)) {
            CopyTask t = list ? c.folders[--c.folders.n] : c.work[--c.work.n];
            c.active++;
            c.listing += list;
            Unlock(c);
            if (list) DoFolder(c, t);
            else if (t.replace) DoReplace(c, t);
            else if (t.kind == CopyTask::Link) DoLink(c, t);
            else if (t.kind == CopyTask::Fetch) DoFetch(c, t);
            else DoFile(c, t);
            Lock(c);
            c.active--;
            c.listing -= list;
            c.scanning -= list;
            if (list || !c.active) WakeAllConditionVariable((CONDITION_VARIABLE*)&c.more);
            continue;
        }
        if (!c.active) break;
        SleepConditionVariableSRW((CONDITION_VARIABLE*)&c.more, (SRWLOCK*)&c.lock, INFINITE, 0);
    }
    Unlock(c);
    WakeAllConditionVariable((CONDITION_VARIABLE*)&c.more);
    return 0;
}

// Several files at once is much faster on an SSD or a network, and much slower where a disk head has to move.
int ThreadsFor(const wchar_t* path, int most) {
    wchar_t root[kMaxPath], vol[64];
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int n = Clamp((int)si.dwNumberOfProcessors, 2, most);
    if (!GetVolumePathNameW(path, root, ARRAYSIZE(root))) return n;
    if (GetDriveTypeW(root) == DRIVE_REMOVABLE) return 2;
    if (!GetVolumeNameForVolumeMountPointW(root, vol, ARRAYSIZE(vol))) return n;
    if (size_t k = wcslen(vol)) vol[k - 1] = 0;
    HANDLE h = CreateFileW(vol, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return n;
    STORAGE_PROPERTY_QUERY q{StorageDeviceSeekPenaltyProperty, PropertyStandardQuery, {}};
    DEVICE_SEEK_PENALTY_DESCRIPTOR s{};
    DWORD got;
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &s, sizeof s, &got, nullptr) && s.IncursSeekPenalty) n = 1;
    CloseHandle(h);
    return n;
}

static void Work(Copier& c) {
    if (!c.folders.n && !c.work.n) return;
    HANDLE t[15];
    constexpr int kMost = ARRAYSIZE(t) + 1;
    c.threads = kMost;
    for (Arr<CopyTask>* a : {&c.folders, &c.work}) if (a->n) {
        c.threads = Min(c.threads, ThreadsFor((*a)[0].from, kMost));
        if ((*a)[0].to) c.threads = Min(c.threads, ThreadsFor((*a)[0].to, kMost));
    }
    int n = 0;
    for (int i = 1; i < c.threads; i++) if ((t[n] = CreateThread(nullptr, 0, CopyThread, &c, 0, nullptr)) != nullptr) n++;
    CopyThread(&c);
    for (int i = 0; i < n; i++) { WaitForSingleObject(t[i], INFINITE); CloseHandle(t[i]); }
    for (Arr<CopyTask>* a : {&c.folders, &c.work}) { for (CopyTask& k : *a) FreeTask(k); a->Clear(); }
    c.scanning = 0;
}

// --------------------------------------------------------------- whole trees
// Several folders at a time. A folder can go once everything in it has gone, and whoever finishes the last of that sees to it.
struct TreeDir { TreeDir* up; volatile LONG left; wchar_t* path; void* give; };      // give: its permissions, if those of what is inside are to follow
struct TreeRun {
    const TreeWork& w;
    const wchar_t* root;
    SRWLOCK lock;
    CONDITION_VARIABLE more;
    Arr<TreeDir*> todo;
    int active, helpers, limit;
    HANDLE t[7];
    volatile bool failed;
};
static DWORD WINAPI TreeThread(void* ctx) {
    TreeRun& r = *(TreeRun*)ctx;
    const TreeWork& w = r.w;
    auto stopped = [&] { return w.stop && *w.stop; };
    AcquireSRWLockExclusive(&r.lock);
    for (;;) {
        if (!r.todo.n) {
            if (!r.active) break;
            SleepConditionVariableSRW(&r.more, &r.lock, INFINITE, 0);
            continue;
        }
        TreeDir* d = r.todo[--r.todo.n];
        r.active++;
        ReleaseSRWLockExclusive(&r.lock);
        Arr<TreeDir*> kids;
        LONG64 files = 0, bytes = 0;
        int take = w.give && !stopped() ? TakeRights(d->path, true, d->up ? d->up->give : w.give, &d->give) : 1;
        if (take < 0) r.failed = true;
        bool ok = stopped() || take <= 0 || Each(d->path, [&](const WIN32_FIND_DATAW& k) {
            if (stopped()) return;
            bool dir = k.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
            if (dir && !Surrogate(k.dwFileAttributes, k.dwReserved0)) {
                TreeDir* sub = (TreeDir*)malloc(sizeof(TreeDir));
                if (!sub) abort();
                *sub = {d, 1, Under(d->path, k.cFileName), nullptr};
                kids.Push(sub);
                return;
            }
            files++;
            bytes += (LONG64)k.nFileSizeHigh << 32 | k.nFileSizeLow;
            if (!w.erase && !w.give) return;
            wchar_t* p = Under(d->path, k.cFileName);
            if (w.give) {
                if (TakeRights(p, dir, d->give, nullptr) < 0) r.failed = true;
                free(p);
                return;
            }
            if (k.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p, k.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
            if (!(dir ? RemoveDirectoryW(p) : DeleteFileW(p))) r.failed = true;
            free(p);
            if (w.files && files == 64) { InterlockedAdd64(w.files, files); files = 0; }
        });
        if (!ok) r.failed = true;
        if (w.files) InterlockedAdd64(w.files, files);
        if (w.bytes) InterlockedAdd64(w.bytes, bytes);
        InterlockedAdd(&d->left, kids.n);
        // This one is done, and so may be those it was the last in.
        TreeDir* up = kids.n ? nullptr : d;
        if (kids.n) InterlockedDecrement(&d->left);     // not the last: the kids are still there
        AcquireSRWLockExclusive(&r.lock);
        if (kids.n) memcpy(r.todo.Grow(kids.n), kids.data, kids.n * sizeof(TreeDir*));
        ReleaseSRWLockExclusive(&r.lock);
        kids.Free();
        while (up && !InterlockedDecrement(&up->left)) {
            TreeDir* next = up->up;
            if (w.erase && !stopped() && !Erase(up->path, true)) r.failed = true;
            free(up->path);
            free(up->give);
            free(up);
            up = next;
        }
        AcquireSRWLockExclusive(&r.lock);
        if (r.todo.n > 1 && !r.limit) r.limit = ThreadsFor(r.root);
        while (r.helpers < r.limit - 1 && r.helpers < r.todo.n - 1 && r.helpers < (int)ARRAYSIZE(r.t)) {
            r.t[r.helpers] = CreateThread(nullptr, 0, TreeThread, &r, 0, nullptr);
            if (!r.t[r.helpers]) { r.limit = 1; break; }
            r.helpers++;
        }
        r.active--;
        if (r.todo.n || !r.active) WakeAllConditionVariable(&r.more);
    }
    ReleaseSRWLockExclusive(&r.lock);
    return 0;
}
bool WalkTree(const wchar_t* p, const TreeWork& w) {
    WIN32_FIND_DATAW d;
    if (!Probe(p, d)) return !Taken(p);
    bool dir = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    if (!dir || Surrogate(d.dwFileAttributes, d.dwReserved0)) {
        if (w.files) InterlockedIncrement64(w.files);
        if (w.bytes) InterlockedAdd64(w.bytes, (LONG64)d.nFileSizeHigh << 32 | d.nFileSizeLow);
        return w.give ? TakeRights(p, dir, w.give, nullptr) >= 0 : !w.erase || Erase(p, dir);
    }
    TreeRun r{w, p, SRWLOCK_INIT, CONDITION_VARIABLE_INIT};
    TreeDir* top = (TreeDir*)malloc(sizeof(TreeDir));
    if (!top) abort();
    *top = {nullptr, 1, _wcsdup(p), nullptr};
    r.todo.Push(top);
    TreeThread(&r);
    for (int i = 0; i < r.helpers; i++) { WaitForSingleObject(r.t[i], INFINITE); CloseHandle(r.t[i]); }
    r.todo.Free();
    return !r.failed && !(w.stop && *w.stop);
}
bool EraseTree(const wchar_t* p) { return WalkTree(p, {true, nullptr, nullptr, nullptr}); }

// -------------------------------------------------------------------- moving
// Files that are only kept online, at or below t.
static void FindAway(Copier& c, CopyTask& t, Arr<CopyTask>& out) {
    if (t.away) { DWORD a = Attr(t.from); t.away = a != INVALID_FILE_ATTRIBUTES && a & kAway; }        // it may have arrived since
    if (t.away) { CopyTask k = t; k.kind = CopyTask::Fetch; k.from = _wcsdup(t.from); k.to = nullptr; out.Push(k); }
    if (t.kind != CopyTask::Folder || c.stop) return;
    Each(t.from, [&](const WIN32_FIND_DATAW& d) {
        bool dir = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY, away = !dir && d.dwFileAttributes & kAway;
        if ((!dir && !away) || Surrogate(d.dwFileAttributes, d.dwReserved0)) return;
        CopyTask k{dir ? CopyTask::Folder : CopyTask::File, dir, false, false, -1, (u64)d.nFileSizeHigh << 32 | d.nFileSizeLow, 0, Under(t.from, d.cFileName)};
        k.away = away;
        FindAway(c, k, out);
        free(k.from);
    });
}
// Within a drive a move is only a change of name. Takes over the paths.
static void MoveTree(Copier& c, CopyTask t) {
    if (!Taken(t.to) || !Icmp(t.from, t.to)) {      // the same one, if only upper and lower case change
        if (t.kind != CopyTask::Link && Leaves(c, t.from, t.to)) {
            Arr<CopyTask> away;
            FindAway(c, t, away);
            if (c.stop) { for (CopyTask& k : away) FreeTask(k); away.Free(); FreeTask(t); return; }
            for (CopyTask& k : away) { k.unit = c.units.n; Expect(c, k); c.work.Push(k); }
            int n = away.n;
            away.Free();
            if (n) { c.units.Push({t.from, t.to, 0, true, t}); return; }        // nothing moves before all of it is here
        }
        if (Slide(c.slide, t.from, t.to)) { Adopt(c, t.from, t.to); Step(c, UndoStep::Move, t.to, t.from); FreeTask(t); return; }
        DWORD err = GetLastError();
        // A write-protected disc says that before it says that it is another drive. What is on it can still be copied.
        bool guarded = (err == ERROR_WRITE_PROTECT || err == ERROR_ACCESS_DENIED) && !SameLetter(t.from, t.to);
        if (err != ERROR_NOT_SAME_DEVICE && !guarded) { t.snag = Snag::None; t.err = (long)err; Lock(c); c.failed.Push(t); Unlock(c); return; }     // in use, or not allowed
        c.crossed = true;
        if (t.kind == CopyTask::Folder) { c.folders.Push(t); c.scanning++; }
        else { c.work.Push(t); Expect(c, t); }
        return;
    }
    DWORD there = Attr(t.to);
    if (t.kind != CopyTask::Folder || !(there & FILE_ATTRIBUTE_DIRECTORY) || LinkAt(t.to)) { c.clash.Push(t); return; }
    Arr<CopyTask> kids;
    Each(t.from, [&](const WIN32_FIND_DATAW& d) {
        bool dir = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY, link = Surrogate(d.dwFileAttributes, d.dwReserved0);
        kids.Push({link ? CopyTask::Link : dir ? CopyTask::Folder : CopyTask::File, dir, false, false, -1, (u64)d.nFileSizeHigh << 32 | d.nFileSizeLow,
                   Stamp(d.ftLastWriteTime), Under(t.from, d.cFileName), Under(t.to, d.cFileName)});
        kids[kids.n - 1].away = !dir && !link && d.dwFileAttributes & kAway;
    });
    for (CopyTask& k : kids) MoveTree(c, k);
    kids.Free();
    c.emptied.Push(_wcsdup(t.from));
    FreeTask(t);
}

// After the copying of a move: the originals of everything that arrived can go, and what waited for the cloud can move.
static void Settle(Copier& c) {
    Arr<CopyUnit> units = c.units;
    c.units = {};
    for (CopyUnit& u : units) {
        if (u.later) {
            if (c.stop) FreeTask(u.t);
            else if (u.failed) c.failed.Push(u.t);
            else MoveTree(c, u.t);          // which looks again: there may be something new in it by now
            continue;
        }
        if (c.stop) EraseTree(u.to);                // stopped: all originals are still there, so take the copies back
        else if (u.failed) { c.kept++; Step(c, UndoStep::Recycle, u.to, nullptr); }
        else if (EraseTree(u.from)) Step(c, UndoStep::Move, u.to, u.from);
        else c.kept++;
        free(u.from);
        free(u.to);
    }
    units.Free();
    // Merged folders that are empty by now. Deeper ones have longer paths.
    if (c.stop) return;
    Sort(c.emptied.data, c.emptied.n, [](auto a, auto b) { return wcslen(a) > wcslen(b); });
    int keep = 0;
    for (wchar_t* p : c.emptied) {
        if (Erase(p, true)) { Step(c, UndoStep::MakeFolder, p, nullptr); free(p); }
        else c.emptied[keep++] = p;
    }
    c.emptied.n = keep;
}

// -------------------------------------------------------------------- public
void AddCopy(Copier& c, const wchar_t* from, const wchar_t* to) {
    WIN32_FIND_DATAW d;
    CopyTask t{CopyTask::File, false, false, false, -1, 0, 0, Long(from), Long(to)};
    if (!Probe(t.from, d)) { c.gone++; FreeTask(t); return; }
    bool link = Surrogate(d.dwFileAttributes, d.dwReserved0);
    t.folder = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    t.time = Stamp(d.ftLastWriteTime);
    // Copying a chosen link gives what it leads to. Links found further down stay links.
    t.kind = link && c.move ? CopyTask::Link : t.folder ? CopyTask::Folder : CopyTask::File;
    if (t.kind == CopyTask::File) { t.size = (u64)d.nFileSizeHigh << 32 | d.nFileSizeLow; t.away = d.dwFileAttributes & kAway; }

    wchar_t *at = RealParent(t.from), *real = t.kind == CopyTask::Folder ? Real(t.from) : _wcsdup(at), *dest = RealParent(t.to);
    bool same = c.move && !Icmp(at, dest) && !wcscmp(wcsrchr(at, '\\'), wcsrchr(dest, '\\'));
    bool inside = t.kind == CopyTask::Folder && Within(real, dest) && !(c.move && !Icmp(real, dest));      // or it only gets other capitals
    if (same) { c.here++; free(at); free(real); free(dest); FreeTask(t); return; }          // already there
    if (inside) c.inside = true;
    if (t.kind == CopyTask::Folder && !inside) { c.roots.Push({_wcsdup(from), Plain(real), Plain(t.to)}); }
    free(at);
    free(real);
    free(dest);
    if (inside) { FreeTask(t); return; }
    if (c.move) MoveTree(c, t);
    else if (t.kind == CopyTask::Folder) { c.folders.Push(t); c.scanning++; }
    else { c.work.Push(t); Expect(c, t); }
}

void AddAgain(Copier& c, CopyTask t) {
    t.snag = Snag::None;
    if (c.move && t.unit < 0 && !t.replace) { MoveTree(c, t); return; }
    Expect(c, t);
    if (t.kind == CopyTask::Folder) { c.folders.Push(t); c.scanning++; }
    else c.work.Push(t);
}
void Unable(Copier& c, const wchar_t* path, Snag why, long err) {
    CopyTask t{CopyTask::File, false, false, false, -1, 0, 0, _wcsdup(path), nullptr, why, err};
    Lock(c);
    c.failed.Push(t);
    Unlock(c);
}

void RunCopy(Copier& c) {
    do {
        EndSlide(c.slide);
        Work(c);
        SwapAll(c);
        if (c.move) Settle(c);
    } while (!c.stop && (c.work.n || c.folders.n));     // what waited for the cloud may go to another drive, or be replaced
    EndSlide(c.slide);
}

void ResolveCopy(Copier& c, Clash how) {
    Arr<CopyTask> tasks = c.clash;
    c.clash = {};
    // How many bytes this will take, for the progress.
    for (CopyTask& t : tasks) Expect(c, t);
    for (CopyTask& t : tasks) {
        WIN32_FIND_DATAW d;
        bool there = Probe(t.to, d), link = there && Surrogate(d.dwFileAttributes, d.dwReserved0);
        bool dir = there && d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
        if (c.stop || how == Clash::Skip || (how == Clash::Newer && there && t.time <= Stamp(d.ftLastWriteTime))) {
            if (t.kind == CopyTask::File) { c.bytes += t.size; c.files++; if (t.away) c.away -= t.size; }
            c.passed += !c.stop;
            FreeTask(t);
            continue;
        }
        if (how == Clash::KeepBoth && there) {
            wchar_t other[kMaxPath], *plain = Plain(t.to);
            if (UniqueName(plain, false, other)) { free(t.to); t.to = Long(other); there = false; }
            free(plain);
            if (t.kind == CopyTask::Folder && !there) c.roots.Push({Plain(t.from), Plain(t.from), Plain(t.to)});
        }
        if (!there) {
            if (c.move) Expect(c, t, -1);           // MoveTree counts it if it takes copying
            if (c.move) MoveTree(c, t);
            else if (t.kind == CopyTask::Folder) { c.folders.Push(t); c.scanning++; }
            else c.work.Push(t);
            continue;
        }
        // A file can take the place of a file, and a link that of a link. Anything else would destroy more than its name says.
        if (t.kind == CopyTask::File ? !dir && !link : t.kind == CopyTask::Link && link && dir == t.folder) { t.replace = true; c.work.Push(t); }
        else { c.kept++; FreeTask(t); }
    }
    tasks.Free();
    RunCopy(c);
}

static void Relink(Copier& c, const wchar_t* was, const wchar_t* now, bool look) {
    wchar_t *a = Long(was), *b = Long(now);
    DWORD at = Attr(b);
    if (at != INVALID_FILE_ATTRIBUTES && at & FILE_ATTRIBUTE_DIRECTORY && !LinkAt(b)) {
        wchar_t* real = RealParent(a);
        c.roots.Push({_wcsdup(was), Plain(real), _wcsdup(now)});
        free(real);
        if (look) { c.folders.Push({CopyTask::Relink, true, false, true, -1, 0, 0, b, nullptr}); c.scanning++; }
        else free(b);
    } else free(b);
    free(a);
}
void AddRelink(Copier& c, const wchar_t* was, const wchar_t* now) { Relink(c, was, now, true); }

// Folders that swap names go through a temporary one, and a folder may be renamed after what is in it. So first find out
// where each was before all of this and where it is now. Every folder is then looked into once: a second look would take
// a link that is right already for an old one.
void RelinkRenamed(Copier& c, const UndoSet& set) {
    struct Net { wchar_t *was, *now; int was_n, now_n; };
    Arr<Net> net;
    auto within = [](const wchar_t* dir, int n, const wchar_t* p, int pn) {
        return n <= pn && (!p[n] || p[n] == '\\') && FoldCase(dir[n - 1]) == FoldCase(p[n - 1]) && !Nicmp(dir, p, n);
    };
    for (const UndoStep& s : set.steps) {
        if (s.kind != UndoStep::Move || !s.dir) continue;
        int was_n = (int)wcslen(s.to), best = -1;
        for (int i = 0; i < net.n; i++) if (within(net[i].now, net[i].now_n, s.to, was_n) && (best < 0 || net[i].now_n > net[best].now_n)) best = i;
        wchar_t* was = best < 0 ? _wcsdup(s.to) : Glue(net[best].was, s.to + net[best].now_n);
        bool known = best >= 0 && net[best].now_n == was_n;
        for (Net& e : net) if (within(s.to, was_n, e.now, e.now_n)) {
            wchar_t* now = Glue(s.from, e.now + was_n);
            free(e.now);
            e.now = now;
            e.now_n = (int)wcslen(now);
        }
        if (known) free(was);
        else net.Push({was, _wcsdup(s.from), (int)wcslen(was), (int)wcslen(s.from)});
    }
    for (int i = 0; i < net.n; i++) {
        bool inner = false;
        for (int k = 0; k < net.n && !inner; k++) inner = net[k].now_n < net[i].now_n && within(net[k].now, net[k].now_n, net[i].now, net[i].now_n);
        Relink(c, net[i].was, net[i].now, !inner);
    }
    for (Net& e : net) { free(e.was); free(e.now); }
    net.Free();
}

int CountLinks(const wchar_t* folder) {
    int n = 0;
    Each(folder, [&](const WIN32_FIND_DATAW& d) {
        if (Surrogate(d.dwFileAttributes, d.dwReserved0)) { n++; return; }
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return;
        wchar_t* sub = Under(folder, d.cFileName);
        n += CountLinks(sub);
        free(sub);
    });
    return n;
}

void FreeCopy(Copier& c) {
    EndSlide(c.slide);
    EndHeir(c.heir);
    for (Arr<CopyTask>* a : {&c.clash, &c.failed, &c.folders, &c.work}) { for (CopyTask& t : *a) FreeTask(t); a->Free(); }
    for (CopyRoot& r : c.roots) { free(r.from); free(r.real); free(r.to); }
    for (wchar_t* p : c.emptied) free(p);
    c.roots.Free();
    c.units.Free();
    c.swaps.Free();
    c.emptied.Free();
}

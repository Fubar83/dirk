// Work on many files at once: renaming a batch, and comparing two folder trees.
#include "copy.h"
#include <windows.h>
#include <stdio.h>

using namespace haft;

static bool Exists(const wchar_t* p) { return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }
// As Windows compares names, which covers more than the letters of English.
static int Compare(const wchar_t* a, const wchar_t* b) { return CompareStringOrdinal(a, -1, b, -1, TRUE) - CSTR_EQUAL; }

// -------------------------------------------------------------- batch rename
// New names may be the old names of others in the batch, as when two files swap theirs. Those go through a temporary name.
void RenamePairs(Copier& c, const wchar_t* paths) {
    struct Item { const wchar_t *from, *to; wchar_t* temp; int depth, at; };
    Arr<Item> items;
    Arr<const wchar_t*> names;
    for (const wchar_t* p = paths; *p;) {
        const wchar_t* to = p + wcslen(p) + 1;
        int depth = 0;
        for (const wchar_t* s = p; *s; s++) depth += *s == '\\';
        items.Push({p, to, nullptr, depth, items.n});
        names.Push(p);
        p = to + wcslen(to) + 1;
    }
    // What is inside a folder goes before the folder itself.
    Sort(items.data, items.n, [](const Item& a, const Item& b) { return a.depth != b.depth ? a.depth > b.depth : a.at < b.at; });
    Sort(names.data, names.n, [](const wchar_t* a, const wchar_t* b) { return Compare(a, b) < 0; });
    auto listed = [&](const wchar_t* p) {
        int lo = 0, hi = names.n;
        while (lo < hi) { int m = (lo + hi) / 2; if (Compare(names[m], p) < 0) lo = m + 1; else hi = m; }
        return lo < names.n && !Compare(names[lo], p);
    };
    auto move = [&](const wchar_t* from, const wchar_t* to) {
        if (!Slide(c.slide, from, to)) return false;
        AddStep(c.set, UndoStep::Move, to, from);
        return true;
    };
    ULONGLONG stamp = GetTickCount64();
    for (int a = 0, b; a < items.n; a = b) {
        for (b = a; b < items.n && items[b].depth == items[a].depth;) b++;
        for (int i = a; i < b; i++) {
            Item& x = items[i];
            if (!Exists(x.from)) { c.gone++; x.to = nullptr; continue; }
            if (!Compare(x.from, x.to) || !Exists(x.to)) continue;      // only upper and lower case changes, or the name is free
            wchar_t temp[kMaxPath];
            const wchar_t* leaf = wcsrchr(x.from, '\\');
            if (!listed(x.to) || !leaf || _snwprintf_s(temp, _TRUNCATE, L"%.*s\\~dirk-%llx-%d", (int)(leaf - x.from), x.from, stamp, i) < 0 || !move(x.from, temp)) { c.kept++; x.to = nullptr; }
            else x.temp = _wcsdup(temp);
        }
        for (int temps = 0; temps < 2; temps++) for (int i = a; i < b; i++) {
            Item& x = items[i];
            if (!x.to || (x.temp != nullptr) != (temps == 1)) continue;
            if (move(x.temp ? x.temp : x.from, x.to)) continue;
            c.kept++;
            if (x.temp) move(x.temp, x.from);
        }
    }
    EndSlide(c.slide);
    for (Item& x : items) free(x.temp);
    items.Free();
    names.Free();
}

// ------------------------------------------------------------------- compare
// Both trees are read side by side, by several threads that share a stack of folders. A folder that only one side has is
// one row, whatever is in it.
struct SyncJob {
    volatile LONG refs, cancel, started;
    SRWLOCK lock;                   // guards everything below up to the blank line
    CONDITION_VARIABLE more;
    Arr<wchar_t*> dirs;             // relative, ending in a backslash
    int pending;
    SyncMsg* out;
    ULONGLONG posted;
    bool finished;

    wchar_t root[2][kMaxPath + 8];
};

static void Unref(SyncJob* s) {
    if (InterlockedDecrement(&s->refs)) return;
    for (wchar_t* d : s->dirs) free(d);
    s->dirs.Free();
    FreeMsg(s->out);
    free(s);
}

struct Found { WIN32_FIND_DATAW d; };
static u64 SizeOf(const WIN32_FIND_DATAW& d) { return (u64)d.nFileSizeHigh << 32 | d.nFileSizeLow; }
static u64 TimeOf(const WIN32_FIND_DATAW& d) { return (u64)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime; }
static bool Folder(const WIN32_FIND_DATAW& d) { return d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY; }
static bool Link(const WIN32_FIND_DATAW& d) { return d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && IsReparseTagNameSurrogate(d.dwReserved0); }

// False if any of it could not be read. That must never pass for an empty folder: it would delete the other side.
static bool List(const wchar_t* dir, Arr<Found>& out, volatile LONG& cancel) {
    wchar_t p[kMaxPath * 2 + 16];
    if (_snwprintf_s(p, _TRUNCATE, L"%s*", dir) < 0) return false;
    Found f;
    HANDLE h = FindFirstFileExW(p, FindExInfoBasic, &f.d, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;       // the root of an empty drive
    DWORD err = 0;
    do {
        const wchar_t* n = f.d.cFileName;
        if (n[0] == '.' && (!n[1] || (n[1] == '.' && !n[2]))) continue;
        constexpr DWORD system = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
        if ((f.d.dwFileAttributes & system) != system) out.Push(f);         // Windows' own, such as the Recycle Bin
    } while (!cancel && FindNextFileW(h, &f.d));
    err = GetLastError();
    FindClose(h);
    Sort(out.data, out.n, [](const Found& a, const Found& b) { return Compare(a.d.cFileName, b.d.cFileName) < 0; });
    return cancel || err == ERROR_NO_MORE_FILES;
}

static bool SameContent(const wchar_t* a, const wchar_t* b, volatile LONG& cancel) {
    constexpr DWORD kChunk = 256 << 10;
    HANDLE f[2];
    const wchar_t* p[] = {a, b};
    for (int i = 0; i < 2; i++) f[i] = CreateFileW(p[i], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    char* buf = (char*)malloc(kChunk * 2);
    if (!buf) abort();
    bool same = f[0] != INVALID_HANDLE_VALUE && f[1] != INVALID_HANDLE_VALUE;
    while (same) {
        DWORD n[2] = {};
        same = !cancel && ReadFile(f[0], buf, kChunk, &n[0], nullptr) && ReadFile(f[1], buf + kChunk, kChunk, &n[1], nullptr) && n[0] == n[1] && !memcmp(buf, buf + kChunk, n[0]);
        if (!n[0]) break;
    }
    free(buf);
    for (HANDLE h : f) if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    return same;
}

static void Send(SyncJob* s) {          // with the lock held
    SyncMsg* m;
    if (s->finished) { m = s->out; s->out = nullptr; m->done = true; }
    else {
        m = (SyncMsg*)calloc(1, sizeof(SyncMsg));
        if (!m) abort();
        m->kind = MsgKind::Sync;
        m->id = s->out->id;
        m->scanned = s->out->scanned;
    }
    s->posted = GetTickCount64();
    PostMsg(m);
}

static DWORD WINAPI SyncThread(void* ctx);
static void AddThread(SyncJob* s) {
    InterlockedIncrement(&s->refs);
    if (HANDLE t = CreateThread(nullptr, 0, SyncThread, s, 0, nullptr)) CloseHandle(t);
    else Unref(s);
}
static DWORD WINAPI SyncThread(void* ctx) {
    SyncJob* s = (SyncJob*)ctx;
    // The first one finds out how many are worthwhile, since asking a disk may take a while.
    if (!InterlockedExchange(&s->started, 1)) for (int i = Min(ThreadsFor(s->root[0]), ThreadsFor(s->root[1])); --i > 0;) AddThread(s);
    Arr<Found> side[2];
    Arr<SyncRow> rows;
    Arr<wchar_t> names;
    Arr<wchar_t*> subs;
    for (;;) {
        AcquireSRWLockExclusive(&s->lock);
        while (!s->cancel && s->pending && !s->dirs.n) SleepConditionVariableSRW(&s->more, &s->lock, INFINITE, 0);
        if (s->cancel || !s->pending) { ReleaseSRWLockExclusive(&s->lock); break; }
        wchar_t* rel = s->dirs[--s->dirs.n];
        ReleaseSRWLockExclusive(&s->lock);

        rows.Clear(); names.Clear(); subs.Clear();
        int same = 0, links = 0, unread = 0, rn = (int)wcslen(rel);
        wchar_t dir[2][kMaxPath * 2 + 16];
        bool ok = true;
        for (int i = 0; i < 2; i++) {
            side[i].Clear();
            swprintf_s(dir[i], L"%s%s", s->root[i], rel);
            ok = ok && List(dir[i], side[i], s->cancel);
        }
        if (!ok) { unread++; side[0].Clear(); side[1].Clear(); }
        for (int a = 0, b = 0; (a < side[0].n || b < side[1].n) && !s->cancel;) {
            int c = a == side[0].n ? 1 : b == side[1].n ? -1 : Compare(side[0][a].d.cFileName, side[1][b].d.cFileName);
            const WIN32_FIND_DATAW *l = c <= 0 ? &side[0][a++].d : nullptr, *r = c >= 0 ? &side[1][b++].d : nullptr, *any = l ? l : r;
            int n = (int)wcslen(any->cFileName);
            if ((l && Link(*l)) || (r && Link(*r))) { links++; continue; }
            if (rn + n + 2 >= kMaxPath) { unread++; continue; }
            SyncRow row{};
            for (int i = 0; i < 2; i++) if (const WIN32_FIND_DATAW* d = i ? r : l) { row.size[i] = SizeOf(*d); row.time[i] = TimeOf(*d); }
            row.dir = Folder(*any);
            if (l && r) {
                if (Folder(*l) != Folder(*r)) row.state = SyncRow::Mismatch;
                else if (row.dir) {
                    wchar_t* sub = (wchar_t*)malloc((rn + n + 2) * sizeof(wchar_t));
                    if (!sub) abort();
                    swprintf_s(sub, rn + n + 2, L"%s%s\\", rel, any->cFileName);
                    subs.Push(sub);
                    continue;
                } else {
                    // FAT keeps even seconds only.
                    bool close = (row.time[0] > row.time[1] ? row.time[0] - row.time[1] : row.time[1] - row.time[0]) <= 20000000;
                    if (row.size[0] == row.size[1]) {
                        if (close) { same++; continue; }
                        constexpr DWORD away = 0x400000 /*RECALL_ON_DATA_ACCESS*/ | FILE_ATTRIBUTE_OFFLINE;
                        if (!((l->dwFileAttributes | r->dwFileAttributes) & away)) {
                            wchar_t p[2][kMaxPath * 2 + 300];
                            swprintf_s(p[0], L"%s%s", dir[0], l->cFileName);
                            swprintf_s(p[1], L"%s%s", dir[1], r->cFileName);
                            if (SameContent(p[0], p[1], s->cancel)) { same++; continue; }
                        }
                    }
                    row.state = close ? SyncRow::Differ : row.time[0] > row.time[1] ? SyncRow::LeftNewer : SyncRow::RightNewer;
                }
            } else row.state = l ? SyncRow::LeftOnly : SyncRow::RightOnly;
            row.name = (u32)names.n;
            row.len = rn + n;
            memcpy(names.Grow(rn), rel, rn * sizeof(wchar_t));
            memcpy(names.Grow(n + 1), any->cFileName, (n + 1) * sizeof(wchar_t));
            rows.Push(row);
        }
        int scanned = side[0].n + side[1].n;
        bool root = !rn;
        free(rel);

        AcquireSRWLockExclusive(&s->lock);
        memcpy(s->dirs.Grow(subs.n), subs.data, subs.n * sizeof(wchar_t*));
        s->pending += subs.n - 1;
        if (!s->finished && !s->cancel) {
            SyncMsg* m = s->out;
            u32 base = (u32)m->names.n;
            for (SyncRow& r : rows) r.name += base;
            memcpy(m->names.Grow(names.n), names.data, names.n * sizeof(wchar_t));
            memcpy(m->rows.Grow(rows.n), rows.data, rows.n * sizeof(SyncRow));
            m->scanned += scanned;
            m->same += same;
            m->links += links;
            m->unread += unread;
            m->failed |= root && !ok;
            if ((s->finished = !s->pending) != 0)
                Sort(m->rows.data, m->rows.n, [m](const SyncRow& a, const SyncRow& b) { return NaturalCompare(m->Name(a), m->Name(b)) < 0; });
            if (s->finished || GetTickCount64() - s->posted > 100) Send(s);
        }
        bool wake = subs.n || !s->pending;
        ReleaseSRWLockExclusive(&s->lock);
        if (wake) WakeAllConditionVariable(&s->more);
    }
    side[0].Free(); side[1].Free();
    rows.Free(); names.Free(); subs.Free();
    Unref(s);
    return 0;
}

SyncJob* StartSync(u32 id, const wchar_t* left, const wchar_t* right) {
    SyncJob* s = (SyncJob*)calloc(1, sizeof(SyncJob));
    if (!s || !(s->out = (SyncMsg*)calloc(1, sizeof(SyncMsg)))) abort();
    s->out->kind = MsgKind::Sync;
    s->out->id = id;
    s->refs = 1;
    s->pending = 1;
    s->dirs.Push(_wcsdup(L""));
    const wchar_t* path[] = {left, right};
    for (int i = 0; i < 2; i++) {
        size_t n = wcslen(path[i]);
        bool unc = path[i][0] == '\\' && path[i][1] == '\\';
        swprintf_s(s->root[i], L"%s%s%s", unc ? L"" : L"\\\\?\\", path[i], n && path[i][n - 1] == '\\' ? L"" : L"\\");
    }
    AddThread(s);
    return s;
}

void EndSync(SyncJob* s) {
    AcquireSRWLockExclusive(&s->lock);
    s->cancel = 1;
    ReleaseSRWLockExclusive(&s->lock);
    WakeAllConditionVariable(&s->more);
    Unref(s);
}

void PlanSync(SyncMsg& m, SyncMode mode) {
    for (SyncRow& r : m.rows) {
        r.act = SyncRow::Skip;
        if (r.state == SyncRow::Mismatch) continue;        // a file here and a folder there: not for a program to decide
        int from = mode == SyncMode::UpdateLeft || mode == SyncMode::MirrorLeft;       // the side that leads, unless both do
        SyncRow::Act copy = from ? SyncRow::ToLeft : SyncRow::ToRight;
        bool mirror = mode == SyncMode::MirrorLeft || mode == SyncMode::MirrorRight;
        bool only_here = r.state == (from ? SyncRow::RightOnly : SyncRow::LeftOnly), newer = r.state == (from ? SyncRow::RightNewer : SyncRow::LeftNewer);
        if (mode == SyncMode::Both) {
            if (r.state == SyncRow::LeftOnly || r.state == SyncRow::LeftNewer) r.act = SyncRow::ToRight;
            if (r.state == SyncRow::RightOnly || r.state == SyncRow::RightNewer) r.act = SyncRow::ToLeft;
        } else if (only_here || newer) r.act = copy;
        else if (mirror) r.act = r.state == SyncRow::LeftOnly || r.state == SyncRow::RightOnly ? SyncRow::Remove : copy;
    }
}

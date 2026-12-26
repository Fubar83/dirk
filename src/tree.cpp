#include "tree.h"
#include "copy.h"
#include <stdio.h>

using namespace haft;

// --------------------------------------------------------------------- cache
// Folders are found by a hash of their path. One that was moved or deleted takes everything below it along, since other
// folders may turn up under the same names.
struct Node {
    u64 key, token;             // token: of the latest reader; 0 once something has changed since
    int up, down, next;
    bool live;
    CachedList* list;
};
struct Cache {
    volatile LONG refs;
    volatile bool dead;
    SRWLOCK lock;
    Arr<Node> nodes;
    int* slots;                 // index into nodes plus one
    u32 cap;
    u64 tokens;
    ULONGLONG used;
    HANDLE dir, stop;
    u64 id;                     // of the folder: another one may turn up under its name
    u32 volume;
    wchar_t root[kMaxPath + 8];
};
struct Record { u64 size, time; u32 attr, tag; int len; };       // the name follows

constexpr LONG64 kMaxBytes = 192 << 20;
constexpr ULONGLONG kIdle = 10 * 60 * 1000;
static volatile LONG64 s_bytes;
static SRWLOCK s_lock = SRWLOCK_INIT;
static Cache* s_caches[3];

constexpr u64 kSeed = 0xcbf29ce484222325ull;
static u64 Hash(u64 h, const wchar_t* s, size_t n) { for (size_t i = 0; i < n; i++) h = (h ^ FoldCase(s[i])) * 0x100000001b3ull; return h; }

static void Drop(CachedList* l) {
    if (!l || InterlockedDecrement(&l->refs)) return;
    InterlockedAdd64(&s_bytes, -(LONG64)l->size);
    free(l);
}
void CloseCache(Cache* c) {
    if (!c || InterlockedDecrement(&c->refs)) return;
    for (Node& n : c->nodes) Drop(n.list);
    c->nodes.Free();
    free(c->slots);
    if (c->dir != INVALID_HANDLE_VALUE) CloseHandle(c->dir);
    if (c->stop) CloseHandle(c->stop);
    free(c);
}

static int* Slot(int* slots, u32 cap, const Arr<Node>& nodes, u64 key) {
    u32 i = u32(key ^ key >> 32) & (cap - 1);
    while (slots[i] && nodes[slots[i] - 1].key != key) i = (i + 1) & (cap - 1);
    return &slots[i];
}
static int Find(const Cache* c, u64 key) { return c->cap ? *Slot(c->slots, c->cap, c->nodes, key) - 1 : -1; }
static int Add(Cache* c, u64 key, u64 up_key) {
    int i = Find(c, key);
    if (i >= 0) return i;
    if ((u32)c->nodes.n * 2 >= c->cap) {
        u32 cap = c->cap ? c->cap * 2 : 1024;
        int* slots = (int*)calloc(cap, sizeof(int));
        if (!slots) abort();
        for (int k = 0; k < c->nodes.n; k++) *Slot(slots, cap, c->nodes, c->nodes[k].key) = k + 1;
        free(c->slots);
        c->slots = slots;
        c->cap = cap;
    }
    int up = Find(c, up_key);
    c->nodes.Push({key, 0, up, -1, up >= 0 ? c->nodes[up].down : -1});
    i = c->nodes.n - 1;
    if (up >= 0) c->nodes[up].down = i;
    *Slot(c->slots, c->cap, c->nodes, key) = i + 1;
    return i;
}
static void Stale(Node& n) { Drop(n.list); n.list = nullptr; n.token = 0; }
// Without recursion: trees can be deep.
static void Gone(Cache* c, int top) {
    for (int i = top;;) {
        Node& n = c->nodes[i];
        Stale(n);
        n.live = false;
        if (n.down >= 0) { i = n.down; continue; }
        while (i != top && c->nodes[i].next < 0) i = c->nodes[i].up;
        if (i == top) return;
        i = c->nodes[i].next;
    }
}

static void Changed(Cache* c, const FILE_NOTIFY_INFORMATION* f, u64 root) {
    int n = int(f->FileNameLength / sizeof(wchar_t)), cut = 0;
    bool is_short = false;      // the name may be one like PROGRA~1, which was never read
    for (int i = 0; i < n; i++) {
        if (f->FileName[i] == '\\') cut = i + 1;
        is_short |= f->FileName[i] == '~' && i + 1 < n && f->FileName[i + 1] >= '0' && f->FileName[i + 1] <= '9';
    }
    u64 dir = Hash(root, f->FileName, cut);
    int up = Find(c, dir), it = Find(c, Hash(Hash(dir, f->FileName + cut, n - cut), L"\\", 1));
    if (up >= 0) Stale(c->nodes[up]);
    else if (is_short) { for (Node& x : c->nodes) Stale(x); return; }
    if (it >= 0) {
        if (f->Action == FILE_ACTION_MODIFIED) Stale(c->nodes[it]); else Gone(c, it);
    } else if (up >= 0 && is_short && f->Action != FILE_ACTION_MODIFIED) for (int i = c->nodes[up].down; i >= 0; i = c->nodes[i].next) Gone(c, i);
}

static void Forget(Cache* c) {          // takes it off the list
    AcquireSRWLockExclusive(&s_lock);
    bool had = false;
    for (Cache*& x : s_caches) if (x == c) { x = nullptr; had = true; }
    ReleaseSRWLockExclusive(&s_lock);
    c->dead = true;
    SetEvent(c->stop);
    if (had) CloseCache(c);
}

constexpr DWORD kNotes = 256 << 10;
struct Watch { Cache* c; OVERLAPPED ov; void* buf; };
static bool Listen(Watch* w) {
    return ReadDirectoryChangesW(w->c->dir, w->buf, kNotes, TRUE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES |
                                 FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE, nullptr, &w->ov, nullptr);
}
static DWORD WINAPI WatchThread(void* ctx) {
    Watch* w = (Watch*)ctx;
    Cache* c = w->c;
    u64 root = Hash(kSeed, c->root, wcslen(c->root));
    HANDLE on[] = {c->stop, w->ov.hEvent};
    bool waiting = true;
    for (;;) {
        DWORD r = WaitForMultipleObjects(2, on, FALSE, 60000), got = 0;
        if (r == WAIT_TIMEOUT) { if (GetTickCount64() - c->used > kIdle) break; continue; }
        if (r != WAIT_OBJECT_0 + 1) break;
        waiting = false;
        if (!GetOverlappedResult(c->dir, &w->ov, &got, FALSE)) break;       // the folder itself is gone
        AcquireSRWLockExclusive(&c->lock);
        if (!got) for (Node& n : c->nodes) { Stale(n); n.live = false; }     // more has changed than fits
        for (const u8* p = (const u8*)w->buf; got;) {
            const FILE_NOTIFY_INFORMATION* f = (const FILE_NOTIFY_INFORMATION*)p;
            Changed(c, f, root);
            if (!f->NextEntryOffset) break;
            p += f->NextEntryOffset;
        }
        ReleaseSRWLockExclusive(&c->lock);
        if (!Listen(w)) break;
        waiting = true;
    }
    Forget(c);
    if (waiting) { DWORD got; CancelIoEx(c->dir, &w->ov); GetOverlappedResult(c->dir, &w->ov, &got, TRUE); }
    // Not when the last user is done: an open folder can't be renamed or ejected.
    AcquireSRWLockExclusive(&c->lock);
    CloseHandle(c->dir);
    c->dir = INVALID_HANDLE_VALUE;
    ReleaseSRWLockExclusive(&c->lock);
    CloseHandle(w->ov.hEvent);
    free(w->buf);
    free(w);
    CloseCache(c);
    return 0;
}

static bool Identify(HANDLE h, u64& id, u32& volume) {
    BY_HANDLE_FILE_INFORMATION i;
    if (h == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(h, &i)) return false;
    id = (u64)i.nFileIndexHigh << 32 | i.nFileIndexLow;
    volume = i.dwVolumeSerialNumber;
    return true;
}
// Windows goes on reporting about a folder after it was moved, but its path may lead elsewhere by now.
static void DropMoved(const wchar_t* root, size_t n) {
    for (int i = 0; i < 3; i++) {
        AcquireSRWLockShared(&s_lock);
        Cache* c = s_caches[i];
        if (c) InterlockedIncrement(&c->refs);
        ReleaseSRWLockShared(&s_lock);
        if (!c) continue;
        size_t cn = wcslen(c->root);
        if (cn <= n && !_wcsnicmp(c->root, root, cn)) {
            HANDLE h = CreateFileW(c->root, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            u64 id;
            u32 volume;
            if (!Identify(h, id, volume) || id != c->id || volume != c->volume) Forget(c);
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
        CloseCache(c);
    }
}

// For a folder inside one that is watched already, that one will do, unless a link leads there: Windows does not look
// through those. A folder that was reached by reading from the top has none above it.
Cache* OpenCache(const wchar_t* root) {
    size_t n = wcslen(root);
    u64 key = Hash(kSeed, root, n);
    wchar_t drive[] = {root[4], ':', '\\', 0};
    if (n < 7 || n >= kMaxPath || root[5] != ':' || GetDriveTypeW(drive) != DRIVE_FIXED || IsLoose(drive)) return nullptr;
    DWORD at = GetFileAttributesW(root);
    if (at == INVALID_FILE_ATTRIBUTES) return nullptr;
    DropMoved(root, n);
    auto known = [&]() -> Cache* {
        for (Cache* c : s_caches) {
            if (!c || c->dead) continue;
            size_t cn = wcslen(c->root);
            if (cn > n || _wcsnicmp(c->root, root, cn)) continue;
            AcquireSRWLockShared(&c->lock);
            int i = Find(c, key);
            bool in = cn == n || (i >= 0 && c->nodes[i].live && !(at & FILE_ATTRIBUTE_REPARSE_POINT));
            ReleaseSRWLockShared(&c->lock);
            if (!in) continue;
            InterlockedIncrement(&c->refs);
            c->used = GetTickCount64();
            return c;
        }
        return nullptr;
    };
    AcquireSRWLockShared(&s_lock);
    Cache* c = known();
    ReleaseSRWLockShared(&s_lock);
    if (c) return c;

    c = (Cache*)calloc(1, sizeof(Cache));
    Watch* w = (Watch*)calloc(1, sizeof(Watch));
    if (!c || !w) abort();
    c->refs = 1;
    wcscpy_s(c->root, root);
    c->used = GetTickCount64();
    c->stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    c->dir = CreateFileW(root, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    w->c = c;
    w->buf = malloc(kNotes);
    w->ov.hEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    // Listening starts before anything is read, so nothing is missed.
    bool ok = c->stop && Identify(c->dir, c->id, c->volume) && w->buf && w->ov.hEvent && Listen(w);
    HANDLE t = nullptr;
    if (ok) {
        c->refs = 2;
        t = CreateThread(nullptr, 0, WatchThread, w, 0, nullptr);
        if (!t) { DWORD got; CancelIoEx(c->dir, &w->ov); GetOverlappedResult(c->dir, &w->ov, &got, TRUE); c->refs = 1; }
    }
    if (!t) {
        if (w->ov.hEvent) CloseHandle(w->ov.hEvent);
        free(w->buf);
        free(w);
        CloseCache(c);
        return nullptr;
    }
    CloseHandle(t);
    AcquireSRWLockExclusive(&s_lock);
    int slot = 0;               // the one not used for longest makes room
    for (int i = 0; i < 3; i++) {
        if (!s_caches[i]) { slot = i; break; }
        if (s_caches[i]->used < s_caches[slot]->used) slot = i;
    }
    Cache* old = s_caches[slot];
    s_caches[slot] = c;
    InterlockedIncrement(&c->refs);
    ReleaseSRWLockExclusive(&s_lock);
    if (old) { old->dead = true; SetEvent(old->stop); CloseCache(old); }
    return c;
}

void KeepCaches(const wchar_t* const* paths, int n) {
    for (int i = 0; i < 3; i++) {
        AcquireSRWLockExclusive(&s_lock);
        Cache* c = s_caches[i];
        bool keep = !c;
        if (c) for (int k = 0; k < n && !keep; k++) {
            size_t cn = wcslen(c->root + 4) - 1;
            keep = !_wcsnicmp(c->root + 4, paths[k], cn) && (!paths[k][cn] || paths[k][cn] == '\\');
        }
        if (!keep) s_caches[i] = nullptr;
        ReleaseSRWLockExclusive(&s_lock);
        if (!keep) { c->dead = true; SetEvent(c->stop); CloseCache(c); }
    }
}

void LetGoCaches(const wchar_t* path) {
    size_t n = wcslen(path);
    for (int i = 0; i < 3; i++) {
        AcquireSRWLockExclusive(&s_lock);
        Cache* c = s_caches[i];
        bool in = c && wcslen(c->root) > n + 5 && !_wcsnicmp(c->root + 4, path, n) && c->root[4 + n] == '\\';     // a folder itself can be moved while it is watched
        if (in) s_caches[i] = nullptr;
        ReleaseSRWLockExclusive(&s_lock);
        if (!in) continue;
        c->dead = true;
        SetEvent(c->stop);
        for (int k = 0; k < 60 && c->refs > 1; k++) Sleep(5);       // its thread, or a search that is ending
        CloseCache(c);
    }
}

// ------------------------------------------------------------------- reading
bool OpenFolder(FolderReader& r, Cache* c, const wchar_t* dir) {
    r.cache = c;
    r.list = nullptr;
    r.at = 0;
    r.find = INVALID_HANDLE_VALUE;
    r.record.Clear();
    r.token = 0;
    r.first = true;
    r.ok = false;
    size_t n = wcslen(dir);
    if (c && !c->dead) {
        r.key = Hash(kSeed, dir, n);
        AcquireSRWLockShared(&c->lock);
        int i = Find(c, r.key);
        if (i >= 0 && c->nodes[i].list) { r.list = c->nodes[i].list; InterlockedIncrement(&r.list->refs); }
        ReleaseSRWLockShared(&c->lock);
        if (r.list) return r.ok = true;
        size_t up = n - 1;
        while (up && dir[up - 1] != '\\') up--;
        AcquireSRWLockExclusive(&c->lock);
        Node& node = c->nodes[Add(c, r.key, Hash(kSeed, dir, up))];
        node.live = true;
        node.token = r.token = ++c->tokens;
        ReleaseSRWLockExclusive(&c->lock);
    }
    wchar_t p[kMaxPath * 2 + 16];
    if (n + 2 > ARRAYSIZE(p)) return false;
    memcpy(p, dir, n * sizeof(wchar_t));
    p[n] = '*';
    p[n + 1] = 0;
    r.find = FindFirstFileExW(p, FindExInfoBasic, &r.ahead, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    return r.find != INVALID_HANDLE_VALUE;
}

bool NextItem(FolderReader& r, WIN32_FIND_DATAW& d) {
    if (r.list) {
        if (r.at >= r.list->size) return false;
        const u8* p = (const u8*)(r.list + 1) + r.at;
        Record x;
        memcpy(&x, p, sizeof x);
        d.dwFileAttributes = x.attr;
        d.dwReserved0 = x.tag;
        d.nFileSizeHigh = DWORD(x.size >> 32);
        d.nFileSizeLow = (DWORD)x.size;
        d.ftLastWriteTime = {(DWORD)x.time, DWORD(x.time >> 32)};
        memcpy(d.cFileName, p + sizeof x, x.len * sizeof(wchar_t));
        d.cFileName[x.len] = 0;
        r.at += int(sizeof x + x.len * sizeof(wchar_t));
        return true;
    }
    while (r.find != INVALID_HANDLE_VALUE) {
        if (r.first) { d = r.ahead; r.first = false; }
        else if (!FindNextFileW(r.find, &d)) { r.ok = GetLastError() == ERROR_NO_MORE_FILES; break; }
        const wchar_t* s = d.cFileName;
        if (s[0] == '.' && (!s[1] || (s[1] == '.' && !s[2]))) continue;
        if (r.token) {
            Record x{(u64)d.nFileSizeHigh << 32 | d.nFileSizeLow, (u64)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime, d.dwFileAttributes, d.dwReserved0, (int)wcslen(s)};
            memcpy(r.record.Grow(sizeof x), &x, sizeof x);
            memcpy(r.record.Grow(int(x.len * sizeof(wchar_t))), s, x.len * sizeof(wchar_t));
        }
        return true;
    }
    return false;
}

void CloseFolder(FolderReader& r) {
    if (r.find != INVALID_HANDLE_VALUE) FindClose(r.find);
    r.find = INVALID_HANDLE_VALUE;
    Drop(r.list);
    r.list = nullptr;
    if (!r.token || !r.ok || s_bytes > kMaxBytes) return;
    CachedList* l = (CachedList*)malloc(sizeof(CachedList) + r.record.n);
    if (!l) return;
    l->refs = 1;
    l->size = r.record.n;
    memcpy(l + 1, r.record.data, r.record.n);
    InterlockedAdd64(&s_bytes, l->size);
    Cache* c = r.cache;
    AcquireSRWLockExclusive(&c->lock);
    int i = Find(c, r.key);
    // Only if nothing has changed since the reading began.
    if (i >= 0 && c->nodes[i].token == r.token) { Drop(c->nodes[i].list); c->nodes[i].list = l; l = nullptr; }
    ReleaseSRWLockExclusive(&c->lock);
    Drop(l);
}

// --------------------------------------------------------------- disk space
struct SpaceDir { wchar_t* path; u32 node; };       // relative, ending in a backslash
struct SpaceJob {
    volatile LONG refs, cancel, started;
    SRWLOCK lock;
    CONDITION_VARIABLE more;
    Arr<SpaceDir> dirs;
    int pending;
    SpaceMsg* out;
    ULONGLONG posted;
    Cache* cache;
    wchar_t root[kMaxPath + 8];
};

static void Unref(SpaceJob* s) {
    if (InterlockedDecrement(&s->refs)) return;
    for (SpaceDir& d : s->dirs) free(d.path);
    s->dirs.Free();
    FreeMsg(s->out);
    CloseCache(s->cache);
    free(s);
}

static void AddUp(SpaceMsg& m) {
    // Whatever is in a folder comes after it.
    for (int i = m.nodes.n; --i > 0;) {
        SpaceNode &x = m.nodes[i], &up = m.nodes[x.up];
        up.size += x.size;
        up.files += x.dir ? x.files : 1;
    }
    m.order.Grow(m.nodes.n);
    for (int i = 0; i < m.nodes.n; i++) m.order[i] = i;
    for (SpaceNode& x : m.nodes) if (x.count > 1)
        Sort(m.order.data + x.first, (int)x.count, [&m](u32 a, u32 b) { return m.nodes[a].size != m.nodes[b].size ? m.nodes[a].size > m.nodes[b].size : a < b; });
}

static DWORD WINAPI SpaceThread(void* ctx);
static void AddThread(SpaceJob* s) {
    InterlockedIncrement(&s->refs);
    if (HANDLE t = CreateThread(nullptr, 0, SpaceThread, s, 0, nullptr)) CloseHandle(t);
    else Unref(s);
}
static DWORD WINAPI SpaceThread(void* ctx) {
    SpaceJob* s = (SpaceJob*)ctx;
    if (!InterlockedExchange(&s->started, 1)) {         // both may take a while on a sleeping disk
        s->cache = OpenCache(s->root);
        for (int i = ThreadsFor(s->root); --i > 0;) AddThread(s);
    }
    Arr<SpaceNode> found;
    Arr<wchar_t> names;
    FolderReader r{};
    size_t rn = wcslen(s->root);
    wchar_t path[kMaxPath * 2 + 16];
    memcpy(path, s->root, rn * sizeof(wchar_t));
    for (;;) {
        AcquireSRWLockExclusive(&s->lock);
        while (!s->cancel && s->pending && !s->dirs.n) SleepConditionVariableSRW(&s->more, &s->lock, INFINITE, 0);
        if (s->cancel || !s->pending) { ReleaseSRWLockExclusive(&s->lock); break; }
        SpaceDir dir = s->dirs[--s->dirs.n];
        ReleaseSRWLockExclusive(&s->lock);

        found.Clear();
        names.Clear();
        u64 bytes = 0;
        size_t pn = wcslen(dir.path);
        memcpy(path + rn, dir.path, (pn + 1) * sizeof(wchar_t));
        bool unread = !OpenFolder(r, s->cache, path);
        WIN32_FIND_DATAW d;
        while (!s->cancel && NextItem(r, d)) {
            size_t n = wcslen(d.cFileName);
            bool link = d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && IsReparseTagNameSurrogate(d.dwReserved0);
            constexpr DWORD away = 0x400000 /*RECALL_ON_DATA_ACCESS*/ | FILE_ATTRIBUTE_OFFLINE;
            SpaceNode x{};
            x.dir = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
            if (link || (!x.dir && d.dwFileAttributes & away)) continue;    // takes no space here
            if (pn + n + 2 >= kMaxPath) { unread = true; continue; }
            x.up = dir.node;
            x.name = (u32)names.n;
            x.len = (u16)n;
            if (!x.dir) bytes += x.size = (u64)d.nFileSizeHigh << 32 | d.nFileSizeLow;
            memcpy(names.Grow((int)n), d.cFileName, n * sizeof(wchar_t));
            found.Push(x);
        }
        unread |= !r.ok;
        CloseFolder(r);

        AcquireSRWLockExclusive(&s->lock);
        bool wake = false;
        if (!s->cancel) {
            SpaceMsg* m = s->out;
            u32 base = (u32)m->names.n, first = (u32)m->nodes.n;
            for (SpaceNode& x : found) x.name += base;
            memcpy(m->names.Grow(names.n), names.data, names.n * sizeof(wchar_t));
            memcpy(m->nodes.Grow(found.n), found.data, found.n * sizeof(SpaceNode));
            m->nodes[dir.node].first = first;
            m->nodes[dir.node].count = (u32)found.n;
            m->nodes[dir.node].unread = unread;
            m->unread += unread;
            m->failed |= unread && !dir.node && !found.n;
            m->bytes += bytes;
            for (int i = 0; i < found.n; i++) if (found[i].dir) {
                size_t n = found[i].len;
                wchar_t* p = (wchar_t*)malloc((pn + n + 2) * sizeof(wchar_t));
                if (!p) abort();
                memcpy(p, dir.path, pn * sizeof(wchar_t));
                memcpy(p + pn, m->names.data + found[i].name, n * sizeof(wchar_t));
                p[pn + n] = '\\';
                p[pn + n + 1] = 0;
                s->dirs.Push({p, first + (u32)i});
                s->pending++;
                wake = true;
            }
            if (!--s->pending) {        // nobody else has work any more
                AddUp(*m);
                m->done = wake = true;
                s->out = nullptr;
                PostMsg(m);
            } else if (GetTickCount64() - s->posted > 100) {
                s->posted = GetTickCount64();
                if (SpaceMsg* p = (SpaceMsg*)calloc(1, sizeof(SpaceMsg))) {
                    p->kind = MsgKind::Space;
                    p->id = m->id;
                    p->scanned = m->nodes.n;
                    p->bytes = m->bytes;
                    PostMsg(p);
                }
            }
        }
        ReleaseSRWLockExclusive(&s->lock);
        if (wake) WakeAllConditionVariable(&s->more);
        free(dir.path);
    }
    found.Free();
    names.Free();
    r.record.Free();
    Unref(s);
    return 0;
}

SpaceJob* StartSpace(u32 id, const wchar_t* path) {
    SpaceJob* s = (SpaceJob*)calloc(1, sizeof(SpaceJob));
    if (!s || !(s->out = (SpaceMsg*)calloc(1, sizeof(SpaceMsg)))) abort();
    s->out->kind = MsgKind::Space;
    s->out->id = id;
    SpaceNode top{};
    top.dir = true;
    s->out->nodes.Push(top);
    s->refs = 1;
    s->pending = 1;
    s->dirs.Push({_wcsdup(L""), 0});
    size_t n = wcslen(path);
    bool unc = path[0] == '\\' && path[1] == '\\';
    swprintf_s(s->root, L"%s%s%s", unc ? L"" : L"\\\\?\\", path, n && path[n - 1] == '\\' ? L"" : L"\\");
    AddThread(s);
    return s;
}

void EndSpace(SpaceJob* s) {
    s->cancel = 1;              // a thread that is about to wait for work may miss this wake-up, so it is sent with the lock held
    AcquireSRWLockExclusive(&s->lock);
    WakeAllConditionVariable(&s->more);
    ReleaseSRWLockExclusive(&s->lock);
    Unref(s);
}

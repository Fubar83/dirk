#include "archive.h"
#include <windows.h>
#include <stdio.h>

using namespace haft;

static bool Digit(wchar_t c) { return c >= '0' && c <= '9'; }

int Icmp(const wchar_t* a, const wchar_t* b) { return CompareStringOrdinal(a, -1, b, -1, TRUE) - CSTR_EQUAL; }
int Nicmp(const wchar_t* a, const wchar_t* b, size_t n) {
    int x = (int)wcsnlen(a, n), y = (int)wcsnlen(b, n);
    return x && y ? CompareStringOrdinal(a, x, b, y, TRUE) - CSTR_EQUAL : x - y;
}

bool LongPath(const wchar_t* p, wchar_t* out, size_t cap, bool slash) {
    bool done = !wcsncmp(p, L"\\\\?\\", 4), net = !done && p[0] == '\\' && p[1] == '\\';
    size_t n = wcslen(p);
    return _snwprintf_s(out, cap, _TRUNCATE, L"%s%s%s", done ? L"" : net ? L"\\\\?\\UNC" : L"\\\\?\\", net ? p + 1 : p, slash && (!n || p[n - 1] != '\\') ? L"\\" : L"") >= 0;
}
size_t TopLength(const wchar_t* p, size_t n) {
    bool deep = n > 6 && !wcsncmp(p, L"\\\\?\\", 4), net = deep ? n > 8 && !Nicmp(p + 4, L"UNC\\", 4) : n > 2 && p[0] == '\\' && p[1] == '\\';
    size_t at = deep ? net ? 8 : 4 : net ? 2 : 0;
    for (int parts = net ? 2 : 1; at < n && parts; at++) if (p[at] == '\\') parts--;
    return at;
}

// Where a letter goes depends on the language: an a with a ring comes after z in Swedish, and is an a in English. Windows
// knows, but asking it about every pair of names is slow. So it is asked once, about the letters of Latin alphabets. Letters
// with the same weight, such as e with and without an accent, only count as different if everything else is the same.
constexpr int kLatin = 0x250;
static u16 s_weight[kLatin];        // 64 for each of the characters in ASCII, with room for others between them
static wchar_t s_letter[kLatin];
static BOOL CALLBACK FindWeights(PINIT_ONCE, void*, void**) {
    auto compare = [](wchar_t a, wchar_t b) {
        return CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | LINGUISTIC_IGNOREDIACRITIC, &a, 1, &b, 1, nullptr, nullptr, 0) - CSTR_EQUAL;
    };
    struct Letter { wchar_t c; int after; } order[kLatin];
    int n = 0;
    for (wchar_t c = 0; c < kLatin; c++) {
        wchar_t low = FoldCase(c);
        s_letter[c] = low < kLatin ? low : c;
        s_weight[c] = c < 0x80 ? u16(low << 6) : u16(0x2000 + c - 0x80);
        if (c < 0x80 || !IsCharAlphaW(c)) continue;
        int lo = 0, hi = 26;        // how many of a to z come before it or are the same
        while (lo < hi) { int m = (lo + hi) / 2; if (compare(c, wchar_t('a' + m)) >= 0) lo = m + 1; else hi = m; }
        if (lo && !compare(c, wchar_t('a' + lo - 1))) { s_letter[c] = wchar_t('a' + lo - 1); s_weight[c] = u16(s_letter[c] << 6); continue; }
        int at = n++;
        while (at && (order[at - 1].after > lo || (order[at - 1].after == lo && compare(order[at - 1].c, c) > 0))) { order[at] = order[at - 1]; at--; }
        order[at] = {c, lo};
    }
    for (int i = 0, rank = 0; i < n; i++) {
        bool same = i && order[i].after == order[i - 1].after;
        if (same && !compare(order[i - 1].c, order[i].c)) s_letter[order[i].c] = s_letter[order[i - 1].c];
        else rank = same ? Min(rank + 1, 63) : 1;
        s_weight[order[i].c] = u16((('a' + order[i].after - 1) << 6) + rank);
    }
    return TRUE;
}
static void NeedWeights() {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, FindWeights, nullptr, nullptr);
}
static u32 Weight(wchar_t c) {
    if (c < 0x80) return u32(c >= 'A' && c <= 'Z' ? c + 32 : c) << 6;
    if (c >= kLatin) return 0x10000 + FoldCase(c);
    NeedWeights();
    return s_weight[c];
}
wchar_t SortLetter(wchar_t c) {
    if (c < 0x80 || c >= kLatin) return FoldCase(c);
    NeedWeights();
    return s_letter[c];
}

int NaturalCompare(Str a, Str b) {
    size_t i = 0, j = 0;
    int accent = 0;
    while (i < a.size() && j < b.size()) {
        if (Digit(a[i]) && Digit(b[j])) {
            while (i < a.size() && a[i] == '0') i++;
            while (j < b.size() && b[j] == '0') j++;
            size_t si = i, sj = j;
            while (i < a.size() && Digit(a[i])) i++;
            while (j < b.size() && Digit(b[j])) j++;
            if (i - si != j - sj) return i - si < j - sj ? -1 : 1;
            for (size_t k = 0; k < i - si; k++)
                if (a[si + k] != b[sj + k]) return a[si + k] < b[sj + k] ? -1 : 1;
            continue;
        }
        wchar_t p = a[i++], q = b[j++];
        if (p == q) continue;
        u32 x = Weight(p), y = Weight(q);
        if (x != y) return x < y ? -1 : 1;
        if (!accent) accent = (int)FoldCase(p) - (int)FoldCase(q);
    }
    if (i < a.size()) return 1;
    return j < b.size() ? -1 : accent;
}

// Junctions and symbolic links, but not other reparse points such as OneDrive folders.
static bool IsLink(const WIN32_FIND_DATAW& d) {
    return d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && IsReparseTagNameSurrogate(d.dwReserved0);
}

constexpr int kMaxFlat = 300000;

Entry MakeEntry(const WIN32_FIND_DATAW& d, int prefix, int len) {
    DWORD at = d.dwFileAttributes;
    Entry e{};
    e.len = u16(prefix + len);
    e.tail = (u16)prefix;
    e.dir = at & FILE_ATTRIBUTE_DIRECTORY;
    e.hidden = at & FILE_ATTRIBUTE_HIDDEN;
    e.special = e.dir && at & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_REPARSE_POINT);
    e.link = e.dir && IsLink(d);
    e.cloud = at & kAway;
    e.ext = e.len;
    if (!e.dir) for (int i = len - 1; i > 0; i--) if (d.cFileName[i] == '.') { e.ext = u16(prefix + i + 1); break; }
    e.size = (u64)d.nFileSizeHigh << 32 | d.nFileSizeLow;
    e.time = (u64)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime;
    return e;
}

// Lists one folder. root is as LongPath makes it, and prefix the path relative to that, empty or ending in a backslash.
// inside gets, per item, the rules that apply within it.
static bool ListInto(Listing* l, const wchar_t* root, Str prefix, IgnoreSet* set, const Rules* rules, Arr<const Rules*>& inside) {
    wchar_t pattern[kMaxPath * 2 + 8];
    if (_snwprintf_s(pattern, _TRUNCATE, L"%s%.*s*", root, (int)prefix.size(), prefix.data()) < 0) return false;
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileExW(pattern, FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return false;
    // prefix may point into l->names, which moves as it grows.
    wchar_t pre[kMaxPath];
    int pn = Min((int)prefix.size(), kMaxPath - 1);
    memcpy(pre, prefix.data(), pn * sizeof(wchar_t));
    int first = l->items.n;
    bool git = false, file = false;
    do {
        const wchar_t* s = d.cFileName;
        if (s[0] == '.' && (!s[1] || (s[1] == '.' && !s[2]))) continue;
        int sn = (int)wcslen(s);
        if (pn + sn >= kMaxPath) continue;
        git |= !wcscmp(s, L".git");
        file |= !(d.dwFileAttributes & kAway) && !wcscmp(s, L".gitignore");       // looking into a folder should not download anything
        Entry e = MakeEntry(d, pn, sn);
        e.name = (u32)l->names.n;
        memcpy(l->names.Grow(pn), pre, pn * sizeof(wchar_t));
        memcpy(l->names.Grow(sn), s, sn * sizeof(wchar_t));
        if (e.link) e.size = 1;     // marks "do not descend"; cleared below
        l->items.Push(e);
    } while (FindNextFileW(h, &d));
    FindClose(h);
    size_t dn = wcslen(pattern) - 1;            // without the star
    if (set) rules = EnterFolder(set, rules, {pattern, dn}, git, file);
    for (int i = first; i < l->items.n; i++) {
        Entry& e = l->items[i];
        const Rules* r = rules;
        Str name = l->Name(e).substr(e.tail);
        if (r && dn + name.size() < ARRAYSIZE(pattern)) {
            memcpy(pattern + dn, name.data(), name.size() * sizeof(wchar_t));
            Ignore ig = Ignored(r, {pattern, dn + name.size()}, dn, e.dir && !e.link);
            e.ignored = ig == Ignore::Yes;
            if (e.dir && ig != Ignore::No) r = EnterIgnored(set, r);
        }
        if (l->flat) inside.Push(r);
    }
    return true;
}

static void CALLBACK LoadWork(PTP_CALLBACK_INSTANCE inst, void* ctx) {
    CallbackMayRunLong(inst);
    Listing* l = (Listing*)ctx;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    if (IsBin(l->path)) {
        ListBin(l);
        QueryPerformanceCounter(&t1);
        l->ms = float(t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart;
        PostMsg(l);
        return;
    }
    if (IsNet(l->path)) { ListNet(l, [](Listing* l) { PostMsg(l); }); return; }
    if ((l->error = Reconnect(l->path)) != 0) { PostMsg(l); return; }
    int arc = l->at = ArchiveAt(l->path);
    // Watch before reading, so nothing that changes in between is missed.
    if (l->tab && !IsLoose(l->path)) {
        wchar_t dir[kMaxPath + 8];      // for an archive: the folder it is in
        LongPath(l->path, dir, ARRAYSIZE(dir));
        if (arc) { dir[wcslen(dir) - wcslen(l->path + arc)] = 0; if (wchar_t* slash = wcsrchr(dir, L'\\')) slash[1] = 0; }
        HANDLE w = FindFirstChangeNotificationW(dir, l->flat && !arc, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                                                FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_ATTRIBUTES);
        l->watch = w == INVALID_HANDLE_VALUE ? nullptr : w;
    }
    if (arc) {
        ListArchive(l);
        QueryPerformanceCounter(&t1);
        l->ms = float(t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart;
        PostMsg(l);
        return;
    }
    IgnoreSet* set = HasGit() ? NewIgnores() : nullptr;
    Arr<const Rules*> inside;
    wchar_t top[kMaxPath + 8];
    LongPath(l->path, top, ARRAYSIZE(top), true);
    if (!ListInto(l, top, {}, set, set ? RulesAbove(set, top) : nullptr, inside)) {
        l->error = GetLastError();
        if (l->error == ERROR_FILE_NOT_FOUND) l->error = 0;     // empty drive root
        else l->file = WhyNet(l->error) == NetWhy::None && !(FileAttr(l->path) & FILE_ATTRIBUTE_DIRECTORY);         // which it says about a path to nothing as well
    }
    // The growing item list doubles as the breadth-first queue.
    if (l->flat) for (int i = 0; i < l->items.n; i++) {
        if (l->items.n > kMaxFlat) { l->truncated = true; break; }
        Entry e = l->items[i];
        if (!e.dir || e.size || (e.ignored && l->skip_ignored)) continue;
        wchar_t pre[kMaxPath + 1];
        memcpy(pre, l->Name(e).data(), e.len * sizeof(wchar_t));
        pre[e.len] = '\\';
        ListInto(l, top, {pre, (size_t)e.len + 1}, set, inside[i], inside);
    }
    inside.Free();
    FreeIgnores(set);
    for (Entry& e : l->items) if (e.dir) e.size = 0;
    QueryPerformanceCounter(&t1);
    l->ms = float(t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart;
    PostMsg(l);
}

void LoadListing(u32 tab, u32 gen, const wchar_t* path, bool flat, bool skip_ignored) {
    Listing* l = (Listing*)calloc(1, sizeof(Listing));
    if (!l) return;
    l->kind = MsgKind::Listing;
    l->tab = tab;
    l->gen = gen;
    l->flat = flat;
    l->skip_ignored = skip_ignored;
    wcscpy_s(l->path, path);
    if (!TrySubmitThreadpoolCallback(LoadWork, l, nullptr)) FreeMsg(l);
}

void PostMsg(Msg* m) { if (!Post(m)) FreeMsg(m); }

void FreeMsg(Msg* m) {
    if (!m) return;
    if (m->kind == MsgKind::Listing) {
        Listing* l = (Listing*)m;
        l->items.Free();
        l->names.Free();
        l->real.Free();
        l->locked.Free();
        if (l->watch) FindCloseChangeNotification(l->watch);
    }
    if (m->kind == MsgKind::Search) { ((SearchMsg*)m)->items.Free(); ((SearchMsg*)m)->names.Free(); }
    if (m->kind == MsgKind::Sync) { ((SyncMsg*)m)->rows.Free(); ((SyncMsg*)m)->names.Free(); }
    if (m->kind == MsgKind::Space) { ((SpaceMsg*)m)->nodes.Free(); ((SpaceMsg*)m)->names.Free(); ((SpaceMsg*)m)->order.Free(); }
    if (m->kind == MsgKind::Git) ((GitMsg*)m)->items.Free();
    if (m->kind == MsgKind::Image) free(((ImageMsg*)m)->px);
    if (m->kind == MsgKind::Preview) { ((PreviewMsg*)m)->text.Free(); ((PreviewMsg*)m)->lines.Free(); }
    if (m->kind == MsgKind::Done) { FreeUndo(((DoneMsg*)m)->back); FreeUndo(((DoneMsg*)m)->rest); }
    free(m);
}

void BuildView(Listing& l, const Query& q, bool hidden, bool ignored, SortColumn col, bool asc, Arr<int>& view) {
    bool all = q.Empty();
    // Nothing fits: settle for names that contain the letters in order, such as "rdm" for readme.
    for (int fuzzy = 0; fuzzy < 2; fuzzy++) {
        view.Clear();
        view.Reserve(l.items.n);
        l.ignored = 0;
        for (int i = 0; i < l.items.n; i++) {
            Entry& e = l.items[i];
            if ((e.hidden && !hidden) || (l.flat && !l.search && !l.bin && e.dir)) continue;
            if (e.ignored && !ignored) { l.ignored++; continue; }
            e.rank = 0;
            if (!all) {
                Str n = l.Name(e);
                size_t at = e.tail;
                int rank = MatchItem(q, e, n, at, at ? MatchFolder(q, n.substr(0, at - 1)) : 0, fuzzy);
                if (rank < 0) continue;
                e.rank = (u8)rank;
            }
            view.Push(i);
        }
        if (view.n || all || l.flat || !q.words) break;
    }
    // Most comparisons are settled by one number: rank, then folders first, then the first letters of the name.
    // Digits compare by value, so the letters stop at the first one, which sorts below every letter.
    struct Key { u64 k; int i; };
    Arr<Key> keys;
    keys.Reserve(view.n);
    for (int i : view) {
        const Entry& e = l.items[i];
        u64 k = 0;
        if (col == SortName) {
            Str n = l.Name(e).substr(e.tail);
            bool more = true;
            for (size_t j = 0; j < 3; j++) {
                u32 w = more && j < n.size() ? Weight(n[j]) : 0;
                if (w && Digit(n[j])) { w = Weight('0'); more = false; }
                if (w > 0xffff) { w = 0x2200 + (w & 0xffff) / 2; more = false; }        // shares its number with another
                k = k << 16 | w;
            }
            if (!asc) k = ~k & 0xffffffffffff;
            k |= (u64)e.rank << 56;
        }
        if (!e.dir) k |= 1ull << 48;            // folders first, whatever the direction
        if (l.dupes) k = e.group;
        keys.Push({k, i});
    }
    Sort(keys.data, keys.n, [&](const Key& ka, const Key& kb) {
        if (ka.k != kb.k) return ka.k < kb.k;
        int ia = ka.i, ib = kb.i;
        const Entry &a = l.items[ia], &b = l.items[ib];
        int c = 0;
        if (col == SortDate) c = a.time < b.time ? -1 : a.time > b.time;
        if (col == SortSize) c = a.size < b.size ? -1 : a.size > b.size;
        if (col == SortType) c = NaturalCompare(l.Ext(a), l.Ext(b));
        if (!c && l.flat) c = NaturalCompare(l.Name(a).substr(a.tail), l.Name(b).substr(b.tail));
        if (!c) c = NaturalCompare(l.Name(a), l.Name(b));
        if (!c) c = ia < ib ? -1 : ia > ib;
        return asc ? c < 0 : c > 0;
    });
    for (int i = 0; i < view.n; i++) view[i] = keys[i].i;
    keys.Free();
}

Str FormatSize(u64 b, wchar_t (&buf)[32]) {
    static const wchar_t* unit[] = {L"B", L"KB", L"MB", L"GB", L"TB", L"PB"};
    int u = 0;
    double v = (double)b;
    while (v >= 1000 && u < 5) { v /= 1024; u++; }
    int n = swprintf_s(buf, u && v < 10 ? L"%.1f %s" : L"%.0f %s", v, unit[u]);
    return {buf, (size_t)n};
}

// Whole minutes go through Windows' own conversion, and the rest stays as it is.
static u64 Convert(u64 t, bool local) {
    constexpr u64 minute = 600000000;
    u64 rest = t % minute;
    FILETIME f{(DWORD)(t - rest), DWORD((t - rest) >> 32)};
    SYSTEMTIME a, b;
    if (!FileTimeToSystemTime(&f, &a) || !(local ? SystemTimeToTzSpecificLocalTimeEx(nullptr, &a, &b) : TzSpecificLocalTimeToSystemTimeEx(nullptr, &a, &b)) || !SystemTimeToFileTime(&b, &f)) return t;
    return ((u64)f.dwHighDateTime << 32 | f.dwLowDateTime) + rest;
}
u64 ToLocal(u64 utc) { return Convert(utc, true); }
u64 ToUtc(u64 local) { return Convert(local, false); }
u64 LocalShift(u64 t) {
    constexpr int span = 43;            // ten days. If it is the same on the first and the last one, so it is between
    static struct { u64 key, shift; bool split; } seen[256];
    auto& s = seen[t >> span & 255];
    if (s.key != (t >> span) + 1) {
        u64 a = t >> span << span, b = a + (1ull << span) - 1;
        s = {(t >> span) + 1, ToLocal(a) - a, false};
        s.split = ToLocal(b) - b != s.shift;
    }
    return s.split ? ToLocal(t) - t : s.shift;
}

Str FormatTime(u64 t, wchar_t (&buf)[32]) {
    if (!t) return {};
    t += LocalShift(t);
    FILETIME local{(DWORD)t, (DWORD)(t >> 32)};
    SYSTEMTIME s{};
    FileTimeToSystemTime(&local, &s);
    int n = swprintf_s(buf, L"%04d-%02d-%02d  %02d:%02d", s.wYear, s.wMonth, s.wDay, s.wHour, s.wMinute);
    return {buf, (size_t)n};
}

Str FormatCount(u64 v, wchar_t (&buf)[32]) {
    wchar_t* p = buf + 31;
    int k = 0;
    do {
        if (k && k % 3 == 0) *--p = ',';
        *--p = wchar_t('0' + v % 10);
        v /= 10;
        k++;
    } while (v);
    return {p, (size_t)(buf + 31 - p)};
}

// -------------------------------------------------------------- folder sizes
// Directory entries already carry file sizes, so no file is opened. Every subfolder is a separate piece of work on
// a shared stack: threads stay busy however lopsided the tree is, and going depth first keeps the stack short.
// A folder is finished once everything below it is; its total is remembered and added to its parent.
// Links are not followed. Sizes are logical, so hard links count each time and compression is ignored.
struct SizeBatch { volatile LONG refs, cancel, left; u32 tab, gen, id; LARGE_INTEGER start; };
struct SizeDir {
    SizeDir *up, *top;
    SizeBatch* batch;
    wchar_t* path;
    u64 hash, time, own;                    // modified: as listed by the parent, and by the folder itself
    volatile LONG64 bytes, live;            // live: running total, only used in the top folder
    volatile LONG pending, partial, shown;
    int index;
};

static Arr<SizeDir*> s_dirs;
static SRWLOCK s_dirs_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_dirs_more = CONDITION_VARIABLE_INIT;

// Totals by path hash. An entry only counts while the folder's modification time is unchanged. NTFS updates the time
// in the parent's listing late, often because the scan itself opened the folder, so both versions are accepted.
struct Total { u64 key, time, own, size; bool partial; };
static Total* s_totals;
static u32 s_totals_cap, s_totals_n;
static SRWLOCK s_totals_lock = SRWLOCK_INIT;

// FNV-1a, so that hashing a folder and then "\name" gives the same as hashing the whole path.
static u64 HashPath(u64 h, Str s) {
    for (wchar_t c : s) h = (h ^ FoldCase(c)) * 0x100000001b3ull;
    return h;
}
static u64 HashChild(u64 dir, Str name) { return HashPath(HashPath(dir, L"\\"), name); }
static u64 HashRoot(const Listing& l) {
    Str p = l.path;
    while (p.size() && p[p.size() - 1] == '\\') p = p.substr(0, p.size() - 1);
    return HashPath(0xcbf29ce484222325ull, p);
}

static Total* Slot(Total* t, u32 cap, u64 key) {
    u32 i = u32(key ^ key >> 32) & (cap - 1);
    while (t[i].key && t[i].key != key) i = (i + 1) & (cap - 1);
    return &t[i];
}

static void Remember(const SizeDir& d) {
    AcquireSRWLockExclusive(&s_totals_lock);
    if (s_totals_n * 4 >= s_totals_cap * 3) {
        u32 cap = s_totals_cap ? s_totals_cap * 2 : 1024;
        Total* t = (Total*)calloc(cap, sizeof(Total));
        if (!t) abort();
        for (u32 i = 0; i < s_totals_cap; i++) if (s_totals[i].key) *Slot(t, cap, s_totals[i].key) = s_totals[i];
        free(s_totals);
        s_totals = t;
        s_totals_cap = cap;
    }
    Total* t = Slot(s_totals, s_totals_cap, d.hash);
    if (!t->key) s_totals_n++;
    *t = {d.hash, d.time, d.own, (u64)d.bytes, d.partial != 0};
    ReleaseSRWLockExclusive(&s_totals_lock);
}

void FillSizes(Listing& l, bool running) {
    if (!s_totals && !running) {
        for (Entry& e : l.items) if (e.sized == Entry::Sizing) { e.size = 0; e.sized = Entry::NoSize; }
        return;
    }
    u64 root = HashRoot(l);
    AcquireSRWLockShared(&s_totals_lock);
    for (Entry& e : l.items) {
        if (!e.dir || e.link || e.sized >= Entry::Sized) continue;
        Total* t = s_totals_cap ? Slot(s_totals, s_totals_cap, HashChild(root, l.Name(e))) : nullptr;
        if (t && t->key && (t->time == e.time || t->own == e.time)) { e.size = t->size; e.sized = t->partial ? Entry::Partial : Entry::Sized; }
        else { e.size = 0; e.sized = running ? Entry::Sizing : Entry::NoSize; }
    }
    ReleaseSRWLockShared(&s_totals_lock);
}

static void Unref(SizeBatch* b) { if (!InterlockedDecrement(&b->refs)) free(b); }
void EndSizes(SizeBatch* b) { InterlockedExchange(&b->cancel, 1); Unref(b); }

static wchar_t* Join(const wchar_t* dir, const wchar_t* name, size_t n) {
    size_t d = wcslen(dir);
    wchar_t* p = (wchar_t*)malloc((d + n + 2) * sizeof(wchar_t));
    if (!p) abort();
    memcpy(p, dir, d * sizeof(wchar_t));
    if (d && p[d - 1] != '\\') p[d++] = '\\';
    memcpy(p + d, name, n * sizeof(wchar_t));
    p[d + n] = 0;
    return p;
}

static SizeDir* NewDir(SizeBatch* b, SizeDir* up, const wchar_t* parent, u64 parent_hash, Str name, u64 time) {
    SizeDir* d = (SizeDir*)calloc(1, sizeof(SizeDir));
    if (!d) abort();
    d->up = up;
    d->top = up ? up->top : d;
    d->batch = b;
    d->path = Join(parent, name.data(), name.size());
    d->hash = HashChild(parent_hash, name);
    d->time = time;
    d->pending = 1;
    d->shown = (LONG)GetTickCount();
    return d;
}

static void PushDirs(const Arr<SizeDir*>& d) {
    AcquireSRWLockExclusive(&s_dirs_lock);
    memcpy(s_dirs.Grow(d.n), d.data, d.n * sizeof(SizeDir*));
    ReleaseSRWLockExclusive(&s_dirs_lock);
    if (d.n > 1) WakeAllConditionVariable(&s_dirs_more); else WakeConditionVariable(&s_dirs_more);
}

static void Report(SizeDir* top, bool done, bool last) {
    SizeBatch* b = top->batch;
    SizeMsg* m = b->cancel ? nullptr : (SizeMsg*)calloc(1, sizeof(SizeMsg));
    if (!m) return;
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    m->kind = MsgKind::Size;
    m->tab = b->tab;
    m->gen = b->gen;
    m->id = b->id;
    m->index = top->index;
    m->size = (u64)top->live;
    m->partial = top->partial;
    m->done = done;
    m->last = last;
    m->ms = float(now.QuadPart - b->start.QuadPart) * 1000 / f.QuadPart;
    PostMsg(m);
}

// One piece of d is done. Finishes d and then its parents, as far up as nothing else is pending.
static void Finish(SizeDir* d) {
    while (d && !InterlockedDecrement(&d->pending)) {
        SizeBatch* b = d->batch;
        SizeDir* up = d->up;
        if (!b->cancel) Remember(*d);       // a cancelled scan has holes
        if (up) {
            InterlockedAdd64(&up->bytes, d->bytes);
            if (d->partial) up->partial = 1;
        } else {
            Report(d, true, !InterlockedDecrement(&b->left));
            Unref(b);
        }
        free(d);
        d = up;
    }
}

static DWORD WINAPI SizeThread(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    Arr<SizeDir*> found;
    for (;;) {
        AcquireSRWLockExclusive(&s_dirs_lock);
        while (!s_dirs.n) SleepConditionVariableSRW(&s_dirs_more, &s_dirs_lock, INFINITE, 0);
        SizeDir* d = s_dirs[--s_dirs.n];
        ReleaseSRWLockExclusive(&s_dirs_lock);

        found.Clear();
        if (!d->batch->cancel) {
            wchar_t* pattern = Join(d->path, L"*", 1);
            WIN32_FIND_DATAW f;
            HANDLE h = FindFirstFileExW(pattern, FindExInfoBasic, &f, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            free(pattern);
            LONG64 sum = 0;
            if (h == INVALID_HANDLE_VALUE) d->partial = 1;
            else {
                do {
                    const wchar_t* s = f.cFileName;
                    if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) { sum += (LONG64)((u64)f.nFileSizeHigh << 32 | f.nFileSizeLow); continue; }
                    u64 time = (u64)f.ftLastWriteTime.dwHighDateTime << 32 | f.ftLastWriteTime.dwLowDateTime;
                    if (s[0] == '.' && !s[1]) d->own = time;
                    if (IsLink(f) || (s[0] == '.' && (!s[1] || (s[1] == '.' && !s[2])))) continue;
                    found.Push(NewDir(d->batch, d, d->path, d->hash, s, time));
                } while (FindNextFileW(h, &f));
                FindClose(h);
            }
            InterlockedAdd64(&d->bytes, sum);
            SizeDir* top = d->top;
            InterlockedAdd64(&top->live, sum);
            // Big folders show a running total a few times a second.
            LONG tick = (LONG)GetTickCount(), was = top->shown;
            if (tick - was > 250 && InterlockedCompareExchange(&top->shown, tick, was) == was) Report(top, false, false);
        }
        free(d->path);
        if (found.n) { InterlockedAdd(&d->pending, found.n); PushDirs(found); }
        Finish(d);
    }
}

SizeBatch* StartSizes(const Listing& l, const Arr<int>& items, u32 id) {
    static bool started;
    if (!started) {
        started = true;
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        for (int i = 0; i < Clamp((int)si.dwNumberOfProcessors, 2, 8); i++)
            if (HANDLE t = CreateThread(nullptr, 0, SizeThread, nullptr, 0, nullptr)) CloseHandle(t);
    }
    SizeBatch* b = (SizeBatch*)calloc(1, sizeof(SizeBatch));
    if (!b) abort();
    b->refs = items.n + 1;
    b->left = items.n;
    b->tab = l.tab;
    b->gen = l.gen;
    b->id = id;
    QueryPerformanceCounter(&b->start);
    wchar_t root[kMaxPath + 8];
    LongPath(l.path, root, ARRAYSIZE(root));
    u64 hash = HashRoot(l);
    Arr<SizeDir*> dirs;
    for (int i = items.n - 1; i >= 0; i--) {        // the stack pops from the end, so the first folder goes last
        const Entry& e = l.items[items[i]];
        SizeDir* d = NewDir(b, nullptr, root, hash, l.Name(e), e.time);
        d->index = items[i];
        dirs.Push(d);
    }
    PushDirs(dirs);
    dirs.Free();
    return b;
}

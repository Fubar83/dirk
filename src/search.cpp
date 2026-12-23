// The filter's query language, and searching a whole folder tree with it.
#include "copy.h"
#include "tree.h"
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>

using namespace haft;

// ------------------------------------------------------------------- queries
static const struct { const wchar_t* name; const wchar_t* exts; } kKinds[] = {
    {L"image", L"|jpg|jpeg|png|gif|bmp|webp|tif|tiff|heic|avif|svg|ico|psd|raw|cr2|nef|arw|dng|"},
    {L"video", L"|mp4|mkv|mov|avi|wmv|webm|m4v|mpg|mpeg|flv|ts|"},
    {L"audio", L"|mp3|wav|flac|m4a|aac|ogg|opus|wma|aiff|mid|"},
    {L"document", L"|pdf|doc|docx|xls|xlsx|ppt|pptx|odt|ods|odp|rtf|txt|md|csv|epub|"},
    {L"code", L"|c|cc|cpp|cxx|h|hpp|cs|java|js|jsx|ts|tsx|mjs|py|rb|go|rs|swift|kt|php|lua|sh|ps1|bat|cmd|sql|html|css|scss|json|xml|yaml|yml|toml|ini|hlsl|glsl|cmake|vue|"},
    {L"archive", L"|zip|7z|rar|tar|gz|bz2|xz|zst|iso|cab|"},
    {L"program", L"|exe|msi|msix|appx|dll|sys|"},
};
constexpr int kKindCount = ARRAYSIZE(kKinds);
constexpr u32 kFolder = 1u << kKindCount, kFile = kFolder << 1, kChanged = kFile << 1;

static u32 KindOf(const Entry& e, Str name) {
    u32 git = e.git ? kChanged : 0;
    if (e.dir) return kFolder | git;
    u32 m = kFile | git;
    size_t dot = name.rfind(L'.');
    if (dot == Str::npos || name.size() - dot > 8) return m;
    wchar_t x[12] = L"|";
    int n = 1;
    for (wchar_t c : name.substr(dot + 1)) x[n++] = FoldCase(c);
    x[n++] = '|';
    x[n] = 0;
    for (int i = 0; i < kKindCount; i++) if (wcsstr(kKinds[i].exts, x)) m |= 1u << i;
    return m;
}

bool WantsGit(const Query& q) { return (q.kinds | q.not_kinds) & kChanged; }

bool Wild(Str p, Str s) {
    // Remembers only the last star, so it cannot blow up on patterns with many of them.
    size_t i = 0, j = 0, star = Str::npos, mark = 0;
    while (j < s.size()) {
        if (i < p.size() && p[i] == '*') { star = i++; mark = j; }
        else if (i < p.size() && (p[i] == '?' || FoldCase(p[i]) == FoldCase(s[j]))) i++, j++;
        else if (star != Str::npos) { i = star + 1; j = ++mark; }
        else return false;
    }
    while (i < p.size() && p[i] == '*') i++;
    return i == p.size();
}

// Folder by folder: * stays within one, ** stands for any number of them, and the pattern may start at any folder.
bool WildPath(Str p, Str s) {
    auto part = [](Str x, size_t i) { size_t e = i; while (e < x.size() && x[e] != '\\') e++; return x.substr(i, e - i); };
    auto skip = [](Str x, size_t i) { while (i < x.size() && x[i] == '\\') i++; return i; };
    size_t first = skip(p, 0), i = first, j = 0, star = first, mark = 0;
    while (j < s.size()) {
        if (i < p.size()) {
            Str a = part(p, i), b = part(s, j);
            size_t next = skip(p, i + a.size());
            if (a == L"**") {
                if (next == p.size()) return true;
                i = star = next;
                mark = j;
                continue;
            }
            if (Wild(a, b)) { i = next; j += b.size() + 1; continue; }
        }
        // Like Wild, it is enough to go back to the last **, or to the start of the pattern.
        mark += part(s, mark).size() + 1;
        j = mark;
        i = star;
    }
    return i == p.size() && i > first;
}

// term is already folded.
static size_t Find(Str text, Str term, size_t from = 0) {
    for (size_t i = from; i + term.size() <= text.size(); i++) {
        size_t k = 0;
        while (k < term.size() && FoldCase(text[i + k]) == term[k]) k++;
        if (k == term.size()) return i;
    }
    return Str::npos;
}

static bool Letter(wchar_t c) { return c > 127 || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool Number(wchar_t c) { return c >= '0' && c <= '9'; }
static bool WordStart(Str s, size_t i) {
    if (!i) return true;
    wchar_t a = s[i - 1], b = s[i];
    if (Letter(a) && Letter(b)) return FoldCase(a) == a && FoldCase(b) != b;     // camelCase
    return !(Number(a) && Number(b));
}

static bool IsPrefix(Str part, const wchar_t* whole) { return part.size() >= 2 && !_wcsnicmp(part.data(), whole, part.size()) && part.size() <= wcslen(whole); }

static void AddOperator(Query& q, Str t, bool exclude) {
    if (t[0] == ':') {
        t = t.substr(1);
        u32 kind = 0;
        for (int i = 0; i < kKindCount; i++) if (IsPrefix(t, kKinds[i].name)) { kind = 1u << i; break; }
        if (!kind && IsPrefix(t, L"folder")) kind = kFolder;
        if (!kind && IsPrefix(t, L"file")) kind = kFile;
        if (!kind && IsPrefix(t, L"changed") && HasGit()) kind = kChanged;
        if (kind) { (exclude ? q.not_kinds : q.kinds) |= kind; return; }
        int days = IsPrefix(t, L"today") ? 0 : IsPrefix(t, L"week") ? 7 : IsPrefix(t, L"month") ? 31 : IsPrefix(t, L"year") ? 365 : -1;
        if (days < 0 || exclude) return;
        SYSTEMTIME now;
        FILETIME local, utc;
        GetLocalTime(&now);
        now.wHour = now.wMinute = now.wSecond = now.wMilliseconds = 0;
        SystemTimeToFileTime(&now, &local);
        LocalFileTimeToFileTime(&local, &utc);
        q.since = Max(q.since, ((u64)utc.dwHighDateTime << 32 | utc.dwLowDateTime) - days * 864000000000ull);
        return;
    }
    double v = 0, scale = 0;
    size_t i = 1;
    for (; i < t.size(); i++) {
        if (Number(t[i])) { v = v * 10 + (t[i] - '0'); if (scale) scale *= 10; }
        else if ((t[i] == '.' || t[i] == ',') && !scale) scale = 1;
        else break;
    }
    if (i == 1) return;
    if (scale) v /= scale;
    wchar_t unit = i < t.size() ? FoldCase(t[i]) : 'm';         // a bare number means MB
    int shift = unit == 'b' ? 0 : unit == 'k' ? 10 : unit == 'g' ? 30 : unit == 't' ? 40 : 20;
    u64 bytes = (u64)Min(v * (double)(1ull << shift), 9e18);
    // Negated, the limit itself is included: !>1k is 1 KB or less.
    if (t[0] == '>') { if (exclude) q.max_size = Min(q.max_size, bytes); else q.min_size = Max(q.min_size, bytes + 1); }
    else if (exclude) q.min_size = Max(q.min_size, bytes);
    else q.max_size = Min(q.max_size, bytes ? bytes - 1 : 0);
}

Query ParseQuery(Str s) {
    Query q{};
    q.max_size = ~0ull;
    int group = 0, used = 0;
    for (size_t i = 0; i < s.size();) {
        if (s[i] == ' ') { i++; continue; }
        bool exclude = s[i] == '!';
        if (exclude) i++;
        if (i < s.size() && (s[i] == ':' || s[i] == '>' || s[i] == '<')) {
            size_t end = i;
            while (end < s.size() && s[end] != ' ') end++;
            AddOperator(q, s.substr(i, end - i), exclude);
            i = end;
            continue;
        }
        bool exact = i < s.size() && s[i] == '=';
        if (exact) i++;
        // One word, or several alternatives separated by |. Quotes keep spaces and special characters.
        bool any = false;
        while (i < s.size() && s[i] != ' ') {
            Query::Term t{};
            t.at = (u16)used;
            t.group = (u8)group;
            t.exclude = exclude;
            bool quoted = false;
            for (; i < s.size() && (quoted || (s[i] != ' ' && s[i] != '|')); i++) {
                if (s[i] == '"') { quoted = !quoted; continue; }
                if (used == ARRAYSIZE(q.text)) break;
                wchar_t c = s[i] == '/' ? L'\\' : FoldCase(s[i]);
                t.wild |= !quoted && (c == '*' || c == '?');
                t.path |= c == '\\';
                q.text[used++] = c;
            }
            t.len = u16(used - t.at);
            // A slash at the end asks for folders with that name.
            while (t.len > 1 && q.text[t.at + t.len - 1] == '\\') { t.len--; t.dir = true; }
            if (t.dir) t.path = q.Text(t).find(L'\\') != Str::npos;
            t.exact = (exact || t.dir) && !t.wild;         // a wildcard always covers the whole name
            if (t.len && q.n < ARRAYSIZE(q.terms) && group < 32) { q.terms[q.n++] = t; any = true; }
            if (i < s.size() && s[i] == '|') i++;
            else if (used == ARRAYSIZE(q.text)) i = s.size();
        }
        if (any && !exclude) { q.words |= 1u << group; group++; }
    }
    return q;
}

u32 MatchFolder(const Query& q, Str folder) {
    u32 m = 0;
    for (int i = 0; i < q.n; i++) {
        const Query::Term& t = q.terms[i];
        if (!t.exclude && !t.wild && !t.path && !t.exact && !(m >> t.group & 1) && Find(folder, q.Text(t)) != Str::npos) m |= 1u << t.group;
    }
    return m;
}

// How well one term fits: 0 the whole name, 1 its start, 2 the start of a word, 3 anywhere, 4 not at all.
static int Fit(const Query& q, const Query::Term& t, Str full, Str name, bool dir) {
    if (t.dir && !dir) return 4;
    Str x = q.Text(t), in = t.path ? full : name;
    if (t.wild) return (t.path ? WildPath(x, in) : Wild(x, in)) ? 1 : 4;
    if (t.exact) {              // with a path, the folders above it may be left out
        if (in.size() < x.size()) return 4;
        size_t at = in.size() - x.size();
        return (!at || (t.path && in[at - 1] == '\\')) && Find(in, x, at) == at ? 0 : 4;
    }
    int best = 4;
    for (size_t at = Find(in, x); at != Str::npos && best > 1; at = Find(in, x, at + 1)) {
        size_t end = at + x.size();
        if (!at && (end == in.size() || in.rfind(L'.') == end)) return 0;
        best = Min(best, !at ? 1 : WordStart(in, at) ? 2 : 3);
    }
    return best;
}

int MatchItem(const Query& q, const Entry& e, Str full, size_t name_at, u32 folder, bool fuzzy) {
    Str name = full.substr(name_at);
    if (q.since && e.time < q.since) return -1;
    if (q.min_size || q.max_size != ~0ull) {
        if (e.dir && e.sized < Entry::Sized) return -1;
        if (e.size < q.min_size || e.size > q.max_size) return -1;
    }
    if (q.kinds | q.not_kinds) {
        u32 k = KindOf(e, name);
        // Being changed comes on top of the kind, and while searching nobody knows yet.
        u32 want = q.kinds & ~kChanged, not_want = e.git == GitUnknown ? q.not_kinds & ~kChanged : q.not_kinds;
        if ((want && !(k & want)) || (q.kinds & kChanged && !(k & kChanged)) || k & not_want) return -1;
    }
    u8 best[32];
    memset(best, 4, sizeof best);
    for (int i = 0; i < q.n; i++) {
        const Query::Term& t = q.terms[i];
        if (!t.exclude && best[t.group] == 0) continue;
        int f = Fit(q, t, full, name, e.dir);
        if (t.exclude) { if (f < 4) return -1; continue; }
        if (fuzzy && f == 4 && !t.wild && !t.path && !t.exact) {
            int score = FuzzyMatch(name, q.Text(t));
            if (score > 0) f = 3;
        }
        best[t.group] = (u8)Min((int)best[t.group], f);
    }
    // Every word has to be found. A folder above may supply some of them, but not all: otherwise searching for a
    // folder would list everything inside it.
    int rank = 0;
    bool here = !q.words;
    for (int g = 0; g < 32 && q.words >> g; g++) {
        if (best[g] == 4 && !(folder >> g & 1)) return -1;
        here |= best[g] < 4;
        rank += best[g];
    }
    return here ? Min(rank, 254) : -1;
}

u64 MatchMarks(const Query& q, Str name) {
    u64 marks = 0;
    for (int i = 0; i < q.n; i++) {
        const Query::Term& t = q.terms[i];
        if (t.exclude) continue;
        // For a wildcard, its longest fixed piece. For a path, the part after the last slash.
        Str x = q.Text(t);
        if (t.path) x = x.substr(x.rfind(L'\\') + 1);
        if (t.wild) {
            Str longest{};
            for (size_t a = 0; a < x.size();) {
                size_t b = a;
                while (b < x.size() && x[b] != '*' && x[b] != '?') b++;
                if (b - a > longest.size()) longest = x.substr(a, b - a);
                a = b + 1;
            }
            x = longest;
        }
        if (x.empty()) continue;
        for (size_t at = Find(name, x); at != Str::npos && at < 64; at = Find(name, x, at + x.size()))
            for (size_t k = at; k < at + x.size() && k < 64; k++) marks |= 1ull << k;
    }
    if (!marks) for (int i = 0; i < q.n; i++) {
        const Query::Term& t = q.terms[i];
        u64 m = 0;
        if (!t.exclude && !t.wild && !t.path && !t.exact && FuzzyMatch(name, q.Text(t), &m) > 0) marks |= m;
    }
    return marks;
}

// True if everything q finds is also found by base, so that results for base only need filtering.
bool Narrows(const Query& q, const Query& base) {
    if (q.min_size < base.min_size || q.max_size > base.max_size || q.since < base.since) return false;
    if ((base.kinds && (!q.kinds || q.kinds & ~base.kinds)) || base.kinds & kChanged & ~q.kinds || base.not_kinds & ~q.not_kinds) return false;
    if (q.words != base.words) return false;        // with another word, folders may now supply the old ones
    for (int i = 0; i < base.n; i++) {
        const Query::Term& b = base.terms[i];
        if (!b.exclude) continue;
        bool kept = false;
        for (int k = 0; k < q.n; k++) {
            const Query::Term& t = q.terms[k];
            kept |= t.exclude && (!t.exact || b.exact) && (!t.dir || b.dir) && ((q.Text(t) == base.Text(b) && t.wild == b.wild) || (!t.wild && !t.path && !b.wild && !b.path && Find(base.Text(b), q.Text(t)) != Str::npos));
        }
        if (!kept) return false;
    }
    for (int k = 0; k < q.n; k++) {
        const Query::Term& t = q.terms[k];
        if (t.exclude) continue;
        bool inside = false;
        for (int i = 0; i < base.n; i++) {
            const Query::Term& b = base.terms[i];
            if (b.exclude || b.group != t.group || (b.dir && !t.dir) || (b.exact && (!t.exact || q.Text(t) != base.Text(b)))) continue;
            inside |= (q.Text(t) == base.Text(b) && t.wild == b.wild) || (!t.wild && !t.path && !b.wild && !b.path && Find(q.Text(t), base.Text(b)) != Str::npos);
        }
        if (!inside) return false;
    }
    return true;
}

// -------------------------------------------------------------------- search
// Several threads share one queue of folders, nearest first, and test names as they are read, so only matches take
// memory. Links are listed but not followed.
constexpr int kMaxFound = 20000;

struct SearchDir { wchar_t* path; const Rules* rules; };

struct SearchJob {
    volatile LONG refs, cancel;
    SRWLOCK lock;                   // guards everything below up to the blank line
    CONDITION_VARIABLE more;
    Arr<SearchDir> dirs;            // paths relative to root, ending in a backslash
    int head, pending, found;
    SearchMsg* out;
    ULONGLONG posted;
    u64 scanned;
    bool finished, skipped;
    bool sorted;                    // the rest is for duplicates
    struct Span { int at, n; };
    Arr<Span> spans;                // files of the same size
    struct Same { u32 id; u64 waste; };
    Arr<Same> same;                 // files of the same content
    int next, left, readers, max_readers;
    u64 read, total;
    bool dupes;

    Query q;
    bool hidden;
    SRWLOCK open;
    bool opened;
    Cache* cache;                   // listings kept from the last time, or null
    IgnoreSet* ignores;             // null: include what git ignores
    u32 tab, gen;
    LARGE_INTEGER start;
    wchar_t root[kMaxPath + 8];
};

static void Unref(SearchJob* s) {
    if (InterlockedDecrement(&s->refs)) return;
    for (int i = s->head; i < s->dirs.n; i++) free(s->dirs[i].path);
    s->dirs.Free();
    s->spans.Free();
    s->same.Free();
    FreeMsg(s->out);
    FreeIgnores(s->ignores);
    CloseCache(s->cache);
    free(s);
}

static void Send(SearchJob* s, bool truncated) {        // with the lock held
    SearchMsg* m = s->out ? s->out : (SearchMsg*)calloc(1, sizeof(SearchMsg));
    s->out = nullptr;
    if (!m) return;
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    m->kind = MsgKind::Search;
    m->tab = s->tab;
    m->gen = s->gen;
    m->scanned = s->scanned;
    m->done = s->finished;
    m->truncated = truncated;
    m->skipped = s->skipped;
    m->percent = s->total ? (int)(s->read * 100 / s->total) : 0;
    m->ms = float(now.QuadPart - s->start.QuadPart) * 1000 / f.QuadPart;
    s->posted = GetTickCount64();
    PostMsg(m);
}

// ---------------------------------------------------------------- duplicates
// Only files of the same size are read, and most of those differ within the first few kilobytes. The rest is read once,
// and its SHA-256 compared.
struct Digest { int item; u8 hash[32]; u64 id; u32 volume; };
constexpr u32 kHead = 16 << 10;

static void Progress(SearchJob* s) {        // without the files collected so far
    SearchMsg* keep = s->out;
    s->out = nullptr;
    Send(s, false);
    s->out = keep;
}

static bool ReadDigest(SearchJob* s, const Entry& e, Digest& d, bool whole, u8* buf, u32 cap) {
    wchar_t p[kMaxPath * 2 + 16];
    AcquireSRWLockShared(&s->lock);
    int n = _snwprintf_s(p, _TRUNCATE, L"%s%.*s", s->root, (int)e.len, s->out->names.data + e.name);
    ReleaseSRWLockShared(&s->lock);
    HANDLE f = n < 0 ? INVALID_HANDLE_VALUE : CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, whole ? FILE_FLAG_SEQUENTIAL_SCAN : 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info;
    bool ok = GetFileInformationByHandle(f, &info) && ((u64)info.nFileSizeHigh << 32 | info.nFileSizeLow) == e.size;
    d.id = (u64)info.nFileIndexHigh << 32 | info.nFileIndexLow;
    d.volume = info.dwVolumeSerialNumber;
    BCRYPT_HASH_HANDLE h = nullptr;
    ok = ok && BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &h, nullptr, 0, nullptr, 0, 0) >= 0;
    u64 left = whole ? e.size : Min(e.size, (u64)kHead);
    while (ok && left && !s->cancel) {
        DWORD got = 0;
        ok = ReadFile(f, buf, (DWORD)Min(left, (u64)cap), &got, nullptr) && got && BCryptHashData(h, buf, got, 0) >= 0;
        left -= got;
        if (whole) InterlockedAdd64((volatile LONG64*)&s->read, got);
    }
    ok = ok && !left && BCryptFinishHash(h, d.hash, sizeof d.hash, 0) >= 0;
    if (h) BCryptDestroyHash(h);
    CloseHandle(f);
    return ok;
}

// Keeps the digests that occur more than once, next to each other.
static void KeepEqual(Arr<Digest>& a) {
    Sort(a.data, a.n, [](const Digest& x, const Digest& y) { return memcmp(x.hash, y.hash, 32) < 0; });
    int keep = 0;
    for (int i = 0, j; i < a.n; i = j) {
        for (j = i + 1; j < a.n && !memcmp(a[i].hash, a[j].hash, 32);) j++;
        if (j - i > 1) for (int k = i; k < j; k++) a[keep++] = a[k];
    }
    a.n = keep;
}

static void FinishDupes(SearchJob* s) {      // with the lock held
    SearchMsg* m = s->out;
    s->out = (SearchMsg*)calloc(1, sizeof(SearchMsg));
    if (!s->out) abort();
    // The groups that waste the most come first.
    Sort(s->same.data, s->same.n, [](const SearchJob::Same& a, const SearchJob::Same& b) { return a.waste != b.waste ? a.waste > b.waste : a.id < b.id; });
    Arr<u32> place;
    place.Grow(s->same.n + 1);
    for (int i = 0; i < s->same.n; i++) place[s->same[i].id] = i + 1;
    if (m) for (Entry e : m->items) if (e.group) {
        const wchar_t* n = m->names.data + e.name;
        e.name = (u32)s->out->names.n;
        e.group = place[e.group];
        memcpy(s->out->names.Grow(e.len), n, e.len * sizeof(wchar_t));
        s->out->items.Push(e);
    }
    place.Free();
    if (m) { m->kind = MsgKind::Search; FreeMsg(m); }
    s->finished = true;
    Send(s, false);
}

static void FindDupes(SearchJob* s) {
    AcquireSRWLockExclusive(&s->lock);
    if (!s->sorted) {
        s->sorted = true;
        s->max_readers = ThreadsFor(s->root);
        if (s->out) {
            Arr<Entry>& a = s->out->items;
            Sort(a.data, a.n, [](const Entry& x, const Entry& y) { return x.size != y.size ? x.size > y.size : x.name < y.name; });
            for (int i = 0, j; i < a.n; i = j) {
                for (j = i + 1; j < a.n && a[j].size == a[i].size;) j++;
                if (j - i > 1) { s->spans.Push({i, j - i}); s->total += a[i].size * (j - i); }
            }
        }
        s->left = s->spans.n;
        if (!s->left) FinishDupes(s);
    }
    bool join = s->readers < s->max_readers && s->spans.n;
    s->readers += join;
    ReleaseSRWLockExclusive(&s->lock);
    if (!join) return;

    constexpr u32 kChunk = 1 << 20;
    u8* buf = (u8*)malloc(kChunk);
    if (!buf) abort();
    Arr<Digest> a;
    for (;;) {
        AcquireSRWLockExclusive(&s->lock);
        int i = s->next++;
        bool stop = i >= s->spans.n || s->cancel;
        SearchJob::Span span = stop ? SearchJob::Span{} : s->spans[i];
        Entry* files = stop ? nullptr : s->out->items.data + span.at;       // each span belongs to one thread, and nothing is added any more
        ReleaseSRWLockExclusive(&s->lock);
        if (stop) break;
        u64 size = files[0].size;
        a.Clear();
        for (int k = 0; k < span.n && !s->cancel; k++) {
            Digest d{};
            d.item = k;
            if (ReadDigest(s, files[k], d, false, buf, kChunk)) a.Push(d);
        }
        // Several names for one file take no extra space.
        Sort(a.data, a.n, [](const Digest& x, const Digest& y) { return x.volume != y.volume ? x.volume < y.volume : x.id != y.id ? x.id < y.id : x.item < y.item; });
        int keep = 0;
        for (int k = 0; k < a.n; k++) if (!keep || a[k].volume != a[keep - 1].volume || a[k].id != a[keep - 1].id) a[keep++] = a[k];
        a.n = keep;
        KeepEqual(a);
        int skipped = span.n - (size > kHead ? a.n : 0);
        InterlockedAdd64((volatile LONG64*)&s->read, (LONG64)(size * skipped));
        if (size > kHead) {
            keep = 0;
            for (int k = 0; k < a.n && !s->cancel; k++) {
                if (ReadDigest(s, files[a[k].item], a[k], true, buf, kChunk)) a[keep++] = a[k];
                if (GetTickCount64() - s->posted > 100) { AcquireSRWLockExclusive(&s->lock); Progress(s); ReleaseSRWLockExclusive(&s->lock); }
            }
            a.n = keep;
            KeepEqual(a);
        }
        AcquireSRWLockExclusive(&s->lock);
        if (!s->cancel) {
            for (int k = 0; k < a.n; k++) {
                if (!k || memcmp(a[k].hash, a[k - 1].hash, 32)) s->same.Push({(u32)s->same.n + 1, 0});
                else s->same[s->same.n - 1].waste += size;
                files[a[k].item].group = (u32)s->same.n;
            }
            if (!--s->left) FinishDupes(s);
            else if (GetTickCount64() - s->posted > 100) Progress(s);
        }
        ReleaseSRWLockExclusive(&s->lock);
    }
    a.Free();
    free(buf);
}

static DWORD WINAPI SearchThread(void* ctx) {
    SearchJob* s = (SearchJob*)ctx;
    Arr<SearchDir> subs;
    Arr<Entry> items;
    Arr<wchar_t> names;
    size_t rn = wcslen(s->root);
    wchar_t path[kMaxPath * 2 + 16];
    memcpy(path, s->root, rn * sizeof(wchar_t));
    wchar_t* rel = path + rn;
    AcquireSRWLockExclusive(&s->open);
    if (!s->opened) { s->cache = OpenCache(s->root); s->opened = true; }
    ReleaseSRWLockExclusive(&s->open);
    FolderReader r{};
    for (;;) {
        AcquireSRWLockExclusive(&s->lock);
        while (!s->cancel && s->pending && s->head == s->dirs.n) SleepConditionVariableSRW(&s->more, &s->lock, INFINITE, 0);
        if (s->cancel || !s->pending) { ReleaseSRWLockExclusive(&s->lock); break; }
        SearchDir next = s->dirs[s->head++];
        wchar_t* dir = next.path;
        ReleaseSRWLockExclusive(&s->lock);

        size_t pn = wcslen(dir);
        memcpy(rel, dir, (pn + 1) * sizeof(wchar_t));
        free(dir);
        subs.Clear();
        items.Clear();
        names.Clear();
        u32 folder = pn ? MatchFolder(s->q, {rel, pn - 1}) : 0;
        int scanned = 0;
        bool git = false, file = false, skipped = false;
        WIN32_FIND_DATAW d;
        if (OpenFolder(r, s->cache, path)) {
            while (!s->cancel && NextItem(r, d)) {
                const wchar_t* f = d.cFileName;
                git |= !wcscmp(f, L".git");
                file |= !wcscmp(f, L".gitignore");
                if (!s->hidden && d.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) continue;
                size_t n = wcslen(f);
                if (pn + n + 2 >= kMaxPath) continue;
                scanned++;
                memcpy(rel + pn, f, (n + 1) * sizeof(wchar_t));
                Entry e = MakeEntry(d, (int)pn, (int)n);
                e.git = GitUnknown;
                if (e.dir && !e.link) {
                    wchar_t* sub = (wchar_t*)malloc((pn + n + 2) * sizeof(wchar_t));
                    if (!sub) abort();
                    memcpy(sub, rel, (pn + n) * sizeof(wchar_t));
                    sub[pn + n] = '\\';
                    sub[pn + n + 1] = 0;
                    subs.Push({sub, nullptr});
                }
                if (s->dupes && (e.dir || !e.size || e.cloud || d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
                if (!s->dupes && MatchItem(s->q, e, {rel, pn + n}, pn, folder) < 0) continue;
                e.name = (u32)names.n;
                memcpy(names.Grow(int(pn + n)), rel, (pn + n) * sizeof(wchar_t));
                items.Push(e);
            }
        }
        CloseFolder(r);
        if (s->ignores && !s->cancel) {
            Str here{path, rn + pn};
            const Rules* rules = EnterFolder(s->ignores, pn ? next.rules : RulesAbove(s->ignores, here), here, git, file);
            if (rules) {
                int keep = 0;
                for (SearchDir& sub : subs) {
                    size_t n = wcslen(sub.path) - 1;        // without the slash
                    memcpy(rel, sub.path, n * sizeof(wchar_t));
                    Ignore ig = Ignored(rules, {path, rn + n}, rn + pn, true);
                    if (ig == Ignore::Yes) {
                        skipped |= Str{rel + pn, n - pn} != L".git";
                        free(sub.path);
                        continue;
                    }
                    subs[keep++] = {sub.path, ig == Ignore::Tracked ? EnterIgnored(s->ignores, rules) : rules};
                }
                subs.n = keep;
                keep = 0;
                for (Entry& e : items) {
                    memcpy(rel, names.data + e.name, e.len * sizeof(wchar_t));
                    if (Ignored(rules, {path, rn + e.len}, rn + pn, e.dir && !e.link) != Ignore::Yes) items[keep++] = e;
                    else skipped |= Str{rel + pn, e.len - pn} != L".git";
                }
                items.n = keep;
            }
        }

        AcquireSRWLockExclusive(&s->lock);
        memcpy(s->dirs.Grow(subs.n), subs.data, subs.n * sizeof(SearchDir));
        s->pending += subs.n - 1;
        s->scanned += scanned;
        s->skipped |= skipped;
        if (!s->finished && !s->cancel) {
            if (items.n) {
                if (!s->out) s->out = (SearchMsg*)calloc(1, sizeof(SearchMsg));
                if (!s->out) abort();
                s->out->kind = MsgKind::Search;
                u32 base = (u32)s->out->names.n;
                for (Entry& e : items) e.name += base;
                memcpy(s->out->names.Grow(names.n), names.data, names.n * sizeof(wchar_t));
                memcpy(s->out->items.Grow(items.n), items.data, items.n * sizeof(Entry));
                s->found += items.n;
            }
            if (s->dupes) { if (GetTickCount64() - s->posted > 60) Progress(s); }
            else {
                bool full = s->found >= kMaxFound;
                s->finished = !s->pending || full;
                if (s->finished || GetTickCount64() - s->posted > 60) Send(s, full);
                if (full) s->cancel = 1;
            }
        }
        bool wake = subs.n || !s->pending || s->cancel;
        ReleaseSRWLockExclusive(&s->lock);
        if (wake) WakeAllConditionVariable(&s->more);
    }
    subs.Free();
    items.Free();
    names.Free();
    r.record.Free();
    if (s->dupes && !s->cancel) FindDupes(s);
    Unref(s);
    return 0;
}

static SearchJob* Start(u32 tab, u32 gen, const wchar_t* path, const Query& q, bool hidden, bool ignored, bool dupes) {
    SearchJob* s = (SearchJob*)calloc(1, sizeof(SearchJob));
    wchar_t* first = (wchar_t*)calloc(1, sizeof(wchar_t));
    if (!s || !first) abort();
    s->q = q;
    s->hidden = hidden;
    s->ignores = ignored || !HasGit() ? nullptr : NewIgnores();
    s->dupes = dupes;
    s->tab = tab;
    s->gen = gen;
    s->refs = 1;
    s->pending = 1;
    s->dirs.Push({first, nullptr});
    size_t n = wcslen(path);
    bool unc = path[0] == '\\' && path[1] == '\\';
    swprintf_s(s->root, L"%s%s%s", unc ? L"" : L"\\\\?\\", path, n && path[n - 1] == '\\' ? L"" : L"\\");
    QueryPerformanceCounter(&s->start);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    for (int i = 0; i < Clamp((int)si.dwNumberOfProcessors, 2, 8); i++) {
        InterlockedIncrement(&s->refs);
        if (HANDLE t = CreateThread(nullptr, 0, SearchThread, s, 0, nullptr)) CloseHandle(t);
        else Unref(s);
    }
    return s;
}

SearchJob* StartSearch(u32 tab, u32 gen, const wchar_t* path, const Query& q, bool hidden, bool ignored) { return Start(tab, gen, path, q, hidden, ignored, false); }
SearchJob* StartDupes(u32 tab, u32 gen, const wchar_t* path, bool hidden, bool ignored) { return Start(tab, gen, path, ParseQuery({}), hidden, ignored, true); }

void EndSearch(SearchJob* s) {
    AcquireSRWLockExclusive(&s->lock);      // so that no thread can check the flag and then miss the wake-up
    s->cancel = 1;
    ReleaseSRWLockExclusive(&s->lock);
    WakeAllConditionVariable(&s->more);
    Unref(s);
}

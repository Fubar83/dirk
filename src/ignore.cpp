// What git ignores: .gitignore at every level, .git/info/exclude and the user's own excludes file, minus tracked files.
#include "files.h"
#include <windows.h>
#include <stdio.h>

using namespace haft;

struct Pattern { u32 at; u16 len; bool negate, dir_only, anchored; };

// Paths git tracks and all folders above them, as hashes. Shared between listings until the index changes.
struct Tracked { volatile LONG refs; u64 id, time, size; u64* keys; u32 cap; };

struct Repo {
    u32 root;                       // length of the path of the working tree, with the trailing slash
    bool fold;                      // names are compared without regard to case
    wchar_t dir[kMaxPath];          // the .git folder
    int hash_bytes;
    Tracked* tracked;
    bool read;
    SRWLOCK lock;
};

struct Rules {                      // one file of patterns; those further up are consulted if it has no opinion
    const Rules* up;
    Repo* repo;
    u32 base;                       // length of the path of the folder it applies to
    bool all;                       // inside an ignored folder that also holds tracked files
    Arr<wchar_t> text;
    Arr<Pattern> pats;
};

struct IgnoreSet { SRWLOCK lock; Arr<Rules*> rules; Arr<Repo*> repos; };

// ------------------------------------------------------------------ matching
// Like git, only A to Z have case.
static wchar_t Lower(wchar_t c) { return c >= 'A' && c <= 'Z' ? wchar_t(c + 32) : c; }
static bool Same(wchar_t a, wchar_t b, bool fold) { return a == b || (fold && Lower(a) == Lower(b)); }

// Git's wildmatch: * and ? stop at slashes, ** between slashes does not. budget bounds hostile patterns.
static bool Glob(const wchar_t* p, const wchar_t* start, const wchar_t* pe, const wchar_t* s, const wchar_t* se, bool fold, int& budget) {
    for (; p < pe; p++, s++) {
        if (--budget < 0) return false;
        if (*p == '*') {
            const wchar_t* q = p;
            while (q < pe && *q == '*') q++;
            if (q - p >= 2 && (p == start || p[-1] == '/') && (q == pe || *q == '/')) {
                if (q == pe) return true;
                for (const wchar_t* k = s;; k++) {      // any number of whole folders
                    if ((k == s || k[-1] == '/') && Glob(q + 1, start, pe, k, se, fold, budget)) return true;
                    if (k == se) return false;
                }
            }
            for (const wchar_t* k = s;; k++) {
                if (Glob(q, start, pe, k, se, fold, budget)) return true;
                if (k == se || *k == '/') return false;
            }
        }
        if (s == se) return false;
        if (*p == '?') { if (*s == '/') return false; continue; }
        if (*p == '[') {
            const wchar_t* q = p + 1;
            bool negate = q < pe && (*q == '!' || *q == '^'), hit = false, closed = false;
            if (negate) q++;
            wchar_t c = fold ? Lower(*s) : *s, other = fold && c >= 'a' && c <= 'z' ? wchar_t(c - 32) : c;
            for (const wchar_t* first = q; q < pe; q++) {
                if (*q == ']' && q != first) { closed = true; break; }
                if (*q == '[' && q + 1 < pe && q[1] == ':') {
                    const wchar_t* e = q + 2;
                    while (e < pe && *e >= 'a' && *e <= 'z') e++;
                    if (e + 1 < pe && *e == ':' && e[1] == ']') {
                        Str name{q + 2, size_t(e - q - 2)};
                        bool digit = c >= '0' && c <= '9', lower = c >= 'a' && c <= 'z', upper = c >= 'A' && c <= 'Z';
                        hit |= (name == L"digit" && digit) || (name == L"alpha" && (lower || upper)) || (name == L"alnum" && (digit || lower || upper)) ||
                               (name == L"lower" && (lower || (fold && upper))) || (name == L"upper" && (upper || (fold && lower))) ||
                               (name == L"space" && (c == ' ' || (c >= 9 && c <= 13))) || (name == L"blank" && (c == ' ' || c == '\t')) ||
                               (name == L"punct" && c > 32 && c < 127 && !digit && !lower && !upper) ||
                               (name == L"xdigit" && (digit || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')));
                        q = e + 1;
                        continue;
                    }
                }
                if (*q == '\\' && q + 1 < pe) q++;
                wchar_t lo = *q;
                hit |= c == lo;                 // even if the range that follows is backwards
                if (q + 2 < pe && q[1] == '-' && q[2] != ']') {
                    q += 2;
                    if (*q == '\\' && q + 1 < pe) q++;
                    hit |= (c >= lo && c <= *q) || (other >= lo && other <= *q);
                }
            }
            if (!closed || hit == negate || c == '/') return false;
            p = q;
            continue;
        }
        if (*p == '\\' && p + 1 < pe) p++;
        if (!Same(*p, *s, fold)) return false;
    }
    return s == se;
}

static void Parse(Rules* r, const char* data, int n) {
    if (n >= 3 && !memcmp(data, "\xEF\xBB\xBF", 3)) data += 3, n -= 3;
    int w = n ? MultiByteToWideChar(CP_UTF8, 0, data, n, nullptr, 0) : 0;
    if (!w) return;
    MultiByteToWideChar(CP_UTF8, 0, data, n, r->text.Grow(w), w);
    for (int i = 0; i < w;) {
        int a = i;
        while (i < w && r->text[i] != '\n') i++;
        int b = i++;
        if (b > a && r->text[b - 1] == '\r') b--;
        while (b > a && r->text[b - 1] == ' ' && !(b - 1 > a && r->text[b - 2] == '\\')) b--;
        if (a == b || r->text[a] == '#') continue;
        Pattern p{};
        if (r->text[a] == '!') { p.negate = true; a++; }
        if (b > a && r->text[b - 1] == '/') { p.dir_only = true; b--; }
        for (int k = a; k < b; k++) p.anchored |= r->text[k] == '/';
        if (b > a && r->text[a] == '/') a++;
        if (a >= b || b - a > 0xffff) continue;
        p.at = (u32)a;
        p.len = u16(b - a);
        r->pats.Push(p);
    }
}

// ------------------------------------------------------------------- reading
static char* ReadAll(const wchar_t* path, int& n, FILETIME* time = nullptr) {
    n = 0;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER size{};
    char* p = nullptr;
    if (GetFileSizeEx(h, &size) && size.QuadPart < (1 << 29) && (p = (char*)malloc((size_t)size.QuadPart + 1)) != nullptr) {
        DWORD got = 0;
        if (!ReadFile(h, p, (DWORD)size.QuadPart, &got, nullptr)) got = 0;
        n = (int)got;
        p[n] = 0;
        if (time) GetFileTime(h, nullptr, nullptr, time);
    }
    CloseHandle(h);
    return p;
}

static Rules* NewRules(IgnoreSet* set, const Rules* up, Repo* repo, u32 base) {
    Rules* r = (Rules*)calloc(1, sizeof(Rules));
    if (!r) abort();
    r->up = up;
    r->repo = repo;
    r->base = base;
    AcquireSRWLockExclusive(&set->lock);
    set->rules.Push(r);
    ReleaseSRWLockExclusive(&set->lock);
    return r;
}

static const Rules* AddFile(IgnoreSet* set, const Rules* up, u32 base, const wchar_t* path) {
    int n;
    char* data = ReadAll(path, n);
    if (!data) return up;
    Rules* r = NewRules(set, up, up->repo, base);
    Parse(r, data, n);
    free(data);
    return r;
}


// Paths inside git's own files may hold "..", which only works without the \\?\ prefix.
static void Resolve(const wchar_t* dir, Str rel, wchar_t (&out)[kMaxPath]) {
    wchar_t t[kMaxPath * 2], r[kMaxPath];
    int n = Min((int)rel.size(), kMaxPath - 1);
    for (int i = 0; i < n; i++) r[i] = rel[i] == '/' ? L'\\' : rel[i];
    r[n] = 0;
    bool absolute = n > 1 && (r[1] == ':' || (r[0] == '\\' && r[1] == '\\'));
    // A downloaded repository must not make us sign in to a server of its choice.
    if (n > 1 && r[0] == '\\' && r[1] == '\\' && dir[0] != '\\') { out[0] = 0; return; }
    swprintf_s(t, L"%s%s%s", absolute ? L"" : dir, absolute ? L"" : L"\\", r);
    if (!GetFullPathNameW(t, kMaxPath, out, nullptr)) out[0] = 0;
}
static bool ReadLine(const wchar_t* path, const char* prefix, const wchar_t* dir, wchar_t (&out)[kMaxPath]) {
    int n;
    char* data = ReadAll(path, n);
    int skip = (int)strlen(prefix);
    bool ok = data && !strncmp(data, prefix, skip);
    if (ok) {
        while (n > skip && (u8)data[n - 1] <= ' ') n--;
        while (skip < n && data[skip] == ' ') skip++;
        wchar_t w[kMaxPath];
        int k = MultiByteToWideChar(CP_UTF8, 0, data + skip, n - skip, w, kMaxPath);
        Resolve(dir, {w, (size_t)k}, out);
        ok = k && out[0];
    }
    free(data);
    return ok;
}

bool GitFolders(const wchar_t* top, wchar_t (&git)[kMaxPath], wchar_t (&common)[kMaxPath]) {
    wchar_t p[kMaxPath + 32];
    if (_snwprintf_s(git, _TRUNCATE, L"%s\\.git", top) < 0) return false;
    DWORD a = GetFileAttributesW(git);
    if (a == INVALID_FILE_ATTRIBUTES) return false;
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {      // a worktree or submodule: the file says where the real one is
        wcscpy_s(p, git);
        if (!ReadLine(p, "gitdir:", top, git)) return false;
    }
    swprintf_s(p, L"%s\\HEAD", git);
    if (GetFileAttributesW(p) & kAway) return false;        // not there, or online only: git would download all it needs
    swprintf_s(p, L"%s\\index", git);
    if (a = GetFileAttributesW(p); a != INVALID_FILE_ATTRIBUTES && a & kAway) return false;
    swprintf_s(p, L"%s\\commondir", git);
    if (!ReadLine(p, "", git, common)) wcscpy_s(common, git);
    return true;
}

// root ends in a backslash. Null if it is not the top of a working tree.
static const Rules* OpenRepo(IgnoreSet* set, Str root) {
    if (root.size() + 8 >= kMaxPath) return nullptr;
    wchar_t top[kMaxPath], git[kMaxPath], common[kMaxPath], p[kMaxPath + 32], v[kMaxPath];
    bool deep = root.size() > 6 && !wcsncmp(root.data(), L"\\\\?\\", 4), net = deep && !Nicmp(root.data() + 4, L"UNC\\", 4);
    Str plain = root.substr(net ? 7 : deep ? 4 : 0);
    swprintf_s(top, L"%s%.*s", net ? L"\\" : L"", (int)plain.size() - 1, plain.data());
    if (!GitFolders(top, git, common)) return nullptr;

    Repo* repo = (Repo*)calloc(1, sizeof(Repo));
    if (!repo) abort();
    repo->root = (u32)root.size();
    wcscpy_s(repo->dir, git);
    swprintf_s(p, L"%s\\config", common);
    GetPrivateProfileStringW(L"core", L"ignorecase", L"true", v, 16, p);
    repo->fold = Icmp(v, L"false") != 0;
    GetPrivateProfileStringW(L"extensions", L"objectformat", L"sha1", v, 16, p);
    repo->hash_bytes = Icmp(v, L"sha256") ? 20 : 32;
    AcquireSRWLockExclusive(&set->lock);
    set->repos.Push(repo);
    ReleaseSRWLockExclusive(&set->lock);

    const Rules* r = NewRules(set, nullptr, repo, repo->root);
    // The user's own file: from the repository's settings, or the global ones, or the default place.
    wchar_t home[MAX_PATH], file[kMaxPath];
    DWORD hn = GetEnvironmentVariableW(L"HOME", home, MAX_PATH);
    if (!hn || hn >= MAX_PATH) hn = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
    if (!hn || hn >= MAX_PATH) home[0] = 0;
    GetPrivateProfileStringW(L"core", L"excludesfile", L"", v, kMaxPath, p);
    if (!v[0]) { swprintf_s(p, L"%s\\.gitconfig", home); GetPrivateProfileStringW(L"core", L"excludesfile", L"", v, kMaxPath, p); }
    if (v[0] == '~') Resolve(home, Str(v).substr(2), file);
    else if (v[0]) {
        int n = 0;
        for (int i = 0; v[i]; i++) { if (v[i] == '\\' && v[i + 1] == '\\') i++; v[n++] = v[i]; }
        Resolve(top, {v, (size_t)n}, file);
    } else {
        DWORD xn = GetEnvironmentVariableW(L"XDG_CONFIG_HOME", v, MAX_PATH);
        if (xn && xn < MAX_PATH) swprintf_s(file, L"%s\\git\\ignore", v);
        else swprintf_s(file, L"%s\\.config\\git\\ignore", home);
    }
    r = AddFile(set, r, repo->root, file);
    swprintf_s(p, L"%s\\info\\exclude", common);
    return AddFile(set, r, repo->root, p);
}

// ------------------------------------------------------------- tracked files
static SRWLOCK s_tracked_lock = SRWLOCK_INIT;
static Tracked* s_tracked[4];

constexpr u64 kSeed = 0xcbf29ce484222325ull;
static u64 Mix(u64 h, wchar_t c, bool fold) { return (h ^ (c == '\\' ? L'/' : fold ? Lower(c) : c)) * 0x100000001b3ull; }

static void Put(Tracked* t, u32& n, u64 key) {
    if ((n + 1) * 2 > t->cap) {
        u32 cap = t->cap ? t->cap * 2 : 1024;
        u64* keys = (u64*)calloc(cap, sizeof(u64));
        if (!keys) abort();
        for (u32 i = 0; i < t->cap; i++) if (u64 k = t->keys[i]) {
            u32 at = u32(k ^ k >> 32) & (cap - 1);
            while (keys[at]) at = (at + 1) & (cap - 1);
            keys[at] = k;
        }
        free(t->keys);
        t->keys = keys;
        t->cap = cap;
    }
    u32 at = u32(key ^ key >> 32) & (t->cap - 1);
    while (t->keys[at] && t->keys[at] != key) at = (at + 1) & (t->cap - 1);
    if (!t->keys[at]) { t->keys[at] = key; n++; }
}

static u32 Be32(const u8* p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static void ReadIndex(Tracked* t, const u8* d, int size, int hash, bool fold) {
    if (size < 12 || memcmp(d, "DIRC", 4)) return;
    u32 version = Be32(d + 4), count = Be32(d + 8), n = 0;
    if (version < 2 || version > 4) return;
    const u8 *p = d + 12, *end = d + size;
    char name[4096];
    int len = 0;
    for (u32 i = 0; i < count; i++) {
        const u8* entry = p;
        int fixed = 40 + hash + 2;
        if (end - p < fixed + 2) return;
        if (version >= 3 && p[fixed - 2] & 0x40) fixed += 2;
        p += fixed;
        int keep = 0;
        if (version == 4) {         // each name says how much of the previous one to drop
            if (p >= end) return;
            u32 drop = *p & 127;
            while (*p++ & 128) { if (p >= end) return; drop = ((drop + 1) << 7) + (*p & 127); }
            if (drop > (u32)len) return;
            keep = len - (int)drop;
        }
        const u8* z = p < end ? (const u8*)memchr(p, 0, end - p) : nullptr;
        if (!z || keep + (z - p) >= (int)sizeof name) return;
        memcpy(name + keep, p, z - p);
        len = keep + int(z - p);
        p = version == 4 ? z + 1 : entry + ((z - entry + 8) & ~7);
        wchar_t w[4096];
        int wn = len ? MultiByteToWideChar(CP_UTF8, 0, name, len, w, ARRAYSIZE(w)) : 0;
        u64 h = kSeed;
        for (int k = 0; k < wn; k++) {
            if (w[k] == '/') Put(t, n, h);
            h = Mix(h, w[k], fold);
        }
        if (wn && w[wn - 1] != '/') Put(t, n, h);
    }
}

static void Release(Tracked* t) { if (t && !InterlockedDecrement(&t->refs)) { free(t->keys); free(t); } }

static Tracked* LoadTracked(const Repo* repo) {
    wchar_t p[kMaxPath + 8];
    swprintf_s(p, L"%s\\index", repo->dir);
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(p, GetFileExInfoStandard, &a)) return nullptr;
    u64 id = kSeed, time = (u64)a.ftLastWriteTime.dwHighDateTime << 32 | a.ftLastWriteTime.dwLowDateTime, size = (u64)a.nFileSizeHigh << 32 | a.nFileSizeLow;
    for (const wchar_t* c = p; *c; c++) id = Mix(id, *c, true);
    id += repo->fold;
    AcquireSRWLockExclusive(&s_tracked_lock);
    Tracked* t = nullptr;
    for (Tracked* x : s_tracked) if (x && x->id == id && x->time == time && x->size == size) t = x;
    if (!t && (t = (Tracked*)calloc(1, sizeof(Tracked))) != nullptr) {
        int n;
        char* data = ReadAll(p, n);
        t->refs = 1;
        t->id = id;
        t->time = time;
        t->size = size;
        if (data) ReadIndex(t, (u8*)data, n, repo->hash_bytes, repo->fold);
        free(data);
        static int next;
        int at = next++ & 3;
        for (int i = 0; i < 4; i++) if (s_tracked[i] && s_tracked[i]->id == id) at = i;
        Release(s_tracked[at]);
        s_tracked[at] = t;
    }
    if (t) InterlockedIncrement(&t->refs);
    ReleaseSRWLockExclusive(&s_tracked_lock);
    return t;
}

static bool IsTracked(Repo* repo, Str path) {
    AcquireSRWLockExclusive(&repo->lock);
    if (!repo->read) { repo->tracked = LoadTracked(repo); repo->read = true; }
    ReleaseSRWLockExclusive(&repo->lock);
    Tracked* t = repo->tracked;
    if (!t || !t->cap) return false;
    u64 h = kSeed;
    for (wchar_t c : path.substr(repo->root)) h = Mix(h, c, repo->fold);
    u32 at = u32(h ^ h >> 32) & (t->cap - 1);
    while (t->keys[at] && t->keys[at] != h) at = (at + 1) & (t->cap - 1);
    return t->keys[at] == h;
}

// ----------------------------------------------------------------- interface
IgnoreSet* NewIgnores() {
    IgnoreSet* s = (IgnoreSet*)calloc(1, sizeof(IgnoreSet));
    if (!s) abort();
    return s;
}

void FreeIgnores(IgnoreSet* s) {
    if (!s) return;
    for (Rules* r : s->rules) { r->text.Free(); r->pats.Free(); free(r); }
    for (Repo* r : s->repos) { Release(r->tracked); free(r); }
    s->rules.Free();
    s->repos.Free();
    free(s);
}

Ignore Ignored(const Rules* rules, Str path, size_t name_at, bool dir) {
    if (!rules) return Ignore::No;
    if (path.substr(name_at) == L".git") return Ignore::Yes;
    wchar_t s[kMaxPath * 2];
    if (path.size() >= ARRAYSIZE(s)) return Ignore::No;
    for (size_t i = 0; i < path.size(); i++) s[i] = path[i] == '\\' ? L'/' : path[i];
    const wchar_t* end = s + path.size();
    bool hit = false;
    for (const Rules* r = rules; r; r = r->up) {
        if (r->all) { hit = true; break; }
        bool found = false;
        for (int i = r->pats.n; i-- && !found;) {       // the last pattern that fits decides
            const Pattern& p = r->pats[i];
            if (p.dir_only && !dir) continue;
            const wchar_t *t = r->text.data + p.at, *te = t + p.len, *k = s + (p.anchored ? r->base : name_at);
            // Git compares the literal start on its own, so that a ** right after it counts as whole folders.
            while (t < te && k < end && *t != '*' && *t != '?' && *t != '[' && *t != '\\' && Same(*t, *k, r->repo->fold)) t++, k++;
            int budget = 20000;
            if (!Glob(t, t, te, k, end, r->repo->fold, budget)) continue;
            found = true;
            hit = !p.negate;
        }
        if (found) break;
    }
    if (!hit) return Ignore::No;
    return IsTracked(rules->repo, path) ? Ignore::Tracked : Ignore::Yes;
}

const Rules* EnterFolder(IgnoreSet* set, const Rules* up, Str dir, bool has_git, bool has_file) {
    if (has_git) if (const Rules* r = OpenRepo(set, dir)) up = r;
    if (!up || up->all || !has_file) return up;
    wchar_t p[kMaxPath * 2 + 16];
    if (dir.size() > kMaxPath * 2) return up;
    swprintf_s(p, L"%.*s.gitignore", (int)dir.size(), dir.data());
    return AddFile(set, up, (u32)dir.size(), p);
}

const Rules* EnterIgnored(IgnoreSet* set, const Rules* up) {
    if (up->all) return up;
    Rules* r = NewRules(set, up, up->repo, up->base);
    r->all = true;
    return r;
}

const Rules* RulesAbove(IgnoreSet* set, Str dir) {
    // Stop above the drive letter or the network share.
    size_t least = TopLength(dir.data(), dir.size());
    const Rules* r = nullptr;
    size_t at = dir.size() - 1;
    while (at > least) {
        while (at && dir[at - 1] != '\\') at--;
        if (at < least) return nullptr;
        if ((r = OpenRepo(set, dir.substr(0, at))) != nullptr) break;
        if (at) at--;
    }
    if (!r) return nullptr;
    r = EnterFolder(set, r, dir.substr(0, at), false, true);
    // Then down again. Whoever opens an ignored folder wants to see what is in it, so nothing is hidden there.
    while (at < dir.size()) {
        size_t end = at;
        while (dir[end] != '\\') end++;
        if (dir.substr(at, end - at) == L".git") return nullptr;
        Ignore i = Ignored(r, dir.substr(0, end), at, true);
        if (i == Ignore::Yes) return nullptr;
        if (i == Ignore::Tracked) r = EnterIgnored(set, r);
        else if (end + 1 < dir.size()) r = EnterFolder(set, r, dir.substr(0, end + 1), false, true);
        at = end + 1;
    }
    return r;
}

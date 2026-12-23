#include "archive.h"
#include "copy.h"
#include "deflate.h"
#include "inflate.h"
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <new>
#include <stdio.h>

using namespace haft;

static u16 U16(const u8* p) { return u16(p[0] | p[1] << 8); }
static u32 U32(const u8* p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static u64 U64(const u8* p) { return U32(p) | (u64)U32(p + 4) << 32; }

u32 Crc(u32 crc, const void* data, size_t n) {
    static u32 t[8][256];
    static volatile bool made;
    if (!made) {        // the same whichever thread does it
        for (u32 i = 0; i < 256; i++) { u32 c = i; for (int k = 0; k < 8; k++) c = c & 1 ? c >> 1 ^ 0xEDB88320 : c >> 1; t[0][i] = c; }
        for (u32 i = 0; i < 256; i++) for (int k = 1; k < 8; k++) t[k][i] = t[k - 1][i] >> 8 ^ t[0][t[k - 1][i] & 255];
        made = true;
    }
    const u8* p = (const u8*)data;
    crc = ~crc;
    for (; n >= 8; n -= 8, p += 8) {
        u32 a = U32(p) ^ crc, b = U32(p + 4);
        crc = t[7][a & 255] ^ t[6][a >> 8 & 255] ^ t[5][a >> 16 & 255] ^ t[4][a >> 24] ^ t[3][b & 255] ^ t[2][b >> 8 & 255] ^ t[1][b >> 16 & 255] ^ t[0][b >> 24];
    }
    while (n--) crc = crc >> 8 ^ t[0][(crc ^ *p++) & 255];
    return ~crc;
}

// --------------------------------------------------------------- what is one
static bool HasExt(Str x, const wchar_t* list) {
    wchar_t key[12];
    if (x.empty() || x.size() > 8) return false;
    int n = 0;
    key[n++] = ' ';
    for (wchar_t c : x) key[n++] = FoldCase(c);
    key[n++] = ' ';
    key[n] = 0;
    return wcsstr(list, key);
}
bool IsArchive(Str name, bool any) {
    size_t dot = name.rfind(L'.'), slash = name.rfind(L'\\');
    if (dot == Str::npos || (slash != Str::npos && dot < slash)) return false;
    Str x = name.substr(dot + 1);
    if (x == L"001") {      // the first part of one that was cut up
        Str rest = name.substr(0, dot);
        return IsArchive(rest);
    }
    return HasExt(x, L" zip zipx 7z rar tar gz tgz bz2 tbz tbz2 xz txz lzma tlz zst tzst z taz cab iso lzh lha cpio xar deb ") ||
           (any && HasExt(x, L" jar war ear apk aab ipa nupkg vsix appx msix xpi crx whl egg epub cbz cbr cb7 cbt docx xlsx pptx docm xlsm pptm odt ods odp 3mf kmz pak pk3 "));
}

static wchar_t* Long(const wchar_t* p) {     // so that paths may be long
    size_t n = wcslen(p) + 10;
    wchar_t* out = (wchar_t*)malloc(n * sizeof(wchar_t));
    if (!out) abort();
    bool unc = p[0] == '\\' && p[1] == '\\', done = unc && p[2] == '?';
    swprintf_s(out, n, L"%s%s", done ? L"" : unc ? L"\\\\?\\UNC\\" : L"\\\\?\\", unc && !done ? p + 2 : p);
    return out;
}
static bool FileAt(const wchar_t* p) {
    wchar_t* l = Long(p);
    DWORD a = GetFileAttributesW(l);
    free(l);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
int ArchiveAt(const wchar_t* path) {
    for (int s = 0, i = 0;; i++) {
        if (path[i] && path[i] != '\\') continue;
        if (i > s && i < kMaxPath && IsArchive({path + s, size_t(i - s)}, true)) {
            wchar_t p[kMaxPath];
            memcpy(p, path, i * sizeof(wchar_t));
            p[i] = 0;
            if (FileAt(p)) return i;
        }
        if (!path[i]) return 0;
        s = i + 1;
    }
}

// ------------------------------------------------------------- the file itself
struct Disk final : Bytes {
    HANDLE h[64];
    u64 end[64];
    int n;
    u32 Read(u64 at, void* to, u32 want) override {
        u32 done = 0;
        for (int i = 0; i < n && done < want; i++) {
            u64 from = i ? end[i - 1] : 0;
            while (at < end[i] && done < want) {
                OVERLAPPED o{};
                u64 off = at - from;
                o.Offset = (DWORD)off;
                o.OffsetHigh = DWORD(off >> 32);
                DWORD got = 0, k = (DWORD)Min((u64)Min(want - done, 1u << 24), end[i] - at);
                if (!ReadFile(h[i], (u8*)to + done, k, &got, &o) || !got) return done;
                done += got;
                at += got;
            }
        }
        return done;
    }
    bool Add(const wchar_t* path) {
        wchar_t* p = Long(path);
        HANDLE f = n < 64 ? CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr) : INVALID_HANDLE_VALUE;
        free(p);
        LARGE_INTEGER z;
        if (f == INVALID_HANDLE_VALUE) return false;
        if (!GetFileSizeEx(f, &z)) { CloseHandle(f); return false; }
        h[n] = f;
        size += z.QuadPart;
        end[n++] = size;
        return true;
    }
    void Close() override { for (int i = 0; i < n; i++) CloseHandle(h[i]); free(this); }
};
static Disk* OpenDisk(const wchar_t* path) {
    void* m = calloc(1, sizeof(Disk));
    if (!m) abort();
    Disk* d = ::new (m) Disk();
    d->n = 0;
    if (!d->Add(path)) { free(d); return nullptr; }
    size_t len = wcslen(path);
    if (len > 4 && len < kMaxPath && !wcscmp(path + len - 4, L".001")) {
        wchar_t p[kMaxPath];
        wcscpy_s(p, path);
        for (int i = 2; i < 64; i++) { swprintf_s(p + len - 3, 4, L"%03d", i); if (!FileAt(p) || !d->Add(p)) break; }
    }
    return d;
}

// --------------------------------------------------------------------- items
struct Item {
    u32 name, up, first, next;      // in a tree: up comes before all that is in it
    u32 hard;                       // another name for this one, or 0
    u32 at;                         // the how manieth in the archive. Not for folders nobody mentioned
    u16 len;
    bool dir, locked, link, vague;  // vague: the size is not known
    u64 size, time;
    u64 off, packed;                // only for zip, from here on
    u32 crc;
    u16 method, flags, stamp;
    u8 aes;                         // strength, 1 to 3
    bool aes_crc;                   // the checksum counts even so
};
enum class Kind : u8 { Zip, Seven, Rar, Other };
struct Archive {
    volatile LONG refs;
    Kind kind;
    bool cut, raw;                  // cut: it ends too early. raw: a single packed file, without a name for it
    wchar_t *file, *key;            // where it is; how it is known: for one inside another that is not the same
    u64 size, time;
    Arr<Item> items;                // the first is the archive itself
    Arr<wchar_t> names;
    Arr<u32> hash;                  // from a folder and a name to an item
    Str Name(const Item& x) const { return {names.data + x.name, x.len}; }
};

static void Drop(Archive* a) {
    if (!a || InterlockedDecrement(&a->refs)) return;
    free(a->file);
    free(a->key);
    a->items.Free();
    a->names.Free();
    a->hash.Free();
    free(a);
}

static u32 HashItem(u32 up, Str name) {
    u32 h = 2166136261u ^ up * 0x9E3779B1u;
    for (wchar_t c : name) h = (h ^ FoldCase(c)) * 16777619u;
    return h ^ h >> 15;
}
static bool Same(Str a, Str b) { return a.size() == b.size() && !_wcsnicmp(a.data(), b.data(), a.size()); }
static u32 Lookup(const Archive& a, u32 up, Str name) {      // 0 if there is none
    if (!a.hash.n) return 0;
    u32 mask = a.hash.n - 1;
    for (u32 i = HashItem(up, name) & mask;; i = (i + 1) & mask) {
        u32 x = a.hash[i];
        if (!x || (a.items[x].up == up && Same(a.Name(a.items[x]), name))) return x;
    }
}
static u32 Insert(Archive& a, u32 up, Str name, bool dir) {
    if (a.items.n * 4 >= a.hash.n * 3) {
        int cap = a.hash.n ? a.hash.n * 2 : 256;
        a.hash.n = 0;
        memset(a.hash.Grow(cap), 0, cap * sizeof(u32));
        for (int x = 1; x < a.items.n; x++) {
            u32 i = HashItem(a.items[x].up, a.Name(a.items[x])) & (cap - 1);
            while (a.hash[i]) i = (i + 1) & (cap - 1);
            a.hash[i] = x;
        }
    }
    u32 x = a.items.n, mask = a.hash.n - 1, i = HashItem(up, name) & mask;
    while (a.hash[i]) i = (i + 1) & mask;
    a.hash[i] = x;
    Item t{};
    t.name = a.names.n;
    t.len = (u16)name.size();
    t.up = up;
    t.dir = dir;
    t.at = ~0u;
    t.next = a.items[up].first;
    a.items[up].first = x;
    memcpy(a.names.Grow(t.len), name.data(), t.len * sizeof(wchar_t));
    a.items.Push(t);
    return x;
}

// One part of a path, made fit for a file system. Names come from strangers: nothing may lead out of the folder things
// are unpacked to, or to a device or another stream of a file.
static Str Clean(Str s, wchar_t (&buf)[256]) {
    static const wchar_t* bad = L"<>:\"|?*";
    int n = 0;
    for (wchar_t c : s) { if (n == 255) break; buf[n++] = c < 32 || wcschr(bad, c) ? L'_' : c; }
    if (!n || (n <= 2 && buf[0] == '.' && buf[n - 1] == '.')) return {};
    if (buf[n - 1] == '.' || buf[n - 1] == ' ') buf[n - 1] = '_';
    size_t base = Str{buf, (size_t)n}.find(L'.');
    if (base == Str::npos) base = n;
    while (base && buf[base - 1] == ' ') base--;
    bool device = base == 3 && HasExt({buf, 3}, L" con prn aux nul ");
    device |= base == 4 && (HasExt({buf, 3}, L" com lpt ")) && ((buf[3] >= '0' && buf[3] <= '9') || buf[3] == 0xB9 || buf[3] == 0xB2 || buf[3] == 0xB3);
    device |= base == 6 && HasExt({buf, 6}, L" conin$ ");
    device |= base == 7 && HasExt({buf, 7}, L" conout$ ");
    if (device) { if (n == 255) n--; memmove(buf + 1, buf, n * sizeof(wchar_t)); buf[0] = '_'; n++; }
    return {buf, (size_t)n};
}
static u32 Find(const Archive& a, Str path, u32 up = 0) {      // as made by Clean; ~0 if there is none
    for (size_t i = 0; i < path.size();) {
        size_t s = i;
        while (i < path.size() && path[i] != '\\') i++;
        if (i > s && (up = Lookup(a, up, path.substr(s, i - s))) == 0) return ~0u;
        i++;
    }
    return up;
}
static u32 FindRaw(const Archive& a, Str path) {       // the same for a name as it is in the archive; 0 if there is none
    u32 up = 0;
    wchar_t part[256];
    for (size_t i = 0; i < path.size(); i++) {
        size_t s = i;
        while (i < path.size() && path[i] != '\\' && path[i] != '/') i++;
        Str c = Clean(path.substr(s, i - s), part);
        if (c.size() && (up = Lookup(a, up, c)) == 0) return 0;
    }
    return up;
}
static u32 Enter(Archive& a, Str path, bool dir) {     // 0 if the name is of no use
    u32 up = 0;
    wchar_t buf[256], part[256];
    size_t i = 0, total = 0;
    Str leaf{};
    auto take = [&](wchar_t (&to)[256]) {       // the next part that is one
        while (i < path.size()) {
            size_t s = i;
            while (i < path.size() && path[i] != '\\' && path[i] != '/') i++;
            Str c = Clean(path.substr(s, i - s), to);
            i++;
            if (c.size()) return c;
        }
        return Str{};
    };
    leaf = take(part);
    if (leaf.empty()) return 0;
    for (;;) {
        total += leaf.size() + 1;
        if (total > 700) return 0;              // longer than anything here can deal with
        wchar_t keep[256];
        Str more = take(keep);
        if (more.empty()) break;
        u32 x = Lookup(a, up, leaf);
        if (x && !a.items[x].dir) x = Lookup(a, up, leaf = {buf, (size_t)swprintf_s(buf, L"%.*s_", (int)Min(leaf.size(), (size_t)254), leaf.data())});
        if (x && !a.items[x].dir) return 0;
        up = x ? x : Insert(a, up, leaf, true);
        memcpy(part, keep, sizeof part);
        leaf = {part, more.size()};
    }
    u32 x = Lookup(a, up, leaf);
    if (!x) return Insert(a, up, leaf, dir);
    // The same name again: the later one counts. If only the case differs, both do.
    if (a.items[x].dir == dir && (dir || a.Name(a.items[x]) == leaf)) return x;
    int stem = (int)leaf.rfind(L'.');
    if (stem <= 0 || dir) stem = (int)leaf.size();
    stem = Min(stem, 200);
    for (int k = 2; k < 1000; k++) {
        Str other{buf, (size_t)_snwprintf_s(buf, _TRUNCATE, L"%.*s (%d)%.*s", stem, leaf.data(), k, (int)Min(leaf.size() - stem, (size_t)40), leaf.data() + stem)};
        if (!Lookup(a, up, other)) return Insert(a, up, other, dir);
    }
    return 0;
}
// Folders get the size of all in them, and the newest time there if they have none.
static void AddUp(Archive& a) {
    for (Item& x : a.items) if (x.dir) x.size = 0;
    for (int i = a.items.n; i-- > 1;) {
        Item &x = a.items[i], &up = a.items[x.up];
        up.size += x.size;
        if (up.at == ~0u && x.time > up.time) up.time = x.time;
    }
}
static u64 UnixTime(int64_t s, u32 ns) { return s < -11644473600ll || s > 900000000000ll ? 0 : (u64)(s + 11644473600ll) * 10000000 + ns / 100; }

// ----------------------------------------------------------------------- zip
static u64 DosTime(u16 date, u16 time) {
    FILETIME local, ft;
    if (!date || !DosDateTimeToFileTime(date, time, &local) || !LocalFileTimeToFileTime(&local, &ft)) return 0;
    return (u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
}
static void ZipName(const u8* p, int n, bool utf8, Arr<wchar_t>& out) {
    out.Clear();
    if (!n) return;
    int k = MultiByteToWideChar(CP_UTF8, utf8 ? 0 : MB_ERR_INVALID_CHARS, (const char*)p, n, out.Grow(n), n);
    if (!k) k = MultiByteToWideChar(CP_OEMCP, 0, (const char*)p, n, out.data, n);      // before there was a flag for UTF-8, not all programs that used it said so
    out.n = k;
}
struct ZipRec { u32 at, item; u16 flags; u64 off, size, packed; };       // at: its record in the list. item: 0 if its name is of no use
struct ZipMap { Arr<u8> list, comment; Arr<ZipRec> recs; u64 begin; };      // begin: where the list is in the file
static ArcError ListZip(Archive& a, Bytes& f, ZipMap* map = nullptr) {
    // The end holds the way to the list. A comment may follow it.
    u32 tail = (u32)Min(f.size, (u64)65557 + 20);
    if (tail < 22) return ArcError::NotOne;
    u8* t = (u8*)malloc(tail);
    if (!t || f.Read(f.size - tail, t, tail) != tail) { free(t); return ArcError::Damaged; }
    int e = -1;
    for (int i = (int)tail - 22; i >= 0; i--) if (U32(t + i) == 0x06054B50 && i + 22 + U16(t + i + 20) <= (int)tail) { e = i; break; }
    if (e < 0) { free(t); return ArcError::NotOne; }
    u64 end = f.size - tail + e, count = U16(t + e + 10), size = U32(t + e + 12), off = U32(t + e + 16);
    bool split = U16(t + e + 4) && U16(t + e + 4) != 0xFFFF;
    if (e >= 20 && U32(t + e - 20) == 0x07064B50) {
        u8 b[56];
        u64 at = U64(t + e - 12);
        if (f.Read(at, b, 56) != 56 || U32(b) != 0x06064B50) { at = end >= 76 ? end - 76 : 0; if (f.Read(at, b, 56) != 56) b[0] = 0; }
        if (U32(b) == 0x06064B50) { end = at; count = U64(b + 32); size = U64(b + 40); off = U64(b + 48); }
    }
    if (map && U16(t + e + 20)) memcpy(map->comment.Grow(U16(t + e + 20)), t + e + 22, U16(t + e + 20));
    free(t);
    if (split) return ArcError::Odd;
    if (size > end || size > 1u << 30) return ArcError::Damaged;
    // Something may have been put in front, such as a program that unpacks it. Then all places are off by as much.
    u64 list = end - size, shift = list - off;
    u8 sig[4];
    if (count && (f.Read(list, sig, 4) != 4 || U32(sig) != 0x02014B50)) {
        list = off;
        shift = 0;
        if (f.Read(list, sig, 4) != 4 || U32(sig) != 0x02014B50) return ArcError::Damaged;
        size = Min(size, f.size - list);
    }
    u8* c = (u8*)malloc((size_t)size + 1);
    if (!c) return ArcError::Damaged;
    if (f.Read(list, c, (u32)size) != size) { free(c); return ArcError::Damaged; }
    Arr<wchar_t> name;
    u32 nth = 0;
    const u8 *p = c, *stop = c + size;
    while (stop - p >= 46 && U32(p) == 0x02014B50) {
        int n = U16(p + 28), xn = U16(p + 30), cn = U16(p + 32);
        if (stop - p < 46 + n + xn + cn) break;
        Item v{};
        u32 made = U16(p + 4), attr = U32(p + 38);
        v.flags = U16(p + 8);
        v.method = U16(p + 10);
        v.stamp = U16(p + 12);
        v.time = DosTime(U16(p + 14), v.stamp);
        v.crc = U32(p + 16);
        v.packed = U32(p + 20);
        v.size = U32(p + 24);
        v.off = U32(p + 42);
        v.locked = v.flags & 1;
        v.at = nth++;
        const u8* raw = p + 46;
        ZipName(raw, n, v.flags & 0x800, name);
        for (const u8 *x = raw + n, *xe = x + xn; xe - x >= 4;) {
            int id = U16(x), k = U16(x + 2);
            const u8* d = x + 4;
            if (xe - d < k) break;
            if (id == 1) {
                const u8* q = d;
                for (u64* w : {&v.size, &v.packed, &v.off}) if (*w == 0xFFFFFFFF && d + k - q >= 8) { *w = U64(q); q += 8; }
            }
            if (id == 0x5455 && k >= 5 && d[0] & 1) v.time = UnixTime((int32_t)U32(d + 1), 0);
            if (id == 0x000A && k >= 32 && U16(d + 4) == 1 && U64(d + 8)) v.time = U64(d + 8);
            if (id == 0x7075 && k > 5 && U32(d + 1) == Crc(0, raw, n)) ZipName(d + 5, k - 5, true, name);
            if (id == 0x9901 && k >= 7 && v.method == 99) { v.aes = d[4]; v.method = U16(d + 5); v.aes_crc = U16(d) == 1; }
            x = d + k;
        }
        v.off += shift;
        bool dir = name.n && (name[name.n - 1] == '/' || (name[name.n - 1] == '\\' && !v.size));
        if (!v.size && !(made >> 8) && attr & FILE_ATTRIBUTE_DIRECTORY) dir = true;
        v.link = !dir && made >> 8 == 3 && (attr >> 16 & 0xF000) == 0xA000;
        u32 i = Enter(a, {name.data, (size_t)name.n}, dir);
        if (map) map->recs.Push({u32(p - c), i, v.flags, v.off, v.size, v.packed});
        if (i) {
            Item& it = a.items[i];
            Item was = it;
            it = v;
            it.name = was.name;
            it.len = was.len;
            it.up = was.up;
            it.first = was.first;
            it.next = was.next;
            it.dir = dir;
            if (dir) it.size = 0;
        }
        p = raw + n + xn + cn;
    }
    a.cut = nth < count && nth != (count & 0xFFFF);
    name.Free();
    if (map) { map->begin = list; if (size) memcpy(map->list.Grow((int)size), c, (size_t)size); }
    free(c);
    return ArcError::None;
}

// The three ways a password may have been turned into bytes. The old kind of encryption never said which.
static int WordBytes(const wchar_t* word, int way, char (&out)[512]) {
    static const UINT pages[] = {CP_UTF8, CP_ACP, CP_OEMCP};
    int n = WideCharToMultiByte(pages[way], 0, word, -1, out, 512, nullptr, nullptr);
    return n > 0 ? n - 1 : 0;
}

// AES as zip has it: what is encrypted is a counter, and the contents are mixed with that.
struct AesPad {
    u64 counter = 0;
    u8 pad[4096];
    u32 at = sizeof pad;
    bool Mix(BCRYPT_KEY_HANDLE key, u8* p, u32 n) {
        for (u32 i = 0; i < n; i++) {
            if (at == sizeof pad) {
                memset(pad, 0, sizeof pad);
                for (u32 k = 0; k < sizeof pad; k += 16) { counter++; memcpy(pad + k, &counter, 8); }
                ULONG z;
                if (BCryptEncrypt(key, pad, sizeof pad, nullptr, nullptr, 0, pad, sizeof pad, &z, 0) < 0) return false;
                at = 0;
            }
            p[i] ^= pad[at++];
        }
        return true;
    }
};
static bool AesKey(u8* bytes, u32 n, BCRYPT_ALG_HANDLE& alg, BCRYPT_KEY_HANDLE& key) {
    return BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) >= 0 &&
           BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof BCRYPT_CHAIN_MODE_ECB, 0) >= 0 &&
           BCryptGenerateSymmetricKey(alg, &key, nullptr, 0, bytes, n, 0) >= 0;
}
struct ZipFeed final : Feed {
    Bytes* f = nullptr;
    u64 at = 0, left = 0;
    bool old_kind = false, broken = false;
    u32 k0 = 0, k1 = 0, k2 = 0;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    BCRYPT_HASH_HANDLE mac = nullptr;
    AesPad pad;

    ~ZipFeed() { Lock(); }
    void Lock() {
        if (key) BCryptDestroyKey(key);
        if (mac) BCryptDestroyHash(mac);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
        key = nullptr;
        mac = nullptr;
        alg = nullptr;
    }
    static u32 Turn(u32 c, u8 b) { return ~Crc(~c, &b, 1); }
    void Stir(u8 b) { k0 = Turn(k0, b); k1 = (k1 + (k0 & 255)) * 134775813 + 1; k2 = Turn(k2, u8(k1 >> 24)); }
    void Undo(u8* p, u32 n) { for (u32 i = 0; i < n; i++) { u32 t = (k2 | 2) & 0xFFFF; p[i] ^= u8(t * (t ^ 1) >> 8); Stir(p[i]); } }

    // Finds where the contents begin, and tries the password if there is one.
    ArcError Open(Bytes* file, const Item& x, const wchar_t* word) {
        u8 h[30], b[32];
        f = file;
        if (f->Read(x.off, h, 30) != 30 || U32(h) != 0x04034B50) return ArcError::Damaged;
        at = x.off + 30 + U16(h + 26) + U16(h + 28);
        left = x.packed;
        if (left > f->size || at > f->size - left) return ArcError::Damaged;
        if (!x.locked) return ArcError::None;
        if (x.flags & 0x40 || x.method == 99) return ArcError::NoCrypt;
        if (!word) return ArcError::Password;
        char w[512], before[512] = "";
        for (int way = 0; way < 3; way++) {
            int n = WordBytes(word, way, w);
            if (way && !strcmp(w, before)) continue;
            strcpy_s(before, w);
            if (!x.aes) {
                if (left < 12 || f->Read(at, b, 12) != 12) return ArcError::Damaged;
                k0 = 0x12345678; k1 = 0x23456789; k2 = 0x34567890;
                for (int i = 0; i < n; i++) Stir((u8)w[i]);
                Undo(b, 12);
                if (b[11] != x.crc >> 24 && !(x.flags & 8 && b[11] == x.stamp >> 8)) continue;
                old_kind = true;
                at += 12;
                left -= 12;
                return ArcError::None;
            }
            if (x.aes > 3) return ArcError::NoCrypt;
            u32 kn = 8 + x.aes * 8, sn = kn / 2;
            u8 keys[66];
            if (left < sn + 12 || f->Read(at, b, sn + 2) != sn + 2) return ArcError::Damaged;
            BCRYPT_ALG_HANDLE sha = nullptr;
            bool ok = BCryptOpenAlgorithmProvider(&sha, BCRYPT_SHA1_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) >= 0 &&
                      BCryptDeriveKeyPBKDF2(sha, (u8*)w, n, b, sn, 1000, keys, kn * 2 + 2, 0) >= 0;
            if (ok && !memcmp(keys + kn * 2, b + sn, 2)) {
                ok = BCryptCreateHash(sha, &mac, nullptr, 0, keys + kn, kn, 0) >= 0 && AesKey(keys, kn, alg, key);
                BCryptCloseAlgorithmProvider(sha, 0);       // the hash keeps what it needs
                SecureZeroMemory(keys, sizeof keys);
                if (!ok) return ArcError::NoCrypt;
                at += sn + 2;
                left -= sn + 12;
                return ArcError::None;
            }
            if (sha) BCryptCloseAlgorithmProvider(sha, 0);
            if (!ok) return ArcError::NoCrypt;
        }
        return ArcError::Wrong;
    }
    u32 More(u8* to, u32 n) override {
        n = (u32)Min((u64)n, left);
        if (!n) return 0;
        u32 got = f->Read(at, to, n);
        if (got != n) broken = true;
        at += got;
        left -= got;
        if (old_kind) Undo(to, got);
        if (key) {
            BCryptHashData(mac, to, got, 0);
            if (!pad.Mix(key, to, got)) { broken = true; return 0; }
        }
        return got;
    }
    // Once everything has been read: is it what was put in?
    bool Sound() {
        if (broken) return false;
        if (!mac) return true;
        u8 skip[512], have[20], want[10];
        while (left) if (!More(skip, sizeof skip)) return false;
        return BCryptFinishHash(mac, have, 20, 0) >= 0 && f->Read(at, want, 10) == 10 && !memcmp(have, want, 10);
    }
};

// ------------------------------------------------------ Windows' own library
struct archive;
struct archive_entry;
// On 32-bit Windows this library is built with __stdcall, unlike libarchive elsewhere.
using LaRead = SSIZE_T(__stdcall*)(archive*, void*, const void**);
using LaSkip = int64_t(__stdcall*)(archive*, void*, int64_t);
using LaSeek = int64_t(__stdcall*)(archive*, void*, int64_t, int);
#define LA(X) \
    X(archive*, read_new, ()) X(int, read_free, (archive*)) X(int, read_next_header, (archive*, archive_entry**)) \
    X(SSIZE_T, read_data, (archive*, void*, size_t)) X(int, read_set_read_callback, (archive*, LaRead)) X(int, read_set_skip_callback, (archive*, LaSkip)) \
    X(int, read_set_seek_callback, (archive*, LaSeek)) X(int, read_set_callback_data, (archive*, void*)) X(int, read_append_callback_data, (archive*, void*)) \
    X(int, read_open1, (archive*)) X(int, read_has_encrypted_entries, (archive*)) X(int, format, (archive*)) X(int, filter_code, (archive*, int)) \
    X(const char*, entry_pathname, (archive_entry*)) X(const wchar_t*, entry_pathname_w, (archive_entry*)) X(int64_t, entry_size, (archive_entry*)) \
    X(int, entry_size_is_set, (archive_entry*)) X(int64_t, entry_mtime, (archive_entry*)) X(long, entry_mtime_nsec, (archive_entry*)) \
    X(unsigned short, entry_filetype, (archive_entry*)) X(const char*, entry_hardlink, (archive_entry*)) X(const wchar_t*, entry_hardlink_w, (archive_entry*)) \
    X(int, entry_is_encrypted, (archive_entry*)) X(int, read_set_format_option, (archive*, const char*, const char*, const char*))
static struct Library {
#define X(r, name, args) r(__stdcall* name) args;
    LA(X)
#undef X
    int(__stdcall* filters[10])(archive*);        // only those the library does itself: for the others it would look for a program to run
    int(__stdcall* formats[14])(archive*);
    int filters_n, formats_n;
    bool ok;
} la;
static bool HasLibrary() {
    static SRWLOCK lock = SRWLOCK_INIT;
    static bool tried;
    AcquireSRWLockExclusive(&lock);
    if (!tried) {
        tried = true;
        if (HMODULE m = LoadLibraryExW(L"archiveint.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
            la.ok = true;
#define X(r, name, args) la.ok &= (la.name = (r(__stdcall*) args)GetProcAddress(m, "archive_" #name)) != nullptr;
            LA(X)
#undef X
            static const char* filters[] = {"gzip", "bzip2", "xz", "lzma", "lzip", "zstd", "lz4", "compress"};
            static const char* formats[] = {"7zip", "rar", "rar5", "tar", "gnutar", "cab", "iso9660", "lha", "cpio", "xar", "ar", "zip", "raw"};
            char b[64];
            for (const char* s : filters) {
                sprintf_s(b, "archive_read_support_filter_%s", s);
                auto f = (int(__stdcall*)(archive*))GetProcAddress(m, b);
                archive* t = la.ok && f ? la.read_new() : nullptr;
                if (!t) continue;
                if (f(t) == 0) la.filters[la.filters_n++] = f;
                la.read_free(t);
            }
            for (const char* s : formats) {
                sprintf_s(b, "archive_read_support_format_%s", s);
                if (auto f = (int(__stdcall*)(archive*))GetProcAddress(m, b)) la.formats[la.formats_n++] = f;
            }
        }
    }
    bool ok = la.ok;
    ReleaseSRWLockExclusive(&lock);
    return ok;
}

struct Reader {         // one run through an archive
    struct Part { Bytes* b; u64 at; u8* buf; } parts[64];
    int n;
    archive* a;

    static constexpr u32 kBuf = 1 << 18;
    static SSIZE_T __stdcall Read(archive*, void* ctx, const void** out) {
        Part& p = *(Part*)ctx;
        u32 got = p.b->Read(p.at, p.buf, kBuf);
        p.at += got;
        *out = p.buf;
        return got;
    }
    static int64_t __stdcall Skip(archive*, void* ctx, int64_t n) {
        Part& p = *(Part*)ctx;
        u64 k = Min((u64)Max(n, (int64_t)0), p.b->size - Min(p.at, p.b->size));
        p.at += k;
        return (int64_t)k;
    }
    static int64_t __stdcall Seek(archive*, void* ctx, int64_t off, int whence) {
        Part& p = *(Part*)ctx;
        int64_t to = off + (whence == SEEK_CUR ? (int64_t)p.at : whence == SEEK_END ? (int64_t)p.b->size : 0);
        if (to < 0) return -30;
        p.at = (u64)to;
        return to;
    }
    void Add(Bytes* b) { if (n < 64) parts[n++] = {b, 0, nullptr}; }
    bool Open(bool seeks = true, bool unchecked = false) {
        if (!HasLibrary() || (a = la.read_new()) == nullptr) return false;
        for (int i = 0; i < la.filters_n; i++) la.filters[i](a);
        for (int i = 0; i < la.formats_n; i++) la.formats[i](a);
        if (unchecked) la.read_set_format_option(a, "zip", "ignorecrc32", "1");
        la.read_set_read_callback(a, Read);
        if (seeks) { la.read_set_skip_callback(a, Skip); la.read_set_seek_callback(a, Seek); }
        for (int i = 0; i < n; i++) {
            parts[i].buf = (u8*)malloc(kBuf);
            if (!parts[i].buf) return false;
            if (i) la.read_append_callback_data(a, &parts[i]); else la.read_set_callback_data(a, &parts[i]);
        }
        return la.read_open1(a) >= -20;
    }
    void Close(bool files) {
        if (a) la.read_free(a);
        for (int i = 0; i < n; i++) { free(parts[i].buf); if (files) parts[i].b->Close(); }
        a = nullptr;
        n = 0;
    }
};

bool DecodeSeven(Bytes* packed, Arr<u8>& out, u64 max) {
    Reader r{};
    archive_entry* e = nullptr;
    r.Add(packed);
    bool ok = r.Open() && la.read_next_header(r.a, &e) >= -20;
    int64_t size = ok ? la.entry_size(e) : 0;
    ok = ok && size > 0 && (u64)size <= max;
    if (ok) {
        u8* p = out.Grow((int)size);
        int64_t at = 0;
        while (at < size) { SSIZE_T k = la.read_data(r.a, p + at, (size_t)(size - at)); if (k <= 0) break; at += k; }
        ok = at == size;
        u8 more;
        if (ok) ok = la.read_data(r.a, &more, 1) == 0;      // the checksum is only looked at once everything is out
    }
    r.Close(false);
    return ok;
}

// All files that make up an archive, and the encryption off if there is any.
struct Source { Reader r; Bytes *disk, *plain; };
static void CloseSource(Source& s) {
    if (s.r.a) la.read_free(s.r.a);
    for (int i = 0; i < s.r.n; i++) { free(s.r.parts[i].buf); if (i) s.r.parts[i].b->Close(); }
    if (s.plain) s.plain->Close();
    if (s.disk) s.disk->Close();
    s = {};
}
static ArcError OpenSource(const Archive& a, const wchar_t* word, Source& s) {
    if (!HasLibrary()) return ArcError::Odd;
    s.disk = OpenDisk(a.file);
    if (!s.disk) return ArcError::Missing;
    if (a.kind == Kind::Seven) {
        ArcError err;
        s.plain = OpenSeven(s.disk, word, err);
        if (!s.plain && err != ArcError::None) return err;
    }
    s.r.Add(s.plain ? s.plain : s.disk);
    if (a.kind == Kind::Rar) {      // name.part1.rar, name.part2.rar... or name.rar, name.r00, name.r01...
        wchar_t p[kMaxPath];
        size_t n = wcslen(a.file);
        if (n > 5 && n < kMaxPath - 4) {
            wcscpy_s(p, a.file);
            size_t digit = n - 5, k = 0;
            while (digit - k > 0 && p[digit - k] >= '0' && p[digit - k] <= '9') k++;
            bool parts = k && k < 6 && digit - k >= 5 && !_wcsnicmp(p + digit - k - 4, L".part", 5);
            if (parts && _wtoi(p + digit - k + 1) != 1) parts = false, k = 0;
            for (int i = 2; i < 64; i++) {
                if (parts) swprintf_s(p + digit - k + 1, kMaxPath - (digit - k + 1), L"%0*d%s", (int)k, i, a.file + n - 4);
                else swprintf_s(p + n - 2, 3, L"%02d", i - 2);
                Bytes* b = FileAt(p) ? OpenDisk(p) : nullptr;
                if (!b) break;
                s.r.Add(b);
            }
        }
    }
    return s.r.Open() ? ArcError::None : ArcError::NotOne;
}

static void EntryName(archive* a, archive_entry* e, bool link, Arr<wchar_t>& out) {
    // Some formats store UTF-16, which the library passes on. Others store bytes, for which it would need a locale to
    // make sense of. They are most often UTF-8.
    int family = la.format(a) & 0xFF0000;
    bool wide = family == 0xE0000 || family == 0xD0000 || family == 0x100000 || family == 0xC0000 || family == 0xA0000;
    const char* s = link ? la.entry_hardlink(e) : la.entry_pathname(e);
    out.Clear();
    if (s && !wide) {
        int n = (int)strlen(s), k = n ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, n, out.Grow(n), n) : 0;
        out.n = k;
        if (k || !n) return;
    }
    const wchar_t* w = link ? la.entry_hardlink_w(e) : la.entry_pathname_w(e);
    if (w) { int n = (int)wcslen(w); memcpy(out.Grow(n), w, n * sizeof(wchar_t)); return; }
    if (s) { int n = (int)strlen(s); out.n = n ? MultiByteToWideChar(CP_ACP, 0, s, n, out.Grow(n), n) : 0; }
}
// The name of the file in a.txt.gz, or of the folder that a.tar.gz deserves.
static Str Stem(Str file) {
    size_t slash = file.rfind(L'\\');
    if (slash != Str::npos) file = file.substr(slash + 1);
    for (int i = 0; i < 2; i++) {
        size_t dot = file.rfind(L'.');
        if (dot == Str::npos || !dot) break;
        bool more = !i && HasExt(file.substr(dot + 1), L" gz bz2 xz zst lzma z 001 ");
        file = file.substr(0, dot);
        size_t next = file.rfind(L'.');
        if (!more || next == Str::npos || !IsArchive(file)) break;
    }
    return file;
}

static ArcError ListOther(Archive& a, const wchar_t* word) {
    Source s{};
    ArcError err = OpenSource(a, word, s);
    if (err != ArcError::None) { CloseSource(s); return err; }
    archive_entry* e = nullptr;
    Arr<wchar_t> name;
    u32 nth = 0;
    int r;
    while ((r = la.read_next_header(s.r.a, &e)) >= -20) {
        if (r == 1) break;          // the end
        if (r == -10) continue;
        Item v{};
        v.at = nth++;
        u16 type = la.entry_filetype(e) & 0170000;
        bool dir = type == 0040000;
        v.link = type == 0120000;
        v.locked = la.entry_is_encrypted(e) || (s.plain && !dir);
        v.vague = !dir && !la.entry_size_is_set(e);
        v.size = dir || v.vague ? 0 : (u64)Max(la.entry_size(e), (int64_t)0);
        v.time = UnixTime(la.entry_mtime(e), (u32)la.entry_mtime_nsec(e));
        if ((la.format(s.r.a) & 0xFF0000) == 0x90000) {        // any file at all would do for this, so it has to be packed at least
            if (nth > 1 || !la.filter_code(s.r.a, 0)) { err = ArcError::NotOne; break; }
            Str stem = Stem(a.key);
            a.raw = true;
            v.vague = true;
            v.time = a.time;
            memcpy((name.Clear(), name.Grow((int)stem.size())), stem.data(), stem.size() * sizeof(wchar_t));
            if (a.size <= 16 << 20) {       // quick enough to find out
                if (u8* b = (u8*)malloc(1 << 18)) { SSIZE_T k; while ((k = la.read_data(s.r.a, b, 1 << 18)) > 0) v.size += k; v.vague = k < 0; free(b); }
            }
        } else {
            u32 hard = 0;
            if (la.entry_hardlink(e) || la.entry_hardlink_w(e)) {
                EntryName(s.r.a, e, true, name);
                hard = FindRaw(a, {name.data, (size_t)name.n});
                if (!hard || a.items[hard].dir) { hard = 0; v.link = true; }
                else { v.size = a.items[hard].size; v.locked = a.items[hard].locked; if (a.items[hard].hard) hard = a.items[hard].hard; }
            }
            v.hard = hard;
            EntryName(s.r.a, e, false, name);
        }
        if (u32 i = Enter(a, {name.data, (size_t)name.n}, dir)) {
            Item& it = a.items[i];
            if (v.hard == i) continue;
            it.at = v.at;
            it.hard = v.hard;
            it.link = v.link;
            it.locked = v.locked;
            it.vague = v.vague;
            it.size = v.size;
            it.time = v.time;
        }
    }
    if (r < -20 && err == ArcError::None) {
        a.cut = true;
        if (!nth) err = la.read_has_encrypted_entries(s.r.a) == 1 ? ArcError::NoCrypt : s.plain ? ArcError::Wrong : ArcError::NotOne;
    }
    if (a.kind == Kind::Rar && !nth && err == ArcError::None && la.read_has_encrypted_entries(s.r.a) == 1) err = ArcError::NoCrypt;
    name.Free();
    CloseSource(s);
    return err;
}

// ----------------------------------------------------------------- passwords
struct Word { wchar_t *key, *word; };
static Arr<Word> s_words;
static SRWLOCK s_words_lock = SRWLOCK_INIT;
static void Wipe(wchar_t* p) { if (p) { SecureZeroMemory(p, wcslen(p) * sizeof(wchar_t)); free(p); } }

static wchar_t* WordFor(const wchar_t* key) {       // a copy, or null
    wchar_t* w = nullptr;
    AcquireSRWLockShared(&s_words_lock);
    for (Word& x : s_words) if (!_wcsicmp(x.key, key)) w = _wcsdup(x.word);
    ReleaseSRWLockShared(&s_words_lock);
    return w;
}
void SetPassword(const wchar_t* key, const wchar_t* word) {
    AcquireSRWLockExclusive(&s_words_lock);
    for (int i = s_words.n; i--;) if (!_wcsicmp(s_words[i].key, key)) { free(s_words[i].key); Wipe(s_words[i].word); s_words.Remove(i); }
    if (word) s_words.Push({_wcsdup(key), _wcsdup(word)});
    ReleaseSRWLockExclusive(&s_words_lock);
}

// ------------------------------------------------------------------- opening
static Archive* s_open[6];      // the ones used last, newest first
static SRWLOCK s_open_lock = SRWLOCK_INIT, s_reading = SRWLOCK_INIT;

static Archive* Known(const wchar_t* key, u64 size, u64 time) {
    Archive* found = nullptr;
    AcquireSRWLockExclusive(&s_open_lock);
    for (int i = 0; i < (int)ARRAYSIZE(s_open); i++) {
        Archive* a = s_open[i];
        if (!a || a->size != size || a->time != time || _wcsicmp(a->key, key)) continue;
        memmove(s_open + 1, s_open, i * sizeof s_open[0]);
        s_open[0] = found = a;
        InterlockedIncrement(&a->refs);
        break;
    }
    ReleaseSRWLockExclusive(&s_open_lock);
    return found;
}
static bool Stat(const wchar_t* path, u64& size, u64& time) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    wchar_t* p = Long(path);
    bool ok = GetFileAttributesExW(p, GetFileExInfoStandard, &d) && !(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    free(p);
    size = (u64)d.nFileSizeHigh << 32 | d.nFileSizeLow;
    time = (u64)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime;
    return ok;
}
static ArcError OpenArchive(const wchar_t* file, const wchar_t* key, Archive*& out) {
    u64 size, time;
    out = nullptr;
    if (!Stat(file, size, time)) return ArcError::Missing;
    if ((out = Known(key, size, time)) != nullptr) return ArcError::None;
    // One at a time: whoever wants the same one can then have it for free.
    AcquireSRWLockExclusive(&s_reading);
    ArcError err = ArcError::None;
    if ((out = Known(key, size, time)) == nullptr) {
        Archive* a = (Archive*)calloc(1, sizeof(Archive));
        if (!a) abort();
        a->refs = 2;            // the caller's, and that of the list
        a->file = _wcsdup(file);
        a->key = _wcsdup(key);
        a->size = size;
        a->time = time;
        auto clear = [&] {
            a->items.Clear();
            a->names.Clear();
            a->hash.Clear();
            Item root{};
            root.dir = true;
            root.at = ~0u;
            a->items.Push(root);
        };
        clear();
        Disk* d = OpenDisk(file);
        u8 head[8] = {};
        if (!d) err = ArcError::Missing;
        else {
            d->Read(0, head, 8);
            a->size = size;
            if (!memcmp(head, "7z\xBC\xAF\x27\x1C", 6)) a->kind = Kind::Seven;
            else if (!memcmp(head, "Rar!\x1A\x07", 6)) a->kind = Kind::Rar;
            else if ((err = ListZip(*a, *d)) == ArcError::NotOne || err == ArcError::Damaged) {      // the library may still find something in half a zip
                a->kind = Kind::Other;
                clear();
            }
            d->Close();
        }
        if (d && a->kind != Kind::Zip) {
            wchar_t* word = WordFor(key);
            ArcError was = err;
            err = ListOther(*a, word);
            if (err == ArcError::NotOne && was == ArcError::Damaged) err = was;
            if (err == ArcError::Password && word) err = ArcError::Wrong;
            if (err == ArcError::Wrong) SetPassword(key, nullptr);
            Wipe(word);
        }
        if (err == ArcError::None) {
            AddUp(*a);
            AcquireSRWLockExclusive(&s_open_lock);
            Archive* old = s_open[ARRAYSIZE(s_open) - 1];
            memmove(s_open + 1, s_open, sizeof s_open - sizeof s_open[0]);
            s_open[0] = a;
            ReleaseSRWLockExclusive(&s_open_lock);
            Drop(old);
            out = a;
        } else { a->refs = 1; Drop(a); }
    }
    ReleaseSRWLockExclusive(&s_reading);
    return err;
}

// ----------------------------------------------------------------- unpacking
// Where one file goes: to the disk, or its beginning to memory.
struct Out final : Drain {
    HANDLE h = INVALID_HANDLE_VALUE;
    u8* mem = nullptr;
    u32 cap = 0, got = 0, crc = 0;
    u64 seen = 0, limit = ~0ull;
    volatile long* stop = nullptr;
    volatile long long* bytes = nullptr;
    ArcError err = ArcError::None;
    bool enough = false;
    bool Take(const u8* p, u32 n) override {
        if (stop && *stop) { err = ArcError::Stopped; return false; }
        if (seen + n > limit) { err = ArcError::Damaged; return false; }       // more than the archive says there is
        seen += n;
        if (mem) {
            u32 k = Min(n, cap - got);
            memcpy(mem + got, p, k);
            got += k;
            enough = got == cap;
            return !enough;
        }
        crc = Crc(crc, p, n);
        for (u32 at = 0; at < n;) {
            DWORD k = 0;
            if (!WriteFile(h, p + at, Min(n - at, 1u << 20), &k, nullptr) || !k) { DWORD e = GetLastError(); err = e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL ? ArcError::Full : ArcError::Write; return false; }
            at += k;
        }
        if (bytes) InterlockedAdd64(bytes, n);
        return true;
    }
};

// A zip with one file in it and no encryption, for the library to unpack what is not done here.
struct OneZip final : Bytes {
    ZipFeed* feed;
    u8 head[64];
    u32 head_n;
    u32 Read(u64 at, void* to, u32 n) override {
        if (at < head_n) { n = Min(n, head_n - (u32)at); memcpy(to, head + at, n); return n; }
        return feed->More((u8*)to, n);
    }
    void Close() override {}
};
static ArcError ZipByLibrary(ZipFeed& feed, const Item& x, Out& out) {
    OneZip z;
    u8* p = z.head;
    bool big = feed.left >= 0xFFFFFFFF || x.size >= 0xFFFFFFFF;
    auto put = [&](u64 v, int n) { while (n--) { *p++ = (u8)v; v >>= 8; } };
    z.feed = &feed;
    put(0x04034B50, 4); put(big ? 45 : 20, 2); put(x.flags & 6, 2); put(x.method, 2); put(0, 4); put(x.aes && !x.aes_crc ? 0 : x.crc, 4);
    put(big ? 0xFFFFFFFF : feed.left, 4); put(big ? 0xFFFFFFFF : x.size, 4); put(1, 2); put(big ? 20 : 0, 2); put('f', 1);
    if (big) { put(1, 2); put(16, 2); put(x.size, 8); put(feed.left, 8); }
    z.head_n = u32(p - z.head);
    z.size = z.head_n + feed.left;
    Reader r{};
    archive_entry* e = nullptr;
    r.Add(&z);
    ArcError err = ArcError::Odd;
    u8* buf = (u8*)malloc(1 << 18);
    // Whether it is what was put in is for the caller to find out: with the newer encryption there is no checksum to compare.
    if (buf && r.Open(false, true) && la.read_next_header(r.a, &e) >= -20) {
        err = ArcError::None;
        while (out.seen < x.size) {
            SSIZE_T k = la.read_data(r.a, buf, 1 << 18);
            if (k <= 0) { err = k == -25 && !out.seen ? ArcError::Odd : ArcError::Damaged; break; }        // said at once: a method it does not know
            if (!out.Take(buf, (u32)k)) { err = out.err; break; }
        }
    }
    free(buf);
    r.Close(false);
    return err;
}

static ArcError FromZip(Bytes* f, const Item& x, const wchar_t* word, Out& out) {
    ZipFeed* feed = ::new (malloc(sizeof(ZipFeed))) ZipFeed();
    ArcError err = feed->Open(f, x, word);
    if (!out.mem) out.limit = x.size;
    if (err == ArcError::None) {
        if (!x.method) {
            u8* buf = (u8*)malloc(1 << 18);
            if (feed->left != x.size) err = ArcError::Damaged;
            while (err == ArcError::None && feed->left) {
                u32 k = feed->More(buf, 1 << 18);
                if (!k) err = ArcError::Damaged;
                else if (!out.Take(buf, k)) err = out.err;
                if (out.enough) break;
            }
            free(buf);
        } else if (x.method == 8 || x.method == 9) {
            Inflated r = Inflate(*feed, out, x.method == 9);
            err = r == Inflated::Broken ? ArcError::Damaged : out.err;
        } else err = ZipByLibrary(*feed, x, out);
        if (err == ArcError::None && !out.enough && (out.seen != x.size || (!out.mem && (!x.aes || x.aes_crc) && out.crc != x.crc) || !feed->Sound())) err = ArcError::Damaged;
        // One in 256 wrong passwords gets past the old kind of encryption, and then only the contents tell.
        if (err == ArcError::Damaged && feed->old_kind) err = ArcError::Wrong;
    }
    feed->~ZipFeed();
    free(feed);
    return err;
}

// Goes through an archive from start to end. pick gets the place of each file in it and returns where it goes, or null;
// done gets the same Out back, with how it went. left is how many are wanted.
template <class P, class D> static ArcError FromOther(const Archive& a, const wchar_t* word, int left, P pick, D done) {
    Source s{};
    ArcError err = OpenSource(a, word, s);
    u8* buf = (u8*)malloc(1 << 18);
    archive_entry* e = nullptr;
    u32 nth = 0;
    while (err == ArcError::None && left) {
        int r = la.read_next_header(s.r.a, &e);
        if (r == -10) continue;
        if (r == 1 || r < -20) { err = ArcError::Damaged; break; }
        u32 at = nth++;
        ArcError one = ArcError::None;
        Out* out = pick(at, one);
        if (!out) { if (one != ArcError::None) err = one; continue; }
        SSIZE_T k;
        while ((k = la.read_data(s.r.a, buf, 1 << 18)) > 0) if (!out->Take(buf, (u32)k)) { one = out->err; break; }
        if (k < 0) one = s.plain ? ArcError::Wrong : la.entry_is_encrypted(e) ? ArcError::NoCrypt : ArcError::Damaged;
        left--;
        if (one == ArcError::Stopped || one == ArcError::Full || one == ArcError::Write || one == ArcError::Wrong || one == ArcError::NoCrypt) err = one;
        done(at, *out, one);
        if (k == -30 && err == ArcError::None && left) err = ArcError::Damaged;
    }
    free(buf);
    CloseSource(s);
    return err;
}

// ------------------------------------------------------------ inside another
static wchar_t s_temp[MAX_PATH];
static u32 PathHash(const wchar_t* p, u64 more) {
    u64 h = 14695981039346656037ull ^ more;
    for (; *p; p++) h = (h ^ FoldCase(*p)) * 1099511628211ull;
    return u32(h ^ h >> 32);
}
static bool TempFolder(wchar_t (&out)[kMaxPath], u32 hash) {
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    if (!s_temp[0]) {
        wchar_t t[MAX_PATH];
        DWORD n = GetTempPathW(MAX_PATH, t);
        if (n && n < MAX_PATH - 24) swprintf_s(s_temp, L"%sdirk-%lu", t, GetCurrentProcessId());
        if (s_temp[0] && !CreateDirectoryW(s_temp, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) s_temp[0] = 0;
    }
    bool ok = s_temp[0];
    ReleaseSRWLockExclusive(&lock);
    if (!ok) return false;
    swprintf_s(out, L"%s\\%08x", s_temp, hash);
    return CreateDirectoryW(out, nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}
void CleanTemp(bool end) {
    if (end) { if (s_temp[0]) EraseTree(s_temp); return; }
    wchar_t t[MAX_PATH], p[MAX_PATH + 280];
    DWORD n = GetTempPathW(MAX_PATH, t);
    if (!n || n > MAX_PATH - 24) return;
    swprintf_s(p, L"%sdirk-*", t);
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW(p, &d);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        // Named after the program that made it. If that is gone, nobody needs it any more.
        const wchar_t* id = d.cFileName + 5;
        size_t k = wcsspn(id, L"0123456789");
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !k || id[k]) continue;
        DWORD pid = wcstoul(id, nullptr, 10), code = 0;
        HANDLE q = pid == GetCurrentProcessId() ? nullptr : OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        bool runs = q ? GetExitCodeProcess(q, &code) && code == STILL_ACTIVE : pid == GetCurrentProcessId() ? false : GetLastError() == ERROR_ACCESS_DENIED;
        if (q) CloseHandle(q);
        if (runs) continue;
        swprintf_s(p, L"%s%s", t, d.cFileName);
        EraseTree(p);
    } while (FindNextFileW(h, &d));
    FindClose(h);
}

// Windows notes where a file was downloaded from, and warns before starting it. What comes out of an archive is no safer.
struct Zone { u8 data[4096]; DWORD n; };
static void ReadZone(const wchar_t* file, Zone& z) {
    wchar_t* p = Long(file);
    size_t n = wcslen(p) + 18;
    wchar_t* s = (wchar_t*)malloc(n * sizeof(wchar_t));
    z.n = 0;
    if (s) {
        swprintf_s(s, n, L"%s:Zone.Identifier", p);
        HANDLE h = CreateFileW(s, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) { if (!ReadFile(h, z.data, sizeof z.data, &z.n, nullptr)) z.n = 0; CloseHandle(h); }
    }
    free(s);
    free(p);
}
static void WriteZone(const wchar_t* path, const Zone& z) {     // path as made by Long
    if (!z.n) return;
    size_t n = wcslen(path) + 18;
    wchar_t* s = (wchar_t*)malloc(n * sizeof(wchar_t));
    if (!s) return;
    swprintf_s(s, n, L"%s:Zone.Identifier", path);
    HANDLE h = CreateFileW(s, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD k;
    if (h != INVALID_HANDLE_VALUE) { WriteFile(h, z.data, z.n, &k, nullptr); CloseHandle(h); }
    free(s);
}

static bool Begin(Out& o, const wchar_t* path, u64 size) {
    o.h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (o.h == INVALID_HANDLE_VALUE) { DWORD e = GetLastError(); o.err = e == ERROR_DISK_FULL ? ArcError::Full : ArcError::Write; return false; }
    if (size > 1 << 20) { FILE_ALLOCATION_INFO i; i.AllocationSize.QuadPart = (LONGLONG)size; SetFileInformationByHandle(o.h, FileAllocationInfo, &i, sizeof i); }      // in one piece
    return true;
}
static void Finish(Out& o, const wchar_t* path, u64 time, bool ok, const Zone& z) {
    FILETIME t{(DWORD)time, DWORD(time >> 32)};
    CloseHandle(o.h);
    o.h = INVALID_HANDLE_VALUE;
    if (!ok) { DeleteFileW(path); return; }
    WriteZone(path, z);
    if (!time) return;
    HANDLE h = CreateFileW(path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);      // after the other stream, which would change it
    if (h != INVALID_HANDLE_VALUE) { SetFileTime(h, nullptr, nullptr, &t); CloseHandle(h); }
}

static ArcError One(const Archive& a, u32 item, Out& out) {
    if (a.items[item].hard) item = a.items[item].hard;
    const Item& x = a.items[item];
    if (x.dir || x.link) return ArcError::Missing;
    wchar_t* word = WordFor(a.key);
    ArcError err;
    if (x.locked && a.kind == Kind::Rar) err = ArcError::NoCrypt;
    else if (x.locked && !word) err = ArcError::Password;
    else if (a.kind == Kind::Zip) {
        Disk* d = OpenDisk(a.file);
        err = d ? FromZip(d, x, word, out) : ArcError::Missing;
        if (d) d->Close();
    } else {
        ArcError how = ArcError::Damaged;
        err = FromOther(a, word, 1, [&](u32 at, ArcError&) { return at == x.at ? &out : nullptr; }, [&](u32, Out&, ArcError e) { how = e; });
        if (err == ArcError::None) err = how;
    }
    if (out.enough) err = ArcError::None;
    if (err == ArcError::Wrong) SetPassword(a.key, nullptr);
    Wipe(word);
    return err;
}
static Str PathOf(const Archive& a, u32 item, wchar_t (&buf)[kMaxPath], u32 below = 0) {       // relative to a folder it is in
    int at = kMaxPath - 1;
    buf[at] = 0;
    for (u32 i = item; i != below && i; i = a.items[i].up) {
        Str n = a.Name(a.items[i]);
        if (i != item) buf[--at] = '\\';
        at -= (int)n.size();
        memcpy(buf + at, n.data(), n.size() * sizeof(wchar_t));
    }
    return {buf + at, size_t(kMaxPath - 1 - at)};
}
static ArcError ToTemp(const Archive& a, u32 item, wchar_t (&out)[kMaxPath], volatile long* stop = nullptr) {
    wchar_t dir[kMaxPath], buf[kMaxPath], part[kMaxPath + 32];
    const Item& x = a.items[item];
    if (!TempFolder(dir, PathHash(PathOf(a, item, buf).data(), PathHash(a.key, a.time ^ a.size)))) return ArcError::Write;
    Str n = a.Name(x);
    if (_snwprintf_s(out, _TRUNCATE, L"%s\\%.*s", dir, (int)n.size(), n.data()) < 0) return ArcError::Write;
    wchar_t* to = Long(out);
    ArcError err = ArcError::None;
    u64 size, time;
    if (!Stat(out, size, time) || (!x.vague && size != x.size)) {
        swprintf_s(part, L"\\\\?\\%s\\~%lu", dir, GetCurrentThreadId());      // seen under its name only once it is whole
        Out o;
        Zone z;
        o.stop = stop;
        ReadZone(a.file, z);
        DeleteFileW(part);
        err = Begin(o, part, x.size) ? One(a, item, o) : o.err;
        if (o.h != INVALID_HANDLE_VALUE) Finish(o, part, x.time, err == ArcError::None, z);
        if (err == ArcError::None && !MoveFileExW(part, to, MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(part);
            if (!Stat(out, size, time)) err = ArcError::Write;
        }
    }
    free(to);
    return err;
}

struct Spot { Archive* a; u32 item; wchar_t locked[kMaxPath]; };
// Follows a path into an archive, and into those inside it. folder: if it ends at an archive, then go into that.
static ArcError Locate(const wchar_t* path, bool folder, Spot& s) {
    s = {};
    int n = ArchiveAt(path);
    if (!n) return ArcError::Missing;
    wchar_t key[kMaxPath], file[kMaxPath];
    wcsncpy_s(key, path, n);
    wcscpy_s(file, key);
    ArcError err = OpenArchive(file, key, s.a);
    if (err != ArcError::None) { wcscpy_s(s.locked, key); return err; }
    for (size_t i = n; path[i];) {
        while (path[i] == '\\') i++;
        size_t b = i;
        while (path[i] && path[i] != '\\') i++;
        if (i == b) break;
        bool more = path[i] && path[i + 1];
        u32 x = s.a->items[s.item].dir ? Lookup(*s.a, s.item, {path + b, i - b}) : 0;
        if (!x) err = ArcError::Missing;
        else if (s.item = x; !s.a->items[x].dir && (more || folder)) {
            if (!IsArchive({path + b, i - b}, true)) err = ArcError::NotOne;
            else if ((err = ToTemp(*s.a, x, file)) == ArcError::None) {
                Archive* in;
                wcsncpy_s(key, path, i);
                err = OpenArchive(file, key, in);
                if (err == ArcError::None) { Drop(s.a); s.a = in; s.item = 0; }
                else wcscpy_s(s.locked, key);
            } else wcscpy_s(s.locked, s.a->key);
        }
        if (err != ArcError::None) { Drop(s.a); s.a = nullptr; return err; }
    }
    return ArcError::None;
}

// ------------------------------------------------------------------- listing
void ListArchive(Listing* l) {
    Spot s;
    l->archive = true;
    ArcError err = Locate(l->path, true, s);
    if (err != ArcError::None) {
        l->error = ERROR_BAD_FORMAT;
        l->arc = (u8)err;
        int n = (int)wcslen(s.locked) + 1;
        memcpy(l->locked.Grow(n), s.locked, n * sizeof(wchar_t));
        return;
    }
    const Archive& a = *s.a;
    l->direct = a.kind == Kind::Zip;
    l->truncated = a.cut;
    size_t end = wcslen(a.file);
    l->editable = l->direct && !a.cut && !_wcsicmp(a.file, a.key) && end > 4 && wcscmp(a.file + end - 4, L".001");       // not one inside another
    auto add = [&](u32 i) {
        const Item& x = a.items[i];
        wchar_t buf[kMaxPath];
        Str path = PathOf(a, i, buf, s.item), name = a.Name(x);
        WIN32_FIND_DATAW d{};
        size_t n = Min(name.size(), (size_t)MAX_PATH - 1);
        memcpy(d.cFileName, name.data(), n * sizeof(wchar_t));
        d.dwFileAttributes = x.dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        d.nFileSizeHigh = DWORD(x.size >> 32);
        d.nFileSizeLow = (DWORD)x.size;
        d.ftLastWriteTime = {(DWORD)x.time, DWORD(x.time >> 32)};
        Entry e = MakeEntry(d, int(path.size() - name.size()), (int)n);
        e.hidden = false;
        e.vague = x.vague;
        if (x.dir) e.sized = Entry::Sized;
        e.name = (u32)l->names.n;
        memcpy(l->names.Grow((int)path.size()), path.data(), path.size() * sizeof(wchar_t));
        l->items.Push(e);
    };
    if (!l->flat) for (u32 i = a.items[s.item].first; i; i = a.items[i].next) add(i);
    else {
        // Whatever is in a folder comes after it.
        u8* in = (u8*)calloc(a.items.n, 1);
        if (in) { in[s.item] = 1; for (int i = 1; i < a.items.n; i++) if (in[a.items[i].up] && (u32)i != s.item) { in[i] = 1; add(i); } }
        free(in);
    }
    Drop(s.a);
}

ArcError ReadPacked(const wchar_t* path, u8* to, u32 cap, u32& got, u64& size) {
    Spot s;
    got = 0;
    size = 0;
    ArcError err = Locate(path, false, s);
    if (err != ArcError::None) return err;
    Out o;
    o.mem = to;
    o.cap = cap;
    size = s.a->items[s.item].vague ? ~0ull : s.a->items[s.item].size;
    err = One(*s.a, s.item, o);
    got = o.got;
    if (!o.enough) size = got;
    Drop(s.a);
    return err;
}
ArcError UnpackTemp(const wchar_t* path, wchar_t (&out)[kMaxPath], wchar_t (&locked)[kMaxPath]) {
    Spot s;
    locked[0] = 0;
    ArcError err = Locate(path, false, s);
    if (err != ArcError::None) { wcscpy_s(locked, s.locked); return err; }
    err = ToTemp(*s.a, s.item, out);
    wcscpy_s(locked, s.a->key);
    Drop(s.a);
    return err;
}

// ---------------------------------------------------------------- many files
struct Extra { u32 item; wchar_t* to; };
struct Plan {
    Archive* a;
    Unpacking* u;
    Arr<wchar_t*> to;           // for each item
    Arr<Extra> again, folders;  // the same contents once more
    Arr<u32> files;
    u64 total;
    bool locked;
    const wchar_t* word;
    Zone zone;
    Disk* disk;
    volatile LONG next, bad, odd, wrong, good, err;
};
static wchar_t* Join(const wchar_t* dir, Str name) {
    size_t n = wcslen(dir);
    wchar_t* p = (wchar_t*)malloc((n + name.size() + 2) * sizeof(wchar_t));
    if (!p) abort();
    memcpy(p, dir, n * sizeof(wchar_t));
    p[n++] = '\\';
    memcpy(p + n, name.data(), name.size() * sizeof(wchar_t));
    p[n + name.size()] = 0;
    return p;
}
static void Want(Plan& p, u32 i, wchar_t* to) {        // takes over to
    const Item& x = p.a->items[i];
    if (x.dir) {
        CreateDirectoryW(to, nullptr);
        for (u32 c = x.first; c; c = p.a->items[c].next) Want(p, c, Join(to, p.a->Name(p.a->items[c])));
        p.folders.Push({i, to});
        return;
    }
    if (x.link) { p.u->links++; free(to); return; }
    if (x.hard) i = x.hard;
    const Item& y = p.a->items[i];
    p.total += y.size;
    if (p.to[i]) { p.again.Push({i, to}); return; }
    p.to[i] = to;
    p.files.Push(i);
    p.locked |= y.locked;
}
static void Settle(Plan& p, u32 i, Out& o, ArcError e) {
    Finish(o, p.to[i], p.a->items[i].time, e == ArcError::None, p.zone);
    if (e == ArcError::None) { if (p.a->items[i].size) InterlockedExchange(&p.good, 1); }     // an empty file says nothing about the password
    else {
        free(p.to[i]);
        p.to[i] = nullptr;
        if (e == ArcError::Wrong) InterlockedIncrement(&p.wrong);
        else if (e == ArcError::Odd || e == ArcError::NoCrypt) InterlockedIncrement(&p.odd);
        else if (e == ArcError::Damaged || e == ArcError::Password) InterlockedIncrement(&p.bad);
        else InterlockedExchange(&p.err, (LONG)e);
    }
    if (p.u->files) InterlockedIncrement64(p.u->files);
}
static DWORD WINAPI ZipThread(void* ctx) {
    Plan& p = *(Plan*)ctx;
    for (;;) {
        LONG k = InterlockedIncrement(&p.next) - 1;
        if (k >= p.files.n || p.err || (p.wrong && !p.good)) return 0;
        u32 i = p.files[k];
        const Item& x = p.a->items[i];
        Out o;
        o.stop = p.u->stop;
        o.bytes = p.u->bytes;
        if (p.u->stop && *p.u->stop) { InterlockedExchange(&p.err, (LONG)ArcError::Stopped); return 0; }
        if (!Begin(o, p.to[i], x.size)) { InterlockedExchange(&p.err, (LONG)o.err); return 0; }
        ArcError e = FromZip(p.disk, x, p.word, o);
        Settle(p, i, o, e);
    }
}

ArcError Unpack(const wchar_t* paths, const wchar_t* dir, Unpacking& u, Arr<wchar_t>& outs) {
    // All of them are in one archive, so the first one leads to it.
    wchar_t first[kMaxPath];
    size_t len = wcslen(paths);
    bool all = len > 2 && !wcscmp(paths + len - 2, L"\\*");
    if (len >= kMaxPath) return ArcError::Missing;
    wcsncpy_s(first, paths, all ? len - 2 : len);
    Spot s;
    ArcError err = Locate(first, all, s);
    if (err != ArcError::None) { wcscpy_s(u.locked, s.locked); return err; }
    Archive& a = *s.a;
    wcscpy_s(u.locked, a.key);
    Plan p{};
    p.a = &a;
    p.u = &u;
    memset(p.to.Grow(a.items.n), 0, a.items.n * sizeof(wchar_t*));
    wchar_t* base = Long(dir);
    auto put = [&](const wchar_t* path) {       // as others know it, without the prefix
        const wchar_t* q = path + (!wcsncmp(path, L"\\\\?\\UNC\\", 8) ? 7 : 4);
        if (q[-1] == 'C') outs.Push('\\');
        int n = (int)wcslen(q) + 1;
        memcpy(outs.Grow(n), q, n * sizeof(wchar_t));
    };
    if (all) {
        // A folder of its own, unless it brings one.
        u32 only = a.items[0].first;
        if (only && !a.items[only].next && a.items[only].dir) {
            wchar_t* to = Join(base, a.Name(a.items[only]));
            put(to);
            Want(p, only, to);
        } else {
            wchar_t clean[256];
            Str stem = Clean(Stem(a.key), clean);
            wchar_t* to = Join(base, stem.empty() ? Str{L"Unpacked"} : stem);
            put(to);
            Want(p, 0, to);
        }
    } else {
        // Files from different folders may have the same name. Those after the first get folders of their own.
        struct Pick { u32 hash, item; int order; };
        Arr<Pick> picks;
        size_t kn = wcslen(a.key);
        for (const wchar_t* q = paths; *q; q += wcslen(q) + 1) {
            u32 i = !_wcsnicmp(q, a.key, kn) ? Find(a, q + kn) : ~0u;
            if (i == ~0u || !i) { u.gone++; continue; }
            picks.Push({HashItem(0, a.Name(a.items[i])), i, picks.n});
        }
        Sort(picks.data, picks.n, [](const Pick& x, const Pick& y) { return x.hash != y.hash ? x.hash < y.hash : x.order < y.order; });
        int same = 0, made = 0;
        for (int k = 0; k < picks.n; k++) {
            same = k && picks[k].hash == picks[k - 1].hash ? same + 1 : 0;
            wchar_t sub[16];
            wchar_t* folder = same ? Join(base, {sub, (size_t)swprintf_s(sub, L"~%d", same)}) : _wcsdup(base);
            if (same > made) { CreateDirectoryW(folder, nullptr); made = same; }
            wchar_t* to = Join(folder, a.Name(a.items[picks[k].item]));
            free(folder);
            put(to);
            Want(p, picks[k].item, to);
        }
        picks.Free();
    }
    outs.Push(0);
    if (u.total) { InterlockedAdd64(u.total, (LONG64)p.total); InterlockedAdd64(u.of, p.files.n + p.again.n); }

    ULARGE_INTEGER space;
    wchar_t* word = WordFor(a.key);
    p.word = word;
    if (GetDiskFreeSpaceExW(base, &space, nullptr, nullptr) && space.QuadPart < p.total) err = ArcError::Full;
    else if (p.locked && a.kind == Kind::Rar) err = ArcError::NoCrypt;
    else if (p.locked && !word) err = ArcError::Password;
    else if (p.files.n) {
        ReadZone(a.file, p.zone);
        if (a.kind == Kind::Zip) {
            p.disk = OpenDisk(a.file);
            if (!p.disk) err = ArcError::Missing;
            else {
                Sort(p.files.data, p.files.n, [&](u32 x, u32 y) { return a.items[x].off < a.items[y].off; });      // in the order they are on the disk
                int n = Min(p.files.n, Min(ThreadsFor(a.file), ThreadsFor(dir)));
                HANDLE t[8];
                int tn = 0;
                for (int i = 1; i < Min(n, 8); i++) if ((t[tn] = CreateThread(nullptr, 0, ZipThread, &p, 0, nullptr)) != nullptr) tn++;
                ZipThread(&p);
                for (int i = 0; i < tn; i++) { WaitForSingleObject(t[i], INFINITE); CloseHandle(t[i]); }
                p.disk->Close();
            }
        } else {
            Arr<u32> at;                // from the place in the archive to the item
            for (u32 i : p.files) { while ((u32)at.n <= a.items[i].at) at.Push(0); at[a.items[i].at] = i; }
            Out o;
            int before = p.files.n;
            err = FromOther(a, word, p.files.n, [&](u32 k, ArcError& e) -> Out* {
                if (u.stop && *u.stop) { e = ArcError::Stopped; return nullptr; }
                if (k >= (u32)at.n || !at[k]) return nullptr;
                o = {};
                o.stop = u.stop;
                o.bytes = u.bytes;
                if (Begin(o, p.to[at[k]], a.items[at[k]].size)) return &o;
                e = o.err;
                return nullptr;
            }, [&](u32 k, Out& out, ArcError e) { Settle(p, at[k], out, e); before--; });
            at.Free();
            // Damage somewhere in the middle takes all after it along.
            if ((err == ArcError::Damaged || err == ArcError::Wrong) && p.good) { err = ArcError::None; p.bad += before; }
            for (u32 i : p.files) if (p.to[i] && err == ArcError::None && before) { if (GetFileAttributesW(p.to[i]) == INVALID_FILE_ATTRIBUTES) { free(p.to[i]); p.to[i] = nullptr; } }
        }
        if (err == ArcError::None && p.err) err = (ArcError)p.err;
        if (err == ArcError::None && p.wrong && !p.good) err = ArcError::Wrong;
        if (err == ArcError::None && !p.good && p.bad) err = ArcError::Damaged;
        if (err == ArcError::None && !p.good && p.odd) err = ArcError::Odd;
    }
    if (err == ArcError::Wrong) SetPassword(a.key, nullptr);
    if (err == ArcError::None) {
        for (Extra& x : p.again) {
            if (!p.to[x.item] || !CopyFileExW(p.to[x.item], x.to, nullptr, nullptr, nullptr, COPY_FILE_FAIL_IF_EXISTS)) p.bad++;
            if (u.files) InterlockedIncrement64(u.files);
            if (u.bytes) InterlockedAdd64(u.bytes, (LONG64)a.items[x.item].size);
        }
        for (Extra& x : p.folders) {        // the innermost come first, so nothing changes the times again
            u64 time = a.items[x.item].time;
            FILETIME t{(DWORD)time, DWORD(time >> 32)};
            HANDLE h = time ? CreateFileW(x.to, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr) : INVALID_HANDLE_VALUE;
            if (h != INVALID_HANDLE_VALUE) { SetFileTime(h, nullptr, nullptr, &t); CloseHandle(h); }
        }
    }
    u.bad += p.bad + p.wrong;
    u.odd += p.odd;
    Wipe(word);
    for (wchar_t* t : p.to) free(t);
    for (Extra& x : p.again) free(x.to);
    for (Extra& x : p.folders) free(x.to);
    p.to.Free();
    p.again.Free();
    p.folders.Free();
    p.files.Free();
    free(base);
    Drop(s.a);
    return err;
}
ArcError UnpackTemp(const wchar_t* paths, Arr<wchar_t>& outs, wchar_t (&locked)[kMaxPath]) {
    static volatile long runs;
    wchar_t dir[kMaxPath];
    locked[0] = 0;
    if (!TempFolder(dir, PathHash(paths, GetTickCount64() * 64 + InterlockedIncrement(&runs)))) return ArcError::Write;
    volatile long stop = 0;
    volatile long long bytes = 0, total = 0, files = 0, of = 0;
    Unpacking u{&stop, &bytes, &total, &files, &of};
    ArcError err = Unpack(paths, dir, u, outs);
    wcscpy_s(locked, u.locked);
    return err;
}
static void CALLBACK FetchWork(PTP_CALLBACK_INSTANCE inst, void* ctx) {
    CallbackMayRunLong(inst);
    PackedMsg* m = (PackedMsg*)ctx;
    m->arc = (u8)UnpackTemp(m->path, m->file, m->locked);
    PostMsg(m);
}
void FetchPacked(const wchar_t* path) {
    PackedMsg* m = (PackedMsg*)calloc(1, sizeof(PackedMsg));
    if (!m) return;
    m->kind = MsgKind::Packed;
    wcscpy_s(m->path, path);
    if (!TrySubmitThreadpoolCallback(FetchWork, m, nullptr)) free(m);
}
u64 PackedSize(const wchar_t* paths, wchar_t (&locked)[kMaxPath], int& files) {
    Spot s;
    u64 sum = 0;
    locked[0] = 0;
    files = 0;
    if (Locate(paths, false, s) != ArcError::None) return 0;
    Archive& a = *s.a;
    size_t kn = wcslen(a.key);
    u8* in = (u8*)calloc(a.items.n, 1);
    for (const wchar_t* q = paths; in && *q; q += wcslen(q) + 1) { u32 i = !_wcsnicmp(q, a.key, kn) ? Find(a, q + kn) : ~0u; if (i != ~0u) in[i] = 1; }
    wchar_t* word = WordFor(a.key);
    if (in) for (int i = 0; i < a.items.n; i++) {
        const Item& x = a.items[i];
        in[i] |= i && in[x.up];
        if (!in[i] || x.dir) continue;
        sum += x.size;
        files++;
        if (x.locked && !word) wcscpy_s(locked, a.key);
    }
    Wipe(word);
    free(in);
    Drop(s.a);
    return sum;
}

#include "pack.inl"

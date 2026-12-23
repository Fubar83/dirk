// Makes zip files and changes them. Part of archive.cpp.
//
// A zip is never changed in place: a new one is written next to it, looked over, and then takes its name. What stays is
// carried over as it is, without unpacking it. What it takes to get the old one back is only what the new one lacks,
// so that goes to a file for undo: a list of places, and those bytes.

constexpr u32 kPiece = 1 << 20;         // long files are packed in pieces of this size, on several threads
constexpr u32 kJustAdded = ~1u;         // Item::at of what is being put in

// ------------------------------------------------------------------ writing
struct Span { u64 was, now, n; };       // the same bytes in the old file and in the new one
struct Maker {
    HANDLE h;
    Bytes* old;
    wchar_t* path;                      // as made by Long
    u64 at, from, left;                 // left: bytes of the old file, beginning at from, that come next
    u8 *buf, *copy;
    u32 used;
    u64 size;                           // written so far, buf not included
    Arr<Span> same;
    volatile long* stop;
    volatile long long* bytes;
    ArcError err;

    void Out(const u8* p, u32 n, u64 where) {
        while (n && err == ArcError::None) {
            OVERLAPPED o{};
            o.Offset = (DWORD)where;
            o.OffsetHigh = DWORD(where >> 32);
            DWORD k = 0;
            if (!WriteFile(h, p, n, &k, &o) || !k) { DWORD e = GetLastError(); err = e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL ? ArcError::Full : ArcError::Write; }
            p += k; n -= k; where += k;
        }
    }
    void Flush() { Out(buf, used, size); size += used; used = 0; }
    void Raw(const u8* p, u32 n) {
        if (used + n > kPiece) Flush();
        if (n >= kPiece) { Out(p, n, size); size += n; }
        else { memcpy(buf + used, p, n); used += n; }
        at += n;
    }
    void Carry() {
        if (!left) return;
        same.Push({from, at, left});
        while (left && err == ArcError::None) {
            u32 k = (u32)Min(left, (u64)kPiece);
            if (*stop) { err = ArcError::Stopped; break; }
            if (old->Read(from, copy, k) != k) { err = ArcError::Damaged; break; }
            Raw(copy, k);
            InterlockedAdd64(bytes, k);
            from += k;
            left -= k;
        }
        left = 0;
    }
    void Keep(u64 off, u64 n) {
        if (left && off != from + left) Carry();
        if (!left) from = off;
        left += n;
    }
    void Write(const void* p, u32 n) { Carry(); Raw((const u8*)p, n); }
    u64 At() { Carry(); return at; }
    void Patch(u64 where, const void* p, u32 n) { Flush(); Out((const u8*)p, n, where); }
    void Back(u64 where) {              // forgets what came after
        if (where >= size) used = u32(where - size);
        else { size = where; used = 0; }
        at = where;
    }
};

static bool NewMaker(Maker& m, const wchar_t* near_, Bytes* old, volatile long* stop, volatile long long* bytes) {
    static volatile long runs;
    wchar_t p[kMaxPath];
    const wchar_t* slash = wcsrchr(near_, L'\\');
    m = {};
    m.h = INVALID_HANDLE_VALUE;
    m.old = old;
    m.stop = stop;
    m.bytes = bytes;
    if (!slash || _snwprintf_s(p, _TRUNCATE, L"%.*s\\~dirk-%x.tmp", int(slash - near_), near_, GetCurrentProcessId() * 1000 + InterlockedIncrement(&runs)) < 0) { m.err = ArcError::Write; return false; }
    m.path = Long(p);
    m.h = CreateFileW(m.path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (m.h == INVALID_HANDLE_VALUE) { m.err = GetLastError() == ERROR_DISK_FULL ? ArcError::Full : ArcError::Write; return false; }
    m.buf = (u8*)malloc(kPiece);
    m.copy = (u8*)malloc(kPiece);
    if (!m.buf || !m.copy) abort();
    return true;
}
static void Shut(Maker& m, u64 time = 0) {      // everything is written, or it failed
    m.Carry();
    m.Flush();
    if (m.err == ArcError::None) {
        LARGE_INTEGER end;
        end.QuadPart = (LONGLONG)m.size;
        if (!SetFilePointerEx(m.h, end, nullptr, FILE_BEGIN) || !SetEndOfFile(m.h) || !FlushFileBuffers(m.h)) m.err = ArcError::Write;
        FILETIME t{(DWORD)time, DWORD(time >> 32)};
        if (time) SetFileTime(m.h, nullptr, nullptr, &t);
    }
    CloseHandle(m.h);
    m.h = INVALID_HANDLE_VALUE;
}
static void EndMaker(Maker& m) {        // also takes away the file, unless it has got its place
    if (m.h != INVALID_HANDLE_VALUE) CloseHandle(m.h);
    if (m.path) DeleteFileW(m.path);
    free(m.path);
    free(m.buf);
    free(m.copy);
    m.same.Free();
}

static void Add16(Arr<u8>& a, u32 v) { u8* p = a.Grow(2); p[0] = (u8)v; p[1] = u8(v >> 8); }
static void Add32(Arr<u8>& a, u32 v) { Add16(a, v & 0xFFFF); Add16(a, v >> 16); }
static void Add64(Arr<u8>& a, u64 v) { Add32(a, (u32)v); Add32(a, u32(v >> 32)); }
static void AddBytes(Arr<u8>& a, const void* p, int n) { if (n) memcpy(a.Grow(n), p, n); }
static void Set32(u8* p, u32 v) { p[0] = (u8)v; p[1] = u8(v >> 8); p[2] = u8(v >> 16); p[3] = u8(v >> 24); }
static void Set16(u8* p, u32 v) { p[0] = (u8)v; p[1] = u8(v >> 8); }
static u32 Cap32(u64 v) { return v >= 0xFFFFFFFF ? 0xFFFFFFFF : (u32)v; }

// ----------------------------------------------------------------- encryption
struct Seal {       // WinZip's AES with 256 bits. It has no checksum of the contents, which would tell something about them
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    BCRYPT_HASH_HANDLE mac = nullptr;
    AesPad pad;
    u8 head[18];
    bool Open(const wchar_t* word) {
        char w[512];
        u8 keys[66];
        int n = WordBytes(word, 0, w);
        BCRYPT_ALG_HANDLE sha = nullptr;
        bool ok = n && BCryptGenRandom(nullptr, head, 16, BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0 &&
                  BCryptOpenAlgorithmProvider(&sha, BCRYPT_SHA1_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) >= 0 &&
                  BCryptDeriveKeyPBKDF2(sha, (u8*)w, n, head, 16, 1000, keys, 66, 0) >= 0 && BCryptCreateHash(sha, &mac, nullptr, 0, keys + 32, 32, 0) >= 0 && AesKey(keys, 32, alg, key);
        memcpy(head + 16, keys + 64, 2);
        if (sha) BCryptCloseAlgorithmProvider(sha, 0);
        SecureZeroMemory(keys, sizeof keys);
        SecureZeroMemory(w, sizeof w);
        return ok;
    }
    bool Do(u8* p, u32 n) { return pad.Mix(key, p, n) && BCryptHashData(mac, p, n, 0) >= 0; }
    bool End(u8 (&tag)[20]) { return BCryptFinishHash(mac, tag, 20, 0) >= 0; }
    ~Seal() {
        if (key) BCryptDestroyKey(key);
        if (mac) BCryptDestroyHash(mac);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
};
static void Free(Seal*& s) { if (s) { s->~Seal(); free(s); } s = nullptr; }

// ------------------------------------------------------------ files going in
struct Added {
    wchar_t *from, *name;       // from: as made by Long, or null. name: with slashes the way zip has them
    bool dir;
    u32 attr;
    u64 size, time;
};
struct Slot {
    int file;
    u64 off;
    u32 n, got, out_n, in_cap, out_cap;
    bool first, last, failed, store, ready;
    u8 *in, *out;
    Seal* seal;
};
struct Press {
    Added* files;
    const wchar_t* word;
    volatile long* stop;
    Slot slot[32];
    int slots, made, taken;
    bool quit;
    SRWLOCK lock, disk;         // disk: held while reading, if that is better done one by one
    bool one_by_one;
    CONDITION_VARIABLE work, done;
};
static void Fit(u8*& p, u32& cap, u32 n) {
    if (cap >= n) return;
    free(p);
    cap = Min(n + n / 2, DeflateRoom(kPiece + kDeflateBack));
    if (cap < n) cap = n;
    if ((p = (u8*)malloc(cap)) == nullptr) abort();
}
static void DoSlot(Press& w, Deflater* d, Slot& s) {
    const Added& f = w.files[s.file];
    s.failed = s.store = false;
    s.got = s.out_n = 0;
    if (f.dir || *w.stop) return;
    u32 before = (u32)Min(s.off, (u64)kDeflateBack);
    Fit(s.in, s.in_cap, before + s.n + 1);
    if (w.one_by_one) AcquireSRWLockExclusive(&w.disk);
    HANDLE h = CreateFileW(f.from, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    s.failed = h == INVALID_HANDLE_VALUE;
    u32 have = 0, want = before + s.n;
    u64 at = s.off - before;
    while (!s.failed && have < want) {
        OVERLAPPED o{};
        o.Offset = DWORD(at + have);
        o.OffsetHigh = DWORD((at + have) >> 32);
        DWORD k = 0;
        if (!ReadFile(h, s.in + have, want - have, &k, &o)) { s.failed = GetLastError() != ERROR_HANDLE_EOF; break; }
        if (!k) break;
        have += k;
    }
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (w.one_by_one) ReleaseSRWLockExclusive(&w.disk);
    if (s.failed || (have < want && !(s.first && s.last))) { s.failed = true; return; }      // it has become shorter
    s.got = have - before;
    if (!s.got) { s.store = true; return; }
    Fit(s.out, s.out_cap, DeflateRoom(s.got));
    s.out_n = Deflate(d, s.in + before, before, s.got, s.last, s.out);
    s.store = s.first && s.last && s.out_n >= s.got;
    if (s.first && w.word) {
        s.seal = ::new (malloc(sizeof(Seal))) Seal();
        if (!s.seal->Open(w.word)) s.failed = true;
    }
}
static DWORD WINAPI PressThread(void* ctx) {
    Press& w = *(Press*)ctx;
    Deflater* d = NewDeflater();
    AcquireSRWLockExclusive(&w.lock);
    for (;;) {
        while (!w.quit && w.taken == w.made) SleepConditionVariableSRW(&w.work, &w.lock, INFINITE, 0);
        if (w.quit) break;
        Slot& s = w.slot[w.taken++ % w.slots];
        ReleaseSRWLockExclusive(&w.lock);
        DoSlot(w, d, s);
        AcquireSRWLockExclusive(&w.lock);
        s.ready = true;
        WakeConditionVariable(&w.done);
    }
    ReleaseSRWLockExclusive(&w.lock);
    FreeDeflater(d);
    return 0;
}

struct Record { Arr<u8> name; u16 flags, method, date, clock; u32 crc, attr; u64 size, packed, off, time; bool aes, big, dir; };
static void NameRecord(Record& r, const Added& f) {
    int n = (int)wcslen(f.name), k = WideCharToMultiByte(CP_UTF8, 0, f.name, n, nullptr, 0, nullptr, nullptr);
    r.name.Clear();
    WideCharToMultiByte(CP_UTF8, 0, f.name, n, (char*)r.name.Grow(k), k, nullptr, nullptr);
    if (f.dir) r.name.Push('/');
    r.flags = k != n ? 0x800 : 0;
    r.dir = f.dir;
    r.attr = (f.attr & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE)) | (f.dir ? FILE_ATTRIBUTE_DIRECTORY : 0);
    r.time = f.time;
    FILETIME ft{(DWORD)f.time, DWORD(f.time >> 32)}, local;
    WORD date = 0x21, clock = 0;        // the first day there is
    if (!FileTimeToLocalFileTime(&ft, &local) || !FileTimeToDosDateTime(&local, &date, &clock)) { date = 0x21; clock = 0; }
    r.date = date;
    r.clock = clock;
}
static void PutHead(const Record& r, bool list, Arr<u8>& out) {     // list: the one at the end of the file
    bool size = r.size >= 0xFFFFFFFF, packed = r.packed >= 0xFFFFFFFF, off = r.off >= 0xFFFFFFFF, wide = list ? size || packed || off : r.big;
    u32 need = r.aes ? 51 : wide ? 45 : 20;
    Add32(out, list ? 0x02014B50 : 0x04034B50);
    if (list) Add16(out, need);         // made on DOS, which is where the attributes are from
    Add16(out, need);
    Add16(out, r.flags | (r.aes ? 1 : 0));
    Add16(out, r.aes ? 99 : r.method);
    Add16(out, r.clock);
    Add16(out, r.date);
    Add32(out, r.aes ? 0 : r.crc);
    Add32(out, !list && wide ? 0xFFFFFFFF : Cap32(r.packed));
    Add32(out, !list && wide ? 0xFFFFFFFF : Cap32(r.size));
    Add16(out, r.name.n);
    int more = out.n;
    Add16(out, 0);
    if (list) { Add16(out, 0); Add32(out, 0); Add32(out, r.attr); Add32(out, Cap32(r.off)); }     // no comment, first disk, no text
    AddBytes(out, r.name.data, r.name.n);
    int from = out.n;
    if (wide) {
        Add16(out, 1);
        Add16(out, list ? 8 * (size + packed + off) : 16);
        if (!list || size) Add64(out, r.size);
        if (!list || packed) Add64(out, r.packed);
        if (list && off) Add64(out, r.off);
    }
    if (r.aes) { Add16(out, 0x9901); Add16(out, 7); Add16(out, 2); AddBytes(out, "AE\3", 3); Add16(out, r.method); }
    if (list && r.time) { Add16(out, 0x000A); Add16(out, 32); Add32(out, 0); Add16(out, 1); Add16(out, 24); for (int i = 0; i < 3; i++) Add64(out, r.time); }
    Set16(out.data + more, out.n - from);
}

// Packs files[0..n) into m, and adds them to the list. unread: those that could not be read, and are left out.
static void PackAll(Maker& m, Arr<Added>& files, const wchar_t* word, Arr<u8>& list, u64& count, Packing& p) {
    if (!files.n) return;
    Press* w = (Press*)calloc(1, sizeof(Press));
    if (!w) abort();
    u64 total = 0;
    int real = 0;
    for (Added& f : files) { total += f.size; if (!f.dir) { real++; if (!w->one_by_one && real == 1) w->one_by_one = ThreadsFor(f.from) == 1; } }
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int threads = (int)Min((u64)Clamp((int)si.dwNumberOfProcessors, 1, 16), 1 + real / 4 + total / kPiece);
    w->files = files.data;
    w->word = word;
    w->stop = p.stop;
    w->slots = threads * 2;
    HANDLE run[16];
    int running = 0;
    for (int i = 0; i < threads; i++) if ((run[running] = CreateThread(nullptr, 0, PressThread, w, 0, nullptr)) != nullptr) SetThreadPriority(run[running++], THREAD_PRIORITY_BELOW_NORMAL);
    if (!running) m.err = ArcError::Stopped;

    Record r{};
    Arr<u8> head;
    Seal* seal = nullptr;
    int file = 0, done = 0;
    u64 off = 0, begun = 0;
    bool dead = false;
    while (m.err == ArcError::None && (file < files.n || done < w->made)) {
        AcquireSRWLockExclusive(&w->lock);
        while (file < files.n && w->made - done < w->slots) {
            Slot& s = w->slot[w->made % w->slots];
            u64 left = files[file].size - off;
            s.file = file;
            s.off = off;
            s.n = (u32)Min(left, (u64)kPiece);
            s.first = !off;
            s.last = left <= kPiece;
            s.ready = false;
            off += s.n;
            if (s.last) { file++; off = 0; }
            w->made++;
            WakeConditionVariable(&w->work);
        }
        Slot& s = w->slot[done % w->slots];
        while (!s.ready) SleepConditionVariableSRW(&w->done, &w->lock, INFINITE, 0);
        ReleaseSRWLockExclusive(&w->lock);
        if (*p.stop) { m.err = ArcError::Stopped; break; }
        done++;
        const Added& f = files[s.file];
        if (s.first) { Free(seal); seal = s.seal; s.seal = nullptr; dead = false; begun = m.At(); }
        InterlockedAdd64(p.bytes, s.n);
        if (s.last && !f.dir) InterlockedIncrement64(p.files);
        if (dead) continue;
        if (s.failed) { m.Back(begun); dead = true; p.unread++; continue; }
        const u8* raw = s.in + Min(s.off, (u64)kDeflateBack);
        u8* data = s.store ? (u8*)raw : s.out;
        u32 k = s.store ? s.got : s.out_n;
        if (s.first) {
            NameRecord(r, f);
            r.off = begun;
            r.method = s.store || f.dir ? 0 : 8;
            r.aes = seal != nullptr;
            r.big = f.size >= 0xF0000000;
            r.crc = 0;
            r.size = r.packed = 0;
        }
        if (s.got) r.crc = Crc(r.crc, raw, s.got);
        r.size += s.got;
        r.packed += k + (r.aes && s.first ? 18 : 0) + (r.aes && s.last ? 10 : 0);
        if (s.first) {
            head.Clear();
            PutHead(r, false, head);
            m.Write(head.data, head.n);
            if (r.aes) m.Write(seal->head, 18);
        }
        bool ok = !r.aes || seal->Do(data, k);
        if (k) m.Write(data, k);
        if (!s.last) { if (!ok) { m.Back(begun); dead = true; p.unread++; } continue; }
        u8 tag[20];
        if (r.aes) { ok &= seal->End(tag); m.Write(tag, 10); }
        if (!ok) { m.Back(begun); dead = true; p.unread++; continue; }
        if (!s.first) { head.Clear(); PutHead(r, false, head); m.Patch(r.off, head.data, head.n); }
        PutHead(r, true, list);
        count++;
    }
    AcquireSRWLockExclusive(&w->lock);
    w->quit = true;
    ReleaseSRWLockExclusive(&w->lock);
    WakeAllConditionVariable(&w->work);
    for (int i = 0; i < running; i++) { WaitForSingleObject(run[i], INFINITE); CloseHandle(run[i]); }
    for (Slot& s : w->slot) { free(s.in); free(s.out); Free(s.seal); }
    Free(seal);
    r.name.Free();
    head.Free();
    free(w);
}

// ------------------------------------------------------------------- changes
struct Change {
    wchar_t zip[kMaxPath];
    Archive* a;                 // of its own, since things are added to it
    ZipMap map;
    Disk* disk;                 // null for a new zip
    Arr<bool> gone;             // for each item
    u32 renamed;
    const wchar_t* name;
    Arr<Added> adds;
    wchar_t* word;
    u64 size, time;
};
static SRWLOCK s_changing = SRWLOCK_INIT;       // one change at a time: the next one builds on it

static Archive* EmptyArchive() {
    Archive* a = (Archive*)calloc(1, sizeof(Archive));
    if (!a) abort();
    a->refs = 1;
    Item root{};
    root.dir = true;
    root.at = ~0u;
    a->items.Push(root);
    return a;
}
static void EndChange(Change& c) {
    if (c.disk) c.disk->Close();
    Drop(c.a);
    c.map.list.Free();
    c.map.comment.Free();
    c.map.recs.Free();
    c.gone.Free();
    for (Added& f : c.adds) { free(f.from); free(f.name); }
    c.adds.Free();
    Wipe(c.word);
}
// path: the zip or anything in it. rest: what comes after the zip.
static ArcError OpenChange(Change& c, const wchar_t* path, const wchar_t*& rest) {
    int n = ArchiveAt(path);
    if (!n) return ArcError::Missing;
    wcsncpy_s(c.zip, path, n);
    rest = path + n;
    while (*rest == '\\') rest++;
    if (n > 4 && !wcscmp(c.zip + n - 4, L".001")) return ArcError::Fixed;
    if (DWORD attr = GetFileAttributesW(c.zip); attr != INVALID_FILE_ATTRIBUTES && attr & FILE_ATTRIBUTE_READONLY) return ArcError::Busy;
    if (!Stat(c.zip, c.size, c.time) || (c.disk = OpenDisk(c.zip)) == nullptr) return ArcError::Missing;
    c.a = EmptyArchive();
    ArcError err = ListZip(*c.a, *c.disk, &c.map);
    if (err == ArcError::None && c.a->cut) err = ArcError::Damaged;
    if (err == ArcError::Odd || err == ArcError::NotOne) err = ArcError::Fixed;
    if (err == ArcError::None) memset(c.gone.Grow(c.a->items.n), 0, c.a->items.n);
    return err;
}
static wchar_t* ZipPath(const Archive& a, u32 folder, Str leaf) {
    wchar_t buf[kMaxPath];
    Str up = PathOf(a, folder, buf);
    size_t n = up.size() + leaf.size() + 2;
    wchar_t* p = (wchar_t*)malloc(n * sizeof(wchar_t));
    if (!p) abort();
    swprintf_s(p, n, L"%.*s%s%.*s", (int)up.size(), up.data(), up.size() ? L"/" : L"", (int)leaf.size(), leaf.data());
    for (wchar_t* s = p; *s; s++) if (*s == '\\') *s = '/';
    return p;
}

// A record in the list, for the same contents at another place, and maybe under another name.
static void MoveRecord(const Change& c, const ZipRec& r, u64 off, const Arr<u8>* name, Arr<u8>& out) {
    const u8* p = c.map.list.data + r.at;
    int n = U16(p + 28), xn = U16(p + 30), cn = U16(p + 32), at = out.n;
    AddBytes(out, p, 46);
    AddBytes(out, name ? name->data : p + 46, name ? name->n : n);
    int from = out.n;
    bool size = r.size >= 0xFFFFFFFF, packed = r.packed >= 0xFFFFFFFF, far_ = off >= 0xFFFFFFFF;
    if (size || packed || far_) {
        Add16(out, 1);
        Add16(out, 8 * (size + packed + far_));
        if (size) Add64(out, r.size);
        if (packed) Add64(out, r.packed);
        if (far_) Add64(out, off);
    }
    for (const u8 *x = p + 46 + n, *e = x + xn; e - x >= 4 && e - x >= 4 + U16(x + 2); x += 4 + U16(x + 2)) if (U16(x) != 1 && !(name && U16(x) == 0x7075)) AddBytes(out, x, 4 + U16(x + 2));
    u8* q = out.data + at;
    if (far_ && U16(q + 6) < 45) Set16(q + 6, 45);
    if (name) { Set16(q + 8, U16(q + 8) | 0x800); Set16(q + 28, name->n); }
    Set32(q + 20, Cap32(r.packed));
    Set32(q + 24, Cap32(r.size));
    Set16(q + 30, out.n - from);
    Set16(q + 34, 0);
    Set32(q + 42, Cap32(off));
    AddBytes(out, p + 46 + n + xn, cn);
}
// The name it has in the zip, with one part of the path replaced: that of the item renamed.
static void NewName(const Change& c, const ZipRec& r, Arr<u8>& out) {
    const u8* p = c.map.list.data + r.at;
    Arr<wchar_t> was, now;
    int n = U16(p + 28), xn = U16(p + 30), depth = 0;
    ZipName(p + 46, n, r.flags & 0x800, was);
    for (const u8 *x = p + 46 + n, *e = x + xn; e - x >= 4 && e - x >= 4 + U16(x + 2); x += 4 + U16(x + 2))
        if (U16(x) == 0x7075 && U16(x + 2) > 5 && U32(x + 5) == Crc(0, p + 46, n)) ZipName(x + 9, U16(x + 2) - 5, true, was);
    for (u32 i = c.a->items[c.renamed].up; i; i = c.a->items[i].up) depth++;
    for (int i = 0; i < was.n;) {
        int s = i;
        wchar_t part[256];
        while (i < was.n && was[i] != '\\' && was[i] != '/') i++;
        Str from{was.data + s, size_t(i - s)};
        if (Clean(from, part).size() && depth-- == 0) from = c.name;
        if (from.size()) memcpy(now.Grow((int)from.size()), from.data(), from.size() * sizeof(wchar_t));
        if (i < was.n) { now.Push('/'); i++; }
    }
    out.Clear();
    int k = WideCharToMultiByte(CP_UTF8, 0, now.data, now.n, nullptr, 0, nullptr, nullptr);
    WideCharToMultiByte(CP_UTF8, 0, now.data, now.n, (char*)out.Grow(k), k, nullptr, nullptr);
    was.Free();
    now.Free();
}

struct PatchHead { u32 magic, spans; u64 size, time, old_size, old_time; };      // of the file it applies to, and of the one it makes
struct PatchSpan { u64 off, n; bool here; };        // here: in the patch itself
constexpr u32 kPatch = 0x31504B44;
// What turns the new file back into the old one. Without room for it, there is no undo.
static bool MakePatch(const Maker& m, Bytes& old, u64 old_time, wchar_t (&out)[kMaxPath]) {
    static volatile long runs;
    wchar_t dir[kMaxPath];
    u64 kept = 0, pos = 0;
    out[0] = 0;
    for (const Span& s : m.same) kept += s.n;
    ULARGE_INTEGER room;
    if (!TempFolder(dir, 0xBAC) || !GetDiskFreeSpaceExW(dir, &room, nullptr, nullptr) || (old.size - kept) > room.QuadPart / 2) return false;
    Arr<PatchSpan> spans;
    u64 here = 0;
    auto add = [&](u64 off, u64 n, bool own) { if (n) { spans.Push({off, n, own}); if (own) here += n; } };
    for (const Span& s : m.same) { add(pos, s.was - pos, true); add(s.now, s.n, false); pos = s.was + s.n; }
    add(pos, old.size - pos, true);
    PatchHead h{kPatch, (u32)spans.n, 0, 0, old.size, old_time};
    swprintf_s(out, L"%s\\%ld.undo", dir, InterlockedIncrement(&runs));
    Stat(m.path, h.size, h.time);
    Maker w{};
    volatile long stop = 0;
    volatile long long bytes = 0;
    w.stop = &stop;
    w.bytes = &bytes;
    w.old = &old;
    w.path = Long(out);
    w.buf = (u8*)malloc(kPiece);
    w.copy = (u8*)malloc(kPiece);
    if (!w.buf || !w.copy) abort();
    w.h = CreateFileW(w.path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    bool ok = w.h != INVALID_HANDLE_VALUE;
    if (ok) {
        // In the list, where the bytes are in the old file. In the patch they follow the list in the same order.
        w.Write(&h, sizeof h);
        for (PatchSpan& s : spans) w.Write(&s, sizeof s);
        for (PatchSpan& s : spans) if (s.here) w.Keep(s.off, s.n);
        w.Carry();
        w.Flush();
        ok = w.err == ArcError::None;
        CloseHandle(w.h);
        w.h = INVALID_HANDLE_VALUE;
    }
    if (ok) { free(w.path); w.path = nullptr; }       // it stays
    else out[0] = 0;
    EndMaker(w);
    spans.Free();
    return ok;
}

static ArcError Swap(const wchar_t* zip, Maker& m) {
    const wchar_t* now = m.path;
    wchar_t* to = Long(zip);
    DWORD attr = GetFileAttributesW(to);
    bool ok = false;
    if (attr != INVALID_FILE_ATTRIBUTES && attr & FILE_ATTRIBUTE_READONLY) { free(to); return ArcError::Busy; }
    for (int i = 0; i < 20 && !ok; i++) {       // someone may be looking at it for a moment, such as a virus scanner
        if (i) Sleep(50);
        ok = ReplaceFileW(to, now, nullptr, REPLACEFILE_IGNORE_MERGE_ERRORS | REPLACEFILE_IGNORE_ACL_ERRORS, nullptr, nullptr);
        if (!ok && GetLastError() != ERROR_SHARING_VIOLATION && GetLastError() != ERROR_ACCESS_DENIED && GetLastError() != ERROR_UNABLE_TO_REMOVE_REPLACED) ok = MoveFileExW(now, to, MOVEFILE_REPLACE_EXISTING);     // not every drive can do the other
    }
    if (ok) SetFileAttributesW(to, attr);
    else if (GetFileAttributesW(to) == INVALID_FILE_ATTRIBUTES) {       // the old one is gone and the new one could not take its name: never take that away as well
        SetFileAttributesW(now, FILE_ATTRIBUTE_NORMAL);
        free(m.path);
        m.path = nullptr;
    }
    free(to);
    return ok ? ArcError::None : ArcError::Busy;
}

// Carries out what c says.
static ArcError Apply(Change& c, Packing& p) {
    Maker m;
    Arr<u8> list, name, bytes;
    Arr<u32> order;
    Arr<u64> places;
    u64 count = 0, first = c.map.begin;
    bool fresh = !c.disk;
    ArcError err = ArcError::None;
    for (int i = 0; i < c.map.recs.n; i++) { order.Push(i); places.Push(0); first = Min(first, c.map.recs[i].off); }
    Sort(order.data, order.n, [&](u32 a, u32 b) { return c.map.recs[a].off < c.map.recs[b].off; });
    InterlockedAdd64(p.total, (LONG64)c.map.begin);

    if (NewMaker(m, c.zip, c.disk, p.stop, p.bytes)) {
        // A program that unpacks it may come first.
        u8 sig[4];
        if (!fresh && first && c.disk->Read(0, sig, 4) == 4 && U32(sig) != 0x04034B50) m.Keep(0, first);
        for (int i = 0; i < order.n && m.err == ArcError::None; i++) {
            const ZipRec& r = c.map.recs[order[i]];
            u64 next = i + 1 < order.n ? c.map.recs[order[i + 1]].off : c.map.begin;
            u8 h[30];
            if (c.disk->Read(r.off, h, 30) != 30 || U32(h) != 0x04034B50) { m.err = ArcError::Damaged; break; }
            u64 data = r.off + 30 + U16(h + 26) + U16(h + 28), end = data + r.packed;
            if (end > next || end < data) { m.err = ArcError::Damaged; break; }
            if (r.flags & 8) end += Min(next - end, (u64)24);       // the sizes once more, in one of several forms
            if (r.item && c.gone[r.item]) continue;
            bool moved = false;
            for (u32 x = c.renamed ? r.item : 0; x && !moved; x = c.a->items[x].up) moved = x == c.renamed;
            places[order[i]] = m.at + m.left;
            if (!moved) { m.Keep(r.off, end - r.off); continue; }
            int n = U16(h + 26), xn = U16(h + 28);
            NewName(c, r, name);
            if (name.n > 0xFFFF) { m.err = ArcError::Write; break; }
            bytes.Clear();
            if (xn && c.disk->Read(r.off + 30 + n, bytes.Grow(xn), xn) != (u32)xn) { m.err = ArcError::Damaged; break; }
            Arr<u8> head;
            AddBytes(head, h, 30);
            AddBytes(head, name.data, name.n);
            int from = head.n;
            for (const u8 *x = bytes.data, *e = x + xn; e - x >= 4 && e - x >= 4 + U16(x + 2); x += 4 + U16(x + 2)) if (U16(x) != 0x7075) AddBytes(head, x, 4 + U16(x + 2));
            Set16(head.data + 6, U16(h + 6) | 0x800);
            Set16(head.data + 26, name.n);
            Set16(head.data + 28, head.n - from);
            m.Write(head.data, head.n);
            head.Free();
            m.Keep(data, end - data);
        }
        for (int i = 0; i < c.map.recs.n && m.err == ArcError::None; i++) {
            const ZipRec& r = c.map.recs[i];
            if (r.item && c.gone[r.item]) continue;
            bool moved = false;
            for (u32 x = c.renamed ? r.item : 0; x && !moved; x = c.a->items[x].up) moved = x == c.renamed;
            if (moved) NewName(c, r, name);
            MoveRecord(c, r, places[i], moved ? &name : nullptr, list);
            count++;
        }
        if (m.err == ArcError::None) PackAll(m, c.adds, c.word, list, count, p);
        if (m.err == ArcError::None && fresh && !count) m.err = ArcError::Empty;
        // The list, and the way to it.
        u64 at = m.At(), size = list.n;
        m.Write(list.data, list.n);
        bytes.Clear();
        if (count >= 0xFFFF || size >= 0xFFFFFFFF || at >= 0xFFFFFFFF) {
            Add32(bytes, 0x06064B50); Add64(bytes, 44); Add16(bytes, 45); Add16(bytes, 45); Add32(bytes, 0); Add32(bytes, 0);
            Add64(bytes, count); Add64(bytes, count); Add64(bytes, size); Add64(bytes, at);
            Add32(bytes, 0x07064B50); Add32(bytes, 0); Add64(bytes, at + size); Add32(bytes, 1);
        }
        Add32(bytes, 0x06054B50); Add32(bytes, 0);
        Add16(bytes, (u32)Min(count, (u64)0xFFFF)); Add16(bytes, (u32)Min(count, (u64)0xFFFF));
        Add32(bytes, Cap32(size)); Add32(bytes, Cap32(at));
        Add16(bytes, c.map.comment.n);
        AddBytes(bytes, c.map.comment.data, c.map.comment.n);
        m.Write(bytes.data, bytes.n);
        Shut(m);
    }
    err = m.err;
    if (err == ArcError::None) {        // is it what it should be?
        const wchar_t* t = m.path;
        Archive* a = EmptyArchive();
        ZipMap map{};
        Disk* d = OpenDisk(t);
        if (!d || (count && ListZip(*a, *d, &map) != ArcError::None) || (u64)map.recs.n != count) err = ArcError::Write;
        if (d) d->Close();
        map.list.Free();
        map.comment.Free();
        map.recs.Free();
        Drop(a);
    }
    if (err == ArcError::None && fresh) {
        wchar_t* to = Long(c.zip);
        SetFileAttributesW(m.path, FILE_ATTRIBUTE_NORMAL);
        if (!MoveFileExW(m.path, to, 0)) err = GetLastError() == ERROR_ALREADY_EXISTS || GetLastError() == ERROR_FILE_EXISTS ? ArcError::Taken : ArcError::Write;
        free(to);
    } else if (err == ArcError::None) {
        u64 z, t;
        if (!Stat(c.zip, z, t) || z != c.size || t != c.time) err = ArcError::Changed;
        else {
            MakePatch(m, *c.disk, c.time, p.undo);
            c.disk->Close();
            c.disk = nullptr;
            err = Swap(c.zip, m);
            if (err != ArcError::None && p.undo[0]) { DeleteFileW(p.undo); p.undo[0] = 0; }
        }
    }
    p.changed = err == ArcError::None;
    EndMaker(m);
    list.Free();
    name.Free();
    bytes.Free();
    order.Free();
    places.Free();
    return err;
}

// ---------------------------------------------------------------- what to add
static Str FreeName(const Archive& a, u32 up, Str leaf, bool dir, wchar_t (&buf)[256]) {
    int stem = dir ? -1 : (int)leaf.rfind(L'.');
    if (stem <= 0) stem = (int)leaf.size();
    for (int k = 2;; k++) {
        Str s{buf, (size_t)_snwprintf_s(buf, _TRUNCATE, L"%.*s (%d)%.*s", Min(stem, 200), leaf.data(), k, (int)Min(leaf.size() - stem, (size_t)40), leaf.data() + stem)};
        if (!Lookup(a, up, s)) return s;
    }
}
// up: the folder in the zip it goes to, or ~0 if that is new. name: what it will be called, taken over.
static void Gather(Change& c, Packing& p, const wchar_t* from, const WIN32_FIND_DATAW& d, u32 up, wchar_t* name) {
    if (*p.stop) { free(name); return; }
    if (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && IsReparseTagNameSurrogate(d.dwReserved0)) { p.links++; free(name); return; }
    Added f{};
    f.dir = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    f.attr = d.dwFileAttributes;
    f.size = f.dir ? 0 : (u64)d.nFileSizeHigh << 32 | d.nFileSizeLow;
    f.time = (u64)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime;
    u32 in = ~0u;
    if (up != ~0u) {
        const wchar_t* s = wcsrchr(name, L'/');
        Str leaf{s ? s + 1 : name};
        wchar_t buf[256];
        if (u32 x = Lookup(*c.a, up, leaf)) {
            const Item was = c.a->items[x];
            bool both = false;
            if (was.dir && f.dir && was.at != kJustAdded) in = x;       // the two become one
            else if (was.dir || f.dir || was.at == kJustAdded) both = true;
            else {
                p.clashes++;
                if (p.how == Clash::KeepBoth) both = true;
                else if (p.how == Clash::Replace || (p.how == Clash::Newer && f.time > was.time + 20000000)) { c.gone[x] = true; c.a->items[x].at = kJustAdded; }
                else { p.skipped++; free(name); return; }
            }
            if (both) {
                leaf = FreeName(*c.a, up, leaf, f.dir, buf);
                free(name);
                name = ZipPath(*c.a, up, leaf);
            }
        }
        if (in == ~0u) {
            Str own{wcsrchr(name, L'/') ? wcsrchr(name, L'/') + 1 : name};
            if (!Lookup(*c.a, up, own)) { u32 i = Insert(*c.a, up, own, f.dir); c.a->items[i].at = kJustAdded; c.gone.Push(false); }
        }
    }
    if (in == ~0u) {
        f.name = _wcsdup(name);
        if (!f.dir) f.from = _wcsdup(from);
        c.adds.Push(f);
        if (!f.dir) { InterlockedAdd64(p.total, (LONG64)f.size); InterlockedIncrement64(p.of); }
    }
    if (f.dir) {
        size_t n = wcslen(from) + 262, k = wcslen(name) + 262;
        wchar_t* sub = (wchar_t*)malloc(n * sizeof(wchar_t));
        if (!sub) abort();
        swprintf_s(sub, n, L"%s\\*", from);
        WIN32_FIND_DATAW e;
        HANDLE h = FindFirstFileExW(sub, FindExInfoBasic, &e, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) p.unread++;
        else {
            do {
                if (!wcscmp(e.cFileName, L".") || !wcscmp(e.cFileName, L"..")) continue;
                wchar_t* inner = (wchar_t*)malloc(k * sizeof(wchar_t));
                if (!inner) abort();
                swprintf_s(inner, k, L"%s/%s", name, e.cFileName);
                swprintf_s(sub, n, L"%s\\%s", from, e.cFileName);
                Gather(c, p, sub, e, in, inner);
            } while (FindNextFileW(h, &e));
            FindClose(h);
        }
        free(sub);
    }
    free(name);
}
static void GatherAll(Change& c, Packing& p, const wchar_t* paths, u32 up) {
    InterlockedIncrement(p.scanning);
    for (const wchar_t* s = paths; *s && !*p.stop; s += wcslen(s) + 1) {
        const wchar_t* leaf = wcsrchr(s, L'\\');
        WIN32_FIND_DATAW d;
        wchar_t* from = Long(s);
        HANDLE h = leaf && leaf[1] ? FindFirstFileExW(from, FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, 0) : INVALID_HANDLE_VALUE;
        if (h == INVALID_HANDLE_VALUE) p.gone++;
        else { FindClose(h); Gather(c, p, from, d, up, ZipPath(*c.a, up, leaf + 1)); }
        free(from);
    }
    InterlockedDecrement(p.scanning);
}

// ------------------------------------------------------------------- public
ArcError MakeZip(const wchar_t* paths, const wchar_t* zip, Packing& p) {
    Change* c = (Change*)calloc(1, sizeof(Change));
    if (!c) abort();
    wcscpy_s(c->zip, zip);
    c->a = EmptyArchive();
    c->gone.Push(false);
    c->word = WordFor(zip);
    p.how = Clash::KeepBoth;
    GatherAll(*c, p, paths, 0);
    p.clashes = 0;
    ArcError err = *p.stop ? ArcError::Stopped : Apply(*c, p);
    EndChange(*c);
    free(c);
    return err;
}

template <class F> static ArcError ChangeZip(const wchar_t* path, Packing& p, F plan) {      // plan(c, item): false if there is nothing to do
    Change* c = (Change*)calloc(1, sizeof(Change));
    if (!c) abort();
    AcquireSRWLockExclusive(&s_changing);
    const wchar_t* rest;
    ArcError err = OpenChange(*c, path, rest);
    u32 at = err == ArcError::None ? Find(*c->a, rest) : 0;
    if (at == ~0u) err = ArcError::Missing;
    if (err == ArcError::None && plan(*c, at, err) && err == ArcError::None) err = *p.stop ? ArcError::Stopped : Apply(*c, p);
    if (err == ArcError::Password || err == ArcError::Wrong) wcscpy_s(p.locked, c->zip);
    ReleaseSRWLockExclusive(&s_changing);
    EndChange(*c);
    free(c);
    return err;
}
ArcError AddToZip(const wchar_t* paths, const wchar_t* folder, bool ask, Packing& p) {
    wchar_t temp[kMaxPath] = L"";
    Arr<wchar_t> outs;
    ArcError err = ArcError::None;
    if (InArchive(paths)) {         // from one archive to another
        static volatile long runs;
        Unpacking* u = (Unpacking*)calloc(1, sizeof(Unpacking));
        if (!u) abort();
        u->stop = p.stop; u->bytes = p.bytes; u->total = p.total; u->files = p.files; u->of = p.of;
        err = TempFolder(temp, PathHash(paths, GetTickCount64() * 64 + InterlockedIncrement(&runs))) ? Unpack(paths, temp, *u, outs) : ArcError::Write;
        p.links += u->links;
        p.gone += u->gone;
        p.unread += u->bad + u->odd;
        wcscpy_s(p.locked, u->locked);
        free(u);
    }
    if (err == ArcError::None) err = ChangeZip(folder, p, [&](Change& c, u32 at, ArcError& e) {
        if (!c.a->items[at].dir) { e = ArcError::Fixed; return false; }
        // If something in there has a password, the rest gets the same.
        for (ZipRec& r : c.map.recs) if (r.flags & 1 && r.item) {
            if ((c.word = WordFor(c.zip)) == nullptr) { e = ArcError::Password; return false; }
            ZipFeed* f = ::new (malloc(sizeof(ZipFeed))) ZipFeed();
            e = f->Open(c.disk, c.a->items[r.item], c.word);
            f->~ZipFeed();
            free(f);
            if (e == ArcError::Wrong) SetPassword(c.zip, nullptr);
            if (e != ArcError::None) return false;
            break;
        }
        GatherAll(c, p, outs.n ? outs.data : paths, at);
        if (ask && p.clashes) return false;
        p.clashes = 0;
        return c.adds.n > 0;
    });
    outs.Free();
    if (temp[0]) EraseTree(temp);
    return err;
}
ArcError DeleteFromZip(const wchar_t* paths, Packing& p) {
    return ChangeZip(paths, p, [&](Change& c, u32, ArcError&) {
        size_t skip = wcslen(c.zip) + 1;
        bool any = false;
        Arr<u32> ups;
        for (const wchar_t* s = paths; *s; s += wcslen(s) + 1) {
            u32 x = wcslen(s) > skip ? Find(*c.a, s + skip) : ~0u;
            if (x == ~0u || !x) { p.gone++; continue; }
            if (!c.gone[x]) ups.Push(c.a->items[x].up);
            c.gone[x] = any = true;
        }
        for (int i = 1; i < c.gone.n; i++) if (c.gone[c.a->items[i].up]) c.gone[i] = true;
        // A folder that was only there because of what was in it stays, now with an entry of its own.
        for (u32 up : ups) {
            Item& x = c.a->items[up];
            if (!up || c.gone[up] || x.at != ~0u) continue;
            bool empty = true;
            for (u32 i = x.first; i && empty; i = c.a->items[i].next) empty = c.gone[i];
            if (!empty) continue;
            x.at = kJustAdded;
            Added f{};
            f.dir = true;
            f.time = x.time;
            f.name = ZipPath(*c.a, x.up, c.a->Name(x));
            c.adds.Push(f);
        }
        ups.Free();
        return any;
    });
}
ArcError RenameInZip(const wchar_t* path, const wchar_t* name, Packing& p) {
    return ChangeZip(path, p, [&](Change& c, u32 at, ArcError& e) {
        if (!at) { e = ArcError::Missing; return false; }
        u32 x = Lookup(*c.a, c.a->items[at].up, name);
        if (x && x != at) { e = ArcError::Taken; return false; }
        c.renamed = at;
        c.name = name;
        return true;
    });
}
ArcError FolderInZip(const wchar_t* path, Packing& p) {
    wchar_t up[kMaxPath];
    const wchar_t* leaf = wcsrchr(path, L'\\');
    if (!leaf) return ArcError::Missing;
    wcsncpy_s(up, path, leaf - path);
    return ChangeZip(up, p, [&](Change& c, u32 at, ArcError& e) {
        if (Lookup(*c.a, at, leaf + 1)) { e = ArcError::Taken; return false; }
        Added f{};
        FILETIME t;
        GetSystemTimeAsFileTime(&t);
        f.dir = true;
        f.time = (u64)t.dwHighDateTime << 32 | t.dwLowDateTime;
        f.name = ZipPath(*c.a, at, leaf + 1);
        c.adds.Push(f);
        return true;
    });
}
ArcError ReverseZip(const wchar_t* zip, const wchar_t* patch, Packing& p) {
    AcquireSRWLockExclusive(&s_changing);
    PatchHead h{};
    Arr<PatchSpan> spans;
    Maker m{};
    m.h = INVALID_HANDLE_VALUE;
    u64 size = 0, time = 0;
    Disk *from = OpenDisk(patch), *now = nullptr;
    ArcError err = ArcError::Changed;
    if (from && from->Read(0, &h, sizeof h) == sizeof h && h.magic == kPatch && Stat(zip, size, time) && size == h.size && time == h.time && (now = OpenDisk(zip)) != nullptr) {
        u32 n = h.spans * (u32)sizeof(PatchSpan);
        if (from->Read(sizeof h, spans.Grow((int)h.spans), n) == n) err = ArcError::None;
        InterlockedAdd64(p.total, (LONG64)h.old_size);
    }
    if (err == ArcError::None && NewMaker(m, zip, now, p.stop, p.bytes)) {
        u64 at = sizeof h + (u64)spans.n * sizeof(PatchSpan);
        for (PatchSpan& s : spans) {
            if (!s.here) { m.Keep(s.off, s.n); continue; }
            for (u64 left = s.n; left && m.err == ArcError::None;) {
                m.Carry();
                u32 k = (u32)Min(left, (u64)kPiece);
                if (from->Read(at, m.copy, k) != k) { m.err = ArcError::Damaged; break; }
                m.Raw(m.copy, k);
                InterlockedAdd64(p.bytes, k);
                at += k;
                left -= k;
            }
        }
        Shut(m, h.old_time);
    }
    if (err == ArcError::None) err = m.err;
    if (err == ArcError::None && m.size != h.old_size) err = ArcError::Damaged;
    if (err == ArcError::None) {
        MakePatch(m, *now, time, p.undo);
        now->Close();
        now = nullptr;
        err = Swap(zip, m);
        if (err != ArcError::None && p.undo[0]) { DeleteFileW(p.undo); p.undo[0] = 0; }
    }
    p.changed = err == ArcError::None;
    if (now) now->Close();
    if (from) from->Close();
    EndMaker(m);
    spans.Free();
    ReleaseSRWLockExclusive(&s_changing);
    return err;
}

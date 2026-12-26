// Makes zip files. Part of archive.cpp. A new one gets its name when it is complete.

constexpr u32 kPiece = 1 << 20;         // long files are packed in pieces of this size, on several threads

// ------------------------------------------------------------------ writing
struct Maker {
    HANDLE h;
    wchar_t* path;                      // as made by Long
    u64 at;
    u8* buf;
    u32 used;
    u64 size;                           // written so far, buf not included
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
    void Write(const void* d, u32 n) {
        const u8* p = (const u8*)d;
        if (used + n > kPiece) Flush();
        if (n >= kPiece) { Out(p, n, size); size += n; }
        else { memcpy(buf + used, p, n); used += n; }
        at += n;
    }
    void Patch(u64 where, const void* p, u32 n) { Flush(); Out((const u8*)p, n, where); }
    void Back(u64 where) {              // forgets what came after
        if (where >= size) used = u32(where - size);
        else { size = where; used = 0; }
        at = where;
    }
};

static bool NewMaker(Maker& m, const wchar_t* near_) {
    static volatile long runs;
    wchar_t p[kMaxPath];
    const wchar_t* slash = wcsrchr(near_, L'\\');
    m = {};
    m.h = INVALID_HANDLE_VALUE;
    if (!slash || _snwprintf_s(p, _TRUNCATE, L"%.*s\\~dirk-%x.tmp", int(slash - near_), near_, GetCurrentProcessId() * 1000 + InterlockedIncrement(&runs)) < 0) { m.err = ArcError::Write; return false; }
    m.path = Long(p);
    m.h = CreateFileW(m.path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (m.h == INVALID_HANDLE_VALUE) { m.err = GetLastError() == ERROR_DISK_FULL ? ArcError::Full : ArcError::Write; return false; }
    m.buf = (u8*)malloc(kPiece);
    if (!m.buf) abort();
    return true;
}
static void Shut(Maker& m) {      // everything is written, or it failed
    m.Flush();
    if (m.err == ArcError::None) {
        LARGE_INTEGER end;
        end.QuadPart = (LONGLONG)m.size;
        if (!SetFilePointerEx(m.h, end, nullptr, FILE_BEGIN) || !SetEndOfFile(m.h) || !FlushFileBuffers(m.h)) m.err = ArcError::Write;
    }
    CloseHandle(m.h);
    m.h = INVALID_HANDLE_VALUE;
}
static void EndMaker(Maker& m) {        // also takes away the file, unless it has got its place
    if (m.h != INVALID_HANDLE_VALUE) CloseHandle(m.h);
    if (m.path) DeleteFileW(m.path);
    free(m.path);
    free(m.buf);
}

static void Add16(Arr<u8>& a, u32 v) { u8* p = a.Grow(2); p[0] = (u8)v; p[1] = u8(v >> 8); }
static void Add32(Arr<u8>& a, u32 v) { Add16(a, v & 0xFFFF); Add16(a, v >> 16); }
static void Add64(Arr<u8>& a, u64 v) { Add32(a, (u32)v); Add32(a, u32(v >> 32)); }
static void AddBytes(Arr<u8>& a, const void* p, int n) { if (n) memcpy(a.Grow(n), p, n); }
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
    u64 real, time;             // what the file says itself, once it is open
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
    bool one_by_one, again;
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
    s.real = f.size;
    if (f.dir || *w.stop) return;
    u32 before = (u32)Min(s.off, (u64)kDeflateBack);
    Fit(s.in, s.in_cap, before + s.n + 1);
    if (w.one_by_one) AcquireSRWLockExclusive(&w.disk);
    HANDLE h = CreateFileW(f.from, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    s.failed = h == INVALID_HANDLE_VALUE;
    LARGE_INTEGER z;
    FILETIME t;
    if (!s.failed && s.first && !w.again && GetFileSizeEx(h, &z) && GetFileTime(h, nullptr, nullptr, &t)) { s.real = (u64)z.QuadPart; s.time = (u64)t.dwHighDateTime << 32 | t.dwLowDateTime; }
    if (s.real != f.size) { CloseHandle(h); if (w.one_by_one) ReleaseSRWLockExclusive(&w.disk); return; }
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
    u64 at = ToLocal(f.time);
    FILETIME local{(DWORD)at, DWORD(at >> 32)};
    WORD date = 0x21, clock = 0;        // the first day there is
    if (!FileTimeToDosDateTime(&local, &date, &clock)) { date = 0x21; clock = 0; }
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
// What a folder says about a file can be old, if it is being written or was changed under another of its names. Files that turn
// out to have another size go to later, with the right one. Without later, the size given is how much of a file is packed.
static void PackAll(Maker& m, Arr<Added>& files, const wchar_t* word, Arr<u8>& list, u64& count, Packing& p, Arr<Added>* later) {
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
    w->again = !later;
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
    bool dead = false, put_off = false;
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
        if (s.first) { Free(seal); seal = s.seal; s.seal = nullptr; dead = false; begun = m.at; }
        if (s.first) if ((put_off = !f.dir && s.real != f.size) == true) {
            InterlockedAdd64(p.total, (LONG64)(s.real - f.size));
            later->Push(f);
            (*later)[later->n - 1].size = s.real;
            (*later)[later->n - 1].time = s.time;
        }
        if (put_off) continue;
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

// ------------------------------------------------------------------- the zip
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
static Str FreeName(const Archive& a, u32 up, Str leaf, bool dir, wchar_t (&buf)[256]) {
    int stem = dir ? -1 : (int)leaf.rfind(L'.');
    if (stem <= 0) stem = (int)leaf.size();
    for (int k = 2;; k++) {
        Str s{buf, (size_t)_snwprintf_s(buf, _TRUNCATE, L"%.*s (%d)%.*s", Min(stem, 200), leaf.data(), k, (int)Min(leaf.size() - stem, (size_t)40), leaf.data() + stem)};
        if (!Lookup(a, up, s)) return s;
    }
}
static void Gather(Arr<Added>& adds, Packing& p, const wchar_t* from, const WIN32_FIND_DATAW& d, const wchar_t* name) {
    if (*p.stop) return;
    if (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && IsReparseTagNameSurrogate(d.dwReserved0)) { p.links++; return; }
    Added f{};
    f.dir = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    f.attr = d.dwFileAttributes;
    f.size = f.dir ? 0 : (u64)d.nFileSizeHigh << 32 | d.nFileSizeLow;
    f.time = (u64)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime;
    f.name = _wcsdup(name);
    if (!f.dir) { f.from = _wcsdup(from); InterlockedAdd64(p.total, (LONG64)f.size); InterlockedIncrement64(p.of); }
    adds.Push(f);
    if (!f.dir) return;
    size_t n = wcslen(from) + 262, k = wcslen(name) + 262;
    wchar_t *sub = (wchar_t*)malloc(n * sizeof(wchar_t)), *inner = (wchar_t*)malloc(k * sizeof(wchar_t));
    if (!sub || !inner) abort();
    swprintf_s(sub, n, L"%s\\*", from);
    WIN32_FIND_DATAW e;
    HANDLE h = FindFirstFileExW(sub, FindExInfoBasic, &e, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) p.unread++;
    else {
        do {
            if (!wcscmp(e.cFileName, L".") || !wcscmp(e.cFileName, L"..")) continue;
            swprintf_s(inner, k, L"%s/%s", name, e.cFileName);
            swprintf_s(sub, n, L"%s\\%s", from, e.cFileName);
            Gather(adds, p, sub, e, inner);
        } while (FindNextFileW(h, &e));
        FindClose(h);
    }
    free(sub);
    free(inner);
}

ArcError MakeZip(const wchar_t* paths, const wchar_t* zip, Packing& p) {
    Arr<Added> adds;
    Archive* names = EmptyArchive();        // items from different folders may be called the same
    InterlockedIncrement(p.scanning);
    for (const wchar_t* s = paths; *s && !*p.stop; s += wcslen(s) + 1) {
        const wchar_t* slash = wcsrchr(s, L'\\');
        WIN32_FIND_DATAW d{};
        wchar_t buf[256], *from = Long(s);
        HANDLE h = slash && slash[1] ? FindFirstFileExW(from, FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, 0) : INVALID_HANDLE_VALUE;
        if (h == INVALID_HANDLE_VALUE) p.gone++;
        else {
            FindClose(h);
            bool dir = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
            Str leaf{slash + 1};
            if (Lookup(*names, 0, leaf)) leaf = FreeName(*names, 0, leaf, dir, buf);
            Insert(*names, 0, leaf, dir);
            Gather(adds, p, from, d, leaf.data());
        }
        free(from);
    }
    Drop(names);
    InterlockedDecrement(p.scanning);

    Maker m{};
    m.h = INVALID_HANDLE_VALUE;
    m.err = ArcError::Stopped;
    Arr<u8> list;
    u64 count = 0;
    wchar_t* word = WordFor(zip);
    if (!*p.stop && NewMaker(m, zip)) {
        Arr<Added> later;
        PackAll(m, adds, word, list, count, p, &later);
        if (m.err == ArcError::None) PackAll(m, later, word, list, count, p, nullptr);
        later.Free();
        if (m.err == ArcError::None && !count) m.err = ArcError::Empty;
        // The list, and the way to it.
        u64 at = m.at, size = list.n;
        if (count >= 0xFFFF || size >= 0xFFFFFFFF || at >= 0xFFFFFFFF) {
            Add32(list, 0x06064B50); Add64(list, 44); Add16(list, 45); Add16(list, 45); Add32(list, 0); Add32(list, 0);
            Add64(list, count); Add64(list, count); Add64(list, size); Add64(list, at);
            Add32(list, 0x07064B50); Add32(list, 0); Add64(list, at + size); Add32(list, 1);
        }
        Add32(list, 0x06054B50); Add32(list, 0);
        Add16(list, (u32)Min(count, (u64)0xFFFF)); Add16(list, (u32)Min(count, (u64)0xFFFF));
        Add32(list, Cap32(size)); Add32(list, Cap32(at));
        Add16(list, 0);
        m.Write(list.data, list.n);
        Shut(m);
    }
    if (m.err == ArcError::None) {      // is it what it should be?
        Archive* a = EmptyArchive();
        Disk* d = OpenDisk(m.path);
        if (!d || ListZip(*a, *d) != ArcError::None || a->cut) m.err = ArcError::Write;
        if (d) d->Close();
        Drop(a);
    }
    if (m.err == ArcError::None) {
        wchar_t* to = Long(zip);
        SetFileAttributesW(m.path, FILE_ATTRIBUTE_NORMAL);
        if (!MoveFileExW(m.path, to, 0)) m.err = GetLastError() == ERROR_ALREADY_EXISTS || GetLastError() == ERROR_FILE_EXISTS ? ArcError::Taken : ArcError::Write;
        free(to);
    }
    ArcError err = m.err;
    EndMaker(m);
    list.Free();
    for (Added& f : adds) { free(f.from); free(f.name); }
    adds.Free();
    Wipe(word);
    return err;
}

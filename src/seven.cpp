// Takes off a 7z archive what Windows' library can't do, or not well, so that it can read the rest: the encryption, PPMd, and
// most filters. That is undone while contents are being read. The list of files is written anew, as if none of it had been
// used; all that describes files stays as it is.
#include "archive.h"
#include <windows.h>
#include <bcrypt.h>
#include <new>

using namespace haft;

constexpr u64 kMaxHeader = 256u << 20;

struct In {
    const u8 *p, *end;
    bool bad;
    u8 Byte() { if (p >= end) { bad = true; return 0; } return *p++; }
    u64 Num() {
        u8 first = Byte(), mask = 0x80;
        u64 v = 0;
        for (int i = 0; i < 8; i++, mask >>= 1) {
            if (!(first & mask)) return v | (u64)(first & (mask - 1)) << (8 * i);
            v |= (u64)Byte() << (8 * i);
        }
        return v;
    }
    int Count(int max) { u64 v = Num(); if (v > (u64)Max(max, 0)) { bad = true; return 0; } return (int)v; }
    int Left() const { return (int)(end - p); }     // no count can be larger than what describes it
    const u8* Skip(u64 n) { const u8* at = p; if (n > (u64)(end - p)) { bad = true; p = end; return at; } p += n; return at; }
};
static void PutNum(Arr<u8>& out, u64 v) {
    u8 first = 0, mask = 0x80;
    int i = 0;
    for (; i < 8; i++, mask >>= 1) {
        if (v < 1ull << (7 * (i + 1))) { first |= u8(v >> (8 * i)); break; }
        first |= mask;
    }
    out.Push(first);
    for (; i > 0; i--) { out.Push((u8)v); v >>= 8; }
}
static void PutBytes(Arr<u8>& out, const void* p, size_t n) { if (n) memcpy(out.Grow((int)n), p, n); }

enum : u32 { kCopy = 0, kDelta = 3, kArm64 = 10, kLzma2 = 0x21, kSwap2 = 0x20302, kSwap4 = 0x20304, kLzma = 0x30101, kPpmd = 0x30401, kDeflate = 0x40108, kBzip2 = 0x40202,
              kPpc = 0x3030205, kIa64 = 0x3030401, kArm = 0x3030501, kArmt = 0x3030701, kSparc = 0x3030805, kAes = 0x6F10701 };

struct Coder {
    const u8 *id, *props;
    int id_n, props_n, ins, outs, in0, out0, pack, step;        // pack, step: the size of what it makes belongs there
    bool gone;
    u32 Id() const { u32 v = 0; if (id_n < 1 || id_n > 4 || ins != 1 || outs != 1) return ~0u; for (int i = 0; i < id_n; i++) v = v << 8 | id[i]; return v; }
};
static bool IsFilter(const Coder& k) {      // one that is done here. The one for x86 programs is left to the library
    switch (k.Id()) {
    case kDelta: return k.props_n == 1;
    case kArm64: return !k.props_n || k.props_n == 4;
    case kSwap2: case kSwap4: case kPpc: case kIa64: case kArm: case kArmt: case kSparc: return !k.props_n;
    }
    return false;
}
struct Bind { int in, out; };
struct Step { u32 id; int props_n; u8 props[5]; u64 size; };        // done here. size: of what comes out
struct Stream { u64 at, size, mid, plain; const u8* props; int props_n, step, steps; };       // props: of the encryption, or null. mid: without it and its padding. plain: after the steps
struct Layout {
    Arr<Stream> packs;
    Arr<Step> steps;
    Arr<u8> info;           // the description of all of it, without what is done here
    bool aes;
    void Free() { packs.Free(); steps.Free(); info.Free(); }
};

// Reads what follows the mark for the streams, up to where the sizes of single files begin.
static bool ReadLayout(In& in, u64 file, Layout& l) {
    u8 id = in.Byte();
    u64 pos = 0;
    if (id == 6) {
        pos = in.Num() + 32;
        int n = in.Count(in.Left());
        id = in.Byte();
        if (id == 9) {
            for (int i = 0; i < n && !in.bad; i++) { u64 z = in.Num(); l.packs.Push({pos, z, z, z, nullptr, 0, 0, 0}); if (z > file || pos > file - z) return false; pos += z; }
            id = in.Byte();
        }
        if (id == 10) {
            u8 all = in.Byte();
            int k = n;
            if (!all) { const u8* bits = in.Skip((n + 7) / 8); if (in.bad) return false; k = 0; for (int i = 0; i < n; i++) k += bits[i / 8] >> (7 - i % 8) & 1; }
            in.Skip(4ull * k);
            id = in.Byte();
        }
        if (id || in.bad || l.packs.n != n) return false;
        id = in.Byte();
    }
    if (id != 7 || in.Byte() != 11) return false;
    int folders = in.Count(in.Left());
    if (in.Byte()) return false;
    Arr<Coder> coders;
    Arr<u8> body, sizes;
    int pack = 0;
    bool ok = true;
    struct Folder { int coder, coders; };
    Arr<Folder> list;
    for (int f = 0; f < folders && ok && !in.bad; f++) {
        Folder d{coders.n, in.Count(32)};
        int ins = 0, outs = 0;
        for (int c = 0; c < d.coders && !in.bad; c++) {
            u8 flags = in.Byte();
            Coder k{};
            k.id_n = flags & 15;
            k.id = in.Skip(k.id_n);
            k.ins = k.outs = 1;
            if (flags & 0x10) { k.ins = in.Count(32); k.outs = in.Count(32); }
            if (flags & 0x20) { k.props_n = in.Count(1 << 16); k.props = in.Skip(k.props_n); }
            if (flags & 0x80 || in.bad) { ok = false; break; }
            k.in0 = ins;
            k.out0 = outs;
            ins += k.ins;
            outs += k.outs;
            k.pack = -1;
            coders.Push(k);
        }
        if (!ok || in.bad || !outs || ins > 64 || outs > 64) { ok = false; break; }
        Bind binds[64];
        int bn = outs - 1, packed[64], pn = ins - bn;
        if (pn < 1) { ok = false; break; }
        for (int i = 0; i < bn; i++) { binds[i] = {in.Count(ins - 1), in.Count(outs - 1)}; }
        if (pn == 1) {
            packed[0] = -1;
            for (int i = 0; i < ins; i++) { bool bound = false; for (int b = 0; b < bn; b++) bound |= binds[b].in == i; if (!bound) { packed[0] = i; break; } }
            if (packed[0] < 0) { ok = false; break; }
        } else for (int i = 0; i < pn; i++) packed[i] = in.Count(ins - 1);
        if (in.bad || pack + pn > l.packs.n) { ok = false; break; }

        // A step that reads straight from the file and can be done here goes, and what it fed reads from the file instead.
        Coder* own = coders.data + d.coder;
        auto fed = [&](int out) { int b = 0; while (b < bn && binds[b].out != out) b++; return b; };
        auto reader = [&](int input) { for (int c = 0; c < d.coders; c++) if (!own[c].gone && own[c].ins == 1 && own[c].outs == 1 && own[c].in0 == input) return c; return -1; };
        auto drop = [&](int c, int slot) {
            int b = fed(own[c].out0);
            if (b == bn) { ok = false; return; }
            packed[slot] = binds[b].in;
            own[c].gone = true;
            for (bn--; b < bn; b++) binds[b] = binds[b + 1];       // in the same order, on which the library depends
        };
        for (int i = 0; i < pn && ok; i++) {
            Stream& s = l.packs[pack + i];
            s.step = l.steps.n;
            int kept = -1, c = reader(packed[i]);
            while (c >= 0 && ok) {
                Coder& k = own[c];
                u32 what = k.Id();
                int b = fed(k.out0), then = b < bn ? reader(binds[b].in) : -1;
                // What the library can unpack comes from there, if a filter follows that it does not have for this.
                bool lzma = what == kLzma || what == kLzma2, first = l.steps.n == s.step && then >= 0 && IsFilter(own[then]);
                if (what == kAes) {
                    if (kept >= 0) ok = false;
                    l.aes = true;
                    s.props = k.props;
                    s.props_n = k.props_n;
                    k.pack = pack + i;
                    k.step = -1;
                } else if (IsFilter(k) || (what == kPpmd && k.props_n == 5) || (first && k.props_n <= 5 && (what == kDeflate || what == kBzip2 || (lzma && own[then].Id() != kDelta)))) {
                    if (l.steps.n - s.step == 8) ok = false;
                    Step t{what, k.props_n, {}, 0};
                    memcpy(t.props, k.props, k.props_n);
                    k.pack = pack + i;
                    k.step = l.steps.n;
                    l.steps.Push(t);
                } else if (what != kCopy || !first) break;
                if (kept >= 0) drop(kept, i);
                kept = c;
                c = then;
            }
            s.steps = l.steps.n - s.step;
            if (kept < 0 || !ok) continue;
            Coder& k = own[kept];
            if (!s.steps && fed(k.out0) < bn) { drop(kept, i); continue; }
            k.id = (const u8*)"\0";         // the last one becomes a plain copy, since the library wants more than a filter
            k.id_n = 1;
            k.props_n = 0;
        }
        for (int c = 0; c < d.coders; c++) if (!own[c].gone && own[c].Id() == kAes) ok = false;
        if (!ok) break;
        int gone = 0;
        for (int c = 0; c < d.coders; c++) gone += own[c].gone;
        auto less = [&](int i, bool out) { int n = i; for (int c = 0; c < d.coders; c++) if (own[c].gone) n -= (out ? own[c].out0 : own[c].in0) < i; return (u64)n; };
        PutNum(body, d.coders - gone);
        for (int c = 0; c < d.coders; c++) {
            Coder& k = own[c];
            if (k.gone) continue;
            bool many = k.ins != 1 || k.outs != 1;
            body.Push(u8(k.id_n | (many ? 0x10 : 0) | (k.props_n ? 0x20 : 0)));
            PutBytes(body, k.id, k.id_n);
            if (many) { PutNum(body, k.ins); PutNum(body, k.outs); }
            if (k.props_n) { PutNum(body, k.props_n); PutBytes(body, k.props, k.props_n); }
        }
        for (int b = 0; b < bn; b++) { PutNum(body, less(binds[b].in, false)); PutNum(body, less(binds[b].out, true)); }
        if (pn > 1) for (int i = 0; i < pn; i++) PutNum(body, less(packed[i], false));
        pack += pn;
        list.Push(d);
    }
    ok = ok && !in.bad && in.Byte() == 12;
    for (int f = 0; f < list.n && ok; f++) {
        Folder& d = list[f];
        for (int c = 0; c < d.coders; c++) {
            Coder& k = coders[d.coder + c];
            for (int o = 0; o < k.outs; o++) {
                u64 z = in.Num();
                if (k.pack >= 0 && k.step >= 0) l.steps[k.step].size = z;
                else if (k.pack >= 0) { Stream& s = l.packs[k.pack]; if (z > s.size || s.size % 16) ok = false; s.mid = z; }
                if (!k.gone) PutNum(sizes, z);
            }
        }
    }
    ok = ok && !in.bad;
    for (Stream& s : l.packs) s.plain = s.steps ? l.steps[s.step + s.steps - 1].size : s.mid;
    const u8* rest = in.p;          // checksums and the end mark
    if (ok) {
        id = in.Byte();
        if (id == 10) {
            int k = folders;
            if (!in.Byte()) { const u8* bits = in.Skip((folders + 7) / 8); k = 0; if (!in.bad) for (int i = 0; i < folders; i++) k += bits[i / 8] >> (7 - i % 8) & 1; }
            in.Skip(4ull * k);
            id = in.Byte();
        }
        ok = !id && !in.bad;
    }
    if (ok) {
        Arr<u8>& o = l.info;
        if (l.packs.n) {
            o.Push(6);
            PutNum(o, 0);
            PutNum(o, l.packs.n);
            o.Push(9);
            for (Stream& s : l.packs) PutNum(o, s.plain);
            o.Push(0);
        }
        o.Push(7);
        o.Push(11);
        PutNum(o, folders);
        o.Push(0);
        PutBytes(o, body.data, body.n);
        o.Push(12);
        PutBytes(o, sizes.data, sizes.n);
        PutBytes(o, rest, in.p - rest);
    }
    coders.Free();
    body.Free();
    sizes.Free();
    list.Free();
    return ok;
}

// ----------------------------------------------------------------- decrypting
// The password goes through SHA-256 half a million times, which is what makes guessing slow. So keep the last result.
struct Secret { u8 key[32], iv[16]; bool ok; };
static Secret MakeKey(const u8* props, int n, const wchar_t* word) {
    Secret k{};
    if (n < 1) return k;
    int power = props[0] & 0x3F, salt_n = props[0] >> 7 & 1, iv_n = props[0] >> 6 & 1, at = 1;
    if (props[0] & 0xC0) {
        if (n < 2) return k;
        salt_n += props[1] >> 4;
        iv_n += props[1] & 15;
        at = 2;
    }
    if (at + salt_n + iv_n > n || iv_n > 16 || (power > 24 && power != 0x3F)) return k;
    const u8* salt = props + at;
    memcpy(k.iv, salt + salt_n, iv_n);
    size_t word_n = wcslen(word) * 2;

    static SRWLOCK lock = SRWLOCK_INIT;
    static struct { u8 props[34]; int n; u8 word[32], key[32]; } kept;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return k;
    u8 mark[32];
    BCryptHash(alg, nullptr, 0, (u8*)word, (ULONG)word_n, mark, 32);
    AcquireSRWLockExclusive(&lock);
    if (kept.n == 1 + salt_n && kept.props[0] == power && !memcmp(kept.props + 1, salt, salt_n) && !memcmp(kept.word, mark, 32)) { memcpy(k.key, kept.key, 32); k.ok = true; }
    ReleaseSRWLockExclusive(&lock);
    if (!k.ok && power == 0x3F) {
        memcpy(k.key, salt, Min(salt_n, 32));
        memcpy(k.key + Min(salt_n, 32), word, Min(word_n, (size_t)32 - Min(salt_n, 32)));
        k.ok = true;
    } else if (!k.ok && BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) >= 0) {
        size_t unit = salt_n + word_n + 8;
        u32 many = (u32)Max((size_t)1, 65536 / unit);
        if (u8* block = (u8*)malloc(unit * many)) {
            for (u32 i = 0; i < many; i++) { memcpy(block + unit * i, salt, salt_n); memcpy(block + unit * i + salt_n, word, word_n); }
            k.ok = true;
            for (u64 i = 0, all = 1ull << power; i < all && k.ok;) {
                u32 m = (u32)Min((u64)many, all - i);
                for (u32 j = 0; j < m; j++) { u64 v = i + j; memcpy(block + unit * j + unit - 8, &v, 8); }
                k.ok = BCryptHashData(h, block, (ULONG)(unit * m), 0) >= 0;
                i += m;
            }
            SecureZeroMemory(block, unit * many);
            free(block);
            k.ok = k.ok && BCryptFinishHash(h, k.key, 32, 0) >= 0;
        }
        BCryptDestroyHash(h);
        if (k.ok) {
            AcquireSRWLockExclusive(&lock);
            kept.n = 1 + salt_n;
            kept.props[0] = (u8)power;
            memcpy(kept.props + 1, salt, salt_n);
            memcpy(kept.word, mark, 32);
            memcpy(kept.key, k.key, 32);
            ReleaseSRWLockExclusive(&lock);
        }
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return k;
}

// Puts back what a filter did before the contents were packed. Most of them turn the targets of jumps in a program into
// distances, or rather the other way round, since then the same target always looks the same.
struct Filter final : Flow {
    Flow* from;
    u32 id, pc, at = 0, ready = 0, have = 0;        // of buf, up to ready is done
    int apart, turn = 0;                            // for kDelta: a byte is the difference from the one that far before it
    bool end = false;
    u8 before[256] = {}, buf[1 << 16];

    Filter(Flow* f, const Step& s) : from(f), id(s.id), pc(0), apart(s.props[0] + 1) { if (s.props_n == 4) memcpy(&pc, s.props, 4); }
    void Close() override { from->Close(); free(this); }
    u32 More(u8* to, u32 n) override {
        while (at == ready) {
            if (end) { if (ready == have) return 0; ready = have; break; }      // the last bytes were too few for it
            memmove(buf, buf + ready, have - ready);
            have -= ready;
            at = ready = 0;
            u32 k = from->More(buf + have, sizeof buf - have);
            if (!k) { end = true; continue; }
            have += k;
            ready = Undo(buf, have);
            pc += ready;
        }
        n = Min(n, ready - at);
        memcpy(to, buf + at, n);
        at += n;
        return n;
    }
    static u32 Big(const u8* p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
    static void PutBig(u8* p, u32 v) { p[0] = u8(v >> 24); p[1] = u8(v >> 16); p[2] = u8(v >> 8); p[3] = (u8)v; }
    u32 Undo(u8* p, u32 n) {                        // how much of it is done
        u32 i = 0;
        switch (id) {
        case kDelta: for (; i < n; i++) { p[i] = before[turn] = u8(before[turn] + p[i]); if (++turn == apart) turn = 0; } return n;
        case kSwap2: for (; i + 2 <= n; i += 2) { u8 t = p[i]; p[i] = p[i + 1]; p[i + 1] = t; } return i;
        case kSwap4: for (; i + 4 <= n; i += 4) { u32 v = Big(p + i); memcpy(p + i, &v, 4); } return i;
        case kArm:
            for (; i + 4 <= n; i += 4) if (p[i + 3] == 0xEB) {
                u32 v = (p[i] | p[i + 1] << 8 | (u32)p[i + 2] << 16) - ((pc + i + 8) >> 2);
                p[i] = (u8)v; p[i + 1] = u8(v >> 8); p[i + 2] = u8(v >> 16);
            }
            return i;
        case kArmt:
            for (; i + 4 <= n; i += 2) if ((p[i + 1] & 0xF8) == 0xF0 && (p[i + 3] & 0xF8) == 0xF8) {
                u32 v = ((p[i + 1] & 7u) << 19 | p[i] << 11 | (p[i + 3] & 7) << 8 | p[i + 2]) - ((pc + i + 4) >> 1);
                p[i + 1] = u8(0xF0 | (v >> 19 & 7)); p[i] = u8(v >> 11); p[i + 3] = u8(0xF8 | (v >> 8 & 7)); p[i + 2] = (u8)v;
                i += 2;
            }
            return i;
        case kPpc: for (; i + 4 <= n; i += 4) { u32 v = Big(p + i); if ((v & 0xFC000003) == 0x48000001) PutBig(p + i, 0x48000001 | ((v & 0x3FFFFFC) - (pc + i) & 0x3FFFFFC)); } return i;
        case kSparc:
            for (; i + 4 <= n; i += 4) {
                u32 v = Big(p + i);
                if (v >> 22 != 0x100 && v >> 22 != 0x1FF) continue;
                v -= (pc + i) >> 2;
                PutBig(p + i, ((0 - (v >> 22 & 1)) << 22 & 0x3FFFFFFF) | (v & 0x3FFFFF) | 0x40000000);
            }
            return i;
        case kArm64:
            for (; i + 4 <= n; i += 4) {
                u32 v, at_ = pc + i;
                memcpy(&v, p + i, 4);
                if (v >> 26 == 0x25) v = 0x94000000 | ((v - (at_ >> 2)) & 0x3FFFFFF);
                else if ((v & 0x9F000000) == 0x90000000) {
                    u32 far_ = (v >> 29 & 3) | (v >> 3 & 0x1FFFFC);
                    if ((far_ + 0x20000) & 0x1C0000) continue;
                    far_ -= at_ >> 12;
                    v = (v & 0x9000001F) | (far_ & 3) << 29 | (far_ & 0x3FFFC) << 3 | ((0 - (far_ & 0x20000)) & 0xE00000);
                } else continue;
                memcpy(p + i, &v, 4);
            }
            return i;
        case kIa64:
            for (; i + 16 <= n; i += 16) {
                static const u8 jumps[32] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 4, 6, 6, 0, 0, 7, 7, 4, 4, 0, 0, 4, 4, 0, 0};
                for (int k = 0; k < 3; k++) {
                    if (!(jumps[p[i] & 31] >> k & 1)) continue;
                    int bit = 5 + 41 * k, off = bit & 7;
                    u8* q = p + i + bit / 8;
                    u64 all = 0;
                    memcpy(&all, q, 6);
                    u64 v = all >> off;
                    if ((v >> 37 & 15) != 5 || v >> 9 & 7) continue;
                    u32 to = (u32(v >> 13 & 0xFFFFF) | u32(v >> 36 & 1) << 20) - ((pc + i) >> 4);
                    v = (v & ~(0x8FFFFFull << 13)) | (u64)(to & 0xFFFFF) << 13 | (u64)(to & 0x100000) << 16;
                    all = (all & ((1u << off) - 1)) | v << off;
                    memcpy(q, &all, 6);
                }
            }
            return i;
        }
        return n;
    }
};

// The archive as it would be without all that: a new start, the contents, and a new list. For one thread.
struct Plain final : Bytes {
    struct Part { u64 at, from, size, mid, packed; BCRYPT_KEY_HANDLE key; u8 iv[16]; bool aes; int step, steps; };
    Bytes* file;
    BCRYPT_ALG_HANDLE alg = nullptr;
    Arr<Part> parts;
    Arr<Step> steps;
    Arr<u8> list;
    Flow* open = nullptr;           // the part that is being unpacked, which only goes forward
    int open_part = 0;
    u64 open_at = 0;
    u8 head[32];
    u64 list_at = 32;
    u8* buf = nullptr;
    static constexpr u32 kBuf = 1 << 17;

    explicit Plain(Bytes* f) : file(f) {}
    void Close() override {
        if (open) open->Close();
        for (Part& p : parts) if (p.key) BCryptDestroyKey(p.key);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
        parts.Free();
        steps.Free();
        list.Free();
        free(buf);
        free(this);
    }
    bool Fill(Layout& l, const wchar_t* word) {
        buf = (u8*)malloc(kBuf + 16);
        if (!buf || BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) < 0 ||
            BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_CBC, sizeof BCRYPT_CHAIN_MODE_CBC, 0) < 0) return false;
        for (Stream& s : l.packs) {
            Part p{list_at, s.at, s.plain, s.mid, s.size, nullptr, {}, s.props != nullptr, s.step, s.steps};
            if (p.aes && word) {
                Secret k = MakeKey(s.props, s.props_n, word);
                if (!k.ok || BCryptGenerateSymmetricKey(alg, &p.key, nullptr, 0, k.key, 32, 0) < 0) return false;
                memcpy(p.iv, k.iv, 16);
                SecureZeroMemory(&k, sizeof k);
            }
            parts.Push(p);
            if (s.plain >> 60 || (list_at += s.plain) >> 60) return false;
        }
        steps = l.steps;
        l.steps = {};
        return true;
    }
    void Finish(Layout& l) {        // as an archive with one file in it
        static const u8 start[] = {1, 4}, one[] = {8, 0, 0, 5, 1, 0x11, 5, 0, 'h', 0, 0, 0, 0, 0};
        PutBytes(list, start, sizeof start);
        PutBytes(list, l.info.data, l.info.n);
        PutBytes(list, one, sizeof one);        // single files, of which the library wants to hear even if there is one, and its name
        Finish();
    }
    void Finish() {         // once list is there
        static const u8 magic[] = {'7', 'z', 0xBC, 0xAF, 0x27, 0x1C, 0, 4};
        memcpy(head, magic, 8);
        u64 off = list_at - 32, n = list.n;
        u32 crc = Crc(0, list.data, list.n);
        memcpy(head + 12, &off, 8);
        memcpy(head + 20, &n, 8);
        memcpy(head + 28, &crc, 4);
        crc = Crc(0, head + 12, 20);
        memcpy(head + 8, &crc, 4);
        size = list_at + list.n;
    }
    u32 ReadRaw(Part& p, u64 off, u8* to, u32 n) {     // without the encryption
        n = (u32)Min((u64)n, p.mid - Min(off, p.mid));
        if (!n) return 0;
        if (!p.aes) return file->Read(p.from + off, to, n);
        if (!p.key) { memset(to, 0, n); return n; }
        // Every block needs the one before it.
        u64 start = off & ~15ull;
        u32 skip = (u32)(off - start), want = Min((skip + n + 15) & ~15u, kBuf);
        n = Min(n, want - skip);
        u8 iv[16];
        if (!start) { memcpy(iv, p.iv, 16); if (file->Read(p.from, buf, want) != want) return 0; }
        else { if (file->Read(p.from + start - 16, buf, want + 16) != want + 16) return 0; memcpy(iv, buf, 16); }
        u8* data = start ? buf + 16 : buf;
        ULONG got = 0;
        if (BCryptDecrypt(p.key, data, want, nullptr, iv, 16, data, want, &got, 0) < 0 || got != want) return 0;
        memcpy(to, data + skip, n);
        return n;
    }
    Flow* Unpack(int part);
    u32 ReadPart(int part, u64 off, u8* to, u32 n) {
        Part& p = parts[part];
        n = (u32)Min((u64)n, p.size - off);
        if (!p.steps) return ReadRaw(p, off, to, n);
        if (p.aes && !p.key) { memset(to, 0, n); return n; }
        if (open && (open_part != part || off < open_at)) { open->Close(); open = nullptr; }
        if (!open) { open = Unpack(part); open_part = part; open_at = 0; }
        if (!open) return 0;
        u8 skip[4096];
        while (open_at < off) { u32 k = open->More(skip, (u32)Min(off - open_at, (u64)sizeof skip)); if (!k) return 0; open_at += k; }
        u32 done = 0;
        while (done < n) { u32 k = open->More(to + done, n - done); if (!k) break; done += k; }
        open_at += done;
        return done;
    }
    // Stops where something begins or ends that has to be unpacked, so that this only happens when it is wanted.
    u32 Read(u64 at, void* dest, u32 n) override {
        u8* to = (u8*)dest;
        u32 done = 0;
        while (done < n && at < size) {
            u32 k = 0;
            if (at < 32) { k = (u32)Min((u64)(n - done), 32 - at); memcpy(to + done, head + at, k); }
            else if (at >= list_at) { k = (u32)Min((u64)(n - done), size - at); memcpy(to + done, list.data + (at - list_at), k); }
            else {
                int lo = 0, hi = parts.n;       // the last one that starts at or before it. Empty ones come before their neighbour
                while (hi - lo > 1) { int m = (lo + hi) / 2; if (parts[m].at <= at) lo = m; else hi = m; }
                if (done && parts[lo].steps) break;
                k = ReadPart(lo, at - parts[lo].at, to + done, n - done);
                if (parts[lo].steps) return done + k;
            }
            if (!k) break;
            done += k;
            at += k;
        }
        return done;
    }
};
static Plain* NewPlain(Bytes* file) {
    void* p = calloc(1, sizeof(Plain));
    if (!p) abort();
    return ::new (p) Plain(file);
}

struct Raw final : Flow {
    Plain* p;
    int part;
    u64 at = 0;
    Raw(Plain* p_, int i) : p(p_), part(i) {}
    void Close() override { free(this); }
    u32 More(u8* to, u32 n) override { u32 k = p->ReadRaw(p->parts[part], at, to, n); at += k; return k; }
};
// What only the library can unpack goes through it on its own, as an archive with one file in it.
struct Nested final : Flow {
    struct Source final : Bytes {
        Plain* p;
        int part;
        u32 Read(u64 at, void* to, u32 n) override { u32 done = 0; while (done < n) { u32 k = p->ReadRaw(p->parts[part], at + done, (u8*)to + done, n - done); if (!k) break; done += k; } return done; }
        void Close() override {}
    } source;
    Plain* plain;
    Flow* flow = nullptr;
    Nested(Plain* p, int part, const Step& s) {
        source.p = p;
        source.part = part;
        source.size = p->parts[part].mid;
        plain = NewPlain(&source);
        Layout l{};
        Arr<u8>& o = l.info;
        l.packs.Push({0, source.size, source.size, source.size, nullptr, 0, 0, 0});
        PutNum(o, 6); PutNum(o, 0); PutNum(o, 1); PutNum(o, 9); PutNum(o, source.size); PutNum(o, 0);
        PutNum(o, 7); PutNum(o, 11); PutNum(o, 1); PutNum(o, 0); PutNum(o, 1);
        int k = s.id > 0xFFFF ? 3 : 1;
        o.Push(u8(k | (s.props_n ? 0x20 : 0)));
        while (k--) o.Push(u8(s.id >> 8 * k));
        if (s.props_n) { PutNum(o, s.props_n); PutBytes(o, s.props, s.props_n); }
        PutNum(o, 12); PutNum(o, s.size); PutNum(o, 0);
        if (plain->Fill(l, nullptr)) { plain->Finish(l); flow = FlowSeven(plain); }
        l.Free();
    }
    void Close() override { if (flow) flow->Close(); plain->Close(); free(this); }
    u32 More(u8* to, u32 n) override { return flow ? flow->More(to, n) : 0; }
};
Flow* Plain::Unpack(int part) {
    Part& p = parts[part];
    Flow* f = ::new (malloc(sizeof(Raw))) Raw(this, part);
    for (int i = p.step; i < p.step + p.steps; i++) {
        Step& s = steps[i];
        if (s.id == kPpmd) {
            Flow* z = OpenPpmd(f, s.props, s.size);
            if (!z) { f->Close(); return nullptr; }
            f = z;
        } else if (s.id == kLzma || s.id == kLzma2 || s.id == kDeflate || s.id == kBzip2) {     // always the first
            f->Close();
            f = ::new (malloc(sizeof(Nested))) Nested(this, part, s);
        } else f = ::new (malloc(sizeof(Filter))) Filter(f, s);
    }
    return f;
}

Bytes* OpenSeven(Bytes* file, const wchar_t* word, ArcError& err, bool& locked) {
    u8 head[32];
    u64 off, n;
    u32 crc;
    locked = false;
    err = ArcError::NotOne;
    if (file->Read(0, head, 32) != 32 || memcmp(head, "7z\xBC\xAF\x27\x1C", 6)) return nullptr;
    memcpy(&off, head + 12, 8);
    memcpy(&n, head + 20, 8);
    memcpy(&crc, head + 28, 4);
    err = ArcError::None;
    if (!n) return nullptr;
    err = ArcError::Damaged;
    if (n > kMaxHeader || n > file->size || off > file->size || 32 + off + n > file->size) return nullptr;
    Arr<u8> list;
    if (file->Read(32 + off, list.Grow((int)n), (u32)n) != n || Crc(0, list.data, (size_t)n) != crc) { list.Free(); return nullptr; }
    // The list may itself be packed, and encrypted. As an archive with one file in it, it can be unpacked like any other.
    for (int round = 0; round < 4 && list.n && list[0] == 0x17; round++) {
        In in{list.data + 1, list.data + list.n, false};
        Layout l{};
        Plain* p = nullptr;
        Arr<u8> next;
        bool ok = ReadLayout(in, file->size, l);
        if (ok && l.aes && !word) { err = ArcError::Password; ok = false; }
        if (ok) {
            p = NewPlain(file);
            ok = p->Fill(l, word);
        }
        if (ok) {
            p->Finish(l);
            ok = DecodeSeven(p, next, kMaxHeader);
            if (!ok) err = l.aes ? ArcError::Wrong : ArcError::Damaged;
        }
        if (p) p->Close();
        l.Free();
        list.Free();
        list = next;
        if (!ok) { list.Free(); return nullptr; }
    }
    // Now the list proper.
    In in{list.data, list.data + list.n, false};
    Layout l{};
    Plain* p = nullptr;
    err = ArcError::None;
    if (in.Byte() == 1) {
        u8 id = in.Byte();
        if (id == 4 && ReadLayout(in, file->size, l) && (l.aes || l.steps.n)) {
            locked = l.aes;
            p = NewPlain(file);
            if (p->Fill(l, word)) {
                p->list.Push(1);
                p->list.Push(4);
                PutBytes(p->list, l.info.data, l.info.n);
                PutBytes(p->list, in.p, in.end - in.p);
                p->Finish();
            } else { p->Close(); p = nullptr; err = ArcError::Odd; }
        }
    }
    l.Free();
    list.Free();
    return p;
}

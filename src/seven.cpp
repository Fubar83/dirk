// Takes the encryption off a 7z archive, so that a library without it can read the rest. Contents are decrypted while they
// are being read. The list of files is written anew, without the encryption in it; all that describes files stays as it is.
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

struct Coder { const u8 *id, *props; int id_n, props_n, ins, outs, in0, out0; bool aes; };
struct Bind { int in, out; };
struct Stream { u64 at, size, plain; const u8* props; int props_n; };       // plain: without the padding
struct Layout {
    Arr<Stream> packs;
    Arr<u8> info;           // the description of all of it, without the encryption
    bool aes;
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
            for (int i = 0; i < n && !in.bad; i++) { u64 z = in.Num(); l.packs.Push({pos, z, z, nullptr, 0}); if (z > file || pos > file - z) return false; pos += z; }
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
    struct Folder { int coder, coders, aes[8], aes_pack[8], aes_n; };
    Arr<Folder> list;
    for (int f = 0; f < folders && ok && !in.bad; f++) {
        Folder d{coders.n, in.Count(32), {}, {}, 0};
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
            k.aes = k.id_n == 4 && !memcmp(k.id, "\x06\xF1\x07\x01", 4) && k.ins == 1 && k.outs == 1;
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

        // An encryption step that reads straight from the file goes, and what it fed reads from the file instead.
        for (int c = 0; c < d.coders && ok; c++) {
            Coder& k = coders[d.coder + c];
            if (!k.aes) continue;
            l.aes = true;
            int slot = -1;
            for (int i = 0; i < pn; i++) if (packed[i] == k.in0) slot = i;
            if (slot < 0 || d.aes_n == 8) { ok = false; break; }
            Stream& s = l.packs[pack + slot];
            s.props = k.props;
            s.props_n = k.props_n;
            d.aes[d.aes_n] = c;
            d.aes_pack[d.aes_n++] = pack + slot;
            if (d.coders == 1) { k.id = (const u8*)"\0"; k.id_n = 1; k.props_n = 0; break; }      // nothing else: a plain copy
            int b = 0;
            while (b < bn && binds[b].out != k.out0) b++;
            if (b == bn) { ok = false; break; }
            packed[slot] = binds[b].in;
            for (bn--; b < bn; b++) binds[b] = binds[b + 1];       // in the same order, on which the library depends
        }
        if (!ok) break;
        bool drop = d.coders > 1;
        auto less = [&](int i, bool out) { int n = i; if (drop) for (int a = 0; a < d.aes_n; a++) n -= (out ? coders[d.coder + d.aes[a]].out0 : coders[d.coder + d.aes[a]].in0) < i; return (u64)n; };
        PutNum(body, d.coders - (drop ? d.aes_n : 0));
        for (int c = 0; c < d.coders; c++) {
            Coder& k = coders[d.coder + c];
            if (k.aes && drop) continue;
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
                if (k.aes) {
                    for (int a = 0; a < d.aes_n; a++) if (d.aes[a] == c) { Stream& s = l.packs[d.aes_pack[a]]; if (z > s.size || s.size % 16) ok = false; s.plain = z; }
                    if (d.coders > 1) continue;
                }
                PutNum(sizes, z);
            }
        }
    }
    ok = ok && !in.bad;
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

// The archive as it would be without encryption: a new start, the contents, and a new list. For one thread.
struct Plain final : Bytes {
    struct Part { u64 at, from, size, packed; BCRYPT_KEY_HANDLE key; u8 iv[16]; bool aes; };
    Bytes* file;
    BCRYPT_ALG_HANDLE alg = nullptr;
    Arr<Part> parts;
    Arr<u8> list;
    u8 head[32];
    u64 list_at = 32;
    u8* buf = nullptr;
    static constexpr u32 kBuf = 1 << 17;

    explicit Plain(Bytes* f) : file(f) {}
    void Close() override {
        for (Part& p : parts) if (p.key) BCryptDestroyKey(p.key);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
        parts.Free();
        list.Free();
        free(buf);
        free(this);
    }
    bool Fill(Layout& l, const wchar_t* word) {
        buf = (u8*)malloc(kBuf + 16);
        if (!buf || BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) < 0 ||
            BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_CBC, sizeof BCRYPT_CHAIN_MODE_CBC, 0) < 0) return false;
        for (Stream& s : l.packs) {
            Part p{list_at, s.at, s.plain, s.size, nullptr, {}, s.props != nullptr};
            if (p.aes && word) {
                Secret k = MakeKey(s.props, s.props_n, word);
                if (!k.ok || BCryptGenerateSymmetricKey(alg, &p.key, nullptr, 0, k.key, 32, 0) < 0) return false;
                memcpy(p.iv, k.iv, 16);
                SecureZeroMemory(&k, sizeof k);
            }
            parts.Push(p);
            list_at += s.plain;
        }
        return true;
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
    u32 ReadPart(Part& p, u64 off, u8* to, u32 n) {
        n = (u32)Min((u64)n, p.size - off);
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
                k = ReadPart(parts[lo], at - parts[lo].at, to + done, n - done);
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

Bytes* OpenSeven(Bytes* file, const wchar_t* word, ArcError& err) {
    u8 head[32];
    u64 off, n;
    u32 crc;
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
            static const u8 start[] = {1, 4}, one[] = {8, 0, 0, 5, 1, 0x11, 5, 0, 'h', 0, 0, 0, 0, 0};
            PutBytes(p->list, start, sizeof start);
            PutBytes(p->list, l.info.data, l.info.n);
            PutBytes(p->list, one, sizeof one);     // single files, of which the library wants to hear even if there is one, and its name
            p->Finish();
            ok = DecodeSeven(p, next, kMaxHeader);
            if (!ok) err = l.aes ? ArcError::Wrong : ArcError::Damaged;
        }
        if (p) p->Close();
        l.packs.Free();
        l.info.Free();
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
        if (id == 4 && ReadLayout(in, file->size, l) && l.aes) {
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
    l.packs.Free();
    l.info.Free();
    list.Free();
    return p;
}

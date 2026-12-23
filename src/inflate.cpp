#include "inflate.h"
#include <new>

using namespace haft;

constexpr int kFast = 10;
struct Codes {
    u16 fast[1 << kFast];       // symbol << 4 | length, or 0 if the code is longer
    u16 count[16], symbol[288];

    // False if the lengths make no sense. Only one with a single entry may be incomplete, and not where one is not allowed.
    bool Build(const u8* len, int n, bool one) {
        memset(this, 0, sizeof *this);
        for (int i = 0; i < n; i++) count[len[i]]++;
        int left = 1, used = n - count[0];
        for (int i = 1; i < 16; i++) { left = left * 2 - count[i]; if (left < 0) return false; }
        if (left && !(one && used <= 1)) return false;
        count[0] = 0;
        u16 at[16] = {};
        u32 code[16] = {}, c = 0;
        for (int i = 1; i < 16; i++) { at[i] = u16(at[i - 1] + count[i - 1]); c = (c + count[i - 1]) << 1; code[i] = c; }
        for (int s = 0; s < n; s++) {
            int l = len[s];
            if (!l) continue;
            symbol[at[l]++] = (u16)s;
            u32 v = code[l]++, r = 0;
            if (l > kFast) continue;
            for (int i = 0; i < l; i++) r |= (v >> i & 1) << (l - 1 - i);
            for (; r < 1 << kFast; r += 1u << l) fast[r] = u16(s << 4 | l);
        }
        return true;
    }
};

struct Inflater {
    static constexpr u32 kIn = 1 << 16, kWindow = 1 << 16, kOut = kWindow * 4, kRoom = 65536 + 8;
    Feed& feed;
    Drain& drain;
    u64 acc = 0;
    int bits = 0, past = 0;         // past: bytes made up after the end
    u32 at = 0, have = 0;
    u32 n = 0, sent = 0;            // in out: what is there, and how much of it has been passed on
    Codes lit, dist;
    u8 in[kIn];
    u8 out[kOut + kRoom];

    Inflater(Feed& f, Drain& d) : feed(f), drain(d) {}

    void Fill() {                   // at least 48 bits
        while (bits <= 56) {
            if (at == have) {
                have = past ? 0 : feed.More(in, kIn);
                at = 0;
                if (!have) { past++; bits += 8; continue; }
            }
            acc |= (u64)in[at++] << bits;
            bits += 8;
        }
    }
    bool Over() const { return past * 8 > bits; }      // it used bits that were not there
    u32 Bits(int k) {
        if (bits < k) Fill();
        u32 v = (u32)acc & ((1u << k) - 1);
        acc >>= k;
        bits -= k;
        return v;
    }
    int Symbol(const Codes& c) {    // needs 15 bits
        u32 e = c.fast[acc & ((1 << kFast) - 1)];
        if (e) { acc >>= e & 15; bits -= e & 15; return e >> 4; }
        int code = 0, first = 0, index = 0;
        for (int l = 1; l < 16; l++) {
            code |= (int)(acc >> (l - 1) & 1);
            int k = c.count[l];
            if (code - k < first) { acc >>= l; bits -= l; return c.symbol[index + (code - first)]; }
            index += k;
            first = (first + k) << 1;
            code <<= 1;
        }
        return -1;
    }
    bool Flush() {
        if (n > sent && !drain.Take(out + sent, n - sent)) return false;
        sent = n;
        if (n >= kOut) { memmove(out, out + n - kWindow, kWindow); n = sent = kWindow; }
        return true;
    }

    Inflated Run(bool big) {
        static const u16 base[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
        static const u8 extra[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        static const u8 order[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        for (bool last = false; !last;) {
            last = Bits(1);
            u32 type = Bits(2);
            if (type == 3) return Inflated::Broken;
            if (type == 0) {
                Bits(bits & 7);
                u32 len = Bits(16), inv = Bits(16);
                if (len != (~inv & 0xFFFF)) return Inflated::Broken;
                while (len) {
                    if (Over()) return Inflated::Broken;
                    if (n >= kOut && !Flush()) return Inflated::Stopped;
                    if (bits >= 8) { out[n++] = (u8)Bits(8); len--; continue; }
                    if (at == have) { at = 0; have = feed.More(in, kIn); if (!have) return Inflated::Broken; }
                    u32 k = Min(Min(len, have - at), kOut + kRoom - n);
                    memcpy(out + n, in + at, k);
                    n += k;
                    at += k;
                    len -= k;
                }
                continue;
            }
            u8 len[320] = {};
            if (type == 1) {
                for (int i = 0; i < 288; i++) len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
                for (int i = 0; i < 32; i++) len[288 + i] = 5;
                if (!lit.Build(len, 288, false) || !dist.Build(len + 288, 32, true)) return Inflated::Broken;
            } else {
                int nl = Bits(5) + 257, nd = Bits(5) + 1, nc = Bits(4) + 4;
                if (nl > 286) return Inflated::Broken;
                u8 cl[19] = {};
                for (int i = 0; i < nc; i++) cl[order[i]] = (u8)Bits(3);
                if (!lit.Build(cl, 19, false)) return Inflated::Broken;
                for (int i = 0; i < nl + nd;) {
                    Fill();
                    int s = Symbol(lit);
                    if (s < 0 || Over()) return Inflated::Broken;
                    if (s < 16) { len[i++] = (u8)s; continue; }
                    if (s == 16 && !i) return Inflated::Broken;
                    u8 v = s == 16 ? len[i - 1] : 0;
                    int k = s == 16 ? 3 + Bits(2) : s == 17 ? 3 + Bits(3) : 11 + Bits(7);
                    if (i + k > nl + nd) return Inflated::Broken;
                    while (k--) len[i++] = v;
                }
                if (!len[256] || !dist.Build(len + nl, nd, true) || !lit.Build(len, nl, true)) return Inflated::Broken;
            }
            for (;;) {
                if (n >= kOut && !Flush()) return Inflated::Stopped;
                if (bits < 48) Fill();              // enough for a length, its extra bits and a distance
                int s = Symbol(lit);
                if (s < 256) {
                    if (s < 0 || Over()) return Inflated::Broken;
                    out[n++] = (u8)s;
                    continue;
                }
                if (s == 256) break;
                s -= 257;
                if (s > 28) return Inflated::Broken;
                u32 l = big && s == 28 ? 3 + Bits(16) : base[s] + Bits(extra[s]);
                if (bits < 32) Fill();
                int d = Symbol(dist);
                if (d < 0 || d > (big ? 31 : 29) || Over()) return Inflated::Broken;
                int x = d < 4 ? 0 : (d >> 1) - 1;
                u32 far_ = d < 4 ? d + 1 : ((2u + (d & 1)) << x) + 1 + Bits(x);
                if (far_ > n) return Inflated::Broken;      // the window is always full once anything has left it
                u8 *to = out + n, *from = to - far_;
                n += l;
                if (far_ >= 8) {
                    // Eight at a time runs over the end by up to seven, which there is room for.
                    for (u8* end = to + l; to < end; to += 8, from += 8) memcpy(to, from, 8);
                } else while (l--) *to++ = *from++;
            }
        }
        if (Over()) return Inflated::Broken;
        return n > sent && !Flush() ? Inflated::Stopped : Inflated::Done;
    }
};

Inflated Inflate(Feed& in, Drain& out, bool big) {
    // Large, so not on the stack.
    Inflater* z = (Inflater*)malloc(sizeof(Inflater));
    if (!z) return Inflated::Stopped;
    Inflated r = (::new (z) Inflater(in, out))->Run(big);
    free(z);
    return r;
}

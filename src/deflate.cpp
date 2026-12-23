#include "deflate.h"
#include <stdlib.h>
#include <string.h>

using namespace haft;

constexpr int kHash = 15, kHash3 = 13, kWindow = 32768, kTokens = 1 << 15;
constexpr int kChain = 40, kNice = 130, kLongest = 258, kNear = 4096;      // kNear: three bytes from further away cost more than they save

struct Deflater {
    int head[1 << kHash], head3[1 << kHash3], prev[kWindow];
    u32 token[kTokens];         // a byte, or a length << 16 | distance
    u32 lit[288], dist[32];     // how often
    u8 *out, len_code[256], dist_code[512];
    u64 bits;
    int have;
};

static const u16 kLenBase[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const u8 kLenExtra[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const u16 kDistBase[] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const u8 kDistExtra[] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

Deflater* NewDeflater() {
    Deflater* d = (Deflater*)malloc(sizeof(Deflater));
    if (!d) abort();
    for (int c = 0; c < 29; c++) for (int l = kLenBase[c]; l < kLenBase[c] + (1 << kLenExtra[c]) && l <= kLongest; l++) d->len_code[l - 3] = (u8)c;
    // Short distances one by one, long ones in steps of 128.
    for (int c = 0; c < 30; c++) for (int x = kDistBase[c] - 1; x < kDistBase[c] - 1 + (1 << kDistExtra[c]); x++) d->dist_code[x < 256 ? x : 256 + (x >> 7)] = (u8)c;
    return d;
}
void FreeDeflater(Deflater* d) { free(d); }

static int DistCode(const Deflater& d, u32 dist) { u32 x = dist - 1; return d.dist_code[x < 256 ? x : 256 + (x >> 7)]; }
static void Put(Deflater& d, u32 v, int n) {
    d.bits |= (u64)v << d.have;
    d.have += n;
    if (d.have >= 32) { memcpy(d.out, &d.bits, 4); d.out += 4; d.bits >>= 32; d.have -= 32; }
}
static void Whole(Deflater& d) {
    while (d.have > 0) { *d.out++ = (u8)d.bits; d.bits >>= 8; d.have -= 8; }
    d.bits = 0;
    d.have = 0;
}

// Lengths of the best codes for these counts, none over max.
static void Lengths(const u32* count, int n, int max, u8* len) {
    struct Leaf { u32 w; int s; } leaf[288];
    int used = 0;
    memset(len, 0, n);
    for (int i = 0; i < n; i++) if (count[i]) leaf[used++] = {count[i], i};
    if (used < 2) {     // a tree needs two leaves, even if one is never used
        int a = used ? leaf[0].s : 0;
        len[a] = 1;
        len[a ? 0 : 1] = 1;
        return;
    }
    Sort(leaf, used, [](const Leaf& a, const Leaf& b) { return a.w != b.w ? a.w < b.w : a.s < b.s; });
    // Two queues, both in order: the leaves, and the nodes made of them.
    u32 w[288];
    int up[576], depth[576];
    int l = 0, m = 0, made = 0;
    auto least = [&](int parent) {
        bool from = l < used && (m >= made || leaf[l].w <= w[m]);
        up[from ? l : used + m] = parent;
        return from ? leaf[l++].w : w[m++];
    };
    for (; made < used - 1;) {
        u32 a = least(used + made), b = least(used + made);
        w[made++] = a + b;
    }
    int per[64] = {}, over = 0;
    depth[used + made - 1] = 0;
    for (int i = used + made - 2; i >= 0; i--) {
        depth[i] = depth[up[i]] + 1;
        if (i < used) { if (depth[i] > max) over++; per[Min(depth[i], max)]++; }
    }
    // Too deep: shorten those, and make room by lengthening others.
    if (over) {
        u32 sum = 0;
        for (int i = 1; i <= max; i++) sum += (u32)per[i] << (max - i);
        while (sum > 1u << max) {
            per[max]--;
            for (int i = max - 1; i > 0; i--) if (per[i]) { per[i]--; per[i + 1] += 2; break; }
            sum--;
        }
    }
    for (int i = 0, b = max; b > 0; b--) for (int k = per[b]; k--;) len[leaf[i++].s] = (u8)b;
}
static void Codes(const u8* len, int n, u16* code) {
    int per[16] = {}, next[16] = {};
    for (int i = 0; i < n; i++) per[len[i]]++;
    per[0] = 0;
    for (int b = 1; b < 16; b++) next[b] = (next[b - 1] + per[b - 1]) << 1;
    for (int i = 0; i < n; i++) {
        int c = len[i] ? next[len[i]]++ : 0, r = 0;
        for (int b = 0; b < len[i]; b++) r |= (c >> b & 1) << (len[i] - 1 - b);
        code[i] = (u16)r;
    }
}

static void Block(Deflater& d, const u8* raw, u32 n, int tokens, bool last) {
    u8 len[288 + 32], fixed[288 + 32];
    u16 code[288], dcode[32];
    d.lit[256] = 1;
    u64 extra = 0;
    for (int c = 0; c < 29; c++) extra += (u64)d.lit[257 + c] * kLenExtra[c];
    for (int c = 0; c < 30; c++) extra += (u64)d.dist[c] * kDistExtra[c];
    u8 ll[288], dl[32];
    Lengths(d.lit, 286, 15, ll);
    Lengths(d.dist, 30, 15, dl);
    ll[286] = ll[287] = dl[30] = dl[31] = 0;

    // The lengths are packed too: runs, and then codes for those.
    int nl = 286, nd = 30;
    while (nl > 257 && !ll[nl - 1]) nl--;
    while (nd > 1 && !dl[nd - 1]) nd--;
    memcpy(len, ll, nl);
    memcpy(len + nl, dl, nd);
    struct Run { u8 s, x; } run[320];
    int runs = 0;
    u32 count[19] = {};
    for (int i = 0; i < nl + nd;) {
        int v = len[i], k = 1;
        while (i + k < nl + nd && len[i + k] == v) k++;
        i += k;
        auto put = [&](int s, int x) { run[runs++] = {(u8)s, (u8)x}; count[s]++; };
        if (!v) while (k >= 3) { int t = Min(k, 138); if (t < 11) put(17, t - 3); else put(18, t - 11); k -= t; }
        else { put(v, 0); k--; while (k >= 3) { int t = Min(k, 6); put(16, t - 3); k -= t; } }
        while (k-- > 0) put(v, 0);
    }
    u8 cl[19];
    u16 ccode[19];
    static const u8 order[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    Lengths(count, 19, 7, cl);
    int nc = 19;
    while (nc > 4 && !cl[order[nc - 1]]) nc--;

    for (int i = 0; i < 288; i++) fixed[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
    memset(fixed + 288, 5, 32);
    u64 own = 3 + 14 + nc * 3 + count[16] * 2 + count[17] * 3 + count[18] * 7 + extra, plain = 3 + extra;
    for (int i = 0; i < 19; i++) own += (u64)count[i] * cl[i];
    for (int i = 0; i < 286; i++) { own += (u64)d.lit[i] * ll[i]; plain += (u64)d.lit[i] * fixed[i]; }
    for (int i = 0; i < 30; i++) { own += (u64)d.dist[i] * dl[i]; plain += (u64)d.dist[i] * 5; }
    u64 stored = (u64)n * 8 + (n / 65535 + 1) * 42;

    if (stored <= own && stored <= plain) {
        while (n) {
            u32 k = Min(n, 65535u);
            Put(d, last && k == n, 3);
            Whole(d);
            u16 h[2] = {(u16)k, (u16)~k};
            memcpy(d.out, h, 4);
            memcpy(d.out + 4, raw, k);
            d.out += 4 + k;
            raw += k;
            n -= k;
        }
    } else {
        Put(d, (last ? 1 : 0) | (own < plain ? 2 : 1) << 1, 3);
        if (own < plain) {
            Put(d, (nl - 257) | (nd - 1) << 5 | (nc - 4) << 10, 14);
            for (int i = 0; i < nc; i++) Put(d, cl[order[i]], 3);
            Codes(cl, 19, ccode);
            for (int i = 0; i < runs; i++) {
                int s = run[i].s;
                Put(d, ccode[s], cl[s]);
                if (s >= 16) Put(d, run[i].x, s == 16 ? 2 : s == 17 ? 3 : 7);
            }
        } else { memcpy(ll, fixed, 288); memcpy(dl, fixed + 288, 32); }
        Codes(ll, 288, code);
        Codes(dl, 32, dcode);
        for (int i = 0; i < tokens; i++) {
            u32 t = d.token[i];
            if (t < 256) { Put(d, code[t], ll[t]); continue; }
            u32 l = t >> 16, x = t & 0xFFFF;
            int c = d.len_code[l - 3], k = DistCode(d, x);
            Put(d, code[257 + c] | (l - kLenBase[c]) << ll[257 + c], ll[257 + c] + kLenExtra[c]);
            Put(d, dcode[k] | (x - kDistBase[k]) << dl[k], dl[k] + kDistExtra[k]);
        }
        Put(d, code[256], ll[256]);
    }
    memset(d.lit, 0, sizeof d.lit);
    memset(d.dist, 0, sizeof d.dist);
}

u32 Deflate(Deflater* s, const u8* p, u32 before, u32 n, bool last, u8* out) {
    Deflater& d = *s;
    const u8* base = p - before;
    int end = int(before + n), at = (int)before, put = 0, tokens = 0, begun = at, misses = 0;
    d.out = out;
    d.bits = 0;
    d.have = 0;
    memset(d.head, 0xFF, sizeof d.head);
    memset(d.head3, 0xFF, sizeof d.head3);
    memset(d.lit, 0, sizeof d.lit);
    memset(d.dist, 0, sizeof d.dist);

    auto word = [&](int i) { u32 v; memcpy(&v, base + i, 4); return v; };
    auto hash = [&](u32 v) { return v * 0x9E3779B1u >> (32 - kHash); };
    auto hash3 = [&](u32 v) { return (v << 8) * 0x9E3779B1u >> (32 - kHash3); };
    auto enter = [&](int to) {      // makes everything before it known
        for (to = Min(to, end - 3); put < to; put++) {
            u32 v = word(put);
            int& h = d.head[hash(v)];
            d.prev[put & (kWindow - 1)] = h;
            h = d.head3[hash3(v)] = put;
        }
    };
    auto same = [&](int a, int b, int max) {
        int k = 0;
        while (k + 4 <= max) { u32 x = word(a + k) ^ word(b + k); if (x) { while (!(x & 255)) { x >>= 8; k++; } return k; } k += 4; }
        while (k < max && base[a + k] == base[b + k]) k++;
        return k;
    };
    auto find = [&](int i, int& len, u32& dist, int chain) {      // something longer than len
        int max = Min(kLongest, end - i);
        if (max < 4 || len >= max) return;
        enter(i);
        u32 v = word(i);
        if (len < 3) if (int c = d.head3[hash3(v)]; c >= 0 && i - c <= kNear && !((word(c) ^ v) & 0xFFFFFF)) { len = same(c, i, max); dist = i - c; }
        for (int c = d.head[hash(v)]; c >= 0 && i - c < kWindow && chain-- && len < max; c = d.prev[c & (kWindow - 1)]) {
            if (base[c + len] != base[i + len] || word(c) != v) continue;
            int k = same(c, i, max);
            if (k > len) { len = k; dist = i - c; if (k >= kNice) break; }
        }
    };
    auto flush = [&](bool end_of_it) { Block(d, base + begun, at - begun, tokens, end_of_it); begun = at; tokens = 0; };
    auto literal = [&] { u8 c = base[at++]; d.token[tokens++] = c; d.lit[c]++; };

    enter(at);
    while (at < end) {
        int len = 0;
        u32 dist = 0;
        find(at, len, dist, kChain);
        if (len < 3) {
            // Where nothing repeats, as in pictures and what is packed already, look less often.
            for (int k = Min(1 + (misses++ >> 9), 12); k-- && at < end && tokens < kTokens;) literal();
            put = Max(put, Min(at, end - 3) - 4);
        } else {
            misses = 0;
            while (len < 32 && at + 1 < end && tokens < kTokens - 2) {      // is there a better one a byte later?
                int more = len;
                u32 other = dist;
                find(at + 1, more, other, len >= 8 ? kChain / 4 : kChain);
                if (more <= len) break;
                literal();
                len = more;
                dist = other;
            }
            d.token[tokens++] = (u32)len << 16 | dist;
            d.lit[257 + d.len_code[len - 3]]++;
            d.dist[DistCode(d, dist)]++;
            at += len;
        }
        if (tokens >= kTokens - 2 && at < end) flush(false);
    }
    flush(last);
    if (!last) { Put(d, 0, 3); Whole(d); memcpy(d.out, "\0\0\xFF\xFF", 4); d.out += 4; }        // an empty block, so that the next piece begins on a whole byte
    else Whole(d);
    return u32(d.out - out);
}

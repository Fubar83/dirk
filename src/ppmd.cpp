// Unpacks PPMd, variant H, the way 7z files have it. Windows' own library also does, but it loses files.
// The method is by Dmitry Shkarin, who gave it to the public domain. For every place in the text it looks at the last few
// characters, and predicts the next one from what came after them before. What follows has to do precisely what the program
// that packed it did, down to the order in which memory is handed out: when that runs out, both start afresh.
#include "archive.h"
#include <windows.h>
#include <new>

using namespace haft;

constexpr int kKinds = 38, kMaxFreq = 124, kMaxOrder = 64;
constexpr u32 kUnit = 12, kTop = 1 << 24;

struct State {                      // a character, how often it came, and where that leads to
    u8 symbol, freq;
    u16 low, high;
    u32 Next() const { return low | (u32)high << 16; }
    void Next(u32 v) { low = (u16)v; high = u16(v >> 16); }
};
struct Context {                    // with one character only, that takes the place of sum and states
    u16 count, sum;
    u32 states, suffix;
    State* One() { return (State*)&sum; }
};
struct Free { u16 used, units; u32 next, prev; };       // used lies over count, and over the first character with its freq: those are never 0
struct Guess { u16 sum; u8 shift, count; };
static_assert(sizeof(State) == 6 && sizeof(Context) == kUnit && sizeof(Free) == kUnit);

struct Ppmd final : Flow {
    Flow* from;
    u64 left;                       // nothing in the contents says where they end
    u8* base = nullptr;             // places in memory are counted from here, and 0 is none
    u32 size = 0, start = 0;        // of what there is to hand out
    int order = 0;

    // Reading
    u32 range = ~0u, code = 0, at = 0, have = 0;
    bool begun = false, broken = false;

    // The model
    Context *low = nullptr, *top = nullptr;     // the context in use, and the longest there is
    State* found = nullptr;
    int fall = 0, run = 0, run0 = 0;            // fall: how many characters the context is shorter than it might be
    u32 escape = 0, success = 0, high = 0;
    u32 text = 0, units = 0, lo = 0, hi = 0;    // characters go up from the start, units in the middle and at the end
    u32 glue = 0;
    u32 lists[kKinds];
    u8 to_units[kKinds], to_kind[128], ns[256], ns_bin[256];
    u8 masked[256], turn = 0;
    Guess guess[25][16], dummy;
    u16 bin[128][64];
    u8 in[1 << 16];

    Ppmd(Flow* f, u64 n) : from(f), left(n) {}
    void Close() override { if (base) VirtualFree(base, 0, MEM_RELEASE); from->Close(); free(this); }

    bool Open(const u8* props) {
        order = props[0];
        size = props[1] | props[2] << 8 | props[3] << 16 | (u32)props[4] << 24;
        if (order < 2 || order > kMaxOrder || size < 1 << 11 || size > 0xFFFFFFFF - 12 * 3) return false;
        start = 4 - (size & 3);
        base = (u8*)VirtualAlloc(nullptr, (size_t)start + size + kUnit, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!base) return false;
        int k = 0;
        for (int i = 0; i < kKinds; i++) {
            for (int step = i >= 12 ? 4 : i / 4 + 1; step--;) to_kind[k++] = (u8)i;
            to_units[i] = (u8)k;
        }
        for (int i = 0; i < 256; i++) ns_bin[i] = i < 2 ? u8(i * 2) : i < 11 ? 4 : 6;
        for (int i = 0; i < 3; i++) ns[i] = (u8)i;
        for (int i = 3, m = 3, more = 1; i < 256; i++) { ns[i] = (u8)m; if (!--more) more = ++m - 2; }
        memset(masked, 0, sizeof masked);
        dummy = {0, 7, 64};
        return true;
    }

    template <class T> T* At(u32 ref) const { return (T*)(base + ref); }
    u32 Ref(const void* p) const { return u32((const u8*)p - base); }
    State* States(Context* c) const { return At<State>(c->states); }
    int Kind(u32 n) const { return to_kind[n - 1]; }

    // ------------------------------------------------------------- memory
    void Give(u32 ref, int kind) { *At<u32>(ref) = lists[kind]; lists[kind] = ref; }
    u32 Get(int kind) { u32 ref = lists[kind]; lists[kind] = *At<u32>(ref); return ref; }
    void GiveAny(u32 ref, u32 n) {              // up to 128 units, in one or two pieces
        int i = Kind(n);
        if (to_units[i] != n) { u32 k = to_units[--i]; Give(ref + k * kUnit, int(n - k - 1)); }
        Give(ref, i);
    }
    void Split(u32 ref, int have_, int want) { GiveAny(ref + to_units[want] * kUnit, u32(to_units[have_] - to_units[want])); }
    void Glue() {                               // makes one of free pieces that lie next to each other
        u32 head = start + size, n = head;      // that is also where memory ends
        glue = 255;
        for (int i = 0; i < kKinds; i++) {
            u32 next = lists[i];
            lists[i] = 0;
            while (next) {
                Free* f = At<Free>(next);
                u32 after = *At<u32>(next);
                f->next = n;
                At<Free>(n)->prev = next;
                n = next;
                f->used = 0;
                f->units = to_units[i];
                next = after;
            }
        }
        *At<Free>(head) = {1, 0, n, At<Free>(head)->prev};
        At<Free>(n)->prev = head;
        if (lo != hi) At<Free>(lo)->used = 1;
        for (; n != head; n = At<Free>(n)->next) {
            Free* f = At<Free>(n);
            for (u32 k = f->units;;) {
                Free* g = f + k;
                k += g->units;
                if (g->used || k >= 0x10000) break;
                At<Free>(g->prev)->next = g->next;
                At<Free>(g->next)->prev = g->prev;
                f->units = (u16)k;
            }
        }
        for (n = At<Free>(head)->next; n != head;) {
            u32 next = At<Free>(n)->next, k = At<Free>(n)->units;
            for (; k > 128; k -= 128, n += 128 * kUnit) Give(n, kKinds - 1);
            GiveAny(n, k);
            n = next;
        }
    }
    u32 Rare(int kind) {
        if (!glue) { Glue(); if (lists[kind]) return Get(kind); }
        for (int i = kind + 1; i < kKinds; i++) if (lists[i]) { u32 ref = Get(i); Split(ref, i, kind); return ref; }
        glue--;
        u32 n = to_units[kind] * kUnit;
        return units - text > n ? units -= n : 0;
    }
    u32 Take(int kind) {                        // 0 if there is no more
        if (lists[kind]) return Get(kind);
        u32 n = to_units[kind] * kUnit;
        if (n <= hi - lo) { lo += n; return lo - n; }
        return Rare(kind);
    }

    // -------------------------------------------------------------- model
    void Restart() {
        static const u16 first[8] = {0x3CDD, 0x1F3F, 0x59BF, 0x48F3, 0x64A1, 0x5ABC, 0x6632, 0x6051};
        memset(lists, 0, sizeof lists);
        text = start;
        hi = start + size;
        lo = units = hi - size / 8 / kUnit * 7 * kUnit;
        glue = 0;
        fall = order;
        run = run0 = -Min(order, 12) - 1;
        success = 0;
        low = top = At<Context>(hi -= kUnit);
        *low = {256, 257, lo, 0};
        found = At<State>(lo);
        lo += 128 * kUnit;
        for (int i = 0; i < 256; i++) found[i] = {(u8)i, 1, 0, 0};
        for (int i = 0; i < 128; i++) for (int k = 0; k < 64; k++) bin[i][k] = u16((1 << 14) - first[k & 7] / (i + 2));
        for (int i = 0; i < 25; i++) for (Guess& g : guess[i]) g = {u16((5 * i + 10) << 3), 3, 4};
    }
    static State* Seek(State* s, u8 symbol) { while (s->symbol != symbol) s++; return s; }

    Context* Successors(bool skip) {            // null if there is no memory
        Context* c = low;
        State* ps[kMaxOrder];
        int n = 0;
        u32 up = found->Next();
        if (!skip) ps[n++] = found;
        while (c->suffix) {
            c = At<Context>(c->suffix);
            State* s = c->count == 1 ? c->One() : Seek(States(c), found->symbol);
            if (s->Next() != up) {
                c = At<Context>(s->Next());
                if (!n) return c;
                break;
            }
            ps[n++] = s;
        }
        State one{base[up], 0, 0, 0};
        one.Next(up + 1);
        if (c->count == 1) one.freq = c->One()->freq;
        else {
            u32 cf = Seek(States(c), one.symbol)->freq - 1u, s0 = (u32)c->sum - c->count - cf;
            one.freq = u8(1 + (2 * cf <= s0 ? 5 * cf > s0 : (2 * cf + 3 * s0 - 1) / (2 * s0)));
        }
        while (n) {
            u32 ref = hi != lo ? hi -= kUnit : lists[0] ? Get(0) : Rare(0);
            if (!ref) return nullptr;
            Context* k = At<Context>(ref);
            k->count = 1;
            *k->One() = one;
            k->suffix = Ref(c);
            ps[--n]->Next(ref);
            c = k;
        }
        return c;
    }
    void Update() {                             // learns what came
        u32 follow = found->Next();
        u8 symbol = found->symbol;
        if (found->freq < kMaxFreq / 4 && low->suffix) {
            Context* c = At<Context>(low->suffix);
            if (c->count == 1) { if (c->One()->freq < 32) c->One()->freq++; }
            else {
                State *all = States(c), *s = Seek(all, symbol);
                if (s != all && s->freq >= s[-1].freq) { State t = *s; *s = s[-1]; *--s = t; }
                if (s->freq < kMaxFreq - 9) { s->freq += 2; c->sum += 2; }
            }
        }
        if (!fall) {
            low = top = Successors(true);
            if (!low) { Restart(); return; }
            found->Next(Ref(low));
            return;
        }
        base[text++] = symbol;
        u32 next = text;
        if (text >= units) { Restart(); return; }
        if (follow) {
            if (follow <= next) {               // so far only a place in the text
                Context* c = Successors(false);
                if (!c) { Restart(); return; }
                follow = Ref(c);
            }
            if (!--fall) { next = follow; text -= top != low; }
        } else {
            found->Next(next);
            follow = Ref(low);
        }
        u32 n = low->count, s0 = (u32)low->sum - n - (found->freq - 1u);
        for (Context* c = top; c != low; c = At<Context>(c->suffix)) {
            u32 k = c->count;
            if (k != 1) {
                if (!(k & 1)) {                 // full
                    int i = Kind(k / 2);
                    if (i != Kind(k / 2 + 1)) {
                        u32 ref = Take(i + 1), old = c->states;
                        if (!ref) { Restart(); return; }
                        memcpy(base + ref, base + old, k / 2 * kUnit);
                        Give(old, i);
                        c->states = ref;
                    }
                }
                c->sum = u16(c->sum + (2 * k < n) + 2 * (4 * k <= n && c->sum <= 8 * k));
            } else {
                u32 ref = Take(0);
                if (!ref) { Restart(); return; }
                State* s = At<State>(ref);
                *s = *c->One();
                c->states = ref;
                s->freq = s->freq < kMaxFreq / 4 - 1 ? u8(s->freq * 2) : u8(kMaxFreq - 4);
                c->sum = u16(s->freq + escape + (n > 3));
            }
            u32 cf = 2 * (u32)found->freq * (c->sum + 6u), sf = s0 + c->sum;
            if (cf < 6 * sf) { cf = 1 + (cf > sf) + (cf >= 4 * sf); c->sum += 3; }
            else { cf = 4 + (cf >= 9 * sf) + (cf >= 12 * sf) + (cf >= 15 * sf); c->sum = u16(c->sum + cf); }
            State* s = States(c) + k;
            s->Next(next);
            s->symbol = symbol;
            s->freq = (u8)cf;
            c->count = u16(k + 1);
        }
        top = low = At<Context>(follow);
    }
    void Rescale() {                            // halves how often each came, and forgets those that were rare
        State *all = States(low), *s = found;
        State t = *s;
        for (; s != all; s--) *s = s[-1];
        *s = t;
        u32 out = (u32)low->sum - s->freq, add = fall != 0, sum;
        s->freq = u8((s->freq + 4 + add) >> 1);
        sum = s->freq;
        for (int i = low->count - 1; i; i--) {
            out -= (++s)->freq;
            s->freq = u8((s->freq + add) >> 1);
            sum += s->freq;
            if (s->freq <= s[-1].freq) continue;
            State *to = s;
            t = *s;
            do *to = to[-1]; while (--to != all && t.freq > to[-1].freq);
            *to = t;
        }
        if (!s->freq) {
            u32 was = low->count, n = 0;
            do n++; while (!(--s)->freq);
            out += n;
            low->count = u16(was - n);
            if (low->count == 1) {
                t = *all;
                do { t.freq = u8(t.freq - (t.freq >> 1)); out >>= 1; } while (out > 1);
                Give(Ref(all), Kind((was + 1) >> 1));
                *(found = low->One()) = t;
                return;
            }
            u32 n0 = (was + 1) >> 1, n1 = (low->count + 1u) >> 1;
            int i0 = Kind(n0), i1 = Kind(n1);
            if (i0 != i1) {
                u32 ref = Ref(all);
                if (lists[i1]) {
                    low->states = Get(i1);
                    memcpy(base + low->states, base + ref, n1 * kUnit);
                    Give(ref, i0);
                } else Split(ref, i0, i1);
            }
        }
        low->sum = u16(sum + out - (out >> 1));
        found = States(low);
    }
    void Go() {                                 // to the context that what was found leads to
        u32 next = found->Next();
        if (!fall && next > text) low = top = At<Context>(next);
        else Update();
    }

    // ------------------------------------------------------------ reading
    u8 Byte() {
        if (at == have) {
            have = broken ? 0 : from->More(in, sizeof in);
            at = 0;
            if (!have) { broken = true; return 0; }
        }
        return in[at++];
    }
    void Fill() { while (range < kTop) { code = code << 8 | Byte(); range <<= 8; } }
    u32 Part(u32 total) { return code / (range /= total); }
    void Use(u32 from_, u32 n) { code -= from_ * range; range *= n; Fill(); }
    static u32 High(u8 symbol) { return symbol >= 0x40 ? 8 : 0; }

    int Symbol() {                              // -1 if there is none
        Context* c = low;
        if (c->count != 1) {
            State* s = States(c);
            u32 v = Part(c->sum), upto = s->freq;
            if (v < upto) {
                Use(0, upto);
                u8 symbol = s->symbol;
                found = s;
                success = 2 * s->freq > c->sum;
                run += (int)success;
                c->sum += 4;
                if ((s->freq += 4) > kMaxFreq) Rescale();
                Go();
                return symbol;
            }
            success = 0;
            for (int i = c->count - 1; i; i--) {
                if ((upto += (++s)->freq) <= v) continue;
                Use(upto - s->freq, s->freq);
                u8 symbol = s->symbol;
                s->freq += 4;
                c->sum += 4;
                found = s;
                if (s->freq > s[-1].freq) {
                    State t = *s;
                    *s = s[-1];
                    *(found = --s) = t;
                    if (s->freq > kMaxFreq) Rescale();
                }
                Go();
                return symbol;
            }
            if (v >= c->sum) return -1;
            high = High(found->symbol);
            Use(upto, c->sum - upto);
            Mask();
            for (int i = c->count; i--; s--) masked[s->symbol] = turn;
        } else {
            State* s = c->One();
            high = High(found->symbol);
            u16& p = bin[s->freq - 1][success + ns_bin[At<Context>(c->suffix)->count - 1] + high + 2 * High(s->symbol) + (run >> 26 & 0x20)];
            u32 edge = (range >> 14) * p, mean = (p + 32u) >> 7;
            if (code < edge) {
                range = edge;
                Fill();
                p = u16(p + 128 - mean);
                u8 symbol = s->symbol;
                found = s;
                if (s->freq < 128) s->freq++;
                success = 1;
                run++;
                Go();
                return symbol;
            }
            static const u8 escapes[16] = {25, 14, 9, 7, 5, 5, 4, 4, 4, 3, 3, 3, 2, 2, 2, 2};
            code -= edge;
            range -= edge;
            Fill();
            p = u16(p - mean);
            escape = escapes[p >> 10];
            Mask();
            masked[s->symbol] = turn;
            success = 0;
        }
        for (;;) {                              // not one of those, so try a shorter context
            u32 seen = low->count;
            do {
                fall++;
                if (!low->suffix) return -1;
                low = At<Context>(low->suffix);
            } while (low->count == seen);
            c = low;
            State *ps[256], *s = States(c);
            u32 n = c->count - seen, sum = 0;
            for (u32 i = 0; i < n; s++) if (masked[s->symbol] != turn) { sum += s->freq; ps[i++] = s; }
            Guess* g = &dummy;
            u32 out = 1;
            if (c->count != 256) {
                g = guess[ns[n - 1]] + ((int)n < At<Context>(c->suffix)->count - c->count) + 2 * (c->sum < 11 * c->count) + 4 * (seen > n) + high;
                out = g->sum >> g->shift;
                g->sum = u16(g->sum - out);
                out += !out;
            }
            u32 total = out + sum, v = Part(total);
            if (v < sum) {
                u32 upto = 0;
                State** p = ps;
                while ((upto += (*p)->freq) <= v) p++;
                s = *p;
                Use(upto - s->freq, s->freq);
                if (g->shift < 7 && !--g->count) { g->sum <<= 1; g->count = u8(3 << g->shift++); }
                u8 symbol = s->symbol;
                found = s;
                c->sum += 4;
                if ((s->freq += 4) > kMaxFreq) Rescale();
                run = run0;
                Update();
                return symbol;
            }
            if (v >= total) return -1;
            Use(sum, out);
            g->sum = u16(g->sum + total);
            while (n) masked[ps[--n]->symbol] = turn;
        }
    }
    void Mask() { if (!++turn) { memset(masked, 0, sizeof masked); turn = 1; } }

    u32 More(u8* to, u32 n) override {
        if (!begun) {
            begun = true;
            if (Byte()) broken = true;
            for (int i = 0; i < 4; i++) code = code << 8 | Byte();
            Restart();
        }
        u32 done = 0;
        n = (u32)Min((u64)n, left);
        while (done < n && !broken) {
            int c = Symbol();
            if (c < 0 || broken) { broken = true; break; }
            to[done++] = (u8)c;
        }
        left -= done;
        return done;
    }
};

Flow* OpenPpmd(Flow* from, const u8* props, u64 size) {
    void* p = malloc(sizeof(Ppmd));
    if (!p) return nullptr;
    Ppmd* z = ::new (p) Ppmd(from, size);
    if (z->Open(props)) return z;
    free(z);
    return nullptr;
}

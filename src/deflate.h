// Packs with Deflate. A long file goes in pieces, which may be packed on different threads and then follow each other.
#pragma once
#include "haft.h"

struct Deflater;
Deflater* NewDeflater();
void FreeDeflater(Deflater* d);
constexpr haft::u32 kDeflateBack = 32768;
constexpr haft::u32 DeflateRoom(haft::u32 n) { return n + n / 3000 + 64; }
// Packs p[0..n), n > 0, and returns the size. The before bytes in front of p, at most kDeflateBack, are in the piece
// before it and can be referred to. out needs DeflateRoom(n).
haft::u32 Deflate(Deflater* d, const haft::u8* p, haft::u32 before, haft::u32 n, bool last, haft::u8* out);

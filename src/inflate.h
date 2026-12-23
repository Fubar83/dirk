// Unpacks Deflate, and Deflate64, which Explorer uses for files over 2 GB.
#pragma once
#include "haft.h"

struct Feed { virtual haft::u32 More(haft::u8* to, haft::u32 n) = 0; };       // 0 at the end or after an error
struct Drain { virtual bool Take(const haft::u8* p, haft::u32 n) = 0; };      // false to stop
enum class Inflated : haft::u8 { Done, Stopped, Broken };
Inflated Inflate(Feed& in, Drain& out, bool big);       // big: Deflate64

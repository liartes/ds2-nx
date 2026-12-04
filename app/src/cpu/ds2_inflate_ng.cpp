// zlib-ng's inflate for the native inflate (ds2-nx, 2026-11-23, the RAM study's point 18; ds2_native_inflate.cpp,
// ds2_native_inflate_ng). A file of its own: zlib-ng.h and the portlibs zlib.h cannot be in one translation unit
// (in_func, z_const, ... declared differently).

#include <cstdint>
#include <new>

#include <zlib-ng.h>

namespace ds2::inflate_ng {

struct Stream {
  zng_stream n{};
};

Stream* Init(int window_bits) {
  auto* s = new (std::nothrow) Stream;
  if (!s) return nullptr;
  if (zng_inflateInit2(&s->n, window_bits) != Z_OK) {
    delete s;
    return nullptr;
  }
  return s;
}

void Reset(Stream* s) { zng_inflateReset(&s->n); }

int Inflate(Stream* s, const uint8_t* in, uint32_t avail_in, uint8_t* out, uint32_t avail_out, int flush,
            uint32_t* left_in, uint32_t* left_out, int* data_type, uint32_t* adler) {
  s->n.next_in = in;
  s->n.avail_in = avail_in;
  s->n.next_out = out;
  s->n.avail_out = avail_out;
  const int r = zng_inflate(&s->n, flush);
  *left_in = s->n.avail_in;
  *left_out = s->n.avail_out;
  *data_type = s->n.data_type;
  *adler = s->n.adler;
  return r;
}

void End(Stream* s) {
  zng_inflateEnd(&s->n);
  delete s;
}

}  // namespace ds2::inflate_ng

// SPDX-License-Identifier: Apache-2.0
// Small canonical-Huffman inflate (RFC 1951) with a zlib wrapper (RFC 1950).
// Every read is checked against the input end and every write against the
// output size; there is no allocation and no recursion.
#include "fbx-inflate.hh"

#include <cstring>

namespace lightusd {
namespace fbx {
namespace {

struct BitReader {
  const uint8_t* p;
  const uint8_t* end;
  uint32_t bits = 0;  // buffered bits, LSB first
  int count = 0;
  bool overrun = false;
  // Next `n` (<= 16) bits, LSB first. Reading past the end sets `overrun`.
  uint32_t Get(int n) {
    while (count < n) {
      if (p >= end) {
        overrun = true;
        return 0;
      }
      bits |= uint32_t(*p++) << count;
      count += 8;
    }
    const uint32_t v = bits & ((1u << n) - 1u);
    bits >>= n;
    count -= n;
    return v;
  }
  void AlignToByte() {
    bits = 0;
    count = 0;
  }
};

constexpr int kMaxBits = 15;

// Canonical Huffman table: number of codes per length and symbols ordered
// by code.
struct Huffman {
  uint16_t count[kMaxBits + 1];
  uint16_t symbol[288];
};

// Build from code lengths. Returns false for an over-subscribed set; an
// incomplete set is accepted (RFC 1951 allows a single distance code).
bool Build(Huffman* h, const uint8_t* lengths, int n) {
  std::memset(h->count, 0, sizeof(h->count));
  for (int i = 0; i < n; ++i) h->count[lengths[i]]++;
  if (h->count[0] == n) return true;  // no codes: decoding any symbol fails
  int left = 1;
  for (int len = 1; len <= kMaxBits; ++len) {
    left <<= 1;
    left -= h->count[len];
    if (left < 0) return false;
  }
  uint16_t offs[kMaxBits + 1];
  offs[1] = 0;
  for (int len = 1; len < kMaxBits; ++len) offs[len + 1] = uint16_t(offs[len] + h->count[len]);
  for (int i = 0; i < n; ++i)
    if (lengths[i]) h->symbol[offs[lengths[i]]++] = uint16_t(i);
  return true;
}

// Decode one symbol bit by bit (codes are stored MSB first). -1 on error.
int Decode(BitReader* br, const Huffman& h) {
  int code = 0, first = 0, index = 0;
  for (int len = 1; len <= kMaxBits; ++len) {
    code |= int(br->Get(1));
    if (br->overrun) return -1;
    const int c = h.count[len];
    if (code - c < first) return h.symbol[index + (code - first)];
    index += c;
    first += c;
    first <<= 1;
    code <<= 1;
  }
  return -1;
}

const uint16_t kLenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                               31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                               2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1,    2,    3,    4,    5,    7,     9,     13,    17,  25,
                                33,   49,   65,   97,   129,  193,   257,   385,   513, 769,
                                1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

struct Output {
  uint8_t* out;
  size_t size;
  size_t pos = 0;
};

const char* Codes(BitReader* br, Output* o, const Huffman& lit, const Huffman& dist) {
  for (;;) {
    int sym = Decode(br, lit);
    if (sym < 0) return "invalid literal/length code";
    if (sym < 256) {
      if (o->pos >= o->size) return "decoded data larger than declared";
      o->out[o->pos++] = uint8_t(sym);
      continue;
    }
    if (sym == 256) return nullptr;
    sym -= 257;
    if (sym >= 29) return "invalid length symbol";
    const size_t len = kLenBase[sym] + br->Get(kLenExtra[sym]);
    const int ds = Decode(br, dist);
    if (ds < 0 || ds >= 30) return "invalid distance code";
    const size_t d = kDistBase[ds] + br->Get(kDistExtra[ds]);
    if (br->overrun) return "truncated deflate stream";
    if (d > o->pos) return "distance before start of output";
    if (len > o->size - o->pos) return "decoded data larger than declared";
    uint8_t* dst = o->out + o->pos;
    const uint8_t* src = dst - d;
    for (size_t i = 0; i < len; ++i) dst[i] = src[i];  // may overlap
    o->pos += len;
  }
}

const char* Dynamic(BitReader* br, Output* o) {
  const int nlen = int(br->Get(5)) + 257, ndist = int(br->Get(5)) + 1, ncode = int(br->Get(4)) + 4;
  if (br->overrun) return "truncated deflate stream";
  if (nlen > 286 || ndist > 30) return "bad dynamic block counts";
  static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
  uint8_t lengths[320] = {0};
  for (int i = 0; i < ncode; ++i) lengths[order[i]] = uint8_t(br->Get(3));
  if (br->overrun) return "truncated deflate stream";
  Huffman lencode, lit, dist;
  if (!Build(&lencode, lengths, 19)) return "bad code length code";
  int index = 0;
  while (index < nlen + ndist) {
    int sym = Decode(br, lencode);
    if (sym < 0) return "invalid code length symbol";
    if (sym < 16) {
      lengths[index++] = uint8_t(sym);
      continue;
    }
    uint8_t len = 0;
    int rep;
    if (sym == 16) {
      if (index == 0) return "repeat with no previous length";
      len = lengths[index - 1];
      rep = 3 + int(br->Get(2));
    } else if (sym == 17) {
      rep = 3 + int(br->Get(3));
    } else {
      rep = 11 + int(br->Get(7));
    }
    if (br->overrun) return "truncated deflate stream";
    if (index + rep > nlen + ndist) return "too many code lengths";
    while (rep--) lengths[index++] = len;
  }
  if (lengths[256] == 0) return "no end-of-block code";
  if (!Build(&lit, lengths, nlen)) return "bad literal/length code";
  if (!Build(&dist, lengths + nlen, ndist)) return "bad distance code";
  return Codes(br, o, lit, dist);
}

const char* Fixed(BitReader* br, Output* o) {
  static Huffman lit, dist;
  static bool built = [] {
    uint8_t l[288];
    int i = 0;
    for (; i < 144; ++i) l[i] = 8;
    for (; i < 256; ++i) l[i] = 9;
    for (; i < 280; ++i) l[i] = 7;
    for (; i < 288; ++i) l[i] = 8;
    Build(&lit, l, 288);
    uint8_t d[30];
    for (i = 0; i < 30; ++i) d[i] = 5;
    Build(&dist, d, 30);
    return true;
  }();
  (void)built;
  return Codes(br, o, lit, dist);
}

const char* Stored(BitReader* br, Output* o) {
  br->AlignToByte();
  if (br->end - br->p < 4) return "truncated stored block";
  const uint32_t len = uint32_t(br->p[0]) | uint32_t(br->p[1]) << 8;
  const uint32_t nlen = uint32_t(br->p[2]) | uint32_t(br->p[3]) << 8;
  br->p += 4;
  if ((len ^ 0xffffu) != nlen) return "stored block length mismatch";
  if (size_t(br->end - br->p) < len) return "truncated stored block";
  if (len > o->size - o->pos) return "decoded data larger than declared";
  if (len) std::memcpy(o->out + o->pos, br->p, len);
  br->p += len;
  o->pos += len;
  return nullptr;
}

}  // namespace

bool ZlibDecode(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size,
                const char** why) {
  const char* dummy;
  if (!why) why = &dummy;
  *why = nullptr;
  if (!in || in_size < 6) {
    *why = "zlib stream too short";
    return false;
  }
  const uint8_t cmf = in[0], flg = in[1];
  if ((cmf & 0x0f) != 8 || (cmf >> 4) > 7 || ((uint32_t(cmf) << 8 | flg) % 31) != 0 ||
      (flg & 0x20)) {
    *why = "invalid zlib header";
    return false;
  }
  BitReader br{in + 2, in + in_size - 4};
  Output o{out, out_size};
  int last;
  do {
    last = int(br.Get(1));
    const uint32_t type = br.Get(2);
    if (br.overrun) {
      *why = "truncated deflate stream";
      return false;
    }
    const char* e = type == 0   ? Stored(&br, &o)
                    : type == 1 ? Fixed(&br, &o)
                    : type == 2 ? Dynamic(&br, &o)
                                : "invalid deflate block type";
    if (!e && br.overrun) e = "truncated deflate stream";
    if (e) {
      *why = e;
      return false;
    }
  } while (!last);
  if (o.pos != out_size) {
    *why = "decoded data smaller than declared";
    return false;
  }
  // Adler-32 over the output (the trailer follows the last byte used; the
  // bit reader may have consumed into it only via whole bytes it buffered).
  const uint8_t* t = in + in_size - 4;
  const uint32_t want = uint32_t(t[0]) << 24 | uint32_t(t[1]) << 16 | uint32_t(t[2]) << 8 | t[3];
  uint32_t a = 1, b = 0;
  for (size_t i = 0; i < out_size;) {
    const size_t n = out_size - i < 5552 ? out_size - i : 5552;
    for (size_t k = 0; k < n; ++k) {
      a += out[i + k];
      b += a;
    }
    a %= 65521u;
    b %= 65521u;
    i += n;
  }
  if ((b << 16 | a) != want) {
    *why = "zlib checksum mismatch";
    return false;
  }
  return true;
}

}  // namespace fbx
}  // namespace lightusd

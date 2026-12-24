#include "sha1.h"
#include <cstring>
namespace duke {
namespace {
struct S { uint32_t pad[6], h[5]; uint32_t lo, hi; uint8_t buf[64]; };
static_assert(sizeof(S) == 116);
uint32_t rol(uint32_t v, int n) { return v << n | v >> (32 - n); }
void block(S& s, const uint8_t* p) {
    uint32_t w[80], a = s.h[0], b = s.h[1], c = s.h[2], d = s.h[3], e = s.h[4];
    for (int i = 0; i < 16; i++) w[i] = uint32_t(p[i * 4]) << 24 | uint32_t(p[i * 4 + 1]) << 16 | uint32_t(p[i * 4 + 2]) << 8 | p[i * 4 + 3];
    for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (int i = 0; i < 80; i++) {
        const uint32_t f = i < 20 ? (b & c) | (~b & d) : i < 40 ? b ^ c ^ d : i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
        const uint32_t k = i < 20 ? 0x5A827999 : i < 40 ? 0x6ED9EBA1 : i < 60 ? 0x8F1BBCDC : 0xCA62C1D6;
        const uint32_t t = rol(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol(b, 30); b = a; a = t;
    }
    s.h[0] += a; s.h[1] += b; s.h[2] += c; s.h[3] += d; s.h[4] += e;
}
}  // namespace
void sha1_init(uint8_t* st) {
    S s{};
    s.h[0] = 0x67452301; s.h[1] = 0xEFCDAB89; s.h[2] = 0x98BADCFE; s.h[3] = 0x10325476; s.h[4] = 0xC3D2E1F0;
    std::memcpy(st, &s, sizeof s);
}
void sha1_update(uint8_t* st, const uint8_t* d, uint32_t n) {
    S s;
    std::memcpy(&s, st, sizeof s);
    uint32_t have = s.lo & 63;
    if ((s.lo += n) < n) s.hi++;
    while (n) {
        const uint32_t k = n < 64 - have ? n : 64 - have;
        std::memcpy(s.buf + have, d, k);
        have += k; d += k; n -= k;
        if (have == 64) { block(s, s.buf); have = 0; }
    }
    std::memcpy(st, &s, sizeof s);
}
void sha1_final(uint8_t* st, uint8_t out[20]) {
    S s;
    std::memcpy(&s, st, sizeof s);
    const uint64_t bits = (uint64_t(s.hi) << 32 | s.lo) * 8;
    uint8_t pad[72] = {0x80};
    const uint32_t have = s.lo & 63, n = have < 56 ? 56 - have : 120 - have;
    for (int i = 0; i < 8; i++) pad[n + uint32_t(i)] = uint8_t(bits >> (56 - i * 8));
    sha1_update(st, pad, n + 8);
    std::memcpy(&s, st, sizeof s);
    for (int i = 0; i < 20; i++) out[i] = uint8_t(s.h[i / 4] >> (24 - i % 4 * 8));
}
}  // namespace duke

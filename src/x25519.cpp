// X25519 field arithmetic transcribed from TweetNaCl (public domain) so the
// PS4 build needs no external crypto dependency.
#include "steamlink/x25519.hpp"

namespace steamlink {
namespace {
using i64 = std::int64_t;
using u8 = std::uint8_t;
using gf = i64[16];

const gf kA24{0xDB41, 1}; // 121665
const u8 kBasePoint[32]{9};

void car25519(gf o) {
    for (int i = 0; i < 16; ++i) {
        o[i] += i64(1) << 16;
        const i64 c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c << 16;
    }
}
void sel25519(gf p, gf q, int b) {
    const i64 c = ~(b - 1);
    for (int i = 0; i < 16; ++i) {
        const i64 t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}
void pack25519(u8* o, const gf n) {
    gf m, t;
    for (int i = 0; i < 16; ++i) t[i] = n[i];
    car25519(t);
    car25519(t);
    car25519(t);
    for (int j = 0; j < 2; ++j) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; ++i) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        const int b = static_cast<int>((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; ++i) {
        o[2 * i] = static_cast<u8>(t[i] & 0xff);
        o[2 * i + 1] = static_cast<u8>(t[i] >> 8);
    }
}
void unpack25519(gf o, const u8* n) {
    for (int i = 0; i < 16; ++i) o[i] = n[2 * i] + (i64(n[2 * i + 1]) << 8);
    o[15] &= 0x7fff;
}
void field_add(gf o, const gf a, const gf b) { for (int i = 0; i < 16; ++i) o[i] = a[i] + b[i]; }
void field_sub(gf o, const gf a, const gf b) { for (int i = 0; i < 16; ++i) o[i] = a[i] - b[i]; }
void field_mul(gf o, const gf a, const gf b) {
    i64 t[31]{};
    for (int i = 0; i < 16; ++i)
        for (int j = 0; j < 16; ++j) t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; ++i) t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; ++i) o[i] = t[i];
    car25519(o);
    car25519(o);
}
void field_sqr(gf o, const gf a) { field_mul(o, a, a); }
void inv25519(gf o, const gf i) {
    gf c;
    for (int a = 0; a < 16; ++a) c[a] = i[a];
    for (int a = 253; a >= 0; --a) {
        field_sqr(c, c);
        if (a != 2 && a != 4) field_mul(c, c, i);
    }
    for (int a = 0; a < 16; ++a) o[a] = c[a];
}
void scalarmult(u8* q, const u8* n, const u8* p) {
    u8 z[32];
    i64 x[80];
    gf a, b, c, d, e, f;
    for (int i = 0; i < 31; ++i) z[i] = n[i];
    z[31] = static_cast<u8>((n[31] & 127) | 64);
    z[0] &= 248;
    unpack25519(x, p);
    for (int i = 0; i < 16; ++i) {
        b[i] = x[i];
        d[i] = a[i] = c[i] = 0;
    }
    a[0] = d[0] = 1;
    for (int i = 254; i >= 0; --i) {
        const int r = (z[i >> 3] >> (i & 7)) & 1;
        sel25519(a, b, r);
        sel25519(c, d, r);
        field_add(e, a, c);
        field_sub(a, a, c);
        field_add(c, b, d);
        field_sub(b, b, d);
        field_sqr(d, e);
        field_sqr(f, a);
        field_mul(a, c, a);
        field_mul(c, b, e);
        field_add(e, a, c);
        field_sub(a, a, c);
        field_sqr(b, a);
        field_sub(c, d, f);
        field_mul(a, c, kA24);
        field_add(a, a, d);
        field_mul(c, c, a);
        field_mul(a, d, f);
        field_mul(d, b, x);
        field_sqr(b, e);
        sel25519(a, b, r);
        sel25519(c, d, r);
    }
    for (int i = 0; i < 16; ++i) {
        x[i + 16] = a[i];
        x[i + 32] = c[i];
        x[i + 48] = b[i];
        x[i + 64] = d[i];
    }
    inv25519(x + 32, x + 32);
    field_mul(x + 16, x + 16, x + 32);
    pack25519(q, x + 16);
}
} // namespace

bool x25519_scalarmult(const Bytes& scalar, const Bytes& point, Bytes& out) {
    if (scalar.size() != 32 || point.size() != 32) return false;
    out.resize(32);
    scalarmult(out.data(), scalar.data(), point.data());
    return true;
}
bool x25519_base(const Bytes& scalar, Bytes& out) {
    if (scalar.size() != 32) return false;
    out.resize(32);
    scalarmult(out.data(), scalar.data(), kBasePoint);
    return true;
}
} // namespace steamlink

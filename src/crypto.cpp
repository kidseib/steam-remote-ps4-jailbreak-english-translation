#include "steamlink/crypto.hpp"
#include <cstring>

namespace steamlink {
namespace {

// ---------------- SHA-256 ----------------
constexpr std::uint32_t rotr(std::uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }
constexpr std::uint32_t sha_k[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
void sha256_block(std::uint32_t h[8], const unsigned char block[64]) {
    std::uint32_t w[64];
    for (unsigned i = 0; i < 16; ++i)
        w[i] = (std::uint32_t(block[i*4])<<24)|(std::uint32_t(block[i*4+1])<<16)|
               (std::uint32_t(block[i*4+2])<<8)|std::uint32_t(block[i*4+3]);
    for (unsigned i = 16; i < 64; ++i) {
        const auto s0 = rotr(w[i-15],7)^rotr(w[i-15],18)^(w[i-15]>>3);
        const auto s1 = rotr(w[i-2],17)^rotr(w[i-2],19)^(w[i-2]>>10);
        w[i] = w[i-16]+s0+w[i-7]+s1;
    }
    auto a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
    for (unsigned i = 0; i < 64; ++i) {
        const auto s1 = rotr(e,6)^rotr(e,11)^rotr(e,25);
        const auto ch = (e&f)^(~e&g);
        const auto t1 = hh+s1+ch+sha_k[i]+w[i];
        const auto s0 = rotr(a,2)^rotr(a,13)^rotr(a,22);
        const auto maj = (a&b)^(a&c)^(b&c);
        const auto t2 = s0+maj;
        hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh;
}

// ---------------- MD5 ----------------
constexpr std::uint32_t mdl(std::uint32_t x, unsigned n) { return (x << n) | (x >> (32 - n)); }
void md5_block(std::uint32_t h[4], const unsigned char block[64]) {
    static const std::uint32_t k[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
        0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
        0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
        0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391};
    static const unsigned s[64] = {
        7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
        5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
        4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
        6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21};
    std::uint32_t m[16];
    for (unsigned i = 0; i < 16; ++i)
        m[i] = std::uint32_t(block[i*4])|(std::uint32_t(block[i*4+1])<<8)|
               (std::uint32_t(block[i*4+2])<<16)|(std::uint32_t(block[i*4+3])<<24);
    auto a=h[0],b=h[1],c=h[2],d=h[3];
    for (unsigned i = 0; i < 64; ++i) {
        std::uint32_t fv; unsigned g;
        if (i < 16) { fv = (b&c)|(~b&d); g = i; }
        else if (i < 32) { fv = (d&b)|(~d&c); g = (5*i+1)%16; }
        else if (i < 48) { fv = b^c^d; g = (3*i+5)%16; }
        else { fv = c^(b|~d); g = (7*i)%16; }
        const auto tmp = d; d = c; c = b;
        b = b + mdl(a+fv+k[i]+m[g], s[i]);
        a = tmp;
    }
    h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;
}

// ---------------- AES-256 ----------------
constexpr unsigned char sbox[256] = {
0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16};
constexpr unsigned char inv_sbox[256] = {
0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d};
inline unsigned char xtime(unsigned char x) { return static_cast<unsigned char>((x << 1) ^ ((x >> 7) * 0x1b)); }
inline unsigned char gmul(unsigned char a, unsigned char b) {
    unsigned char result = 0;
    while (b) {
        if (b & 1) result ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return result;
}
struct Aes {
    unsigned char round_key[15][16];
    unsigned rounds;
    explicit Aes(const Bytes& key) {
        const unsigned nk = static_cast<unsigned>(key.size()) / 4; // 4/6/8
        rounds = nk + 6;                                          // 10/12/14
        unsigned char expanded[240];
        std::memcpy(expanded, key.data(), key.size());
        unsigned char rcon = 1;
        const unsigned total = 4 * (rounds + 1);
        for (unsigned i = nk; i < total; ++i) {
            unsigned char temp[4];
            std::memcpy(temp, expanded + (i-1)*4, 4);
            if (i % nk == 0) {
                const unsigned char t0 = temp[0];
                temp[0] = static_cast<unsigned char>(sbox[temp[1]] ^ rcon);
                temp[1] = sbox[temp[2]];
                temp[2] = sbox[temp[3]];
                temp[3] = sbox[t0];
                rcon = xtime(rcon);
            } else if (nk > 6 && i % nk == 4) {
                for (auto& byte : temp) byte = sbox[byte];
            }
            for (unsigned j = 0; j < 4; ++j)
                expanded[i*4+j] = static_cast<unsigned char>(expanded[(i-nk)*4+j] ^ temp[j]);
        }
        for (unsigned r = 0; r <= rounds; ++r)
            std::memcpy(round_key[r], expanded + r*16, 16);
    }
    void add_round_key(unsigned char state[16], unsigned round) const {
        for (unsigned i = 0; i < 16; ++i) state[i] ^= round_key[round][i];
    }
    void encrypt_block(unsigned char state[16]) const {
        add_round_key(state, 0);
        for (unsigned round = 1; round <= rounds; ++round) {
            for (auto& byte : *reinterpret_cast<unsigned char(*)[16]>(state)) byte = sbox[byte];
            unsigned char shifted[16];
            for (unsigned r = 0; r < 4; ++r)
                for (unsigned c = 0; c < 4; ++c)
                    shifted[r + 4*c] = state[r + 4*((c + r) % 4)];
            std::memcpy(state, shifted, 16);
            if (round != rounds) {
                for (unsigned c = 0; c < 4; ++c) {
                    unsigned char* col = state + 4*c;
                    const auto a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                    col[0] = static_cast<unsigned char>(gmul(a0,2)^gmul(a1,3)^a2^a3);
                    col[1] = static_cast<unsigned char>(a0^gmul(a1,2)^gmul(a2,3)^a3);
                    col[2] = static_cast<unsigned char>(a0^a1^gmul(a2,2)^gmul(a3,3));
                    col[3] = static_cast<unsigned char>(gmul(a0,3)^a1^a2^gmul(a3,2));
                }
            }
            add_round_key(state, round);
        }
    }
    void decrypt_block(unsigned char state[16]) const {
        add_round_key(state, rounds);
        for (int round = static_cast<int>(rounds) - 1; round >= 0; --round) {
            unsigned char shifted[16];
            for (unsigned r = 0; r < 4; ++r)
                for (unsigned c = 0; c < 4; ++c)
                    shifted[r + 4*c] = state[r + 4*((c + 4 - (r % 4)) % 4)];
            std::memcpy(state, shifted, 16);
            for (auto& byte : *reinterpret_cast<unsigned char(*)[16]>(state)) byte = inv_sbox[byte];
            add_round_key(state, round);
            if (round != 0) {
                for (unsigned c = 0; c < 4; ++c) {
                    unsigned char* col = state + 4*c;
                    const auto a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                    col[0] = static_cast<unsigned char>(gmul(a0,14)^gmul(a1,11)^gmul(a2,13)^gmul(a3,9));
                    col[1] = static_cast<unsigned char>(gmul(a0,9)^gmul(a1,14)^gmul(a2,11)^gmul(a3,13));
                    col[2] = static_cast<unsigned char>(gmul(a0,13)^gmul(a1,9)^gmul(a2,14)^gmul(a3,11));
                    col[3] = static_cast<unsigned char>(gmul(a0,11)^gmul(a1,13)^gmul(a2,9)^gmul(a3,14));
                }
            }
        }
    }
};
Bytes pkcs7_pad(const Bytes& input) {
    const std::size_t pad = 16 - (input.size() % 16);
    Bytes out = input;
    out.insert(out.end(), pad, static_cast<std::uint8_t>(pad));
    return out;
}
bool pkcs7_unpad(Bytes& data) {
    if (data.empty() || data.size() % 16) return false;
    const auto pad = data.back();
    if (pad < 1 || pad > 16 || pad > data.size()) return false;
    for (std::size_t i = data.size()-pad; i < data.size(); ++i)
        if (data[i] != pad) return false;
    data.resize(data.size()-pad);
    return true;
}
Bytes hmac(const Bytes& key, const Bytes& message, Bytes (*hash)(const Bytes&), std::size_t block) {
    Bytes k = key;
    if (k.size() > block) k = hash(k);
    k.resize(block, 0);
    Bytes inner(block), outer(block);
    for (std::size_t i = 0; i < block; ++i) {
        inner[i] = static_cast<std::uint8_t>(k[i] ^ 0x36);
        outer[i] = static_cast<std::uint8_t>(k[i] ^ 0x5c);
    }
    inner.insert(inner.end(), message.begin(), message.end());
    const auto inner_hash = hash(inner);
    outer.insert(outer.end(), inner_hash.begin(), inner_hash.end());
    return hash(outer);
}
} // namespace

Bytes sha256(const Bytes& input) {
    std::uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                          0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    Bytes padded = input;
    const auto bit_length = static_cast<std::uint64_t>(input.size()) * 8;
    padded.push_back(0x80);
    while (padded.size() % 64 != 56) padded.push_back(0);
    for (int i = 7; i >= 0; --i) padded.push_back(static_cast<std::uint8_t>(bit_length >> (8*i)));
    for (std::size_t offset = 0; offset < padded.size(); offset += 64)
        sha256_block(h, padded.data() + offset);
    Bytes out(32);
    for (unsigned i = 0; i < 8; ++i) {
        out[i*4] = static_cast<std::uint8_t>(h[i] >> 24);
        out[i*4+1] = static_cast<std::uint8_t>(h[i] >> 16);
        out[i*4+2] = static_cast<std::uint8_t>(h[i] >> 8);
        out[i*4+3] = static_cast<std::uint8_t>(h[i]);
    }
    return out;
}
Bytes md5(const Bytes& input) {
    std::uint32_t h[4] = {0x67452301,0xefcdab89,0x98badcfe,0x10325476};
    Bytes padded = input;
    const auto bit_length = static_cast<std::uint64_t>(input.size()) * 8;
    padded.push_back(0x80);
    while (padded.size() % 64 != 56) padded.push_back(0);
    for (int i = 0; i < 8; ++i) padded.push_back(static_cast<std::uint8_t>(bit_length >> (8*i)));
    for (std::size_t offset = 0; offset < padded.size(); offset += 64)
        md5_block(h, padded.data() + offset);
    Bytes out(16);
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned j = 0; j < 4; ++j)
            out[i*4+j] = static_cast<std::uint8_t>(h[i] >> (8*j));
    return out;
}
Bytes hmac_sha256(const Bytes& key, const Bytes& message) { return hmac(key, message, sha256, 64); }
Bytes hmac_md5(const Bytes& key, const Bytes& message) { return hmac(key, message, md5, 64); }

std::uint32_t crc32(const Bytes& input) {
    std::uint32_t crc = 0xffffffff;
    for (const auto byte : input) {
        crc ^= byte;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0u);
    }
    return crc ^ 0xffffffff;
}
std::uint32_t crc32c(const std::uint8_t* data, std::size_t size) {
    static std::uint32_t table[256]{};
    static bool initialized = false;
    if (!initialized) {
        for (std::uint32_t value = 0; value < 256; ++value) {
            auto crc = value;
            for (unsigned bit = 0; bit < 8; ++bit)
                crc = (crc >> 1) ^ ((crc & 1) ? 0x82f63b78u : 0u);
            table[value] = crc;
        }
        initialized = true;
    }
    std::uint32_t crc = 0xffffffff;
    for (std::size_t i = 0; i < size; ++i)
        crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
    return crc ^ 0xffffffff;
}
std::uint32_t crc32c(const Bytes& input) { return crc32c(input.data(), input.size()); }
bool aes128_block_encrypt(const Bytes& block16, const Bytes& key16, Bytes& out) {
    if (block16.size() != 16 || key16.size() != 16) return false;
    const Aes aes(key16);
    out = block16;
    aes.encrypt_block(out.data());
    return true;
}
bool aes128_block_decrypt(const Bytes& block16, const Bytes& key16, Bytes& out) {
    if (block16.size() != 16 || key16.size() != 16) return false;
    const Aes aes(key16);
    out = block16;
    aes.decrypt_block(out.data());
    return true;
}
Bytes aes128_cbc_encrypt(const Bytes& plain, const Bytes& key16, const Bytes& iv) {
    if (key16.size() != 16 || iv.size() != 16) return {};
    const Aes aes(key16);
    Bytes data = pkcs7_pad(plain);
    Bytes previous = iv;
    for (std::size_t offset = 0; offset < data.size(); offset += 16) {
        for (unsigned i = 0; i < 16; ++i) data[offset+i] ^= previous[i];
        aes.encrypt_block(data.data() + offset);
        std::memcpy(previous.data(), data.data() + offset, 16);
    }
    return data;
}
bool aes128_cbc_decrypt(const Bytes& cipher, const Bytes& key16, const Bytes& iv, Bytes& out) {
    if (key16.size() != 16 || iv.size() != 16 || cipher.empty() || cipher.size() % 16) return false;
    const Aes aes(key16);
    Bytes data = cipher;
    Bytes previous = iv;
    for (std::size_t offset = 0; offset < data.size(); offset += 16) {
        Bytes block(data.data() + offset, data.data() + offset + 16);
        aes.decrypt_block(data.data() + offset);
        for (unsigned i = 0; i < 16; ++i) data[offset+i] ^= previous[i];
        previous = std::move(block);
    }
    if (!pkcs7_unpad(data)) return false;
    out = std::move(data);
    return true;
}
bool aes256_block_encrypt(const Bytes& block16, const Bytes& key32, Bytes& out) {
    if (block16.size() != 16 || key32.size() != 32) return false;
    const Aes aes(key32);
    out = block16;
    aes.encrypt_block(out.data());
    return true;
}
bool aes256_block_decrypt(const Bytes& block16, const Bytes& key32, Bytes& out) {
    if (block16.size() != 16 || key32.size() != 32) return false;
    const Aes aes(key32);
    out = block16;
    aes.decrypt_block(out.data());
    return true;
}
Bytes aes256_ecb_encrypt(const Bytes& plain, const Bytes& key32) {
    if (key32.size() != 32) return {};
    const Aes aes(key32);
    Bytes data = pkcs7_pad(plain);
    for (std::size_t offset = 0; offset < data.size(); offset += 16)
        aes.encrypt_block(data.data() + offset);
    return data;
}
bool aes256_ecb_decrypt(const Bytes& cipher, const Bytes& key32, Bytes& out) {
    if (key32.size() != 32 || cipher.size() % 16 || cipher.empty()) return false;
    const Aes aes(key32);
    Bytes data = cipher;
    for (std::size_t offset = 0; offset < data.size(); offset += 16)
        aes.decrypt_block(data.data() + offset);
    if (!pkcs7_unpad(data)) return false;
    out = std::move(data);
    return true;
}
Bytes aes256_cbc_encrypt(const Bytes& plain, const Bytes& key32, const Bytes& iv) {
    if (key32.size() != 32 || iv.size() != 16) return {};
    const Aes aes(key32);
    Bytes data = pkcs7_pad(plain);
    unsigned char previous[16];
    std::memcpy(previous, iv.data(), 16);
    for (std::size_t offset = 0; offset < data.size(); offset += 16) {
        for (unsigned i = 0; i < 16; ++i) data[offset+i] ^= previous[i];
        aes.encrypt_block(data.data() + offset);
        std::memcpy(previous, data.data() + offset, 16);
    }
    return data;
}
bool aes256_cbc_decrypt(const Bytes& cipher, const Bytes& key32, const Bytes& iv, Bytes& out) {
    if (key32.size() != 32 || iv.size() != 16 || cipher.size() % 16 || cipher.empty()) return false;
    const Aes aes(key32);
    Bytes data = cipher;
    unsigned char previous[16];
    std::memcpy(previous, iv.data(), 16);
    for (std::size_t offset = 0; offset < data.size(); offset += 16) {
        unsigned char block[16];
        std::memcpy(block, data.data() + offset, 16);
        aes.decrypt_block(data.data() + offset);
        for (unsigned i = 0; i < 16; ++i) data[offset+i] ^= previous[i];
        std::memcpy(previous, block, 16);
    }
    if (!pkcs7_unpad(data)) return false;
    out = std::move(data);
    return true;
}
Bytes steam_symmetric_encrypt(const Bytes& plain, const Bytes& key32) {
    if (key32.size() != 32) return {};
    // Deterministic IV derived from content? No: Steam uses a random IV.
    // Callers on PS4 have no OS RNG here, so derive from key+plain hash; the
    // host only needs a self-consistent IV stored in the prefix.
    const auto seed = sha256(key32);
    Bytes iv(16);
    const auto material = sha256(Bytes(plain.begin(), plain.end()));
    for (unsigned i = 0; i < 16; ++i) iv[i] = static_cast<std::uint8_t>(seed[i] ^ material[i] ^ 0x5a);
    Bytes head;
    if (!aes256_block_encrypt(iv, key32, head)) return {};
    const auto body = aes256_cbc_encrypt(plain, key32, iv);
    if (body.empty()) return {};
    head.insert(head.end(), body.begin(), body.end());
    return head;
}
bool steam_symmetric_decrypt(const Bytes& cipher, const Bytes& key32, Bytes& out) {
    if (key32.size() != 32 || cipher.size() < 32 || (cipher.size() % 16)) return false;
    const Bytes head(cipher.begin(), cipher.begin() + 16);
    Bytes iv;
    if (!aes256_block_decrypt(head, key32, iv)) return false;
    const Bytes body(cipher.begin() + 16, cipher.end());
    return aes256_cbc_decrypt(body, key32, iv, out);
}
std::string hex(const Bytes& bytes) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size()*2);
    for (const auto byte : bytes) {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 15]);
    }
    return out;
}
bool from_hex(const std::string& text, Bytes& out) {
    if (text.size() % 2) return false;
    Bytes result;
    result.reserve(text.size()/2);
    const auto value = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int hi = value(text[i]), lo = value(text[i+1]);
        if (hi < 0 || lo < 0) return false;
        result.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    out = std::move(result);
    return true;
}
} // namespace steamlink

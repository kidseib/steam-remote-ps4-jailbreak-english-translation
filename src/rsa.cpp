#include "steamlink/rsa.hpp"
#include <cstring>

namespace steamlink {
namespace {
struct Big {
    std::vector<std::uint32_t> limbs; // little-endian, no trailing zero limbs
};

void trim(Big& value) {
    while (!value.limbs.empty() && value.limbs.back() == 0) value.limbs.pop_back();
}
Big from_bytes(const Bytes& big_endian) {
    Big value;
    value.limbs.assign((big_endian.size() + 3) / 4, 0);
    std::size_t limb = 0;
    unsigned shift = 0;
    for (auto it = big_endian.rbegin(); it != big_endian.rend(); ++it) {
        value.limbs[limb] |= std::uint32_t(*it) << shift;
        shift += 8;
        if (shift == 32) { shift = 0; ++limb; }
    }
    trim(value);
    return value;
}
Bytes to_bytes(const Big& value, std::size_t length) {
    Bytes out(length, 0);
    std::size_t limb = 0;
    unsigned shift = 0;
    for (std::size_t i = 0; i < length; ++i) {
        const std::uint32_t word = limb < value.limbs.size() ? value.limbs[limb] : 0;
        out[length - 1 - i] = static_cast<std::uint8_t>(word >> shift);
        shift += 8;
        if (shift == 32) { shift = 0; ++limb; }
    }
    return out;
}
int cmp(const Big& a, const Big& b) {
    if (a.limbs.size() != b.limbs.size()) return a.limbs.size() < b.limbs.size() ? -1 : 1;
    for (std::size_t i = a.limbs.size(); i-- > 0;)
        if (a.limbs[i] != b.limbs[i]) return a.limbs[i] < b.limbs[i] ? -1 : 1;
    return 0;
}
Big sub(const Big& a, const Big& b) { // requires a >= b
    Big out;
    out.limbs.resize(a.limbs.size(), 0);
    std::int64_t borrow = 0;
    for (std::size_t i = 0; i < a.limbs.size(); ++i) {
        std::int64_t diff = std::int64_t(a.limbs[i]) -
                            (i < b.limbs.size() ? std::int64_t(b.limbs[i]) : 0) - borrow;
        borrow = diff < 0 ? 1 : 0;
        out.limbs[i] = static_cast<std::uint32_t>(diff + (borrow << 32));
    }
    trim(out);
    return out;
}
Big mul(const Big& a, const Big& b) {
    if (a.limbs.empty() || b.limbs.empty()) return {};
    Big out;
    out.limbs.assign(a.limbs.size() + b.limbs.size(), 0);
    for (std::size_t i = 0; i < a.limbs.size(); ++i) {
        std::uint64_t carry = 0;
        for (std::size_t j = 0; j < b.limbs.size(); ++j) {
            const std::uint64_t product =
                std::uint64_t(a.limbs[i]) * b.limbs[j] + out.limbs[i + j] + carry;
            out.limbs[i + j] = static_cast<std::uint32_t>(product);
            carry = product >> 32;
        }
        out.limbs[i + b.limbs.size()] = static_cast<std::uint32_t>(carry);
    }
    trim(out);
    return out;
}
void shl1(Big& value) {
    std::uint32_t carry = 0;
    for (auto& limb : value.limbs) {
        const std::uint32_t next = limb >> 31;
        limb = (limb << 1) | carry;
        carry = next;
    }
    if (carry) value.limbs.push_back(carry);
}
unsigned bit_length(const Big& value) {
    if (value.limbs.empty()) return 0;
    unsigned bits = 32 * (static_cast<unsigned>(value.limbs.size()) - 1);
    for (std::uint32_t word = value.limbs.back(); word; word >>= 1) ++bits;
    return bits;
}
bool get_bit(const Big& value, unsigned index) {
    const std::size_t limb = index / 32;
    if (limb >= value.limbs.size()) return false;
    return (value.limbs[limb] >> (index % 32)) & 1u;
}
Big mod_binary(const Big& value, const Big& modulus) {
    Big rest;
    for (unsigned i = bit_length(value); i-- > 0;) {
        shl1(rest);
        if (get_bit(value, i)) {
            if (rest.limbs.empty()) rest.limbs.push_back(0);
            rest.limbs[0] |= 1;
        }
        if (cmp(rest, modulus) >= 0) rest = sub(rest, modulus);
    }
    return rest;
}
Big modexp(Big base, const Bytes& exponent, const Big& modulus) {
    if (modulus.limbs.empty()) return {};
    Big result;
    result.limbs.push_back(1);
    if (cmp(result, modulus) >= 0) result = mod_binary(result, modulus);
    base = mod_binary(base, modulus);
    bool started = false;
    for (const auto byte : exponent) {
        for (int bit = 7; bit >= 0; --bit) {
            if (!started) {
                if (!((byte >> bit) & 1)) continue;
                started = true;
                result = base;
                continue;
            }
            result = mod_binary(mul(result, result), modulus);
            if ((byte >> bit) & 1) result = mod_binary(mul(result, base), modulus);
        }
    }
    if (!started) { result.limbs.clear(); result.limbs.push_back(1); }
    if (cmp(result, modulus) >= 0) result = mod_binary(result, modulus);
    return result;
}
bool hex_value(const std::string& hex, Bytes& out) {
    if (hex.empty() || hex.size() % 2 != 0) return false;
    out.clear();
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        unsigned value = 0;
        for (unsigned k = 0; k < 2; ++k) {
            const char c = hex[i + k];
            value <<= 4;
            if (c >= '0' && c <= '9') value |= unsigned(c - '0');
            else if (c >= 'a' && c <= 'f') value |= unsigned(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') value |= unsigned(c - 'A' + 10);
            else return false;
        }
        out.push_back(static_cast<std::uint8_t>(value));
    }
    return true;
}
} // namespace

Bytes rsa_modexp(const Bytes& base, const std::string& exponent_hex,
                 const std::string& modulus_hex) {
    Bytes modulus_bytes, exponent_bytes;
    if (!hex_value(modulus_hex, modulus_bytes) || !hex_value(exponent_hex, exponent_bytes))
        return {};
    const Big modulus = from_bytes(modulus_bytes);
    if (modulus.limbs.empty()) return {};
    const Big result = modexp(from_bytes(base), exponent_bytes, modulus);
    return to_bytes(result, modulus_bytes.size());
}

Bytes rsa_pkcs1v15_encrypt(const Bytes& message, const std::string& modulus_hex,
                           const std::string& exponent_hex, std::uint64_t seed) {
    Bytes modulus_bytes, exponent_bytes;
    if (!hex_value(modulus_hex, modulus_bytes) || !hex_value(exponent_hex, exponent_bytes))
        return {};
    const std::size_t key_length = modulus_bytes.size();
    if (key_length < 11 || message.size() + 11 > key_length) return {};
    std::uint64_t state = seed ? seed : 0x9e3779b97f4a7c15ull;
    state ^= 0x5deece66dull;
    const auto next_byte = [&state]() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return static_cast<std::uint8_t>(state >> 33);
    };
    Bytes padded;
    padded.reserve(key_length);
    padded.push_back(0x00);
    padded.push_back(0x02);
    const std::size_t padding = key_length - 3 - message.size();
    for (std::size_t i = 0; i < padding; ++i) {
        std::uint8_t byte = 0;
        while (byte == 0) byte = next_byte();
        padded.push_back(byte);
    }
    padded.push_back(0x00);
    padded.insert(padded.end(), message.begin(), message.end());
    const Big modulus = from_bytes(modulus_bytes);
    const Big cipher = modexp(from_bytes(padded), exponent_bytes, modulus);
    return to_bytes(cipher, key_length);
}

bool rsa_pkcs1v15_decrypt(const Bytes& cipher, const std::string& modulus_hex,
                          const std::string& exponent_hex, Bytes& message) {
    Bytes modulus_bytes, exponent_bytes;
    if (!hex_value(modulus_hex, modulus_bytes) || !hex_value(exponent_hex, exponent_bytes))
        return false;
    const std::size_t key_length = modulus_bytes.size();
    if (cipher.size() != key_length) return false;
    const Big modulus = from_bytes(modulus_bytes);
    if (cmp(from_bytes(cipher), modulus) >= 0) return false;
    const Big plain = modexp(from_bytes(cipher), exponent_bytes, modulus);
    const Bytes padded = to_bytes(plain, key_length);
    if (padded.size() < 11 || padded[0] != 0x00 || padded[1] != 0x02) return false;
    std::size_t separator = 2;
    while (separator < padded.size() && padded[separator] != 0x00) ++separator;
    if (separator < 10 || separator >= padded.size()) return false; // PS must hold >= 8 bytes
    message.assign(padded.begin() + separator + 1, padded.end());
    return true;
}
} // namespace steamlink

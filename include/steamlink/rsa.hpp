#pragma once
#include "steamlink/crypto.hpp"
#include <cstdint>
#include <string>

namespace steamlink {
// Minimal big-integer RSA used by the recovered device-authorization flow.
// All values cross this API as big-endian hex strings or big-endian bytes.

// Raw modular exponentiation, result padded to the modulus length.
Bytes rsa_modexp(const Bytes& base, const std::string& exponent_hex,
                 const std::string& modulus_hex);

// RSAES-PKCS1-v1_5 encryption with random nonzero padding.
// Returns modulus_hex.size()/2 bytes, or empty when the message is longer
// than k-11 bytes or the key is malformed.
Bytes rsa_pkcs1v15_encrypt(const Bytes& message, const std::string& modulus_hex,
                           const std::string& exponent_hex, std::uint64_t seed);

// RSAES-PKCS1-v1_5 decryption (exponent is the private d); used by tests to
// verify the math against an OpenSSL-produced interop vector.
bool rsa_pkcs1v15_decrypt(const Bytes& cipher, const std::string& modulus_hex,
                          const std::string& exponent_hex, Bytes& message);
} // namespace steamlink

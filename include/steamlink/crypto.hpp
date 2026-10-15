#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace steamlink {
using Bytes = std::vector<std::uint8_t>;

// SHA-256 (FIPS 180-4). Returns 32 bytes.
Bytes sha256(const Bytes& input);
// CRC-32 (IEEE 802.3, reflected, init/xorout 0xFFFFFFFF), like zlib/Steam.
std::uint32_t crc32(const Bytes& input);
// CRC-32C (Castagnoli, reflected, init/xorout 0xFFFFFFFF), used by the
// stream-network packet checksums (CRC32PolyC in the client).
std::uint32_t crc32c(const std::uint8_t* data, std::size_t size);
std::uint32_t crc32c(const Bytes& input);
// AES-256 ECB with PKCS#7 padding.
Bytes aes256_ecb_encrypt(const Bytes& plain, const Bytes& key32);
bool aes256_ecb_decrypt(const Bytes& cipher, const Bytes& key32, Bytes& out);
// Single 16-byte block, no padding (low level; used by tests).
bool aes256_block_encrypt(const Bytes& block16, const Bytes& key32, Bytes& out);
bool aes256_block_decrypt(const Bytes& block16, const Bytes& key32, Bytes& out);
// AES-256 CBC with PKCS#7 padding. iv must be 16 bytes.
Bytes aes256_cbc_encrypt(const Bytes& plain, const Bytes& key32, const Bytes& iv);
bool aes256_cbc_decrypt(const Bytes& cipher, const Bytes& key32, const Bytes& iv, Bytes& out);
// AES-128 (16-byte keys), used by the media session key.
Bytes aes128_cbc_encrypt(const Bytes& plain, const Bytes& key16, const Bytes& iv);
bool aes128_cbc_decrypt(const Bytes& cipher, const Bytes& key16, const Bytes& iv, Bytes& out);
bool aes128_block_encrypt(const Bytes& block16, const Bytes& key16, Bytes& out);
bool aes128_block_decrypt(const Bytes& block16, const Bytes& key16, Bytes& out);
// Steam CCrypto::SymmetricEncrypt wire format:
//   [AES-256-ECB(iv, key): 16 bytes][AES-256-CBC(plaintext, key, iv): N bytes]
// with a random IV and PKCS#7 padding.
Bytes steam_symmetric_encrypt(const Bytes& plain, const Bytes& key32);
bool steam_symmetric_decrypt(const Bytes& cipher, const Bytes& key32, Bytes& out);
// HMAC-MD5 and HMAC-SHA256 (used by the Remote Play session layer).
Bytes hmac_sha256(const Bytes& key, const Bytes& message);
Bytes hmac_md5(const Bytes& key, const Bytes& message);
Bytes md5(const Bytes& input);
// Hex helpers for logs and persistence.
std::string hex(const Bytes& bytes);
bool from_hex(const std::string& text, Bytes& out);
} // namespace steamlink

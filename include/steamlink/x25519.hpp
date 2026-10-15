#pragma once
#include "steamlink/crypto.hpp"

namespace steamlink {
// X25519 (Curve25519 Diffie-Hellman). The Steam Link client generates its
// key exchange key pair with CCrypto::GenerateKeyExchangeKeyPair, which the
// disassembly shows delegating to curve25519_donna; scalars are clamped
// exactly like RFC 7748.

// out = scalar * point (clamped scalar, 32-byte u-coordinate).
bool x25519_scalarmult(const Bytes& scalar, const Bytes& point, Bytes& out);
// out = scalar * basepoint(9).
bool x25519_base(const Bytes& scalar, Bytes& out);
} // namespace steamlink

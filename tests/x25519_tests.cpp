#include "steamlink/x25519.hpp"
#include <cstdlib>
#include <iostream>

using steamlink::Bytes;
static void check(bool condition, const char* message) {
    if (!condition) { std::cerr << "FAIL: " << message << '\n'; std::exit(1); }
}
static Bytes from_hex_text(const char* value) {
    Bytes out;
    check(steamlink::from_hex(value, out), "from_hex");
    return out;
}
int main() {
    // RFC 7748 section 5.2 single-scalar multiplication vectors.
    {
        const auto scalar = from_hex_text("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4");
        const auto point = from_hex_text("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c");
        Bytes out;
        check(steamlink::x25519_scalarmult(scalar, point, out), "vector 1 computes");
        check(steamlink::hex(out) == "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552",
            "vector 1 output");
    }
    {
        const auto scalar = from_hex_text("4b66e9d4d1b4673c5ad22691957d6af5c11b6421e0ea01d42ca4169e7918ba0d");
        const auto point = from_hex_text("e5210f12786811d3f4b7959d0538ae2c31dbe7106fc03c3efc4cd549c715a493");
        Bytes out;
        check(steamlink::x25519_scalarmult(scalar, point, out), "vector 2 computes");
        check(steamlink::hex(out) == "95cbde9476e8907d7aade45cb4b873f88b595a68799fa152e6f8f7647aac7957",
            "vector 2 output");
    }
    // RFC 7748 section 6.1 Diffie-Hellman: both sides reach the same secret.
    const auto alice_private = from_hex_text("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
    const auto bob_private = from_hex_text("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb");
    Bytes alice_public, bob_public;
    check(steamlink::x25519_base(alice_private, alice_public), "alice public");
    check(steamlink::x25519_base(bob_private, bob_public), "bob public");
    check(steamlink::hex(alice_public) == "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a",
        "alice public vector");
    check(steamlink::hex(bob_public) == "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f",
        "bob public vector");
    Bytes shared_alice, shared_bob;
    check(steamlink::x25519_scalarmult(alice_private, bob_public, shared_alice), "shared alice");
    check(steamlink::x25519_scalarmult(bob_private, alice_public, shared_bob), "shared bob");
    check(shared_alice == shared_bob, "shared secrets agree");
    check(steamlink::hex(shared_alice) == "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742",
        "shared secret vector");
    // Size validation.
    Bytes out;
    check(!steamlink::x25519_scalarmult(Bytes(31, 0), bob_public, out), "short scalar rejected");
    check(!steamlink::x25519_base(Bytes(33, 0), out), "long scalar rejected");
    std::cout << "PASS: X25519 RFC 7748 scalarmult and Diffie-Hellman vectors\n";
}

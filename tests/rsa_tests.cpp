#include "steamlink/rsa.hpp"
#include "steamlink/valve_key.hpp"
#include <cstdlib>
#include <cstring>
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
// 512-bit interop key pair; the ciphertext was produced by OpenSSL (Node
// crypto.publicEncrypt, RSA_PKCS1_PADDING) over MSG_INTEROP and must decrypt
// with d through our bignum.
static const char* kInteropModulus =
    "bc178026d5a4c9e1ea90c6dec50608bddcafe2dd8619defc0bc1cbeff2f027ca"
    "9b542b50898cbae31bb646bc6a83f9b3e0628b125536a027e5289c89d2876a69";
static const char* kInteropExponent = "010001";
static const char* kInteropPrivate =
    "5a720a83a2143da7cefd9343a80640c9db8710566997a32c1c133297cd804201"
    "4d8fc5cb39e053f548cce2ac891ddd490b924766955d433c758955f7ee572021";
static const char* kInteropCipher =
    "7027b78fa029b37294c5dca128cd31ad671692bfc8edfe294b296a564fe133b1"
    "3679f18cedbfb46caf520f6fa93770c1c4c9c09ed8ea0c83dbe4b1e0a5f2e463";
static const char* kInteropMessageHex =
    "737465616d6c696e6b2072736120696e7465726f7020766563746f72";

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--emit") == 0) {
        // External interop check: print one ciphertext for OpenSSL to decrypt.
        const Bytes plain = from_hex_text(kInteropMessageHex);
        std::cout << steamlink::hex(steamlink::rsa_pkcs1v15_encrypt(plain, kInteropModulus,
            kInteropExponent, 0x1234)) << '\n';
        return 0;
    }
    (void)argc;
    // Raw modexp sanity: 2^10 mod 0x03e8 = 0x18, padded to the modulus size.
    check(steamlink::hex(steamlink::rsa_modexp(Bytes{0x02}, "0a", "03e8")) == "0018", "modexp 2^10 mod 1000");
    check(steamlink::hex(steamlink::rsa_modexp(Bytes{0x03}, "00", "03e8")) == "0001", "modexp exponent zero");
    check(steamlink::rsa_modexp(Bytes{0x02}, "0a", "zz").empty(), "malformed key rejected");
    // OpenSSL-produced ciphertext decrypts with the private exponent.
    Bytes message;
    check(steamlink::rsa_pkcs1v15_decrypt(from_hex_text(kInteropCipher), kInteropModulus, kInteropPrivate, message),
        "interop ciphertext decrypts");
    check(steamlink::hex(message) == kInteropMessageHex, "interop plaintext matches");
    // Our encrypt -> our decrypt round trip on the same key.
    const Bytes plain = from_hex_text(kInteropMessageHex);
    const Bytes cipher = steamlink::rsa_pkcs1v15_encrypt(plain, kInteropModulus, kInteropExponent, 0x1234);
    check(cipher.size() == 64, "cipher is modulus sized");
    Bytes back;
    check(steamlink::rsa_pkcs1v15_decrypt(cipher, kInteropModulus, kInteropPrivate, back) && back == plain,
        "round trip recovers the message");
    // Two encryptions differ (random PKCS#1 padding) yet both decrypt.
    const Bytes cipher2 = steamlink::rsa_pkcs1v15_encrypt(plain, kInteropModulus, kInteropExponent, 0x99);
    check(cipher2 != cipher, "padding is randomized");
    check(steamlink::rsa_pkcs1v15_decrypt(cipher2, kInteropModulus, kInteropPrivate, back) && back == plain,
        "second ciphertext decrypts");
    // Message too long for the key is rejected instead of silently truncated.
    check(steamlink::rsa_pkcs1v15_encrypt(Bytes(54, 'x'), kInteropModulus, kInteropExponent, 1).empty(),
        "oversized message rejected");
    // The embedded Valve key parses and encrypts to 256 bytes.
    check(std::strlen(steamlink::valve_universe1_public_key.modulus) == 512, "valve modulus is 2048-bit");
    const Bytes valve = steamlink::rsa_pkcs1v15_encrypt(plain, steamlink::valve_universe1_public_key.modulus,
        steamlink::valve_universe1_public_key.exponent, 42);
    check(valve.size() == 256, "valve key produces 256-byte ciphertext");
    check(steamlink::rsa_pkcs1v15_encrypt(Bytes(246, 'x'), steamlink::valve_universe1_public_key.modulus,
        steamlink::valve_universe1_public_key.exponent, 42).empty(), "valve key length limit");
    std::cout << "PASS: RSA modexp, PKCS#1 v1.5 OpenSSL interop vector and embedded Valve key\n";
}

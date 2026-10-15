#include "steamlink/crypto.hpp"
#include <cstdlib>
#include <iostream>

using steamlink::Bytes;
static void check(bool condition, const char* message) {
    if (!condition) { std::cerr << "FAIL: " << message << '\n'; std::exit(1); }
}
static Bytes text(const char* value) { return Bytes(value, value + std::char_traits<char>::length(value)); }
static Bytes from_hex_text(const char* value) {
    Bytes out;
    check(steamlink::from_hex(value, out), "from_hex");
    return out;
}
int main() {
    check(steamlink::hex(steamlink::sha256(text("abc"))) ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256 abc");
    check(steamlink::hex(steamlink::sha256({})) ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "sha256 empty");
    Bytes long_input(1000, 0x61);
    check(steamlink::sha256(long_input).size() == 32, "sha256 multi-block");
    check(steamlink::crc32(text("123456789")) == 0xcbf43926, "crc32 model vector");
    check(steamlink::crc32({}) == 0, "crc32 empty");
    check(steamlink::hex(steamlink::md5({})) == "d41d8cd98f00b204e9800998ecf8427e", "md5 empty");
    check(steamlink::hex(steamlink::md5(text("abc"))) == "900150983cd24fb0d6963f7d28e17f72", "md5 abc");
    // FIPS-197 C.3 AES-256 single block.
    const auto key = from_hex_text("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
    const auto plain = from_hex_text("00112233445566778899aabbccddeeff");
    Bytes cipher;
    check(steamlink::aes256_block_encrypt(plain, key, cipher), "aes block encrypt");
    check(steamlink::hex(cipher) == "8ea2b7ca516745bfeafc49904b496089", "aes256 FIPS-197");
    Bytes roundtrip;
    check(steamlink::aes256_block_decrypt(cipher, key, roundtrip) && roundtrip == plain, "aes block decrypt");
    // ECB with padding round trip and ciphertext length.
    const auto encrypted = steamlink::aes256_ecb_encrypt(text("hello"), key);
    check(encrypted.size() == 16, "pkcs7 pads to one block");
    Bytes decrypted;
    check(steamlink::aes256_ecb_decrypt(encrypted, key, decrypted) && decrypted == text("hello"), "ecb round trip");
    const auto full = steamlink::aes256_ecb_encrypt(Bytes(16, 0x42), key);
    check(full.size() == 32, "aligned input adds a full padding block");
    check(steamlink::aes256_ecb_decrypt(Bytes(15, 0), key, decrypted) == false, "reject unaligned ciphertext");
    Bytes tampered = encrypted; tampered[0] ^= 1;
    check(!steamlink::aes256_ecb_decrypt(tampered, key, decrypted), "reject corrupted padding");
    // CBC round trip (NIST SP 800-38A layout, self-consistency after padding).
    const auto iv = from_hex_text("000102030405060708090a0b0c0d0e0f");
    const auto cbc = steamlink::aes256_cbc_encrypt(text("steamlink cbc"), key, iv);
    check(cbc.size() % 16 == 0 && cbc.size() > 0, "cbc padded");
    Bytes cbc_plain;
    check(steamlink::aes256_cbc_decrypt(cbc, key, iv, cbc_plain) && cbc_plain == text("steamlink cbc"), "cbc round trip");
    Bytes wrong_iv_plain;
    auto bad_iv = iv; bad_iv[0] ^= 1;
    // A wrong IV only corrupts the first block; padding may still validate,
    // but the recovered plaintext must differ.
    const bool wrong_ok = steamlink::aes256_cbc_decrypt(cbc, key, bad_iv, wrong_iv_plain);
    check(!wrong_ok || wrong_iv_plain != text("steamlink cbc"), "cbc wrong iv corrupts output");
    // HMAC vectors (RFC 4231 test case 2: key "Jefe", data "what do ya want for nothing?").
    check(steamlink::hex(steamlink::hmac_sha256(text("Jefe"), text("what do ya want for nothing?"))) ==
        "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", "hmac-sha256 RFC 4231");
    check(steamlink::hex(steamlink::hmac_md5(text("Jefe"), text("what do ya want for nothing?"))) ==
        "750c783e6ab0b503eaa86e310a5db738", "hmac-md5 RFC 2104");
    Bytes parsed;
    check(steamlink::from_hex("00ff10", parsed) && parsed.size() == 3 && parsed[1] == 0xff, "from_hex valid");
    check(!steamlink::from_hex("0g", parsed), "from_hex rejects invalid");
    check(!steamlink::from_hex("abc", parsed), "from_hex rejects odd length");
    std::cout << "PASS: SHA-256, MD5, CRC-32, AES-256 (FIPS-197), CBC, HMAC vectors and hex helpers\n";
}

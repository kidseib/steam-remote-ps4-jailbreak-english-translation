#pragma once

namespace steamlink {
// RSA-2048 public keys embedded in the Steam Link client for the per-Steam-
// universe CKeyEscrow tickets. Extracted from SteamLink.apkm's
// libshell_x86_64.so at file offset 0x46a995 (a base64 SPKI table whose
// entries the app selects by the host's universe; universe 1 is the public
// universe used by consumer Steam clients). The exponent is the Fermat prime
// 0x11 (17), not 65537; OpenSSL and the wire behavior agree.
struct RsaKeyHex {
    const char* modulus;
    const char* exponent;
};
inline constexpr RsaKeyHex valve_universe1_public_key{
    "c7b8902ea4249b5ee124fa4688ea5bfd0247b50a622a4da99b5ce89a2baab374b86f03aba19fa65fdc86cace46a44eb5ab421a69d10378c3b86723dfc2395bea4ab39dab912761e3e343ab9824b0456e57dabadefda4d1c1c7ab285e647db1188bccf8efe58a7595ccdd31845c0cf75b8ab4b2707d218ef6d46a115d085fcc754a75c50dd8d018936cf5e9642c6645637ec3b5094811b9ceedb17d234781ce5445c2ddb38a787c958512167d7a2f3f3479ac2721aadd98119ee832f321c629c6572434a242f5aff51307ceda08232ef56460d4f191c8f4884a3e2a143617100c43cf55ad1fc7c705207d868697cc9b23deed4607632f7ea54d4989833dc920e7",
    "11"};
} // namespace steamlink

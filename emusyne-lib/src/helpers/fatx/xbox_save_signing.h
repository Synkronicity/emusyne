#pragma once
#include <array>
#include <span>
#include <vector>

#include "helpers/int.h"
#include "helpers/sha1.h"

// An Xbox game's saves are signed, not encrypted. A signature is 20 bytes of HMAC-SHA1 over some of a
// file's bytes; the game chooses which bytes and where the signature goes. The title's key is the first 16
// bytes of HMAC-SHA1, under the kernel's certificate key, of the 16-byte signature key in its XBE
// certificate (+C0h; its alternate title IDs' keys follow at +D0h). The kernel keeps it in
// XboxSignatureKey (export 325) while the title runs. A roamable signature (XCalculateSignatureBegin's
// flags 0) is HMAC-SHA1 under the title's key. One that stays on its console (flag 1, non-roamable) is
// HMAC-SHA1 under the console's HDD key (XboxHDKey, export 323, from the EEPROM) of that roamable
// signature. The XDK's code does this inside each game.
namespace xbox_saves {

using key16 = std::array<u8, 16>;
using signature = sha1::digest;

[[nodiscard]] key16 title_key(std::span<const u8, 16> certificate_signature_key);
// The key a console signs with: its HDD key, or, when that is all zero, the EEPROM's bytes at 36h-45h
// (the serial number's last ten digits and the MAC address), which XAPI reads in its place.
[[nodiscard]] key16 console_key(const key16 &hdd_key, std::span<const u8, 256> eeprom);
[[nodiscard]] signature console_signature(const key16 &hdd_key, const signature &roamable);

enum signature_kind : u8 {
    SK_roamable,
    SK_console,
};

struct file_signature {
    signature_kind kind{};
    u32 at{};
    u32 from{};
    u32 bytes{};
    bool operator==(const file_signature &) const = default;
};

[[nodiscard]] bool fits(const file_signature &s, u64 file_bytes);

// Games put a signature in the last 20 bytes over all before them, in the first 20 over the rest, after
// the bytes it covers, or in a header over the bytes from a few fields past it to the end.
[[nodiscard]] std::vector<file_signature> find_signatures(std::span<const u8> file, const key16 &title_key,
                                                          const key16 *hdd_key);

// Some games check a file with a plain SHA-1, which every console computes alike, instead of a signature.
// Whiplash's signatures.dat holds the SHA-1 of its other bytes in its first 20, then each game file's SHA-1.
[[nodiscard]] bool hashes_itself(std::span<const u8> file);

[[nodiscard]] bool sign_again(std::vector<u8> &file, std::span<const file_signature> signatures,
                              const key16 &title_key, const key16 &hdd_key);

} // namespace xbox_saves

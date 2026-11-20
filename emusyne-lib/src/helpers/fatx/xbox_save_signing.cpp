#include <algorithm>
#include <optional>

#include "xbox_save_signing.h"

namespace xbox_saves {

namespace {

// The kernel's certificate key, the same in every retail kernel (gothi.co.uk, "Xbox save resigning: a
// technical overview", 2010).
constexpr u8 certificate_key[16]{0x5c, 0x07, 0x33, 0xae, 0x04, 0x01, 0xf7, 0xe8,
                                 0xba, 0x79, 0x93, 0xfd, 0xcd, 0x2f, 0x1f, 0xe0};
constexpr u32 signature_bytes = 20;
constexpr u64 most_searched = static_cast<u64>(64) << 20;
constexpr u32 header_window = 4096;
constexpr u32 header_fields = 96;
constexpr u64 large_file = static_cast<u64>(8) << 20;

bool overlaps(u64 a, u64 a_bytes, u64 b, u64 b_bytes) { return a < b + b_bytes && b < a + a_bytes; }

struct plain_hash {
    [[nodiscard]] sha1::context start() const { return {}; }
    [[nodiscard]] signature finish(const sha1::context &running) const { return running.finish(); }
    [[nodiscard]] signature sign(std::span<const u8> bytes) const { return sha1::hash(bytes); }
};

template<typename HASH, typename CHECK>
void each_layout(std::span<const u8> file, const HASH &hash, CHECK &&check) {
    const u64 n = file.size();
    std::vector<u32> ends;
    for (u64 b = 4; b + signature_bytes <= n && b <= header_window; b += 4) ends.push_back(static_cast<u32>(b));
    const u64 tail = n - signature_bytes > header_window ? (n - signature_bytes - header_window + 3) & ~static_cast<u64>(3) : 4;
    for (u64 b = tail; b + signature_bytes <= n; b += 4) ends.push_back(static_cast<u32>(b));
    ends.push_back(static_cast<u32>(n - signature_bytes));
    std::sort(ends.begin(), ends.end());
    ends.erase(std::unique(ends.begin(), ends.end()), ends.end());
    sha1::context running = hash.start();
    u64 fed = 0;
    for (const u32 b : ends) {
        running.update(file.subspan(fed, b - fed));
        fed = b;
        if (check(0, b, hash.finish(running), b)) return;
    }
    const u64 last_field = n > large_file ? signature_bytes + 8 : header_fields;
    for (u64 a = signature_bytes; a <= last_field && a + 4 <= n; a += 4) {
        const signature value = hash.sign(file.subspan(a));
        for (u64 at = 0; at + signature_bytes <= a; at += 4)
            if (check(static_cast<u32>(a), static_cast<u32>(n - a), value, static_cast<u32>(at))) return;
    }
}

} // namespace

key16 title_key(std::span<const u8, 16> certificate_signature_key) {
    const sha1::digest d = sha1::hmac(certificate_key, certificate_signature_key);
    key16 out{};
    std::copy_n(d.begin(), out.size(), out.begin());
    return out;
}

key16 console_key(const key16 &hdd_key, std::span<const u8, 256> eeprom) {
    if (std::any_of(hdd_key.begin(), hdd_key.end(), [](u8 b) { return b != 0; })) return hdd_key;
    key16 out{};
    std::copy_n(eeprom.begin() + 0x36, out.size(), out.begin());
    return out;
}

signature console_signature(const key16 &hdd_key, const signature &roamable) { return sha1::hmac(hdd_key, roamable); }

bool fits(const file_signature &s, u64 file_bytes) {
    return s.bytes && static_cast<u64>(s.at) + signature_bytes <= file_bytes &&
           static_cast<u64>(s.from) + s.bytes <= file_bytes &&
           !overlaps(s.at, signature_bytes, s.from, s.bytes);
}

std::vector<file_signature> find_signatures(std::span<const u8> file, const key16 &title_key, const key16 *hdd_key) {
    std::vector<file_signature> out;
    if (file.size() < signature_bytes + 4 || file.size() > most_searched) return out;
    const sha1::hmac_key title(title_key);
    std::optional<sha1::hmac_key> console;
    if (hdd_key) console.emplace(*hdd_key);
    signature last{};
    std::optional<signature> console_sig;
    each_layout(file, title, [&](u32 from, u32 bytes, const signature &roamable, u32 at) {
        if (roamable != last) {
            last = roamable;
            console_sig.reset();
        }
        const u8 *there = file.data() + at;
        signature_kind kind = SK_roamable;
        if (std::equal(roamable.begin(), roamable.end(), there))
            kind = SK_roamable;
        else if (console) {
            if (!console_sig) console_sig = console->sign(roamable);
            if (!std::equal(console_sig->begin(), console_sig->end(), there)) return false;
            kind = SK_console;
        } else
            return false;
        if (std::none_of(out.begin(), out.end(), [&](const file_signature &s) { return s.at == at; }))
            out.push_back({kind, at, from, bytes});
        return false;
    });
    std::sort(out.begin(), out.end(), [](const file_signature &x, const file_signature &y) { return x.at < y.at; });
    return out;
}

bool hashes_itself(std::span<const u8> file) {
    if (file.size() < signature_bytes + 4 || file.size() > most_searched) return false;
    bool found = false;
    each_layout(file, plain_hash{}, [&](u32, u32, const signature &value, u32 at) {
        found = std::equal(value.begin(), value.end(), file.data() + at);
        return found;
    });
    return found;
}

bool sign_again(std::vector<u8> &file, std::span<const file_signature> signatures, const key16 &title_key,
                const key16 &hdd_key) {
    for (const file_signature &s : signatures)
        if (!fits(s, file.size())) return false;
    const sha1::hmac_key title(title_key), console(hdd_key);
    std::vector<u8> out = file;
    std::vector<bool> written(signatures.size());
    for (size_t round = 0; round < signatures.size(); ++round) {
        size_t next = signatures.size();
        for (size_t i = 0; i < signatures.size() && next == signatures.size(); ++i) {
            if (written[i]) continue;
            const file_signature &s = signatures[i];
            bool ready = true;
            for (size_t j = 0; j < signatures.size() && ready; ++j)
                ready = j == i || written[j] || !overlaps(signatures[j].at, signature_bytes, s.from, s.bytes);
            if (ready) next = i;
        }
        if (next == signatures.size()) return false;
        const file_signature &s = signatures[next];
        signature value = title.sign({out.data() + s.from, s.bytes});
        if (s.kind == SK_console) value = console.sign(value);
        std::copy(value.begin(), value.end(), out.begin() + s.at);
        written[next] = true;
    }
    file = std::move(out);
    return true;
}

} // namespace xbox_saves

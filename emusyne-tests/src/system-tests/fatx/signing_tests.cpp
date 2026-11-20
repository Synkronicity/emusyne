#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>

#include "helpers/fatx/xbox_save_signing.h"
#include "helpers/fatx/xbox_saves.h"
#include "helpers/qcow2/qcow2_image.h"
#include "helpers/sha1.h"
#include "qcow2_host.h"
#include "xbox_save_files.h"

#include "support.h"

namespace fatx_test {

namespace {

std::vector<u8> bytes_of(std::string_view text) { return {text.begin(), text.end()}; }

std::vector<u8> hex(std::string_view text) {
    std::vector<u8> out;
    for (size_t n = 0; n + 1 < text.size(); n += 2) {
        const auto digit = [](char c) { return static_cast<u8>(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10); };
        out.push_back(static_cast<u8>(digit(text[n]) << 4 | digit(text[n + 1])));
    }
    return out;
}

xbox_saves::key16 key_of(std::string_view text) {
    xbox_saves::key16 key{};
    const std::vector<u8> b = hex(text);
    std::copy_n(b.begin(), key.size(), key.begin());
    return key;
}

std::string hex_of(std::span<const u8> b) {
    std::string out;
    for (const u8 c : b) {
        const char digits[] = "0123456789abcdef";
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

std::vector<u8> noise(u64 size, u64 seed) {
    rng r(seed);
    std::vector<u8> out(size);
    for (u8 &b : out) b = static_cast<u8>(r.next());
    return out;
}

std::vector<u8> utf16(const std::string &text) {
    std::vector<u8> out{0xFF, 0xFE};
    for (const char c : text) {
        out.push_back(static_cast<u8>(c));
        out.push_back(0);
    }
    return out;
}

bool same_layouts(std::vector<xbox_saves::file_signature> a, std::vector<xbox_saves::file_signature> b) {
    const auto by_at = [](const xbox_saves::file_signature &x, const xbox_saves::file_signature &y) { return x.at < y.at; };
    std::sort(a.begin(), a.end(), by_at);
    std::sort(b.begin(), b.end(), by_at);
    return a == b;
}

std::string layouts_text(const std::vector<xbox_saves::file_signature> &sigs) {
    std::string out;
    for (const xbox_saves::file_signature &s : sigs)
        out += std::string(s.kind == xbox_saves::SK_console ? " console" : " roamable") + "@" + std::to_string(s.at) +
               "[" + std::to_string(s.from) + "+" + std::to_string(s.bytes) + ")";
    return out.empty() ? " none" : out;
}

// The certificates' signature keys of four titles (their discs' default.xbe, +C0h) and the keys the
// kernel makes of them, as their saves on the fixture disk verify.
struct TITLE_VECTOR {
    const char *id;
    const char *certificate_key;
    const char *title_key;
};
constexpr TITLE_VECTOR blinx{"4d530013", "46fcd474e613f07e93aaf5252a7468a1", "bf9b81a6ea7de638e350af41837b18e7"};
constexpr TITLE_VECTOR conker{"4d530051", "9558795db13ec595fe7829dff7789fb6", "6d146075577a583f7a1d177a8c689d42"};
constexpr TITLE_VECTOR raw2{"5451000d", "274c256be23dcd7d42796cefc09c7e7e", "0ab0894c74b626f5d44a7212ba794c1f"};
constexpr TITLE_VECTOR whiplash{"45530011", "078b908201eb6a2f7d2481ad7b440c32", "ba2e2a515b29dd4873b736d2d027811f"};

void hashes() {
    const auto digest_is = [](const sha1::digest &d, const char *want, const char *label) {
        check(hex_of(d) == want, std::string("sha1: ") + label + ": " + hex_of(d));
    };
    digest_is(sha1::hash({}), "da39a3ee5e6b4b0d3255bfef95601890afd80709", "empty");
    digest_is(sha1::hash(bytes_of("abc")), "a9993e364706816aba3e25717850c26c9cd0d89d", "abc");
    digest_is(sha1::hash(bytes_of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
              "84983e441c3bd26ebaae4aa1f95129e5e54670f1", "two blocks");
    const std::vector<u8> million(1000000, 'a');
    digest_is(sha1::hash(million), "34aa973cd4c4daa4f61eeb2bdbad27316534016f", "a million a's");
    // The same bytes fed in uneven pieces.
    sha1::context pieces;
    for (size_t at = 0, step = 1; at < million.size(); at += step, step = step * 3 % 997 + 1)
        pieces.update(std::span<const u8>(million).subspan(at, std::min(step, million.size() - at)));
    digest_is(pieces.finish(), "34aa973cd4c4daa4f61eeb2bdbad27316534016f", "a million a's in pieces");
    // RFC 2202's cases 1, 2 and 6 (a key longer than a block).
    digest_is(sha1::hmac(std::vector<u8>(20, 0x0b), bytes_of("Hi There")), "b617318655057264e28bc0b6fb378c8ef146be00",
              "hmac 1");
    digest_is(sha1::hmac(bytes_of("Jefe"), bytes_of("what do ya want for nothing?")),
              "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79", "hmac 2");
    digest_is(sha1::hmac(std::vector<u8>(80, 0xaa), bytes_of("Test Using Larger Than Block-Size Key - Hash Key First")),
              "aa4ae5e15272d00e95705637ce8a3b55ed402112", "hmac 6");
}

// Black (45410083): the kernel's XboxSignatureKey while it ran is the title key here; its Profile save, made on a
// console with HDD key 1749...ca, holds at 6124 the console signature of the roamable one over its first 6124 bytes.
constexpr TITLE_VECTOR black{"45410083", "87d30d70e361dd1c517b588e0118c3e0", "1ea93131b62b13b8f86f433b46d348e9"};

void derivations() {
    {
        const xbox_saves::key16 hdd = key_of("1749724d74772b0cca6121f575a0d4ca");
        const std::vector<u8> roamable = hex("1eac3d66e95403cc4079943736d96f27cff54421");
        xbox_saves::signature r{};
        std::copy(roamable.begin(), roamable.end(), r.begin());
        check(hex_of(xbox_saves::console_signature(hdd, r)) == "d8fb61d64d265264b3a4d96ff7a283c1aae07603",
              "Black's Profile: the console signature of its roamable one");
    }
    for (const TITLE_VECTOR *t : {&blinx, &conker, &raw2, &whiplash, &black}) {
        const std::vector<u8> certificate = hex(t->certificate_key);
        const xbox_saves::key16 key = xbox_saves::title_key(std::span<const u8, 16>(certificate.data(), 16));
        check(hex_of(key) == t->title_key, std::string("the title key of ") + t->id + ": " + hex_of(key));
    }
    // A console with no HDD key signs with its serial number's last ten digits and its MAC address.
    std::array<u8, 256> eeprom{};
    for (u32 n = 0; n < 256; ++n) eeprom[n] = static_cast<u8>(n);
    const xbox_saves::key16 zero{};
    const xbox_saves::key16 hdd_of_eeprom = key_of("0102030405060708090a0b0c0d0e0f10");
    check(xbox_saves::console_key(hdd_of_eeprom, eeprom) == hdd_of_eeprom, "a console's key: its HDD key");
    check(hex_of(xbox_saves::console_key(zero, eeprom)) == "363738393a3b3c3d3e3f404142434445",
          "a console's key without an HDD key: EEPROM 36h-45h");
    // A console signature is the HMAC, under the HDD key, of the roamable one.
    const xbox_saves::key16 hdd = key_of("00112233445566778899aabbccddeeff");
    const xbox_saves::signature roamable = sha1::hmac(key_of(blinx.title_key), bytes_of("save"));
    check(xbox_saves::console_signature(hdd, roamable) == sha1::hmac(hdd, roamable), "a console signature");
}

// A file of `size` noise bytes with signatures where `layouts` say, each written by sign_again.
std::vector<u8> signed_file(u64 size, u64 seed, const std::vector<xbox_saves::file_signature> &layouts,
                            const xbox_saves::key16 &title, const xbox_saves::key16 &hdd) {
    std::vector<u8> file = noise(size, seed);
    check(xbox_saves::sign_again(file, layouts, title, hdd), "sign a file of " + std::to_string(size) + layouts_text(layouts));
    return file;
}

void layouts() {
    const xbox_saves::key16 title = key_of(conker.title_key);
    const xbox_saves::key16 console_a = key_of("1749724d74772b0cca6121f575a0d4ca");
    const xbox_saves::key16 console_b = key_of("c0ffee00c0ffee00c0ffee00c0ffee00");
    using xbox_saves::SK_console;
    using xbox_saves::SK_roamable;
    const u32 n = 6144;
    // The layouts games use: the last 20 bytes over the rest (Blinx, Conker, Brothers in Arms, Black), the first
    // 20 over the rest, a header's signature over the bytes before it (Conker) and over the bytes from a few fields
    // past it (Raw 2); one inside the bytes another covers.
    const std::vector<std::vector<xbox_saves::file_signature>> cases{
        {{SK_roamable, n - 20, 0, n - 20}},
        {{SK_console, n - 20, 0, n - 20}},
        {{SK_roamable, 0, 20, n - 20}},
        {{SK_console, 0, 20, n - 20}},
        {{SK_roamable, 12, 0, 12}, {SK_roamable, n - 20, 0, n - 20}},
        {{SK_console, 12, 0, 12}, {SK_roamable, n - 20, 0, n - 20}},
        {{SK_roamable, 4, 28, n - 28}},
        {{SK_console, 4, 28, n - 28}},
        {{SK_console, 40, 0, 40}, {SK_console, 64, 84, n - 84}},
    };
    u64 seed = 1;
    for (const auto &want : cases) {
        const std::string label = "layout" + layouts_text(want);
        std::vector<u8> file = signed_file(n, seed++, want, title, console_a);
        const auto found = xbox_saves::find_signatures(file, title, &console_a);
        check(same_layouts(found, want), label + ": found" + layouts_text(found));
        // Without the console's key, or with another's, only the roamable ones.
        std::vector<xbox_saves::file_signature> roamable;
        for (const auto &s : want)
            if (s.kind == SK_roamable) roamable.push_back(s);
        const auto blind = xbox_saves::find_signatures(file, title, nullptr);
        const auto other = xbox_saves::find_signatures(file, title, &console_b);
        // A roamable signature over a console one is still found; one over the bytes the console's covers too.
        check(same_layouts(blind, roamable) && same_layouts(other, roamable),
              label + ": without its console" + layouts_text(blind) + " /" + layouts_text(other));
        check(xbox_saves::find_signatures(file, key_of(raw2.title_key), &console_a).empty(), label + ": another title");
        // Signed again for another console: found there, the rest of the file unchanged.
        std::vector<u8> again = file;
        check(xbox_saves::sign_again(again, want, title, console_b), label + ": sign again");
        check(same_layouts(xbox_saves::find_signatures(again, title, &console_b), want), label + ": for the new console");
        bool console = false;
        for (const auto &s : want) console |= s.kind == SK_console;
        check(console == (again != file), label + ": changed only when signed for the console");
        u64 changed = 0;
        for (size_t at = 0; at < file.size(); ++at) changed += file[at] != again[at];
        check(changed <= 20 * want.size(), label + ": only signatures change");
    }
    // Large files: a header's signature over the bytes just past it, and the last 20 bytes over the rest.
    for (const auto &want : std::vector<std::vector<xbox_saves::file_signature>>{
             {{SK_console, 4, 28, (9u << 20) - 28}}, {{SK_console, (9u << 20) - 20, 0, (9u << 20) - 20}}}) {
        const std::vector<u8> file = signed_file(9u << 20, 99, want, title, console_a);
        check(same_layouts(xbox_saves::find_signatures(file, title, &console_a), want), "a 9 MB file:" + layouts_text(want));
    }
    // Files of every short size, noise and zeros: nothing found, nothing breaks.
    for (u32 size = 0; size < 80; ++size) {
        check(xbox_saves::find_signatures(noise(size, size + 100), title, &console_a).empty(),
              "noise of " + std::to_string(size) + " bytes");
        check(xbox_saves::find_signatures(std::vector<u8>(size), title, &console_a).empty(),
              "zeros of " + std::to_string(size) + " bytes");
    }
    // A layout that does not fit, or two signatures each over the other: refused, the file untouched.
    std::vector<u8> small = noise(100, 7);
    const std::vector<u8> before = small;
    const std::vector<std::vector<xbox_saves::file_signature>> bad{
        {{SK_console, 90, 0, 90}},
        {{SK_console, 0, 20, 100}},
        {{SK_console, 10, 0, 40}},
        {{SK_console, 0, 0, 0}},
        {{SK_console, 0xFFFFFFF0u, 0, 20}},
        {{SK_console, 20, 0xFFFFFFF0u, 40}},
        {{SK_console, 0, 20, 40}, {SK_console, 40, 0, 20}},
    };
    for (const auto &layout : bad) {
        check(!xbox_saves::sign_again(small, layout, title, console_a) && small == before, "refused:" + layouts_text(layout));
        for (const auto &s : layout) check(!xbox_saves::fits(s, small.size()) || layout.size() > 1, "does not fit");
    }
}

// The kernel's saves on the fixture disk: each title's key verifies them, in the layout found.
void fixture_saves(const std::string &fixture) {
    std::error_code exists_error;
    if (fixture.empty() || !std::filesystem::exists(fixture, exists_error)) {
        std::printf("fatx signing: no fixture disk: its saves are skipped\n");
        return;
    }
    std::string error;
    std::unique_ptr<qcow2::file_io> file = qcow2_host::open_file(fixture, false, error, true);
    qcow2::image image;
    if (!check(file && image.open(std::move(file), fixture, qcow2_host::options(), error), "open the fixture: " + error))
        return;
    fatx::qcow2_io io(image);
    fatx::volume e;
    if (!check(e.open_partition(io, 'E'), "open E:")) return;
    using xbox_saves::SK_roamable;
    struct SAVE_FILE {
        const TITLE_VECTOR *title;
        const char *path;
        std::vector<xbox_saves::file_signature> want;
    };
    const std::vector<SAVE_FILE> files{
        {&blinx, "UDATA/4d530013/00780F5619D6/gamedata.dat", {{SK_roamable, 5980, 0, 5980}}},
        {&conker, "UDATA/4d530051/1A3C18578013/conker.bin", {{SK_roamable, 12, 0, 12}, {SK_roamable, 5612, 0, 5612}}},
        {&raw2, "UDATA/5451000d/02871B605091/raw2user.xsv", {{SK_roamable, 4, 28, 347480}}},
        // Whiplash keeps SHA-1 hashes of its files (signatures.dat), signed by no key.
        {&whiplash, "UDATA/45530011/42A12B6CE2D5/game00.dat", {}},
        {&whiplash, "UDATA/45530011/42A12B6CE2D5/signatures.dat", {}},
    };
    const xbox_saves::key16 some_console = key_of("1749724d74772b0cca6121f575a0d4ca");
    for (const SAVE_FILE &f : files) {
        std::vector<u8> bytes;
        if (!check(e.read(f.path, bytes), std::string("read ") + f.path)) continue;
        const auto found = xbox_saves::find_signatures(bytes, key_of(f.title->title_key), &some_console);
        check(same_layouts(found, f.want), std::string(f.path) + ":" + layouts_text(found));
        std::vector<u8> again = bytes;
        check(xbox_saves::sign_again(again, f.want, key_of(f.title->title_key), some_console) && again == bytes,
              std::string(f.path) + ": roamable signatures written again are the same");
    }
}

// A game's saves as the kernel lays them out, one file signed for its console, one roamable, one neither.
constexpr const char *game_id = "4e4e0001";
constexpr const char *game_save = "UDATA/4e4e0001/0A0B0C0D0E0F";

void populate_game(fatx::volume &v, const xbox_saves::key16 &title, const xbox_saves::key16 &hdd) {
    const fatx::times t{fatx::encode_time({2026, 11, 19, 10, 0, 0}), fatx::encode_time({2026, 11, 19, 10, 0, 2}),
                        fatx::encode_time({2026, 11, 19, 10, 0, 4})};
    check(v.make_directories(game_save, t) &&
              v.write_file("UDATA/4e4e0001/TitleMeta.xbx", utf16("TitleName=Test Game\r\n"), t) &&
              v.write_file(std::string(game_save) + "/SaveMeta.xbx", utf16("Name=Slot 1\r\n"), t),
          "populate the game");
    using xbox_saves::SK_console;
    using xbox_saves::SK_roamable;
    check(v.write_file(std::string(game_save) + "/game.sav", signed_file(6144, 21, {{SK_console, 6124, 0, 6124}}, title, hdd), t) &&
              v.write_file(std::string(game_save) + "/options.dat", signed_file(92, 22, {{SK_roamable, 0, 20, 72}}, title, hdd), t) &&
              v.write_file(std::string(game_save) + "/plain.bin", noise(300, 23), t),
          "populate the game's files");
}

xbox_save_files::signing keys_with(const xbox_saves::key16 &title, const xbox_saves::key16 *hdd) {
    xbox_save_files::signing keys;
    keys.console = hdd != nullptr;
    if (hdd) keys.hdd_key = *hdd;
    keys.title_key = [title](const std::string &id, xbox_saves::key16 &key, std::string &disc) {
        if (id != game_id) return false;
        key = title;
        disc = "/discs/Test Game.iso";
        return true;
    };
    return keys;
}

// The game's console-signed file on a volume, verified for a console: its layout found under that one's key.
bool signed_for(fatx::volume &v, const std::string &save, const xbox_saves::key16 &title, const xbox_saves::key16 &hdd) {
    std::vector<u8> bytes;
    if (!v.read(save + "/game.sav", bytes)) return false;
    const auto found = xbox_saves::find_signatures(bytes, title, &hdd);
    return found.size() == 1 && found[0].kind == xbox_saves::SK_console && found[0].at == 6124;
}

std::vector<u8> file_on(fatx::volume &v, const std::string &path) {
    std::vector<u8> bytes;
    static_cast<void>(v.read(path, bytes));
    return bytes;
}

std::string fresh_folder(const std::string &work, const std::string &name) {
    const std::string dir = work + "/" + name;
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
    std::filesystem::create_directories(dir, ignored);
    return dir;
}

void import_and_restore(const std::string &work) {
    const xbox_saves::key16 title = key_of("0f1e2d3c4b5a69788796a5b4c3d2e1f0");
    const xbox_saves::key16 hdd_a = key_of("1749724d74772b0cca6121f575a0d4ca");
    const xbox_saves::key16 hdd_b = key_of("c0ffee00c0ffee00c0ffee00c0ffee00");
    const std::string console_a = "182785028528 d95c5cf2", console_b = "182785028528 0badf00d";
    memory_volume source(u64(4) << 20, 512, 32);
    populate_game(source.v, title, hdd_a);
    check(signed_for(source.v, game_save, title, hdd_a), "the source's save is signed for its console");
    const xbox_save_files::signing keys_a = keys_with(title, &hdd_a), keys_b = keys_with(title, &hdd_b);
    const std::string folder = fresh_folder(work, "signing");
    std::string error;

    // Exported with the source's keys: the manifest records each signature, never a key.
    const std::string zip = folder + "/game.zip";
    xbox_saves::save_set exported;
    check(xbox_save_files::export_zip(source.v, {game_id, {}, true, false}, zip, "/disks/a.qcow2", console_a, 1795000000,
                                      &keys_a, exported, error),
          "export: " + error);
    check(exported.signatures_title && exported.signatures_console && exported.signatures.size() == 2 &&
              xbox_saves::console_signed(exported),
          "export: two signatures recorded, one for the console");
    const std::string text = exported.text();
    check(text.find("signatures title-console\n") != std::string::npos &&
              text.find("s console 6124 0 6124 " + std::string(game_save) + "/game.sav\n") != std::string::npos &&
              text.find("s roamable 0 20 72 " + std::string(game_save) + "/options.dat\n") != std::string::npos,
          "the manifest's signature lines:\n" + text);
    check(text.find(hex_of(hdd_a)) == std::string::npos && text.find(hex_of(title)) == std::string::npos,
          "no key in the manifest");
    check(xbox_saves::unsigned_files(exported) == std::vector<std::string>{std::string(game_save) + "/plain.bin"},
          "the file with no signature");

    xbox_save_files::import_package package;
    check(xbox_save_files::open_import(zip, 1795000000, package, error) && package.sets.size() == 1 &&
              package.sets[0].signatures.size() == 2 && package.sets[0].signatures_console,
          "the zip's manifest keeps the signatures: " + error);
    if (package.sets.size() != 1) return;
    const xbox_saves::save_set &set = package.sets[0];
    const auto import_into = [&](fatx::volume &v, const std::string &console, const xbox_save_files::signing *keys,
                                 xbox_saves::existing_saves mode, xbox_save_files::resign_outcome &outcome) {
        xbox_saves::apply_result result;
        const bool ok = xbox_save_files::import_set(v, package, set, mode, 1795000000, console, keys, result, outcome, error);
        return ok && result.check.clean();
    };
    xbox_save_files::resign_outcome outcome;

    // Another console: the console-signed file signed again for it, the rest as it was.
    memory_volume other(u64(4) << 20, 512, 32);
    check(import_into(other.v, console_b, &keys_b, xbox_saves::ES_refuse, outcome) &&
              outcome.state == xbox_save_files::RS_resigned && outcome.files == 1 && outcome.disc == "/discs/Test Game.iso",
          "import on another console re-signs: " + error);
    check(signed_for(other.v, game_save, title, hdd_b) && !signed_for(other.v, game_save, title, hdd_a),
          "the save is signed for the new console");
    check(file_on(other.v, std::string(game_save) + "/options.dat") == file_on(source.v, std::string(game_save) + "/options.dat") &&
              file_on(other.v, std::string(game_save) + "/plain.bin") == file_on(source.v, std::string(game_save) + "/plain.bin"),
          "the roamable and unsigned files as they were");
    check(outcome.unmatched == std::vector<std::string>{std::string(game_save) + "/plain.bin"} && outcome.console_looked,
          "the file without a signature is named");
    const std::string said = xbox_save_files::resign_text(outcome);
    check(said.find("Re-signed for this console (1 file)") == 0 && said.find("plain.bin") != std::string::npos,
          "what the user is told: " + said);
    // Kept beside the one there: the new save is signed for this console too.
    check(import_into(other.v, console_b, &keys_b, xbox_saves::ES_keep_both, outcome) &&
              outcome.state == xbox_save_files::RS_resigned,
          "keep both: " + error);
    std::vector<fatx::entry> saves;
    check(other.v.list("UDATA/4e4e0001", saves), "list the saves");
    u32 signed_saves = 0;
    for (const fatx::entry &s : saves)
        if (s.directory()) signed_saves += signed_for(other.v, "UDATA/4e4e0001/" + s.name, title, hdd_b);
    check(signed_saves == 2, "both saves signed for the console: " + std::to_string(signed_saves));

    // The same console: as it was.
    memory_volume same(u64(4) << 20, 512, 32);
    check(import_into(same.v, console_a, &keys_a, xbox_saves::ES_refuse, outcome) &&
              outcome.state == xbox_save_files::RS_same_console && xbox_save_files::resign_text(outcome).empty() &&
              signed_for(same.v, game_save, title, hdd_a),
          "the same console: nothing done");
    // No disc of the game; a disk with no console yet: as it was, and said why.
    memory_volume no_disc(u64(4) << 20, 512, 32);
    xbox_save_files::signing blind = keys_b;
    blind.title_key = nullptr;
    check(import_into(no_disc.v, console_b, &blind, xbox_saves::ES_refuse, outcome) &&
              outcome.state == xbox_save_files::RS_no_disc && signed_for(no_disc.v, game_save, title, hdd_a) &&
              xbox_save_files::resign_text(outcome).find("no disc of Test Game") != std::string::npos,
          "no disc: " + xbox_save_files::resign_text(outcome));
    memory_volume no_console(u64(4) << 20, 512, 32);
    const xbox_save_files::signing unknown = keys_with(title, nullptr);
    check(import_into(no_console.v, "", &unknown, xbox_saves::ES_refuse, outcome) &&
              outcome.state == xbox_save_files::RS_console_unknown && signed_for(no_console.v, game_save, title, hdd_a),
          "a disk with no console yet");

    // Exported without the game's disc: no layout recorded, so nothing re-signed on import.
    const std::string bare_zip = folder + "/bare.zip";
    xbox_saves::save_set bare;
    const xbox_save_files::signing no_title = keys_with(key_of("00000000000000000000000000000000"), &hdd_a);
    xbox_save_files::signing a_blind = no_title;
    a_blind.title_key = nullptr;
    check(xbox_save_files::export_zip(source.v, {game_id, {}, true, false}, bare_zip, "", console_a, 1795000000, &a_blind,
                                      bare, error) &&
              !bare.signatures_title && bare.signatures.empty() && bare.text().find("signatures") == std::string::npos,
          "an export without the disc records none: " + error);
    xbox_save_files::import_package bare_package;
    check(xbox_save_files::open_import(bare_zip, 1795000000, bare_package, error) && bare_package.sets.size() == 1,
          "open it");
    if (bare_package.sets.size() == 1) {
        memory_volume target(u64(4) << 20, 512, 32);
        xbox_saves::apply_result result;
        check(xbox_save_files::import_set(target.v, bare_package, bare_package.sets[0], xbox_saves::ES_refuse,
                                          1795000000, console_b, &keys_b, result, outcome, error) &&
                  outcome.state == xbox_save_files::RS_no_layout && signed_for(target.v, game_save, title, hdd_a) &&
                  !xbox_save_files::resign_text(outcome).empty(),
              "no layout recorded: imported as it was, and said");
    }
    // Exported from a disk whose console is not known: roamable ones recorded, the rest named.
    const std::string half_zip = folder + "/half.zip";
    xbox_saves::save_set half;
    check(xbox_save_files::export_zip(source.v, {game_id, {}, true, false}, half_zip, "", "", 1795000000, &unknown, half,
                                      error) &&
              half.signatures_title && !half.signatures_console && half.signatures.size() == 1,
          "an export with the title's key alone finds the roamable signature");
    check(xbox_saves::unsigned_files(half).size() == 2, "and names the other two files");

    // The archive: backed up with the keys, restored on another console, signed for it.
    const std::string archive = folder + "/archive";
    xbox_save_files::backup_result backed;
    check(xbox_save_files::archive_backup(source.v, archive, "/disks/a.qcow2", console_a, 1795000000, "manual", nullptr,
                                          backed, error) &&
              backed.written == 1,
          "back up without keys: " + error);
    std::vector<xbox_save_files::archived_version> versions;
    check(xbox_save_files::archive_list(archive, versions, error) && versions.size() == 1 &&
              !versions[0].set.signatures_title,
          "the version has no signatures recorded");
    check(xbox_save_files::archive_backup(source.v, archive, "/disks/a.qcow2", console_a, 1795000100, "manual", &keys_a,
                                          backed, error) &&
              backed.written == 0,
          "backed up again with the keys: no new version");
    check(xbox_save_files::archive_list(archive, versions, error) && versions.size() == 1 &&
              versions[0].set.signatures_console && versions[0].set.signatures.size() == 2 &&
              versions[0].set.captured == 1795000000,
          "the version now records its signatures, its capture time kept");
    if (versions.size() == 1) {
        memory_volume restored(u64(4) << 20, 512, 32);
        xbox_saves::apply_result result;
        check(xbox_save_files::archive_restore(restored.v, archive, versions[0].manifest, xbox_saves::ES_refuse,
                                               1795000000, console_b, &keys_b, result, outcome, error) &&
                  outcome.state == xbox_save_files::RS_resigned && signed_for(restored.v, game_save, title, hdd_b),
              "restore on another console re-signs: " + error);
        std::vector<u8> blob;
        std::string hash;
        for (const xbox_saves::set_entry &entry : versions[0].set.entries)
            if (entry.path.ends_with("game.sav")) hash = entry.sha256;
        std::ifstream in(archive + "/blobs/" + hash.substr(0, 2) + "/" + hash, std::ios::binary);
        blob.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        check(blob == file_on(source.v, std::string(game_save) + "/game.sav"), "the archive keeps the file as it was");
    }

    // A manifest's signature lines that make no sense are dropped, not trusted.
    xbox_saves::save_set parsed;
    const std::string manifest =
        "emusyne-xbox-save 1\ntitle 4e4e0001\nsignatures title-console\n"
        "f 00 00000000 00000000 00000000 60 - UDATA/4e4e0001/0A0B0C0D0E0F/a.bin\n"
        "s console 40 0 40 UDATA/4e4e0001/0A0B0C0D0E0F/a.bin\n"
        "s console 41 0 40 UDATA/4e4e0001/0A0B0C0D0E0F/a.bin\n"
        "s console 0 10 40 UDATA/4e4e0001/0A0B0C0D0E0F/a.bin\n"
        "s console x 0 40 UDATA/4e4e0001/0A0B0C0D0E0F/a.bin\n"
        "s sideways 40 0 40 UDATA/4e4e0001/0A0B0C0D0E0F/a.bin\n"
        "s console 40 0 40 UDATA/4e4e0001/0A0B0C0D0E0F/missing.bin\n"
        "s console 99999999999 0 40 UDATA/4e4e0001/0A0B0C0D0E0F/a.bin\n"
        "s console 40 0 40\n"
        "s\n";
    check(xbox_saves::save_set::parse(manifest, parsed, error) && parsed.signatures.size() == 1 &&
              parsed.signatures[0].where == xbox_saves::file_signature{xbox_saves::SK_console, 40, 0, 40},
          "a manifest's bad signature lines: " + std::to_string(parsed.signatures.size()) + " kept");
}

// A list of SHA-1s like Whiplash's signatures.dat: the SHA-1 of its other bytes first, then its files'.
std::vector<u8> sha1_list(const std::vector<std::vector<u8>> &files) {
    std::vector<u8> list(512);
    for (size_t n = 0; n < files.size(); ++n) {
        const sha1::digest d = sha1::hash(files[n]);
        std::copy(d.begin(), d.end(), list.begin() + 20 * static_cast<i64>(n + 1));
    }
    const sha1::digest self = sha1::hash(std::span<const u8>(list).subspan(20));
    std::copy(self.begin(), self.end(), list.begin());
    return list;
}

// Files a plain SHA-1 checks move to any console as they are, so an import does not name them.
void unkeyed_hashes(const std::string &work, const std::string &fixture) {
    const std::vector<u8> scores = noise(4000, 31), level = noise(53760, 32), loose = noise(300, 33);
    const std::vector<u8> list = sha1_list({scores, level});
    std::vector<u8> broken = list;
    broken[300] ^= 1;
    check(xbox_saves::hashes_itself(list) && !xbox_saves::hashes_itself(broken) && !xbox_saves::hashes_itself(scores) &&
              !xbox_saves::hashes_itself(loose),
          "a list of SHA-1s holds its own, until it is changed");

    const std::string dir = "UDATA/45530011/42A12B6CE2D5/";
    std::map<std::string, std::vector<u8>> files{{dir + "scores.dat", scores}, {dir + "level.dat", level},
                                                 {dir + "signatures.dat", list}, {dir + "loose.bin", loose},
                                                 {dir + "SaveMeta.xbx", utf16("Name=Slot 1\r\n")}};
    xbox_saves::save_set set;
    for (const auto &[path, bytes] : files) {
        xbox_saves::set_entry e;
        e.path = path;
        e.size = static_cast<u32>(bytes.size());
        set.entries.push_back(e);
    }
    bool readable = true;
    const xbox_saves::file_source from_files = [&](const xbox_saves::set_entry &e, std::vector<u8> &bytes,
                                                   std::string &why) {
        const auto it = files.find(e.path);
        if (!readable || it == files.end()) {
            why = e.path + " cannot be read";
            return false;
        }
        bytes = it->second;
        return true;
    };
    const auto named = [&]() {
        std::vector<std::string> out = xbox_saves::unsigned_files(set, from_files);
        std::sort(out.begin(), out.end());
        return out;
    };
    check(xbox_saves::unsigned_files(set).size() == 4, "with no keyed signature, all four are unsigned");
    check(named() == std::vector<std::string>{dir + "loose.bin"}, "those the list checks are not named");
    files[dir + "signatures.dat"] = broken;
    check(named() == std::vector<std::string>{dir + "loose.bin", dir + "signatures.dat"},
          "a changed list is named, the files it checks are not");
    readable = false;
    check(named().size() == 4, "files that cannot be read are named");

    // Whiplash's save on the fixture disk, exported with its key and imported on another console.
    std::error_code exists_error;
    if (fixture.empty() || !std::filesystem::exists(fixture, exists_error)) return;
    std::string error;
    std::unique_ptr<qcow2::file_io> file = qcow2_host::open_file(fixture, false, error, true);
    qcow2::image image;
    if (!check(file && image.open(std::move(file), fixture, qcow2_host::options(), error), "open the fixture: " + error))
        return;
    fatx::qcow2_io io(image);
    fatx::volume e;
    if (!check(e.open_partition(io, 'E'), "open E:")) return;
    const auto whiplash_keys = [](const xbox_saves::key16 &hdd) {
        xbox_save_files::signing keys;
        keys.console = true;
        keys.hdd_key = hdd;
        keys.title_key = [](const std::string &id, xbox_saves::key16 &key, std::string &disc) {
            if (id != whiplash.id) return false;
            key = key_of(whiplash.title_key);
            disc = "/discs/Whiplash.iso";
            return true;
        };
        return keys;
    };
    const xbox_save_files::signing keys_a = whiplash_keys(key_of("1749724d74772b0cca6121f575a0d4ca"));
    const xbox_save_files::signing keys_b = whiplash_keys(key_of("c0ffee00c0ffee00c0ffee00c0ffee00"));
    const std::string zip = fresh_folder(work, "unkeyed") + "/whiplash.zip";
    xbox_saves::save_set exported;
    check(xbox_save_files::export_zip(e, {whiplash.id, {}, true, false}, zip, fixture, "182785028528 d95c5cf2",
                                      1795000000, &keys_a, exported, error) &&
              exported.signatures_title && exported.signatures.empty() && xbox_saves::unsigned_files(exported).size() == 9,
          "Whiplash exported with its key: no keyed signature in its nine files: " + error);
    xbox_save_files::import_package package;
    if (!check(xbox_save_files::open_import(zip, 1795000000, package, error) && package.sets.size() == 1,
               "open it: " + error))
        return;
    memory_volume other(u64(4) << 20, 512, 32);
    xbox_saves::apply_result result;
    xbox_save_files::resign_outcome outcome;
    check(xbox_save_files::import_set(other.v, package, package.sets[0], xbox_saves::ES_refuse, 1795000000,
                                      "182785028528 0badf00d", &keys_b, result, outcome, error) &&
              result.check.clean() && outcome.state == xbox_save_files::RS_not_needed && outcome.unmatched.empty() &&
              xbox_save_files::resign_text(outcome).empty(),
          "imported on another console with nothing to say: " + xbox_save_files::resign_text(outcome) + error);
}

} // namespace

int run_signing(const std::string &work, const std::string &fixture) {
    std::error_code ignored;
    std::filesystem::create_directories(work, ignored);
    hashes();
    derivations();
    layouts();
    fixture_saves(fixture);
    import_and_restore(work);
    unkeyed_hashes(work, fixture);
    return finish("signing");
}

} // namespace fatx_test

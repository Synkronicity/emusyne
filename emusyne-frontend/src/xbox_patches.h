#pragma once
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "helpers/int.h"
#include "system/xbox/xbox_titles.h"

// The Xbox games' patches the user added (IPS and BPS files to a game's default.xbe), kept on the host beside the
// saves: <saves>/xbox/patches/<title ID>/<default.xbe's SHA-1>/, the files and patches.txt, a line a patch ("on" or
// "off", "16:9" or "4:3", the file's name). The core asks for a title's as its disc goes in (user_patches_for) and
// puts the ones that are on in the game's memory as it starts; the disc image is never changed.
namespace xbox_patches {

struct entry {
    std::string file;      // the patch's file name in the folder
    bool on{true};
    bool widescreen{};     // it makes the game draw 16:9 (guessed from the name when added; the user can correct it)
};

struct store {
    std::filesystem::path root; // <saves>/xbox/patches

    explicit store(std::filesystem::path saves_folder) : root(std::move(saves_folder) / "xbox" / "patches") {}
    [[nodiscard]] std::filesystem::path folder(u32 title_id, const std::string &xbe_sha1) const;
    [[nodiscard]] std::vector<entry> list(u32 title_id, const std::string &xbe_sha1) const;
    // A copy of the file into the game's folder, on and with the name's 16:9 guess; false with why.
    bool add(u32 title_id, const std::string &xbe_sha1, const std::filesystem::path &file, std::string &error) const;
    bool remove(u32 title_id, const std::string &xbe_sha1, const std::string &file, std::string &error) const;
    bool set_on(u32 title_id, const std::string &xbe_sha1, const std::string &file, bool on) const;
    bool set_widescreen(u32 title_id, const std::string &xbe_sha1, const std::string &file, bool widescreen) const;
    // The patches that are on, read for the core.
    [[nodiscard]] std::vector<XBOX::user_patch> enabled(u32 title_id, const std::string &xbe_sha1) const;
    // The core's user_patches_for, reading this store.
    [[nodiscard]] std::function<std::vector<XBOX::user_patch>(u32, const std::string &)> provider() const;

private:
    bool write(const std::filesystem::path &folder, const std::vector<entry> &entries) const;
};

// What the UIs say about patches, in one place.
inline constexpr const char *network_notice =
    "While a patch is on, the Xbox's network cable is out until the next power-on. A patch can change anything in a "
    "game (walls you can see through, say), so a patched game never plays with other people.";
inline constexpr const char *release_notice =
    "A patch is checked against this game's exact release (its default.xbe) and goes into the game's memory as the "
    "game starts; the disc is never changed, so it works with any BIOS. BPS patches carry their release's checksum. "
    "IPS patches carry none: one made for another release can break the game, so turn it off if the game misbehaves.";
inline constexpr const char *restart_notice = "A change takes effect when the machine next restarts or the disc goes in again, never in the running game.";

} // namespace xbox_patches

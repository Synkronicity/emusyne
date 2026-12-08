#include "xbox_game_content.h"
#include "xbox_save_files.h"

namespace xbox_game_content {

bool sync_disk(const std::string &disk_path, const std::string &root, std::vector<std::string> &done, std::string &error) {
    done.clear();
    if (disk_path.empty() || root.empty()) return true;
    std::vector<library_item> items;
    std::vector<std::string> skipped;
    if (!list_library(root, items, skipped) || items.empty()) return true;
    const xbox_save_files::signing keys = xbox_save_files::signing_for_disk(disk_path, {});
    if (!keys.console) {
        error = "this disk's console is not known (no EEPROM beside it in " + disk_path +
                ".nvram), so its content cannot be signed for it";
        return false;
    }
    std::unique_ptr<xbox_save_files::opened_disk> disk = xbox_save_files::open_disk(disk_path, true, error);
    if (!disk) return false;
    if (!sync_all(disk->e, keys.kernel_hdd_key, root, done, error)) return false;
    return xbox_save_files::close_disk(*disk, nullptr, error);
}

} // namespace xbox_game_content

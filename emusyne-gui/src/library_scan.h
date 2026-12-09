#pragma once
// The console interface's game lists, scanned on a thread of their own: each system's games folders walked (the
// files its models run, saved machines, Xbox hard disks) at a low priority, the lists kept in a file next to the
// settings. A list comes from that file at once while it is checked: a folder (or one inside it) changed since,
// or a saved machine, and its system is walked again. The interface takes the lists as they finish.

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "helpers/enums.h"
#include "helpers/int.h"

struct core_mode_description;

// A game the lists show: built on the scan's thread (strings only).
struct library_entry {
    std::string label;
    std::string path;
    std::string detail;      // the model it runs on, and where it is
    jsm::systems system{};
    bool machine{};          // a saved machine (.emachine) or an Xbox hard disk (.qcow2), not media
    std::string key;         // the path as the used and favorite lists hold it (AppSettings::usage_path)
};

// What a system's list is made from, as the settings had it when it was asked for.
struct library_request {
    std::string family_id;
    std::vector<std::string> folders;
    std::vector<const core_mode_description *> modes; // the models offered
    const core_mode_description *chosen{};            // the model chosen
    std::vector<std::string> machines;                // saved machines to list (the recent ones), each its family's
    std::vector<std::string> xbox_disks;              // Xbox hard disks to list (the chosen one, the console's own)
    bool rescan{};                                    // walk the folders whatever the file says
};

// Names in the order a person reads them: case aside, and a run of digits by its value ("Game 2" before
// "Game 10"). Negative, zero or positive, as strcmp.
int natural_compare(std::string_view a, std::string_view b);
// The games list's letter strip: where a name files, 0 under & (a symbol, or a letter beyond A-Z), 1 under #
// (a digit), 2 on under A to Z.
int strip_letter(std::string_view label);

// How far down a games folder's folders the lists look, and how many files a system's walk looks at in all: a
// folder of games sorted into folders by system, maker or letter is listed, a whole disk chosen by mistake is not
// walked.
constexpr int library_folder_depth = 6;
constexpr size_t library_folder_files = 50000;

struct library_result {
    std::string family_id;
    std::vector<library_entry> games;
    bool rescanned{};        // asked with rescan
};

class library_scanner {
public:
    explicit library_scanner(std::string cache_path);
    ~library_scanner();
    library_scanner(const library_scanner &) = delete;
    library_scanner &operator=(const library_scanner &) = delete;

    // A system's list: from the file at once when it holds one made the same way, then checked; else walked.
    // A system asked for again before its list finished is asked once, as last asked.
    void request(library_request request);
    // The lists finished since the last call.
    void take(std::vector<library_result> &out);
    // Paused, the thread waits (between two files) until it is not: a heavy game runs.
    void set_paused(bool paused);

private:
    struct stamp {
        std::string path;
        i64 time{};          // its last write, -1 for none
    };
    struct cached {
        std::string key;     // what the folders' list was made from: the folders, the models
        std::vector<stamp> stamps; // the folders walked and the saved machines read in them
        std::vector<library_entry> games; // the folders' games
    };
    void run();
    void load_cache();
    void save_cache();
    bool still_valid(const cached &entry);
    // The folders' walk; false when the thread was told to stop.
    bool scan(const library_request &request, cached &out);
    // The saved machines and Xbox hard disks asked for, ahead of the folders' games (those not among them).
    static std::vector<library_entry> list_machines(const library_request &request);
    static std::vector<library_entry> merged(const std::vector<library_entry> &machines,
                                             const std::vector<library_entry> &media);
    void wait_while_paused();

    std::string cache_path;
    std::thread thread;
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<library_request> queue;          // under mutex
    std::vector<library_result> done;            // under mutex
    bool paused{};                               // under mutex
    std::atomic<bool> stopping{false};
    // The thread's own.
    std::map<std::string, cached> cache;
    bool cache_dirty{};
};

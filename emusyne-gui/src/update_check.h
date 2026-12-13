#pragma once
// "Notify me of updates to Emusyne": at most once a day, a background question to GitHub for the project's
// releases, and the answer told at quit (imgui_emusyne_app::start_update_check, poll_update_check,
// tell_update_at_quit). A failed question is silent; only seven days without an answer are told.
#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// A release newer than the running build: its version (no leading v), its page, and the line its notes mark
// urgent ("Urgent: ..."), else empty.
struct update_release {
    std::string version, url, urgent;
};

// One question's answer, filled by its thread and read once `done`.
struct update_answer {
    std::atomic<bool> done{};
    bool ok{};                          // GitHub answered with a list of releases
    std::vector<update_release> newer;  // newest first
};

// a < b: -1, equal: 0, a > b: 1, by their dotted numbers (a leading v ignored, a missing part 0).
int compare_versions(std::string_view a, std::string_view b);

// The published releases in GitHub's answer (its releases API's JSON) newer than `current`, newest first. False
// when the answer is not such a list.
bool newer_releases(std::string_view json, std::string_view current, std::vector<update_release> &newer);

// Asks on a thread of its own, which never outlives what it fills (shared) and is not waited for at quit.
void ask_for_updates(std::shared_ptr<update_answer> answer, std::string current);

// Where the releases are, for a notice that sends someone to look.
inline constexpr const char *update_releases_page = "https://github.com/raddad772/emusyne/releases";

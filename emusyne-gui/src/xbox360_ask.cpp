// "Turn on the Xbox 360?", asked once of an install with only the Xbox on: one that chose its systems before Emusyne
// had the 360, or that took "Xbox only" at the first launch. The 360 is off until it says yes. Any other install
// has the 360 as it has every system it was not asked about, and a list of systems chosen by name says so itself.
#include <algorithm>

#include "application.h"

// In [settings]: the question is still to be answered (the app may be closed on it).
static constexpr char ask_key[] = "ask_xbox360";

void imgui_emusyne_app::look_for_xbox360_ask() {
    if (xbox360_ask_looked || benchmark_mode) return;
    xbox360_ask_looked = true;
    const auto is = [](const char *id) {
        return [id](const core_family_description *family) { return family->id.value == id; };
    };
    const auto here = available_families();
    if (std::none_of(here.begin(), here.end(), is("xbox360"))) return; // not in this build, or not for this computer
    if (!settings.get_system_choice("xbox360")) {
        const auto on = offered_families(); // the 360 among them: nothing has said it is off
        if (on.size() != 2 || std::none_of(on.begin(), on.end(), is("xbox"))) return;
        settings.set_system_enabled("xbox360", false);
        settings.set_setting_bool(ask_key, true);
    }
    xbox360_ask = settings.get_setting_bool(ask_key, false);
}

void imgui_emusyne_app::ask_xbox360() {
    // Not over a game or another question.
    if (!xbox360_ask || fsys || show_bios_warning || show_load_error || app_notice_open()) return;
    if (update_checks_allowed && !settings.get<setting::notify_updates_asked>()) return;
    xbox360_ask = false;
    if (settings.get_system_choice("xbox360").value_or(false)) { // turned on in Settings > Systems meanwhile
        settings.set_setting_bool(ask_key, false);
        return;
    }
    show_app_notice("Xbox 360",
                    "Emusyne plays Xbox 360 games too. It is new, and some games still have problems.\n\n"
                    "Turn on the Xbox 360? Settings > Systems turns it on or off later.",
                    {"Turn it on", "Not now"}, [this](int chosen) {
                        settings.set_setting_bool(ask_key, false);
                        if (chosen == 0) settings.set_system_enabled("xbox360", true);
                    });
}

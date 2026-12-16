#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "helpers/hardware_configuration.h"
#include "helpers/input_record.h"
#include "system/pc/pc_catalog.h"

namespace {

void require(bool condition, const char *message) {
    if (condition) return;
    std::fprintf(stderr, "PC board configuration failed: %s\n", message);
    std::exit(1);
}

std::set<std::string_view> required_firmware(const core_mode_description &mode,
                                             const machine_construction_request &request) {
    std::set<std::string_view> result;
    for (const auto &file : mode.firmware->files)
        if (configuration_dependencies_match(file.dependencies, request.configuration))
            result.insert(file.filename);
    return result;
}

// PC (Pentium+) unless a mode is named: PC (Early) is "pc.early".
machine_construction_request resolve(const hardware_catalog &catalog,
                                     std::span<const configuration_assignment> assignments,
                                     catalog_id mode_id = {"pc.lle"}) {
    machine_construction_request request;
    configuration_error error;
    require(make_machine_construction_request(catalog, {"pc"}, mode_id,
                                              assignments, request, error),
            error.message.c_str());
    return request;
}

bool resolves(const hardware_catalog &catalog, std::span<const configuration_assignment> assignments,
              catalog_id mode_id) {
    machine_construction_request request;
    configuration_error error;
    return make_machine_construction_request(catalog, {"pc"}, mode_id, assignments, request, error);
}

system_config bridge(const machine_construction_request &request) {
    system_config config;
    configuration_error error;
    require(pc_system_config_from_request(request, config, error), error.message.c_str());
    return config;
}

} // namespace

int main() {
    hardware_catalog &catalog = get_hardware_catalog();
    catalog_error catalog_error;
    require(catalog.validate(catalog_error), catalog_error.message.c_str());
    const auto *mode = catalog.find_core_mode({"pc.lle"});
    const auto *early = catalog.find_core_mode({"pc.early"});
    require(mode && mode->firmware && early && early->firmware &&
            mode->label == "PC (Pentium+)" && early->label == "PC (Early)" &&
            mode->system == jsm::systems::PC386 && early->system == jsm::systems::PC_EARLY &&
            catalog.find_core_family_for_mode(mode->id) == catalog.find_core_family_for_mode(early->id),
        "the two PC machines share the PC family and each has firmware requirements");

    // These construction fields are rendered by the ordinary computer configuration dialog.
    const auto *board_field = find_config_field(*mode, {"board"});
    const auto *bios_field = find_config_field(*mode, {"bios"});
    const auto *disk_field = find_config_field(*mode, {"disk_model"});
    require(board_field && board_field->label == "Motherboard" &&
            board_field->apply_phase == CAP_construct &&
            board_field->default_choice_id == catalog_id{"compatible"} &&
            find_config_choice(*board_field, {"bx6"}) &&
            bios_field && bios_field->label == "System BIOS" &&
            find_config_choice(*bios_field, {"bx6"}) &&
            disk_field && disk_field->label == "Hard drive type" &&
            disk_field->default_choice_id == catalog_id{"7200rpm"} &&
            find_config_choice(*disk_field, {"5400rpm"}) &&
            find_config_choice(*disk_field, {"instant"}) && find_config_choice(*disk_field, {"instant"})->retired,
        "motherboard, BIOS, and hard drive choices are visible in computer configuration; immediate media is retired");

    // Both machines declare the same fields in the same order, so a configuration hashes alike in
    // either; each offers only the choices that go with its CPUs.
    require(mode->configuration.size() == early->configuration.size() &&
            mode->config_schema_version == early->config_schema_version,
        "the two PC machines declare the same configuration fields");
    for (size_t field = 0; field < mode->configuration.size(); ++field)
        require(mode->configuration[field].id == early->configuration[field].id &&
                mode->configuration[field].historical_choice_id ==
                    early->configuration[field].historical_choice_id,
            "the two PC machines declare their fields in the same order");
    const auto choice_ids = [](const core_mode_description &m, std::string_view field) {
        std::set<std::string_view> ids;
        for (const auto &choice : find_config_field(m, {field})->choices) ids.insert(choice.id.value);
        return ids;
    };
    require(choice_ids(*mode, "cpu") == std::set<std::string_view>{"pentium", "pentium_2", "pentium_3"} &&
            choice_ids(*early, "cpu") == std::set<std::string_view>{"8086", "80286", "80386", "80486"} &&
            choice_ids(*mode, "board") == std::set<std::string_view>{"compatible", "bx6"} &&
            choice_ids(*early, "board") == std::set<std::string_view>{"compatible"} &&
            choice_ids(*mode, "bios") == std::set<std::string_view>{"bochs", "bx6"} &&
            choice_ids(*early, "bios") == std::set<std::string_view>{"micronics", "bochs"} &&
            choice_ids(*mode, "bios_rev") == std::set<std::string_view>{"legacy", "seabios"} &&
            choice_ids(*early, "bios_rev") == std::set<std::string_view>{"legacy"} &&
            choice_ids(*mode, "video") == std::set<std::string_view>{"et4000", "geforce3_ti500"} &&
            choice_ids(*early, "video") == std::set<std::string_view>{"et4000"} &&
            choice_ids(*mode, "sound_card") == choice_ids(*early, "sound_card") &&
            choice_ids(*mode, "ram").count("128_mb") && !choice_ids(*early, "ram").count("128_mb") &&
            choice_ids(*early, "ram").count("64_mb"),
        "PC (Pentium+) and PC (Early) offer their own CPUs, boards, BIOSes, video cards and RAM");
    {
        const configuration_assignment early_cpu[]{{.field_id = "cpu", .value = make_choice_value("80486")}};
        const configuration_assignment pentium_cpu[]{{.field_id = "cpu", .value = make_choice_value("pentium_2")}};
        const configuration_assignment micronics_bios[]{{.field_id = "bios", .value = make_choice_value("micronics")}};
        const configuration_assignment geforce3_video[]{
            {.field_id = "video", .value = make_choice_value("geforce3_ti500")}};
        const configuration_assignment big_ram[]{{.field_id = "ram", .value = make_choice_value("128_mb")}};
        require(!resolves(catalog, early_cpu, {"pc.lle"}) && !resolves(catalog, pentium_cpu, {"pc.early"}) &&
                !resolves(catalog, micronics_bios, {"pc.lle"}) &&
                !resolves(catalog, geforce3_video, {"pc.early"}) && !resolves(catalog, big_ram, {"pc.early"}),
            "each PC machine refuses the other's CPUs and hardware");
    }

    const auto defaults = resolve(catalog, {});
    const auto default_config = bridge(defaults);
    require(default_config.pc_cpu == 5 && default_config.pc_cpu_mhz == 300 &&
            default_config.pc_board == 0 && default_config.pc_bios == 1 &&
            default_config.pc_bios_rev == 0 && default_config.pc_video == 0 &&
            default_config.pc_sound == 2 && default_config.pc_disk_model == 2 &&
            default_config.pc_ram_mb == 64,
        "PC (Pentium+) defaults to a 300 MHz Pentium II, compatible board, Bochs, VGA, SB16, 64 MB");
    require(required_firmware(*mode, defaults) ==
            std::set<std::string_view>{"BIOS-bochs-legacy", "VGABIOS-lgpl-latest.bin"},
        "default Bochs path requires only its original system and VGA ROMs");
    const auto early_defaults = resolve(catalog, {}, {"pc.early"});
    const auto early_default_config = bridge(early_defaults);
    require(early_default_config.pc_cpu == 3 && early_default_config.pc_cpu_mhz == 33 &&
            early_default_config.pc_board == 0 && early_default_config.pc_bios == 1 &&
            early_default_config.pc_bios_rev == 0 && early_default_config.pc_video == 0 &&
            early_default_config.pc_sound == 2 && early_default_config.pc_disk_model == 2 &&
            early_default_config.pc_ram_mb == 16,
        "PC (Early) defaults to a 33 MHz 486, compatible board, Bochs, VGA, SB16, 16 MB");
    require(required_firmware(*early, early_defaults) ==
            std::set<std::string_view>{"BIOS-bochs-legacy", "VGABIOS-lgpl-latest.bin"},
        "PC (Early)'s default Bochs path requires the same system and VGA ROMs");

    // A configuration hashes as its fields resolve, whichever machine resolves it. These complete
    // configurations hash as they did when one PC machine held every CPU.
    {
        const auto complete = [&](std::initializer_list<std::pair<const char *, const char *>> values,
                                  catalog_id mode_id) {
            std::vector<configuration_assignment> assignments;
            for (const auto &[field, choice] : values)
                assignments.push_back({field, make_choice_value(choice)});
            return resolve(catalog, assignments, mode_id);
        };
        const auto p2 = complete({{"cpu", "pentium_2"}, {"cpu_mhz", "300_mhz"}, {"board", "compatible"},
                                  {"bios", "bochs"}, {"bios_rev", "legacy"}, {"video", "et4000"},
                                  {"sound_card", "sound_blaster_16"}, {"ram", "64_mb"}, {"boot", "hard_disk"},
                                  {"disk_model", "7200rpm"}}, {"pc.lle"});
        require(p2.configuration.hash == 0x18fbd1a62c6137daull && p2.hash == 0x78074ba79057e5bcull,
            "a saved Pentium II machine keeps its configuration and construction hashes");
        const auto p3 = complete({{"cpu", "pentium_3"}, {"cpu_mhz", "500_mhz"}, {"board", "bx6"},
                                  {"bios", "bx6"}, {"bios_rev", "legacy"}, {"video", "geforce3_ti500"},
                                  {"sound_card", "sound_blaster_16"}, {"ram", "128_mb"}, {"boot", "hard_disk"},
                                  {"disk_model", "7200rpm"}}, {"pc.lle"});
        require(p3.configuration.hash == 0x38c88acd0dacec71ull && p3.hash == 0x4171cacfb33562f9ull,
            "a saved BX6 GeForce3 machine keeps its configuration and construction hashes");
        const auto i486 = complete({{"cpu", "80486"}, {"cpu_mhz", "33_mhz"}, {"board", "compatible"},
                                    {"bios", "bochs"}, {"bios_rev", "legacy"}, {"video", "et4000"},
                                    {"sound_card", "sound_blaster_16"}, {"ram", "12_mb"}, {"boot", "hard_disk"},
                                    {"disk_model", "7200rpm"}}, {"pc.early"});
        require(i486.configuration.hash == 0xd87ddb1d931c47d4ull && i486.hash != 0x33937fda11ce14c1ull,
            "a 486 machine keeps its configuration hash; its construction hash names PC (Early)");
    }

    // A configuration from before board, video and disk_model existed keeps a hash that leaves out those it was not
    // given; saved, it reads back to that hash, also when it was given one of them at its historical choice (that one
    // stays in the hash). A hash no set of its fields gives is not saved.
    {
        const auto *early_mode = catalog.find_core_mode({"pc.early"});
        const auto round_trip = [&](std::span<const configuration_assignment> given, size_t expect_saved) {
            const auto request = resolve(catalog, given, {"pc.early"});
            std::vector<resolved_configuration_entry> entries;
            require(configuration_entries_to_save(*early_mode, request.configuration, entries),
                    "a set of an older configuration's fields gives its hash");
            require(entries.size() == expect_saved, "an older configuration saves the fields its hash covers");
            std::vector<configuration_assignment> saved;
            for (const auto &entry : entries) saved.push_back({entry.field_id, entry.value});
            const auto again = resolve(catalog, saved, {"pc.early"});
            require(again.configuration.hash == request.configuration.hash && again.hash == request.hash &&
                        again.configuration.entries == request.configuration.entries,
                    "an older configuration reads back as it was saved");
            return request;
        };
        std::vector<configuration_assignment> older{
            {"cpu", make_choice_value("80386")}, {"cpu_mhz", make_choice_value("33_mhz")},
            {"bios", make_choice_value("bochs")}, {"bios_rev", make_choice_value("legacy")},
            {"sound_card", make_choice_value("sound_blaster_16")}, {"ram", make_choice_value("12_mb")},
            {"boot", make_choice_value("hard_disk")}};
        const auto plain = round_trip(older, 7);
        older.push_back({"board", make_choice_value("compatible")});
        const auto with_board = round_trip(older, 8);
        require(with_board.configuration.hash != plain.configuration.hash,
                "an added field given at its historical choice is in the hash");
        resolved_machine_configuration stale = plain.configuration;
        stale.hash ^= 1;
        std::vector<resolved_configuration_entry> unused;
        require(!configuration_entries_to_save(*early_mode, stale, unused),
                "a hash no set of the configuration's fields gives is refused");
    }

    // A configuration saved under pc.lle that names an 8086-486 is a PC (Early) machine, with the
    // configuration hash it was saved with; one naming a Pentium-class CPU stays PC (Pentium+).
    {
        const saved_configuration_value gui_section[]{
            {"schema_version", "1"}, {"config_hash", "7329658939925840106"}, {"cpu", "80386"},
            {"bios", "bochs"}, {"sound_card", "sound_blaster_16"}, {"ram", "12_mb"}};
        const saved_configuration_value pentium[]{{"cpu", "pentium_2"}, {"ram", "32_mb"}};
        const saved_configuration_value overridden[]{{"cpu", "80486"}, {"cpu", "pentium"}};
        require(&saved_configuration_mode(catalog, *mode, gui_section) == early &&
                &saved_configuration_mode(catalog, *mode, pentium) == mode &&
                &saved_configuration_mode(catalog, *mode, overridden) == mode &&
                &saved_configuration_mode(catalog, *early, gui_section) == early &&
                moved_configuration_origin(catalog, *early) == mode &&
                !moved_configuration_origin(catalog, *mode),
            "a pc.lle configuration naming an 8086-486 resolves as PC (Early), its last CPU counting");
        const configuration_assignment dos386[]{
            {.field_id = "cpu", .value = make_choice_value("80386")},
            {.field_id = "bios", .value = make_choice_value("bochs")},
            {.field_id = "sound_card", .value = make_choice_value("sound_blaster_16")},
            {.field_id = "ram", .value = make_choice_value("12_mb")}};
        const auto moved = resolve(catalog, dos386, {"pc.early"});
        // The pc.lle hashes this configuration had: the one PC machine's defaults were these values.
        require(moved.configuration.hash == 0x22e9f484fcbf8081ull &&
                saved_construction_hash_matches(moved, "pc.lle", 0xfe201ff582fa6af5ull) &&
                saved_construction_hash_matches(moved, "pc.early", moved.hash) &&
                !saved_construction_hash_matches(moved, "pc.early", 0xfe201ff582fa6af5ull) &&
                !saved_construction_hash_matches(moved, "pc.lle", moved.hash),
            "a moved configuration keeps its configuration hash and its pc.lle construction hash identifies it");

        input_record_header recorded;
        recorded.core_family = "pc";
        recorded.core_mode = "pc.lle";
        recorded.config_schema_version = 1;
        recorded.config_hash = 0xd87ddb1d931c47d4ull;
        recorded.construction_hash = 0x33937fda11ce14c1ull;
        for (const auto &[field, choice] : std::initializer_list<std::pair<const char *, const char *>>{
                 {"cpu", "80486"}, {"cpu_mhz", "33_mhz"}, {"board", "compatible"}, {"bios", "bochs"},
                 {"bios_rev", "legacy"}, {"video", "et4000"}, {"sound_card", "sound_blaster_16"},
                 {"ram", "12_mb"}, {"boot", "hard_disk"}, {"disk_model", "7200rpm"}})
            recorded.machine_configuration.push_back({field, make_choice_value(choice)});
        machine_construction_request replayed;
        configuration_error replay_error;
        require(input_record_machine_construction_request(recorded, replayed, replay_error) &&
                replayed.mode == early && replayed.configuration.hash == 0xd87ddb1d931c47d4ull,
            "a pc.lle 486 recording replays as PC (Early)");
        recorded.construction_hash ^= 1;
        require(!input_record_machine_construction_request(recorded, replayed, replay_error),
            "a moved recording is still held to its construction hash");
    }

    // A saved older PC configuration can omit both fields; resolution supplies defaults.
    const configuration_assignment older_saved[]{
        {.field_id = "cpu", .value = make_choice_value("80486")},
        {.field_id = "bios", .value = make_choice_value("micronics")},
        {.field_id = "ram", .value = make_choice_value("8_mb")},
    };
    const auto micronics = resolve(catalog, older_saved, {"pc.early"});
    const auto micronics_config = bridge(micronics);
    require(micronics_config.pc_board == 0 && micronics_config.pc_bios == 0 &&
            micronics_config.pc_disk_model == 2 && micronics_config.pc_ram_mb == 8,
        "older Micronics selections gain compatible board and 7200 RPM defaults");
    require(required_firmware(*early, micronics) ==
            std::set<std::string_view>{"micronics386-even.bin", "micronics386-odd.bin", "ibm_vga.bin"},
        "Micronics retains its original firmware requirements");

    const configuration_assignment modern_bochs_saved[]{
        {.field_id = "bios", .value = make_choice_value("bochs")},
        {.field_id = "bios_rev", .value = make_choice_value("seabios")},
    };
    const auto modern_bochs = resolve(catalog, modern_bochs_saved);
    require(bridge(modern_bochs).pc_bios_rev == 1 &&
            required_firmware(*mode, modern_bochs) ==
                std::set<std::string_view>{"BIOS-bochs-latest", "VGABIOS-lgpl-latest.bin"},
        "stable Bochs modern revision ID retains its ROM and VGA selection");

    const configuration_assignment bx6_choices[]{
        {.field_id = "cpu", .value = make_choice_value("pentium_2")},
        {.field_id = "cpu_mhz", .value = make_choice_value("450_mhz")},
        {.field_id = "board", .value = make_choice_value("bx6")},
        {.field_id = "bios", .value = make_choice_value("bx6")},
        {.field_id = "ram", .value = make_choice_value("16_mb")},
        {.field_id = "disk_model", .value = make_choice_value("instant")},
    };
    const auto bx6 = resolve(catalog, bx6_choices);
    const auto bx6_config = bridge(bx6);
    require(bx6_config.pc_cpu == 5 && bx6_config.pc_cpu_mhz == 450 &&
            bx6_config.pc_board == 1 && bx6_config.pc_bios == 2 &&
            bx6_config.pc_ram_mb == 16 && bx6_config.pc_disk_model == 0,
        "BX6 and the retired immediate hard drive setting still bridge before construction");
    require(required_firmware(*mode, bx6) ==
            std::set<std::string_view>{"BX6_EG.BIN", "VGABIOS-lgpl-latest.bin"},
        "Award BIOS requires BX6_EG.BIN and the existing VGA ROM");
    bool bx6_hash_found = false;
    for (const auto &file : mode->firmware->files)
        if (file.filename == "BX6_EG.BIN") {
            bx6_hash_found = file.sha256 ==
                "e72f4e183084b6e7de582833894be33c7ac845c2099709cbb0195cf685c713ba";
        }
    require(bx6_hash_found, "BX6 ROM has its verified SHA-256 requirement");

    // Every machine has a video card, the ISA ET4000 unless the BX6 takes the AGP GeForce3.
    const auto *video_field = find_config_field(*mode, {"video"});
    require(video_field && video_field->label == "Video card" &&
            video_field->default_choice_id == catalog_id{"et4000"} &&
            default_config.pc_video == 0 && micronics_config.pc_video == 0 && bx6_config.pc_video == 0,
        "the video card defaults to the ISA ET4000");
    const auto *et4000_choice = find_config_choice(*video_field, {"et4000"});
    const auto *geforce3_choice = find_config_choice(*video_field, {"geforce3_ti500"});
    require(et4000_choice && et4000_choice->label == "Tseng ET4000 (ISA)" && !et4000_choice->in_development &&
            geforce3_choice && geforce3_choice->in_development &&
            development_hardware_id(*mode, *video_field, *geforce3_choice) == "pc.lle.video.geforce3_ti500",
        "the GeForce3 is in-development hardware behind its own switch");
    std::vector<configuration_assignment> geforce3_choices(std::begin(bx6_choices), std::end(bx6_choices));
    geforce3_choices.push_back({.field_id = "video", .value = make_choice_value("geforce3_ti500")});
    const auto geforce3 = resolve(catalog, geforce3_choices);
    const auto geforce3_config = bridge(geforce3);
    require(geforce3_config.pc_video == 1 && geforce3_config.pc_board == 1 && geforce3_config.pc_bios == 2,
        "a BX6 with the GeForce3 bridges its video card");
    require(required_firmware(*mode, geforce3) ==
            std::set<std::string_view>{"BX6_EG.BIN", "Leadtek.3Ti500.64.011105_AGP.bin"},
        "the GeForce3 VBIOS replaces the ISA VGA ROM");
    bool geforce3_hash_found = false;
    for (const auto &file : mode->firmware->files)
        if (file.filename == "Leadtek.3Ti500.64.011105_AGP.bin") {
            geforce3_hash_found = file.sha256 ==
                "13a89642cd7e9214eaa81fcd151f2fb719b8382ffc8830a41c6e8f4439881e60";
        }
    require(geforce3_hash_found, "the GeForce3 VBIOS has its verified SHA-256 requirement");

    {
        const configuration_assignment geforce3_without_agp[]{
            {.field_id = "video", .value = make_choice_value("geforce3_ti500")},
        };
        system_config rejected;
        configuration_error agp_error;
        require(!pc_system_config_from_request(resolve(catalog, geforce3_without_agp), rejected, agp_error) &&
                agp_error.field_id == "video" && !agp_error.message.empty(),
            "the GeForce3 fails before construction on a board without an AGP slot");
    }

    // Serialize each resolved choice as the same text saved in machine configuration files,
    // parse it through the public assignment API, and compare canonical identity and values.
    std::vector<configuration_assignment> saved;
    for (const auto &entry : bx6.configuration.entries) {
        configuration_assignment parsed;
        configuration_error error;
        const auto text = configuration_value_text(entry.value);
        require(make_configuration_assignment(*mode, {entry.field_id}, text, parsed, error),
                error.message.c_str());
        saved.push_back(std::move(parsed));
    }
    const auto reloaded = resolve(catalog, saved);
    require(reloaded.configuration.entries == bx6.configuration.entries &&
            reloaded.configuration.hash == bx6.configuration.hash &&
            reloaded.hash == bx6.hash && reloaded.hash != defaults.hash &&
            bridge(reloaded).pc_disk_model == 0,
        "saved BX6 and hard drive selections round-trip with stable construction identity");

    configuration_error error;
    system_config invalid_config;
    const configuration_assignment board_only[]{
        {.field_id = "board", .value = make_choice_value("bx6")},
        {.field_id = "ram", .value = make_choice_value("16_mb")},
    };
    const auto mismatched_board = resolve(catalog, board_only);
    require(!pc_system_config_from_request(mismatched_board, invalid_config, error) &&
            error.field_id == "bios" && !error.message.empty(),
        "BX6 motherboard with a non-Award BIOS fails before PC construction");
    const configuration_assignment bios_only[]{
        {.field_id = "bios", .value = make_choice_value("bx6")},
    };
    const auto mismatched_bios = resolve(catalog, bios_only);
    require(!pc_system_config_from_request(mismatched_bios, invalid_config, error) &&
            error.field_id == "board" && !error.message.empty(),
        "Award BIOS with compatible motherboard fails before PC construction");
    const configuration_assignment bx6_socket7_cpu[]{
        {.field_id = "cpu", .value = make_choice_value("pentium")},
        {.field_id = "board", .value = make_choice_value("bx6")},
        {.field_id = "bios", .value = make_choice_value("bx6")},
        {.field_id = "ram", .value = make_choice_value("16_mb")},
    };
    const auto unsupported_cpu = resolve(catalog, bx6_socket7_cpu);
    require(!pc_system_config_from_request(unsupported_cpu, invalid_config, error) &&
            error.field_id == "cpu" && !error.message.empty(),
        "BX6 rejects the Socket 7 Pentium while the compatible board takes it");
    const configuration_assignment bx6_p3[]{
        {.field_id = "cpu", .value = make_choice_value("pentium_3")},
        {.field_id = "cpu_mhz", .value = make_choice_value("450_mhz")},
        {.field_id = "board", .value = make_choice_value("bx6")},
        {.field_id = "bios", .value = make_choice_value("bx6")},
        {.field_id = "ram", .value = make_choice_value("64_mb")},
    };
    require(bridge(resolve(catalog, bx6_p3)).pc_cpu == 6,
        "BX6 also accepts the Pentium III Slot 1 profile");
    const configuration_assignment bx6_defaults[]{
        {.field_id = "board", .value = make_choice_value("bx6")},
        {.field_id = "bios", .value = make_choice_value("bx6")},
    };
    require(bridge(resolve(catalog, bx6_defaults)).pc_board == 1,
        "the default Pentium II, its speed and its RAM fit the BX6");
    const configuration_assignment bx6_12mb[]{
        {.field_id = "cpu", .value = make_choice_value("pentium_2")},
        {.field_id = "board", .value = make_choice_value("bx6")},
        {.field_id = "bios", .value = make_choice_value("bx6")},
        {.field_id = "ram", .value = make_choice_value("12_mb")},
    };
    const auto unsupported_ram = resolve(catalog, bx6_12mb);
    require(!pc_system_config_from_request(unsupported_ram, invalid_config, error) &&
            error.field_id == "ram" && !error.message.empty(),
        "BX6 rejects 12 MB, which its SDRAM DIMMs do not make");
    const configuration_assignment bx6_unsupported_ratio[]{
        {.field_id = "cpu", .value = make_choice_value("pentium_2")},
        {.field_id = "cpu_mhz", .value = make_choice_value("233_mhz")},
        {.field_id = "board", .value = make_choice_value("bx6")},
        {.field_id = "bios", .value = make_choice_value("bx6")},
        {.field_id = "ram", .value = make_choice_value("16_mb")},
    };
    const auto unsupported_ratio = resolve(catalog, bx6_unsupported_ratio);
    require(!pc_system_config_from_request(unsupported_ratio, invalid_config, error) &&
            error.kind == CFE_invalid_value && error.field_id == "cpu_mhz" &&
            !error.message.empty(),
        "BX6 rejects a speed without a P6 ratio on its modeled 100 MHz bus");
    const configuration_assignment compatible_233[]{
        {.field_id = "cpu", .value = make_choice_value("pentium_2")},
        {.field_id = "cpu_mhz", .value = make_choice_value("233_mhz")},
    };
    const auto compatible_233_config = bridge(resolve(catalog, compatible_233));
    require(compatible_233_config.pc_board == 0 && compatible_233_config.pc_cpu_mhz == 233,
        "compatible board retains the 233 MHz speed choice");

    std::puts("PC board configuration: PASS");
    return 0;
}

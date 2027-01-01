//
#ifndef _WIN32
#include <execinfo.h> // backtrace(): POSIX only; absent on mingw
#endif
#ifdef __ANDROID__
#include <malloc.h>
#endif

#include "headless.h"
#include "el1_host.h"
#include "helpers/build_info.h"
#include "qcow2_host.h"
#include "sparse_container.h"
#include "xbox360_console_setup.h"
#if EMUSYNE_HAS_CORE(xbox)
#include "system/xbox/xbox_new_machine.h"
#include "system/xbox/xbox_titles.h"
#include "helpers/sha1.h"
#include "helpers/xbe_patch.h"
#include "xbox_save_files.h"
#include <fstream>
#endif

namespace headless {
#if defined(JSM_VULKAN) && (EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox))
std::unique_ptr<NVxx_host_renderer> g_gf3_live_owner = std::make_unique<NVxx_host_renderer>();
NVxx_host_renderer &g_gf3_live = *g_gf3_live_owner;
#endif
} // namespace headless

using namespace headless;

#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(dreamcast)
i32 dc_gpu_main(i32 argc, char **argv, bool el1);
#endif
#if EMUSYNE_HAS_CORE(xbox)
i32 run_save_tool(i32 argc, char **argv);

// xbe-patches DISC PATCH...: each IPS or BPS patch planned against the disc's default.xbe as the Xbox puts it in
// RAM (sites, or why not). The disc: an XISO, or a full image whose game partition starts at 18300000h.
static int xbe_patches(int argc, char **argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s xbe-patches DISC PATCH...\n", argv[0]);
        return 2;
    }
    std::ifstream disc(argv[2], std::ios::binary);
    if (!disc) {
        std::fprintf(stderr, "cannot open %s\n", argv[2]);
        return 1;
    }
    disc.seekg(0, std::ios::end);
    const u64 total = static_cast<u64>(disc.tellg());
    u64 partition = 0;
    const XBOX::partition_reader read = [&](u64 at, void *out, u64 bytes) {
        if (at + partition > total || bytes > total - at - partition) return false;
        disc.clear();
        disc.seekg(static_cast<std::streamoff>(at + partition));
        disc.read(static_cast<char *>(out), static_cast<std::streamsize>(bytes));
        return static_cast<u64>(disc.gcount()) == bytes;
    };
    XBOX::title_info title = XBOX::read_disc_title(read, total);
    if (!title.id && total > 0x18300000) {
        partition = 0x18300000;
        title = XBOX::read_disc_title(read, total - partition);
    }
    const std::vector<u8> xbe = XBOX::read_disc_xbe(read, total - partition);
    if (!title.id || xbe.empty()) {
        std::fprintf(stderr, "%s: no Xbox game partition with a default.xbe\n", argv[2]);
        return 1;
    }
    std::string hash;
    for (u8 b : sha1::hash(xbe)) {
        char two[3];
        std::snprintf(two, sizeof two, "%02x", b);
        hash += two;
    }
    std::printf("disc: %s (title %08x), default.xbe %zu bytes, SHA-1 %s\n", title.name.c_str(), title.id, xbe.size(), hash.c_str());
    int refused = 0;
    for (int n = 3; n < argc; ++n) {
        std::ifstream in(argv[n], std::ios::binary);
        const std::vector<u8> bytes{std::istreambuf_iterator<char>(in), {}};
        const xbe_patch::plan plan = xbe_patch::plan_patch(xbe, bytes);
        const std::string name = std::filesystem::path(argv[n]).filename().string();
        if (!plan.ok) {
            refused++;
            std::printf("REFUSED %s: %s\n", name.c_str(), plan.error.c_str());
            continue;
        }
        std::string sections;
        for (const std::string &s : plan.sections) sections += (sections.empty() ? "" : ",") + s;
        std::printf("OK %s: %zu sites, %u bytes (%u in the header, %u signature/digest bytes left), sections %s%s\n", name.c_str(),
                    plan.sites.size(), plan.changed_bytes, plan.header_bytes, plan.ignored_bytes,
                    sections.empty() ? "-" : sections.c_str(), xbe_patch::name_says_widescreen(name) ? ", 16:9" : "");
    }
    return refused ? 3 : 0;
}
#endif
i32 run_x360_tu_tool(i32 argc, char **argv);
i32 run_xbox_content_tool(i32 argc, char **argv);

int main(int argc, char **argv)
{
    install_sparse_containers();
#if defined(JSM_VULKAN) && (EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox))
    const struct live_renderer_teardown {
        ~live_renderer_teardown() { g_gf3_live_owner.reset(); }
    } live_renderer_teardown;
#endif
#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(xbox)
    if (argc > 1 && std::strcmp(argv[1], "inspect-replay") == 0) return inspect_replay(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "inspect-replay-many") == 0) return inspect_replay_many(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "inspect-pick") == 0) return inspect_pick(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "inspect-geometry") == 0) return inspect_geometry(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "inspect-list") == 0) return inspect_list(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "inspect-vertices") == 0) return inspect_vertices(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "inspect-program") == 0) return inspect_program(argc, argv);
#endif
#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(xbox360)
    if (argc > 1 && std::strcmp(argv[1], "xenos-replay") == 0) return xenos_replay(argc, argv);
#endif
#if EMUSYNE_HAS_CORE(xbox)
    if (argc > 1 && std::strcmp(argv[1], "xbe-patches") == 0) return xbe_patches(argc, argv);
#endif
    setvbuf(stdout, nullptr, _IONBF, 0); // unbuffered so progress shows live
#if defined(__ANDROID__)
    // bionic gives a freed page straight back to the kernel unless a decay time is set.
    // Freed pages wait a second instead.
    mallopt(M_DECAY_TIME, 1);
#endif
    log_host_info();
    if (argc == 4 && !strcmp(argv[1], "--import-machine")) {
        if (std::filesystem::path(argv[3]).extension() != machine_container::extension) {
            std::fprintf(stderr, "import failed: a machine container is an .emachine file (an Xbox's hard disk is a .qcow2)\n");
            return 1;
        }
        std::atomic<u64> progress{0};
        std::atomic<bool> cancel{false}, done{false};
        const u64 total = machine_container::import_bytes(argv[2]);
        std::string error;
        bool imported = false;
        std::thread worker([&] {
            imported = machine_container::import_disk(argv[2], argv[3], &progress, &cancel, error);
            done.store(true);
        });
        while (!done.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            if (total) std::printf("\rimporting %s: %3.0f%%", argv[2], 100.0 * static_cast<f64>(progress.load()) / static_cast<f64>(total));
        }
        worker.join();
        std::printf("\n");
        if (!imported) {
            std::fprintf(stderr, "import failed: %s\n", error.c_str());
            return 1;
        }
        std::printf("imported %s -> %s\n", argv[2], argv[3]);
        return 0;
    }
#if EMUSYNE_HAS_CORE(xbox360)
    if (argc > 1 && !std::strcmp(argv[1], "--x360-setup")) {
        // An Xbox 360 of this install's own: FOLDER is the firmware folder (--bios).
        xbox360_console_setup::options wanted;
        std::vector<const char *> paths;
        for (i32 i = 2; i < argc; ++i) {
            if (!std::strcmp(argv[i], "--any-version")) wanted.any_version = true;
            else if (!std::strcmp(argv[i], "--seed") && i + 1 < argc) wanted.has_seed = true, wanted.seed = std::strtoull(argv[++i], nullptr, 0);
            else paths.push_back(argv[i]);
        }
        std::string error;
        if (paths.size() != 2) {
            std::fprintf(stderr, "usage: %s --x360-setup PACKAGE FOLDER [--seed N] [--any-version]; PACKAGE is "
                                 "J-Runner-with-Extras.zip or the folder it was unpacked into\n", argv[0]);
            return 2;
        }
        if (!xbox360_console_setup::install(paths[0], paths[1], wanted, error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        std::printf("an Xbox 360's nand.bin, fuses.bin, key_1bl.bin and pubkey_1bl.bin are in %s\n", paths[1]);
        return 0;
    }
#endif
    if (argc > 2 && (!strncmp(argv[1], "--tu-", 5) || !strncmp(argv[1], "--x360-fatx-", 12))) {
        const i32 status = run_x360_tu_tool(argc, argv);
        if (status >= 0) return status;
        std::fprintf(stderr, "usage: %s --tu-disc DISC | --tu-check PACKAGE | --tu-library LIBRARY | --tu-add LIBRARY PACKAGE | "
                             "--tu-unity LISTING.json | --tu-list HDD.img | --tu-install HDD.img PACKAGE | "
                             "--tu-remove HDD.img TITLEID | --tu-sync HDD.img DISC LIBRARY | "
                             "--x360-fatx-ls HDD.img [PART:]PATH | --x360-fatx-check HDD.img [PART] | --x360-fatx-saves HDD.img BACKUPS; an Xbox 360 drive "
                             "image is raw, its partitions data (Partition1), compat, cache0, cache1; PACKAGE a title update or "
                             "downloadable content; --tu-install, --tu-remove and --tu-sync write the image\n",
                     argv[0]);
        return 2;
    }
#if EMUSYNE_HAS_CORE(xbox)
    if (argc > 2 && !strncmp(argv[1], "--xbox-content-", 15)) {
        const i32 status = run_xbox_content_tool(argc, argv);
        if (status >= 0) return status;
        std::fprintf(stderr, "usage: %s --xbox-content-meta ContentMeta.xbx [X.qcow2] | --xbox-content-list X.qcow2 | "
                             "--xbox-content-library LIBRARY | --xbox-content-add LIBRARY FOLDER [GAME NAME] | "
                             "--xbox-content-keep X.qcow2 TDATA/TITLE/$c/OFFER LIBRARY [GAME NAME] | "
                             "--xbox-content-sync X.qcow2 LIBRARY; an Xbox game's downloadable content and updates "
                             "(TDATA\\TITLE\\$c\\OFFER, $u), signed for the console whose EEPROM is in X.qcow2.nvram; "
                             "--xbox-content-sync writes the disk\n",
                     argv[0]);
        return 2;
    }
    if (argc > 2 && (!strncmp(argv[1], "--fatx-", 7) || !strncmp(argv[1], "--saves-", 8) ||
                     !strncmp(argv[1], "--soundtrack-", 13) ||
                     !strcmp(argv[1], "--nvram-hdd-key"))) {
        const i32 status = run_save_tool(argc, argv);
        if (status >= 0) return status;
        std::fprintf(stderr, "usage: %s --fatx-ls X.qcow2 [E:/PATH] | --fatx-check X.qcow2 [LETTER] | "
                             "--fatx-copy SRC.qcow2 C:/PATH DST.qcow2 C:/PATH | --fatx-put X.qcow2 HOST_FOLDER E:/PATH | "
                             "--saves-list X.qcow2 [ARCHIVE] | --saves-icons X.qcow2 DIR | --saves-backup X.qcow2 [ARCHIVE] | "
                             "--saves-restore X.qcow2 MANIFEST [--replace|--keep-both] | "
                             "--saves-export X.qcow2 E:/UDATA/TITLE[/SAVE] OUT.zip [--title-data] | "
                             "--saves-import X.qcow2 IN.zip|FOLDER|OTHER.qcow2 [--replace|--keep-both] | "
                             "--saves-signatures X.qcow2 [TITLE] | --nvram-hdd-key IN.nvram OUT.nvram KEY; "
                             "the --saves-* tools take --discs PATH (a disc or a folder of them) for titles' keys\n",
                     argv[0]);
        return 2;
    }
    // --own-identity: its NVRAM file with a console identity of its own, as the GUI makes a machine; without it the
    // machine starts from the fixed default EEPROM, the same every run.
    const bool own_identity = argc >= 3 && !strcmp(argv[argc - 1], "--own-identity");
    const i32 machine_args = own_identity ? argc - 1 : argc;
    if ((machine_args == 3 || machine_args == 4) && !strcmp(argv[1], "--new-machine")) {
        const std::string destination = argv[2];
        if (std::filesystem::path(destination).extension() != ".qcow2") {
            std::fprintf(stderr, "new machine failed: an Xbox hard disk is a .qcow2 file\n");
            return 1;
        }
        const std::time_t made_at = machine_args == 4 ? static_cast<std::time_t>(std::strtoll(argv[3], nullptr, 10))
                                                      : std::time(nullptr);
        std::vector<disk_piece> pieces;
        std::string error;
        if (!XBOX::new_disk(XBOX::stamps_at(made_at), pieces, error) ||
            !qcow2_host::create_disk(destination, XBOX::new_disk_bytes, pieces, error)) {
            std::fprintf(stderr, "new machine failed: %s\n", error.c_str());
            return 1;
        }
        if (own_identity && !xbox_save_files::new_machine_nvram(destination, error)) {
            std::fprintf(stderr, "new machine failed: its NVRAM file: %s\n", error.c_str());
            return 1;
        }
        std::printf("new machine %s\n", destination.c_str());
        return 0;
    }
#endif
    bool request_legacy = false, explicit_el1 = false;
    for (i32 i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(argv[0]);
            std::puts("Execution: EL1 by default on macOS; --legacy explicitly selects process execution.");
            return 0;
        }
        request_legacy |= !strcmp(argv[i], "--legacy");
        explicit_el1 |= !strcmp(argv[i], "--el1");
    }
    if (request_legacy && explicit_el1) {
        std::fprintf(stderr, "--el1 and --legacy are mutually exclusive\n");
        return 1;
    }
    const bool use_el1 = explicit_el1 || (el1::default_resident() && !request_legacy);
    if (!el1::allow_execution_mode(!use_el1)) return 1;
#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(dreamcast)
    for (i32 i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--hw-render") && strcmp(argv[i], "--hw-every")) continue;
        const i32 status = dc_gpu_main(argc, argv, use_el1 && el1::dreamcast_resident());
        if (el1::abandoned_reason()) el1::leave(status); // exit()'s handlers may wait on its locks
        return status;
    }
#endif
#if !defined(_WIN32) && !(defined(__ANDROID__) && __ANDROID_API__ < 33) // bionic has backtrace() from API 33
    std::set_terminate([] {
        void *bt[64]; i32 n = backtrace(bt, 64); backtrace_symbols_fd(bt, n, 2); abort(); });
#endif
    for (i32 i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--version")) {
            std::printf("%s\n%s", emusyne::build::version_line().c_str(), emusyne::build::core_versions().c_str());
            return 0;
        }
    }
    if (argc < 2) { usage(argv[0]); return 1; }

    run_config cfg;
    if (const std::optional<i32> exit_code = parse_command_line(argc, argv, use_el1, cfg)) return *exit_code;

    const i32 status = run_game(cfg);
    if (el1::abandoned_reason()) el1::leave(status); // exit()'s handlers may wait on its locks
    return status;
}

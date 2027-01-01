// The guest patches (xbox360_patches.h): each with why it is there and what it leaves running.
#include "xbox360_patches.h"

#include <algorithm>
#include <array>
#include <cstring>

#include "helpers/sha1.h"
#include "helpers/test_env.h"

namespace XBOX360 {

namespace {

constexpr u32 NOP = 0x60000000;

u32 be32(const u8 *p) { return u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3]; }

// 16 bytes at `at` as four (address, word) pairs.
std::vector<std::pair<u32, u32>> words16(u32 at, const u8 *bytes) {
    std::vector<std::pair<u32, u32>> out;
    for (u32 i = 0; i < 4; ++i) out.emplace_back(at + 4 * i, be32(bytes + 4 * i));
    return out;
}

// Consecutive words from `at`.
template <size_t N> std::vector<std::pair<u32, u32>> run(u32 at, const std::array<u32, N> &words) {
    std::vector<std::pair<u32, u32>> out;
    for (size_t i = 0; i < N; ++i) out.emplace_back(at + 4 * static_cast<u32>(i), words[i]);
    return out;
}

std::vector<guest_patch> make() {
    std::vector<guest_patch> list;

    // The retail XEX key, seeded (2026-12-02). The 1888 hypervisor decrypts the key of an image with
    // no manufacturing flags (the dashboard's, most of the system's) with the 16 bytes at real
    // address 0x54 (HV 0x3594), which it derives at boot (HV 0x2340) as the first 16 bytes of
    // HMAC-SHA1(the 8 bytes at HV+0x18, the XEX1 key at its globals +1088). HV+0x18 is read from the
    // security engine at 0x250B8 (HV 0x233C), which reads 0 here: a real chip returns a fixed value no
    // source gives, and HMAC cannot be undone to find it. So where 0x54 holds what that derivation
    // gives from 0, the retail XEX2 key is put in its place: the key the dashboard's blocks decrypt
    // with (checked against their SHA-1s). Both keys are public facts (Xenia lists them). The
    // hypervisor derives it about 0.05 s into a boot and first uses it seconds later.
    {
        static constexpr std::array<u8, 16> XEX1_KEY{0xa2, 0x6c, 0x10, 0xf7, 0x1f, 0xd9, 0x35, 0xe9,
                                                     0x8b, 0x99, 0x92, 0x2c, 0xe9, 0x32, 0x15, 0x72};
        static constexpr std::array<u8, 16> XEX2_RETAIL_KEY{0x20, 0xb1, 0x85, 0xa5, 0x9d, 0x28, 0xfd, 0xc3,
                                                            0x40, 0x58, 0x3f, 0xbb, 0x08, 0x96, 0xbf, 0x91};
        const sha1::digest from_zero = sha1::hmac(std::array<u8, 8>{}, XEX1_KEY);
        list.push_back({"retail XEX key", "xbox360 hypervisor",
                        "the retail XEX key seeded at 0x54, where the hypervisor derived one from the security engine's "
                        "0x250B8 (read as 0; its real value has no source)",
                        words16(0x54, from_zero.data()), words16(0x54, XEX2_RETAIL_KEY.data()), false});
    }

    // The 1888 kernel's EDRAM training compares the link's CRCs with its tables "qualification" and
    // "validation" (0x80095C68, from states 5 and 7 of 0x800987C8). Each table's CRCs are those of its
    // own test stream's traffic, which nothing here computes, and the ports answer qualification's
    // (xenos_edram.h). The owner's decision (2026-12-02): hook the training rather than model when the
    // ports hold which. The comparison's four mismatch stores (li r3,0) become nops once the kernel is
    // in RAM, so it passes; it still reads every port.
    {
        static constexpr u32 MISMATCH = 0x38600000;
        list.push_back({"EDRAM CRC compare", "xbox360 kernel",
                        "the EDRAM training's CRC comparison (1888: 0x80095C68) hooked to pass: which test's CRCs the link "
                        "holds has no source (the owner's decision)",
                        {{0x95c68, 0x38600001}, {0x95ca8, MISMATCH}, {0x95cf8, MISMATCH}, {0x95d34, MISMATCH}, {0x95d6c, MISMATCH}},
                        {{0x95ca8, NOP}, {0x95cf8, NOP}, {0x95d34, NOP}, {0x95d6c, NOP}},
                        false});
    }

    // The same comparison in the 17559 kernel, word for word the 1888 one's (0x800C8F68, its four
    // mismatch stores at 0x800C8FA8, 0x800C8FF8, 0x800C9034, 0x800C906C). Unhooked, the 17559
    // kernel stops at its EDRAM error, E74. The same decision (the owner's, 2026-12-02).
    {
        static constexpr u32 MISMATCH = 0x38600000;
        list.push_back({"EDRAM CRC compare (17559)", "xbox360 kernel",
                        "the EDRAM training's CRC comparison (17559: 0x800C8F68) hooked to pass: which test's CRCs the "
                        "link holds has no source (the owner's decision)",
                        {{0xc8f68, 0x38600001}, {0xc8fa8, MISMATCH}, {0xc8ff8, MISMATCH}, {0xc9034, MISMATCH}, {0xc906c, MISMATCH}},
                        {{0xc8fa8, NOP}, {0xc8ff8, NOP}, {0xc9034, NOP}, {0xc906c, NOP}},
                        true});
    }

    // The controller security method's challenge rounds (1888 kernel): after a controller's
    // identification block passes (0x800A8AE0) and its category's protocol version matches its
    // security descriptor's (0x800A8BE4), the kernel would start the encrypted challenge and verify
    // rounds (0x800A87D0). Hooked to finish as they do when the controller passes: the completion with
    // status 0 (0x800A1D90), which keeps the security record the identification filled. A newer
    // version than the category's passes the same way; an older one still asks the other request
    // (0x800A8BEC). No controller key is used (the owner's decision, 2026-12-03: patch now, answer the
    // method later). At 0xA8C3C: li r4,0; b 0x800A8AA4 (mr r3,r31; bl 0x800A1D90).
    list.push_back({"controller security", "xbox360 kernel",
                    "the controller security method's challenge rounds (1888: 0x800A8C3C) hooked to pass after the "
                    "identification block: no controller key (the owner's decision)",
                    run(0xa8c3c, std::array<u32, 5>{0x40990010, 0x3c80c005, 0x60841012, 0x4bfffe60, 0x4bfffb85}),
                    {{0xa8c3c, 0x38800000}, {0xa8c40, 0x4bfffe64}},
                    true});

    // The hard drive's security sector check (1888: SataDiskAuthenticateDevice, 0x800DD7C0): after it
    // has read sector 16, matched its serial, firmware and model to the drive's IDENTIFY strings and
    // checked its sector count, the kernel hashes it and verifies Microsoft's RSA signature over it.
    // Hooked from there (0x800DD874) to the success path (0x800DD920: the logo hash kept, the drive's
    // next request, the count returned): an emulated drive's sector carries no signature (the owner's
    // decision, 2026-12-03, as with the controllers).
    list.push_back({"hard drive security sector", "xbox360 kernel",
                    "the hard drive security sector's signature check (1888: 0x800DD874) hooked to "
                    "pass after its strings and sector count match: no signature (the owner's decision)",
                    run(0xdd86c, std::array<u32, 4>{0x2b1f015c, 0x419a00f4, 0x39400014, 0x39210060}),
                    {{0xdd874, 0x48000000u | (0xdd920 - 0xdd874)}},
                    true});

    // The hypervisor's check that a disc-only title runs from the disc it was pressed on: for an
    // image flagged XGD2-media-only (the xex image flags' 0x8), HvxCreateImageMapping (syscall 17;
    // 1888's hypervisor at 0x3234) calls 0x8AF8, which answers 1 only when a disc has authenticated
    // (the drive's challenges answered from its security sector) and its media ID matches the
    // image's; else the mapping fails with C0050002 and the dashboard's Play Game does nothing. A disc
    // image carries no security sector, so no disc authenticates: the check's branch at 0x3250 is made
    // to take the passing path (the owner's decision, 2026-12-03, as with the hard drive's
    // signature). The image's other checks run as they are.
    list.push_back({"disc media check", "xbox360 hypervisor",
                    "the disc media check of XGD2-only titles (1888: 0x3250) hooked to pass: no "
                    "disc authenticates without its security sector (the owner's decision)",
                    run(0x3248, std::array<u32, 5>{0x480058b1, 0x2b030000, 0x409a0010, 0x3fe0c005, 0x63ff0002}),
                    {{0x3250, 0x48000000u | (0x3260 - 0x3250)}},
                    true});

    // A console certificate's own signature (1888 kernel: XeKeysConsoleSignatureVerification, export
    // 0x257, at 0x800BC0D8). A console signs what it makes (a gamer profile, a save) with its private
    // key and puts its certificate beside the signature; the check takes this console's certificate,
    // requires the same console type, verifies the certificate's signature with Microsoft's master
    // key (key 0x3C, 2048 bits: 0x800BC1B4 calls the RSA check), then the content's signature with the
    // certificate's public key. The made-up console's keyvault has a real key pair, but its
    // certificate's signature is random (only Microsoft can make one), so everything it signs was
    // refused: the dashboard made a profile and could not sign it in ("Can't Sign In"). Only the
    // certificate's signature failing is passed over (0x800BC1BC's branch to the failure, made a
    // nop); the content's signature is still checked with the certificate's key (the owner's
    // decision, 2026-12-04).
    list.push_back({"console certificate signature", "xbox360 kernel",
                    "a console certificate's Microsoft signature (1888: 0x800BC1BC, in XeKeysConsoleSignatureVerification) "
                    "passed over; the signature it carries is still checked with its key: the made-up console's "
                    "certificate cannot carry Microsoft's (the owner's decision)",
                    run(0xbc1ac, std::array<u32, 5>{0x389f00a8, 0x38610060, 0x4bfffea5, 0x28030000, 0x41820044}),
                    {{0xbc1bc, NOP}},
                    true});

    // The same four in the 17559 kernel and hypervisor, each found by the same code (the owner's
    // decisions above, 2026-12-03 and 2026-12-04, carried to the newer system). Without them its
    // dashboard showed a disc title's Play Game and nothing came of pressing it.

    // Controller security: the version compare's branch at 0x800DBBD8 and its failure (C0051012)
    // before the completion; hooked to the completion with status 0 (0x800DBA54: mr r3,r31; bl
    // 0x800D7468), as 1888's 0x800A8C3C.
    list.push_back({"controller security (17559)", "xbox360 kernel",
                    "the controller security method's challenge rounds (17559: 0x800DBBD8) hooked to pass after the "
                    "identification block: no controller key (the owner's decision)",
                    run(0xdbbd8, std::array<u32, 5>{0x40990010, 0x3c80c005, 0x60841012, 0x4bfffe74, 0x4bfffb91}),
                    {{0xdbbd8, 0x38800000}, {0xdbbdc, 0x48000000u | ((0xdba54 - 0xdbbdc) & 0x03fffffc)}},
                    true});

    // The hard drive's security sector: after the sector-count checks (0x8015DA94), its hash
    // (0x80114D78) and the RSA check with key 2 (0x80109C90); hooked from 0x8015DA9C to the success
    // path (0x8015DAD8: the logo hash kept, the next request, the count returned), as 1888's 0x800DD874.
    list.push_back({"hard drive security sector (17559)", "xbox360 kernel",
                    "the hard drive security sector's signature check (17559: 0x8015DA9C) hooked to pass after its "
                    "strings and sector count match: no signature (the owner's decision)",
                    run(0x15da94, std::array<u32, 4>{0x2b1f015c, 0x419a0070, 0x39400014, 0x39210060}),
                    {{0x15da9c, 0x48000000u | (0x15dad8 - 0x15da9c)}},
                    true});

    // The 17559 kernel's move of a thread that stands as its processor's next (the owner's decision, 2026-12-24;
    // XBOX360_MOVE_NEXT_FIX=0, a test switch: the kernel as it is). KeSetAffinityThread (0x80070378) on a thread in
    // that state (3: made ready over the running thread, the switch still to come) goes to 0x8007792C, which picks
    // another thread to stand in: the best ready one, and with none ready the idle thread, its marker set
    // (0x80077940). The running thread, which could simply have gone on, then gives way at its level's lowering
    // (0x80075130): it queues itself as ready and the idle thread runs, whose loop (0x8007588C) reads the queues only
    // when told to. Nothing tells it, so the thread waits until something else is made ready on that processor, and
    // where nothing ever is, for ever. BioShock 2 gets there at its sign-in: its main thread (priority 13, processor
    // 0) raises a loader thread's priority to 14 and moves it to processor 1 while the loader waits for a disc read on
    // processor 0; the read ending in between leaves the main thread in processor 0's ready queue and every processor
    // idle (5 of 24 runs while disc reads ended at once; the disc's minimum hold, core::sata_paced, keeps the read out
    // of that window, and this closes it whatever the timing).
    // Here, with no ready thread to stand in: if the running thread is not the idle thread, the processor's next
    // thread is cleared and the running thread goes on; if it is the idle thread, as before (marker, the idle thread
    // named). Nine words, in those the hard drive security patch above jumps over (0x8015DAA0 on, dead once
    // 0x8015DA9C branches past them, which is expected here):
    //   0x80077940  b 0x8015DAA0
    //   0x8015DAA0  lwz r10,0(r30)      the running thread
    //   0x8015DAA4  lwz r11,8(r30)      the idle thread
    //   0x8015DAA8  cmplw cr6,r10,r11
    //   0x8015DAAC  beq cr6,0x8015DABC
    //   0x8015DAB0  li r11,0
    //   0x8015DAB4  stw r11,4(r30)      no next thread
    //   0x8015DAB8  b 0x800779D0        the move itself, as before
    //   0x8015DABC  stw r11,88(r30)     the idle marker (the word displaced)
    //   0x8015DAC0  b 0x80077948        the idle thread named, as before
    if (const char *fix = test_env("XBOX360_MOVE_NEXT_FIX"); !(fix && fix[0] == '0')) {
        auto expect = run(0x77938, std::array<u32, 8>{0x7c6b1b79, 0x4082000c, 0x817e0008, 0x917e0058, 0x39400003, 0x994b006c, 0x917e0004,
                                                      0x4800007c});
        for (const auto &e : run(0x15da9c, std::array<u32, 10>{0x48000000u | (0x15dad8 - 0x15da9c), 0x39210060, 0x39000000, 0x38e00000,
                                                               0x38c00000, 0x38a00000, 0x3880005c, 0x38610080, 0x4bfb72bd, 0x38a100dc}))
            expect.push_back(e);
        const auto branch = [](u32 from, u32 to) { return 0x48000000u | ((to - from) & 0x03fffffc); };
        auto write = run(0x15daa0, std::array<u32, 9>{0x815e0000, 0x817e0008, 0x7f0a5840, 0x419a0010, 0x39600000, 0x917e0004,
                                                      branch(0x15dab8, 0x779d0), 0x917e0058, branch(0x15dac0, 0x77948)});
        write.emplace_back(0x77940, branch(0x77940, 0x15daa0));
        list.push_back({"move of a next thread (17559)", "xbox360 kernel",
                        "the kernel's move of a thread that stands as its processor's next (17559: 0x80077940): with no ready "
                        "thread to stand in, the running thread goes on, where the kernel named the idle thread and left the "
                        "running one in a queue the idle loop does not read (the owner's decision)",
                        expect, write, true});
    }

    // The disc media check of XGD2-only titles in the 17559 hypervisor: 0x24D58 compares an
    // authenticated disc's media ID with the image's; its failure (C0050002) at 0x2CC8C. The branch
    // at 0x2CC88 made to take the passing path, as 1888's 0x3250.
    list.push_back({"disc media check (17559)", "xbox360 hypervisor",
                    "the disc media check of XGD2-only titles (17559: 0x2CC88) hooked to pass: no disc "
                    "authenticates without its security sector (the owner's decision)",
                    run(0x2cc80, std::array<u32, 5>{0x4bff80d9, 0x2b030000, 0x409a0010, 0x3fe0c005, 0x63ff0002}),
                    {{0x2cc88, 0x48000000u | (0x2cc98 - 0x2cc88)}},
                    true});

    // A console certificate's Microsoft signature in the 17559 kernel's
    // XeKeysConsoleSignatureVerification (export 0x257, 0x8010BF20): the certificate's 168 bytes hashed
    // (0x80114D78), its signature checked with key 0x3C (or 0x3A for the other console type) at
    // 0x8010C020; the failure branch at 0x8010C028 made a nop. The content's own signature is still
    // checked with the certificate's key (0x8010C058), as 1888's 0x800BC1BC.
    list.push_back({"console certificate signature (17559)", "xbox360 kernel",
                    "a console certificate's Microsoft signature (17559: 0x8010C028, in "
                    "XeKeysConsoleSignatureVerification) passed over; the signature it carries is still checked with "
                    "its key: the made-up console's certificate cannot carry Microsoft's (the owner's decision)",
                    run(0x10c018, std::array<u32, 5>{0x389f00a8, 0x38610060, 0x4bffdbf1, 0x28030000, 0x4182ff6c}),
                    {{0x10c028, NOP}},
                    true});

    // XGD3 media verification in the 17559 XAM: a disc's 32 KB blocks hashed against the table near its
    // end, which XAM finds through the kernel's IOCTL 0x24090 (0x800986C0). The kernel answers that from
    // the disc's security sector, once the hypervisor has authenticated it (0x8010AE48); a dump has no
    // security sector, so it answers STATUS_TOO_MANY_SECRETS, the verification context records failure
    // (its flag 8, status 1381), and XAM's 0x81855C90 marks the disc's verification failed (flag 0x10),
    // which XamMediaVerificationFailedBlocks (export 0x9BE) reports as ERROR_FILE_CORRUPT: Dragon's
    // Dogma then shows "This disc is unreadable" seconds after its start. The branch at 0x81855CD4 taken
    // always, so a disc that cannot authenticate counts no failed blocks: what a console reports for a
    // pressed disc whose blocks match their hashes (the dump's do: its table checked against its blocks).
    list.push_back({"XGD3 media verification (17559)", "xbox360 XAM",
                    "XAM's XGD3 media verification (17559: 0x81855CD4) reports no failed blocks where the disc cannot "
                    "authenticate: no security sector in the dump (the owner's decision, 2026-12-20)",
                    run(0x81855cc4, std::array<u32, 8>{0x807f0010, 0x81630000, 0x83c3007c, 0x556b0739, 0x41820010, 0x817f000c,
                                                       0x616b0010, 0x917f000c}),
                    {{0x81855cd4, 0x48000010}},
                    true, true});

    // The disc authenticated again in the 17559 XAM: its loader has the drive authenticate the disc before a disc's title starts
    // (0x816ADC50), but at the first start since power-on, where it takes the disc as it is. So each later one (the game left for
    // the dashboard, then Play Game) asks the kernel through IOCTL 0x24094, which refuses without the disc's security sector; XAM
    // (0x816ADAC0) makes 0xC0053100 of that, and the dashboard shows "Unrecognized Disc. This disc is unreadable." The kernel is
    // still asked; its refusal passes, as at the first start.
    list.push_back({"disc authentication at a later start (17559)", "xbox360 XAM",
                    "XAM's authentication of the disc before each start of its title but the first (17559: 0x816ADAC0) passes where the "
                    "drive cannot do it: no security sector in the dump (the owner's decision, 2027-01-01)",
                    run(0x816adb2c, std::array<u32, 4>{0x3d60c005, 0x7feafe70, 0x616b3100, 0x7d435838}),
                    {{0x816adb38, 0x38600000}},
                    true, true});

    // Microsoft's signature on a package in the 17559 XAM (the owner's decision, 2027-01-01). Before a package is opened, 0x8167C370
    // hashes its header's licenses and content ID (0x118 bytes from 0x22C) and has the kernel check the signature over them
    // (0x80109C90: key 1 for LIVE, 0 for PIRS), and answers 0x80070570, ERROR_FILE_CORRUPT, where it does not hold. A backup made
    // to run on other consoles than its own has its licenses rewritten, and no signature of Microsoft's can be over those: every
    // such arcade title was refused. The two failure branches made nops: the package counts as the kind it says it is. What it
    // is licensed for is still read from it as it stands (a trial is a trial, another console's license no one else's), and its
    // content is still checked against its hashes. A console's own packages (CON) are checked as before.
    list.push_back({"package signature (17559)", "xbox360 XAM",
                    "Microsoft's signature on a LIVE or PIRS package (17559: 0x8167C400, 0x8167C42C) passed over: a backup whose "
                    "licenses were rewritten cannot carry one; its licenses and hashes are read and checked as ever (the owner's "
                    "decision, 2027-01-01)",
                    [] {
                        auto expect = run(0x8167c3ec, std::array<u32, 6>{0x38be0004, 0x38810060, 0x38600000, 0x483f612d, 0x2c030000, 0x418200b0});
                        for (const auto &e : run(0x8167c418, std::array<u32, 6>{0x38be0004, 0x38810060, 0x38600001, 0x483f6101, 0x2c030000, 0x41820018}))
                            expect.push_back(e);
                        return expect;
                    }(),
                    {{0x8167c400, NOP}, {0x8167c42c, NOP}},
                    true, true});

    // A title on the hard drive started at power-on (the owner's decision, 2027-01-01). The system starts a
    // disc's title by itself, or the dashboard; for a title in a package (an arcade title, a demo) it has no setting. The
    // dashboard starts one the player picks with XAM's own call, which opens the package (its licenses
    // looked at as ever), and has the loader end the running title and start the default.xex in it. Here the same call is made
    // for the player, once a power-on, from the dashboard's own first thread, as it asks XAM what it was started for (and, with a
    // profile to sign in, once XAM says it is in: XamUserGetSigninState and RtlSleep called in turn until then). Only
    // applied where the machine was given such a title (core::start_title_path); nothing else of the system's is changed.
    {
        auto expect = run(XAM_GET_LAUNCH_DATA, std::array<u32, 4>{HOST_CALL_DISPLACED, 0x9181fff8, 0x9421ffa0, 0x3d6081aa});
        for (const auto &e : run(XAM_LAUNCH_IMAGE_FROM_FILE, std::array<u32, 8>{0x7c872378, 0x7c641b78, 0x39200000, 0x39000000,
                                                                               0x38c00000, 0x38a00000, 0x386000fe, 0x4bfffdac}))
            expect.push_back(e);
        for (const auto &e : run(XAM_USER_GET_SIGNIN_STATE, std::array<u32, 6>{HOST_CALL_DISPLACED, 0x480502b1, 0x9421ff80, 0x3d6081aa,
                                                                              0x7c7f1b78, 0x3bcb28e0}))
            expect.push_back(e);
        for (const auto &e : run(XAM_RTL_SLEEP, std::array<u32, 6>{HOST_CALL_DISPLACED, 0x9181fff8, 0xfbc1ffe8, 0xfbe1fff0, 0x9421ff90,
                                                                  0x7c9f2378}))
            expect.push_back(e);
        list.push_back({"start of a title on the hard drive (17559)", "xbox360 XAM",
                        "XAM's XamLoaderGetLaunchData (17559: 0x816A0430), which the dashboard calls as it starts: at the first call since "
                        "power-on XAM is asked to start the title's package (XamContentLaunchImageFromFileInternal, 0x816F0108), as where "
                        "the player picks it, once the profile is signed in; XAM's own code then runs",
                        expect, {{XAM_GET_LAUNCH_DATA, native_call_word(native_call::start_title)}}, true, true});
    }

    // Three profiles on every drive (the owner's wish, 2027-01-01): a game with split screen wants each player signed in, and the
    // console has one profile made by hand, by a controller, for each. Applied with "Sign in at start" on alone.
    {
        auto expect = run(XAM_NOTIFY_CREATE_LISTENER, std::array<u32, 8>{HOST_CALL_DISPLACED, 0x9181fff8, 0xfbc1ffe8, 0xfbe1fff0, 0x9421ff90,
                                                                        0x7c7f1b78, 0x7c9e2378, 0x483c8e31});
        for (const auto &e : run(XAM_WRITE_NEW_PROFILE, std::array<u32, 6>{0x21660000, 0x38c00000, 0x7d6b5910, 0x556b003c, 0x38eb0003, 0x4bfffbec}))
            expect.push_back(e);
        for (const auto &e : run(XAM_SIGN_IN_DEFAULT, std::array<u32, 6>{0x7d8802a6, 0x480500bd, 0x9421ff50, 0x7c7f1b78, 0x7c9e2378, 0x7cbd2b78}))
            expect.push_back(e);
        list.push_back({"three profiles (17559)", "xbox360 XAM",
                        "XAM's XamNotifyCreateListener (17559: 0x816A9378), which a title calls as it starts: where the hard drive has fewer than "
                        "three profiles, XAM makes the missing ones, and signs in Player1 where there was none (Player2 and on: 0x81686D78, where its own XamProfileCreate "
                        "ends); its own code then runs",
                        expect, {{XAM_NOTIFY_CREATE_LISTENER, native_call_word(native_call::make_profiles)}}, true, true});
    }

    // A yield repeated in a loop sleeps the host thread a little first (native_call::delay_yield; the
    // owner, 2026-12-12: look for idle loops to eliminate, the host is a fanless MacBook Air). The 17559
    // kernel's KeDelayExecutionThread at 0x80072B58; applied in real time with XBOX360_YIELD_US set (by default on macOS
    // with three host threads, 200 us) or the poll park on
    // (core::apply_guest_patches), never on the fixed clock, so its state hashes are unchanged. With three host threads
    // the wait is from the sixteenth in a row, the thread's turns passing it by, as the yield's below.
    list.push_back({"yield sleep (17559)", "xbox360 kernel",
                    "the kernel's KeDelayExecutionThread (17559: 0x80072B58): a zero-length delay repeated within a "
                    "millisecond first waits on the host (XBOX360_YIELD_US; three host threads: from the sixteenth in a row, "
                    "its turns pass it by), an interrupt ending the wait; the kernel's own code then runs",
                    run(0x72b58, std::array<u32, 6>{HOST_CALL_DISPLACED, 0x4809a059, 0x9421ff50, 0x83ed0100, 0x7c7c1b78, 0x7c982378}),
                    {{0x72b58, native_call_word(native_call::delay_yield)}},
                    true});

    // The same for a yield proper (native_call::yield_now): the 17559 kernel's NtYieldExecution at 0x80075EA8; applied in
    // real time with XBOX360_YIELD_NOW_US set, and by default on macOS with three host threads (200 us; elsewhere none: it
    // changes when a thread that waits so sees the time). Both parks ask the kernel's queues first (core::yield_has_taker):
    // those offsets are this kernel's, and the expected words here keep the patch from any other.
    list.push_back({"yield sleep, NtYieldExecution (17559)", "xbox360 kernel",
                    "the kernel's NtYieldExecution (17559: 0x80075EA8): from the sixteenth yield in a row (less than a millisecond between them) each first "
                    "waits on the host (XBOX360_YIELD_NOW_US; three host threads: its turns pass it by), an interrupt ending the wait; the kernel's own code then runs",
                    run(0x75ea8, std::array<u32, 6>{HOST_CALL_DISPLACED, 0x48096d21, 0x9421ff90, 0x83ed0100, 0x4bfff209, 0x7dab6b78}),
                    {{0x75ea8, native_call_word(native_call::yield_now)}},
                    true});

    // The owner's decision, 2026-12-23 (XBOX360_NO_DOLBY=0: the encoder runs as on the console): the 17559 kernel compresses every sound frame into Dolby Digital for
    // the digital output, on hardware thread 4, whether or not the settings use it (with audio flags of 1, no Dolby, the engine
    // is never started and the frames still made). Nothing here hears that output (core::audio_frame). In Rise of the Tomb Raider
    // it took 8.5 ms of the main thread's 46 a picture. The kernel's own encoder (0x80130A30) stands idle while a byte beside
    // its state is set; its set-up (0x8012C018) clears that byte: here it sets it.
    if (const char *idle = test_env("XBOX360_NO_DOLBY"); !(idle && idle[0] == '0')) {
        auto expect = run(0x12c018, std::array<u32, 3>{0x39600000, 0x99630024, 0x4e800020});
        for (const auto &e : run(0x130b08, std::array<u32, 3>{0x897f0034, 0x2b0b0000, 0x409a02d8})) expect.push_back(e);
        list.push_back({"no Dolby Digital (17559)", "xbox360 kernel",
                        "the kernel's Dolby Digital encoder (17559: 0x80130A30) left idle, by its own flag: nothing hears the digital output",
                        expect,
                        {{0x12c018, 0x39600001}},
                        true});
    }

    // Who halts the machine (native_call::halt_all): the 17559 kernel's halt of every processor at
    // 0x8006A8B0, called from six places (power commands to the SMC and others), reported as it starts.
    list.push_back({"halt report (17559)", "xbox360 kernel",
                    "the kernel's halt of every processor (17559: 0x8006A8B0): the thread asking for it reported, "
                    "with its registers and back chain; the kernel's own code then runs",
                    run(0x6a8b0, std::array<u32, 4>{HALT_ALL_DISPLACED, 0x38800000, 0x386ba890, 0x4800a26c}),
                    {{0x6a8b0, native_call_word(native_call::halt_all)}},
                    true});

    // The hypervisors' SHA-1 run natively (the owner's decision, 2026-12-07: a native hash, not the
    // checks skipped). The hypervisor hashes each image it loads and each page of it, an image's
    // header for its signature, and keys; it runs at keyed addresses (bits 32-39 set: 17559's at
    // 0x4_0002_2xxx), which leave the cached interpreter, so all of it ran single-stepped: about
    // 10 s of a game's launch for its 20 MB. XeCryptShaUpdate and the block transform (which Final
    // calls) start with `hostcall` (native_call); every byte they leave is the guest's own code's.
    // 1888's: Init 0xC8C0, the transform 0xC908, Update 0xCDA0, Final 0xCEC0, the one-call XeCryptSha
    // 0xCF88. 17559's: 0x226F0, 0x22738, 0x22BD0, 0x22CF0, 0x22DB8.
    {
        const auto hook = [&](const char *name, const char *report, u32 at, const std::array<u32, 6> &words, native_call n) {
            list.push_back({name, "xbox360 hypervisor", report, run(at, words), {{at, native_call_word(n)}}, true});
        };
        hook("SHA-1 update (1888)", "the hypervisor's XeCryptShaUpdate (1888: 0xCDA0) runs natively", 0xcda0,
             {HOST_CALL_DISPLACED, 0x48001789, 0xf821ff71, 0x7c7d1b78, 0x7cbf2b78, 0x7c9e2378}, native_call::sha_update);
        hook("SHA-1 transform (1888)", "the hypervisor's SHA-1 block transform (1888: 0xC908) runs natively", 0xc908,
             {HOST_CALL_DISPLACED, 0x48001c19, 0xf821fe21, 0x7c771b78, 0x7c832378, 0x38a00010}, native_call::sha_transform);
        hook("SHA-1 update (17559)", "the hypervisor's XeCryptShaUpdate (17559: 0x22BD0) runs natively", 0x22bd0,
             {HOST_CALL_DISPLACED, 0x4800a7ff, 0xf821ff71, 0x7c7d1b78, 0x7cbf2b78, 0x7c9e2378}, native_call::sha_update);
        hook("SHA-1 transform (17559)", "the hypervisor's SHA-1 block transform (17559: 0x22738) runs natively", 0x22738,
             {HOST_CALL_DISPLACED, 0x4800a7f7, 0xf821fe21, 0x7c771b78, 0x7c832378, 0x38a00010}, native_call::sha_transform);
    }

    return list;
}

} // namespace

const std::vector<guest_patch> &guest_patches() {
    static const std::vector<guest_patch> list = make();
    return list;
}

namespace {
u32 load_be(const u8 *p) { return u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3]; }
void store_be(u8 *p, u32 v) {
    for (u32 i = 0; i < 4; ++i) p[i] = static_cast<u8>(v >> (24 - 8 * i));
}
} // namespace

namespace {
// SHA-1 over bytes that come in pieces: whole blocks where they lie, the rest through a block of
// its own.
struct sha_feed {
    u32 (&h)[5];
    u8 block[64]{};
    u32 have{};
    void feed(const u8 *p, u64 n) {
        if (have) {
            const u64 take = std::min<u64>(64 - have, n);
            std::memcpy(block + have, p, take);
            have += static_cast<u32>(take), p += take, n -= take;
            if (have < 64) return;
            sha1::compress_blocks(h, block, 1);
            have = 0;
        }
        sha1::compress_blocks(h, p, n / 64);
        p += n / 64 * 64, n %= 64;
        if (n) std::memcpy(block, p, n), have = static_cast<u32>(n);
    }
};
// Bytes [offset, offset + n) of the data, copied to `to`.
void copy_out(const sha_bytes &data, u64 offset, u64 n, u8 *to) {
    while (n) {
        const std::span<const u8> p = data.piece(offset, n);
        std::memcpy(to, p.data(), p.size());
        to += p.size(), offset += p.size(), n -= p.size();
    }
}
struct flat_bytes final : sha_bytes {
    const u8 *at;
    explicit flat_bytes(const u8 *at) : at(at) {}
    std::span<const u8> piece(u64 offset, u64 most) const override { return {at + offset, most}; }
};
} // namespace

// The guest's update, as what it leaves: the SHA-1 words after the partial block's bytes and the
// data's first `hashed` bytes (the partial fill, then whole blocks), and the buffer as its copies
// leave it, in their order: the partial fill, the last whole block (unaligned only), the tail.
void xecrypt_sha_update(u8 *state, const sha_bytes &data, u32 bytes, u64 data_ea) {
    const u32 count = load_be(state);
    store_be(state, count + bytes);
    u8 *buffer = state + 0x18;
    const u32 index = count & 63;
    if (index && index + bytes < 64) {
        copy_out(data, 0, bytes, buffer + index);
        return;
    }
    const u32 fill = index ? 64 - index : 0, blocks = (bytes - fill) / 64, hashed = fill + 64 * blocks, tail = bytes - hashed;
    u32 h[5];
    for (u32 i = 0; i < 5; ++i) h[i] = load_be(state + 4 + 4 * i);
    sha_feed f{h};
    f.feed(buffer, index);
    for (u64 at = 0; at < hashed;) {
        const std::span<const u8> p = data.piece(at, hashed - at);
        f.feed(p.data(), p.size());
        at += p.size();
    }
    for (u32 i = 0; i < 5; ++i) store_be(state + 4 + 4 * i, h[i]);
    if (fill) copy_out(data, 0, fill, buffer + index);
    if (blocks && ((data_ea + fill) & 3)) copy_out(data, hashed - 64, 64, buffer);
    if (tail) copy_out(data, hashed, tail, buffer);
}

bool d3d_gpu_wait_at(const u8 *ram, u64 at, u64 bytes) {
    if (at < 4 || at + 40 > bytes) return false;
    const auto word = [&](u64 a) { return u32{ram[a]} << 24 | u32{ram[a + 1]} << 16 | u32{ram[a + 2]} << 8 | ram[a + 3]; };
    // (word, mask) from the hint on.
    static constexpr std::array<std::pair<u32, u32>, 10> after{{{GPU_WAIT_PARK_DISPLACED, ~0u}, // or 2,2,2
                                                                 {0x897d0000, 0xffff0000},         // lbz r11,d(r29)
                                                                 {0x556b07bd, ~0u},                // rlwinm. r11,r11,0,30,30
                                                                 {0x40820000, 0xffff0003},         // bne d
                                                                 {0x817d0000, 0xffff0000},         // lwz r11,d(r29)
                                                                 {0x814d0100, ~0u},                // lwz r10,0x100(r13)
                                                                 {0x813f0008, ~0u},                // lwz r9,8(r31)
                                                                 {0x810b0000, ~0u},                // lwz r8,0(r11)
                                                                 {0x83ca0058, ~0u},                // lwz r30,0x58(r10)
                                                                 {0x7f094040, ~0u}}};              // cmplw cr6,r9,r8
    for (size_t i = 0; i < after.size(); ++i)
        if ((word(at + 4 * i) & after[i].second) != after[i].first) return false;
    // The spin's loop: a conditional branch back (bdnz, or bne after a count).
    const u32 before = word(at - 4);
    return (before >> 26) == 16 && (before & 0x8000) && !(before & 3);
}

bool spin_barrier_clear_at(const u8 *ram, u64 at, u64 bytes, u32 &loop) {
    if (at < 48 || at + 8 > bytes) return false;
    const auto word = [&](u64 a) { return u32{ram[a]} << 24 | u32{ram[a + 1]} << 16 | u32{ram[a + 2]} << 8 | ram[a + 3]; };
    constexpr u32 BLR = 0x4e800020, SPIN_HINT = 0x7ffffb78;
    const u32 store = word(at), load = word(at - 20), compare = word(at - 16), branch = word(at - 12), clear = word(at - 4);
    if ((store & 0xfc000003) != 0xf8000000 || word(at + 4) != BLR || word(at - 8) != BLR || word(at - 24) != SPIN_HINT) return false;
    const i32 back = static_cast<i16>(branch & 0xfffc);
    loop = static_cast<u32>(12 - back);
    return loop >= 24 && loop <= 40 && (load & 0xfc000003) == 0xe8000000 && ((load ^ store) & 0x001ffffc) == 0  // ld rY, the store's d(rB)
           && (compare & 0xfc60ffff) == 0x2c200000 && ((compare ^ (load >> 5)) & 0x001f0000) == 0 // cmpdi rY,0
           && (branch >> 26) == 16 && (branch & 0x8000) && !(branch & 3)
           && (clear & 0xfc1fffff) == 0x38000000 && ((clear ^ store) & 0x03e00000) == 0; // li rX,0
}

void xecrypt_sha_update(u8 *state, const u8 *data, u32 bytes, u64 data_ea) { xecrypt_sha_update(state, flat_bytes{data}, bytes, data_ea); }

void xecrypt_sha_transform(u8 *h, const u8 *block) {
    u32 words[5];
    for (u32 i = 0; i < 5; ++i) words[i] = load_be(h + 4 * i);
    sha1::compress_blocks(words, block, 1);
    for (u32 i = 0; i < 5; ++i) store_be(h + 4 * i, words[i]);
}

// The cycle model, from the instructions the hypervisors' own code retires on the interpreter
// (1888's and 17559's alike; x360-sha-hook-tests): a call 40 (43 onto a partial block); a block's
// transform 2860 with its call, 2868 with the update's loop; its memcpy 26 and 3 a byte where the
// source and destination differ in their low two bits, else 3/4 of one (the state lies word-aligned:
// the buffer's address is its fill's). Within 1% of every case over 2000 instructions.
namespace {
constexpr u64 SHA_TRANSFORM = 2860, SHA_BLOCK = 2868;
u64 memcpy_cycles(u64 bytes, u64 source, u64 destination) {
    if (!bytes) return 0;
    return 26 + (((source - destination) & 3) ? 3 * bytes : 3 * bytes / 4);
}
} // namespace

u64 xecrypt_sha_update_cycles(u32 count, u32 bytes, u64 data_ea) {
    const u32 index = count & 63;
    if (index && index + bytes < 64) return 43 + memcpy_cycles(bytes, data_ea, index);
    const u32 fill = index ? 64 - index : 0, blocks = (bytes - fill) / 64, tail = bytes - fill - 64 * blocks;
    u64 cycles = index ? 43 : 40;
    if (fill) cycles += memcpy_cycles(fill, data_ea, index) + SHA_BLOCK;
    const u64 at = data_ea + fill;
    cycles += u64{blocks} * (SHA_BLOCK + ((at & 3) ? memcpy_cycles(64, at, 0) : 0));
    return cycles + memcpy_cycles(tail, at + 64ull * blocks, 0);
}
u64 xecrypt_sha_transform_cycles() { return SHA_TRANSFORM; }

} // namespace XBOX360

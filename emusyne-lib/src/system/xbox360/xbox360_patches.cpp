// The guest patches (xbox360_patches.h): each with why it is there and what it leaves running.
#include "xbox360_patches.h"

#include <array>

#include "helpers/sha1.h"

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

    return list;
}

} // namespace

const std::vector<guest_patch> &guest_patches() {
    static const std::vector<guest_patch> list = make();
    return list;
}

} // namespace XBOX360

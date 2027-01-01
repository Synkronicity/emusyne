// A reboot the SMC was asked for (82h 04): the machine powered on again, as at the start, with the
// flash as this run wrote it (the image file is not written), the hard drive and the disc as they
// are. A system update writes the flash, then asks for this.
void core::reboot() {
    std::fprintf(stderr, "[xbox360] reboot (SMC 82h 04) at %llu machine cycles: powered on again with the flash as written this run\n",
                 static_cast<unsigned long long>(machine_cycles));
    // XBOX360_FLASH_DUMP=path: the flash as this run left it, written there first (with its spare
    // bytes where the image had them), to inspect what the system wrote (tools/x360_nand.py).
    if (const char *path = test_env("XBOX360_FLASH_DUMP"); path && *path) {
        const std::vector<u8> &image = nand_physical.empty() ? nand : nand_physical;
        if (FILE *f = std::fopen(path, "wb")) {
            std::fwrite(image.data(), 1, image.size(), f);
            std::fclose(f);
            std::fprintf(stderr, "[xbox360] flash written to %s (%zu bytes)\n", path, image.size());
        }
    }
    rebooting = true;
    reset();
    rebooting = false;
}

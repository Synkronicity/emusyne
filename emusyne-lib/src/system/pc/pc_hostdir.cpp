
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "pc_bus.h"

namespace PC {

namespace {

// AT fixed-disk types the ROM BIOS knows. Types 1-14 live in a CMOS nibble, so staying inside
// that range keeps the drive addressable without the extended-type registers.
struct DriveType { u8 type; u32 cyls, heads, spt; };
constexpr DriveType drive_types[] = {
    {1, 306, 4, 17}, {2, 615, 4, 17}, {3, 615, 6, 17},
    {8, 733, 5, 17}, {5, 940, 6, 17}, {4, 940, 8, 17}, {9, 900, 15, 17},
};

struct Entry { std::string name83; std::vector<u8> data; u16 date{}, time{}; };

// FAT pair: date = year-1980:7 month:4 day:5, time = hour:5 min:6 sec/2:5. Before 1980 stays 0,
// which DOS displays as an empty timestamp.
void fat_stamp(const std::filesystem::path &p, u16 &date, u16 &time)
{
    std::error_code ec;
    auto ft = std::filesystem::last_write_time(p, ec);
    if (ec) return;
    auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        ft - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
    std::time_t t = std::chrono::system_clock::to_time_t(sys);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    if (tm.tm_year < 80) return;
    date = static_cast<u16>(((tm.tm_year - 80) << 9) | ((tm.tm_mon + 1) << 5) | tm.tm_mday);
    time = static_cast<u16>((tm.tm_hour << 11) | (tm.tm_min << 5) | (tm.tm_sec / 2));
}

// 8.3, space padded.
std::string to_83(const std::string &in)
{
    std::string stem = in, ext;
    size_t dot = in.find_last_of('.');
    if (dot != std::string::npos && dot != 0) { stem = in.substr(0, dot); ext = in.substr(dot + 1); }
    auto clean = [](std::string s, size_t n) {
        std::string o;
        for (char c : s) {
            if (o.size() >= n) break;
            u8 u = static_cast<u8>(c);
            if (u >= 'a' && u <= 'z') u = static_cast<u8>(u - 32);
            else if (!((u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || strchr("!#$%&'()-@^_`{}~", u)))
                u = '_';
            o.push_back(static_cast<char>(u));
        }
        while (o.size() < n) o.push_back(' ');
        return o;
    };
    return clean(stem, 8) + clean(ext, 3);
}

void put16(std::vector<u8> &v, size_t off, u16 x) { v[off] = x & 0xFF; v[off + 1] = x >> 8; }

void put32(std::vector<u8> &v, size_t off, u32 x)
{
    v[off] = x & 0xFF; v[off + 1] = (x >> 8) & 0xFF; v[off + 2] = (x >> 16) & 0xFF; v[off + 3] = x >> 24;
}

} // namespace

bool core::attach_hdd_dir(const char *dirpath)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(dirpath, ec)) {
        printf("\n[pc] hdd-dir: '%s' is not a directory", dirpath);
        return false;
    }

    std::vector<Entry> files;
    u64 payload = 0;
    for (const auto &de : fs::directory_iterator(dirpath, ec)) {
        if (ec) break;
        if (!de.is_regular_file()) continue;
        std::string leaf = de.path().filename().string();
        if (!leaf.empty() && leaf[0] == '.') continue;
        std::ifstream f(de.path(), std::ios::binary);
        if (!f) continue;
        Entry e;
        e.name83 = to_83(leaf);
        fat_stamp(de.path(), e.date, e.time);
        e.data.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        payload += e.data.size();
        files.push_back(std::move(e));
    }
    if (files.size() > 511) {
        printf("\n[pc] hdd-dir: %zu files exceeds the 511-entry root", files.size());
        return false;
    }

    constexpr u32 SEC = 512, SPC = 4, NFAT = 2, NROOT = 512, RESV = 1;
    const u64 want = payload + payload / 8 + 512 * 1024;
    const DriveType *dt = nullptr;
    for (const auto &c : drive_types)
        if (static_cast<u64>(c.cyls) * c.heads * c.spt * SEC >= want) { dt = &c; break; }
    if (!dt) {
        printf("\n[pc] hdd-dir: %llu bytes exceeds the largest BIOS drive type", static_cast<unsigned long long>(payload));
        return false;
    }

    const u32 total = dt->cyls * dt->heads * dt->spt;
    const u32 pstart = dt->spt, psecs = total - pstart;
    const u32 rootsec = (NROOT * 32 + SEC - 1) / SEC;
    u32 fatsz = 1;
    for (u32 t = 1; t < 4096; t++) {
        u32 cl = (psecs - (RESV + NFAT * t + rootsec)) / SPC;
        if (((cl + 2) * 2 + SEC - 1) / SEC <= t) { fatsz = t; break; }
    }
    const u32 clusters = (psecs - (RESV + NFAT * fatsz + rootsec)) / SPC;

    hdd_mapping.release();
    hdd_image.assign(static_cast<size_t>(total) * SEC, 0);
    auto &img = hdd_image;

    auto chs = [&](u32 lba, u8 *o) {
        u32 c = lba / (dt->heads * dt->spt), h = (lba / dt->spt) % dt->heads, s = lba % dt->spt + 1;
        o[0] = static_cast<u8>(h);
        o[1] = static_cast<u8>(((c >> 2) & 0xC0) | (s & 0x3F));
        o[2] = static_cast<u8>(c & 0xFF);
    };
    u8 *pe = &img[0x1BE];
    pe[0] = 0x80; chs(pstart, pe + 1); pe[4] = 0x06; chs(total - 1, pe + 5);
    put32(img, 0x1BE + 8, pstart); put32(img, 0x1BE + 12, psecs);
    img[510] = 0x55; img[511] = 0xAA;

    const size_t vbr = static_cast<size_t>(pstart) * SEC;
    img[vbr] = 0xEB; img[vbr + 1] = 0x3C; img[vbr + 2] = 0x90;
    memcpy(&img[vbr + 3], "MSDOS5.0", 8);
    put16(img, vbr + 11, SEC); img[vbr + 13] = SPC; put16(img, vbr + 14, RESV);
    img[vbr + 16] = NFAT; put16(img, vbr + 17, NROOT); put16(img, vbr + 19, 0);
    img[vbr + 21] = 0xF8; put16(img, vbr + 22, static_cast<u16>(fatsz));
    put16(img, vbr + 24, static_cast<u16>(dt->spt)); put16(img, vbr + 26, static_cast<u16>(dt->heads));
    put32(img, vbr + 28, pstart); put32(img, vbr + 32, psecs);
    img[vbr + 36] = 0x80; img[vbr + 38] = 0x29; put32(img, vbr + 39, 0x1234ABCD);
    memcpy(&img[vbr + 43], "EMUSYNE_HD ", 11);
    memcpy(&img[vbr + 54], "FAT16   ", 8);
    img[vbr + 510] = 0x55; img[vbr + 511] = 0xAA;

    const size_t fat0 = vbr + static_cast<size_t>(RESV) * SEC;
    const size_t fat1 = fat0 + static_cast<size_t>(fatsz) * SEC;
    const size_t root = fat1 + static_cast<size_t>(fatsz) * SEC;
    const size_t data = root + static_cast<size_t>(rootsec) * SEC;
    auto fat_set = [&](u32 cl, u16 val) {
        put16(img, fat0 + cl * 2, val);
        put16(img, fat1 + cl * 2, val);
    };
    fat_set(0, 0xFFF8); fat_set(1, 0xFFFF);

    // The label in the boot record is only a copy; DIR reads the root-directory entry.
    memcpy(&img[root], "EMUSYNE_HD ", 11);
    img[root + 11] = 0x08; // volume label

    u32 next = 2, placed = 1;
    for (size_t i = 0; i < files.size(); i++) {
        const auto &e = files[i];
        u32 need = static_cast<u32>((e.data.size() + SPC * SEC - 1) / (SPC * SEC));
        if (need == 0) need = 1;
        if (next + need > clusters + 2) {
            printf("\n[pc] hdd-dir: out of space, dropped %s and later files", e.name83.c_str());
            break;
        }
        u8 *de = &img[root + placed * 32];
        memcpy(de, e.name83.data(), 11);
        de[11] = 0x20; // archive
        put16(img, root + placed * 32 + 22, e.time);
        put16(img, root + placed * 32 + 24, e.date);
        put16(img, root + placed * 32 + 26, e.data.empty() ? 0 : static_cast<u16>(next));
        put32(img, root + placed * 32 + 28, static_cast<u32>(e.data.size()));
        if (!e.data.empty()) {
            memcpy(&img[data + static_cast<size_t>(next - 2) * SPC * SEC], e.data.data(), e.data.size());
            for (u32 k = 0; k < need; k++)
                fat_set(next + k, k + 1 == need ? 0xFFFF : static_cast<u16>(next + k + 1));
            next += need;
        }
        placed++;
    }

    ata.image = hdd_image.data();
    ata.image_size = hdd_image.size();
    ata.cyls = dt->cyls; ata.heads = dt->heads; ata.spt = dt->spt;

    // Drive-0 type in the high nibble of CMOS 0x12, then re-checksum so POST accepts the
    // configuration instead of demanding a SETUP round-trip.
    ensure_cmos_bound();
    cmos.ram[0x12] = static_cast<u8>((dt->type << 4) | (cmos.ram[0x12] & 0x0F));
    cmos_checksum();

    printf("\n[pc] hdd-dir '%s': %zu files, %llu bytes -> type %u (%u/%u/%u, %u KB)",
           dirpath, files.size(), static_cast<unsigned long long>(payload), dt->type,
           dt->cyls, dt->heads, dt->spt, total / 2);
    return true;
}

} // namespace PC

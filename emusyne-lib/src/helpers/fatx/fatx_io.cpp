#include <algorithm>
#include <cstdio>
#include <cstring>

#include "helpers/qcow2/qcow2_image.h"

#include "fatx.h"

namespace fatx {

bool memory_io::read(u64 offset, std::span<u8> out) {
    if (offset > bytes.size() || out.size() > bytes.size() - offset) return false;
    std::memcpy(out.data(), bytes.data() + offset, out.size());
    return true;
}

bool memory_io::write(u64 offset, std::span<const u8> in) {
    if (read_only || offset > bytes.size() || in.size() > bytes.size() - offset) return false;
    std::memcpy(bytes.data() + offset, in.data(), in.size());
    return true;
}

bool piece_io::read(u64 offset, std::span<u8> out) {
    if (offset > bytes || out.size() > bytes - offset) return false;
    std::fill(out.begin(), out.end(), 0);
    const u64 end = offset + out.size();
    auto run = runs.upper_bound(offset);
    if (run != runs.begin()) --run;
    for (; run != runs.end() && run->first < end; ++run) {
        const u64 run_end = run->first + run->second.size();
        if (run_end <= offset) continue;
        const u64 from = std::max(offset, run->first), to = std::min(end, run_end);
        std::memcpy(out.data() + (from - offset), run->second.data() + (from - run->first), to - from);
    }
    return true;
}

bool piece_io::write(u64 offset, std::span<const u8> in) {
    if (offset > bytes || in.size() > bytes - offset) return false;
    if (in.empty()) return true;
    u64 start = offset, end = offset + in.size();
    auto first = runs.upper_bound(offset);
    if (first != runs.begin()) {
        auto before = std::prev(first);
        if (before->first + before->second.size() >= offset) first = before;
    }
    auto last = first;
    while (last != runs.end() && last->first <= end) {
        start = std::min(start, last->first);
        end = std::max(end, last->first + last->second.size());
        ++last;
    }
    std::vector<u8> joined(end - start, 0);
    for (auto run = first; run != last; ++run)
        std::memcpy(joined.data() + (run->first - start), run->second.data(), run->second.size());
    std::memcpy(joined.data() + (offset - start), in.data(), in.size());
    runs.erase(first, last);
    runs.emplace(start, std::move(joined));
    return true;
}

std::vector<disk_piece> piece_io::pieces() const {
    std::vector<disk_piece> out;
    out.reserve(runs.size());
    for (const auto &[offset, run] : runs) out.push_back({offset, run});
    return out;
}

bool qcow2_io::read(u64 offset, std::span<u8> out) {
    if (snapshot < 0) return image.read(offset, out);
    return image.read_snapshot(static_cast<u32>(snapshot), offset, out);
}

bool qcow2_io::write(u64 offset, std::span<const u8> in) {
    return snapshot < 0 && image.writable() && image.write(offset, in);
}

u64 qcow2_io::size() const {
    if (snapshot < 0) return image.size();
    const qcow2::snapshot &s = image.snapshots()[static_cast<size_t>(snapshot)];
    return s.disk_size;
}

bool qcow2_io::writable() const { return snapshot < 0 && image.writable(); }

bool reader_io::read(u64 offset, std::span<u8> out) {
    if (!reader.read_bytes || offset > reader.bytes || out.size() > reader.bytes - offset) return false;
    return reader.read_bytes(reader.ctx, offset, out.data(), out.size());
}

bool reader_io::write(u64 offset, std::span<const u8> in) {
    if (!reader.write_bytes || offset > reader.bytes || in.size() > reader.bytes - offset) return false;
    return reader.write_bytes(reader.ctx, offset, in.data(), in.size());
}

u64 reader_io::size() const { return reader.bytes; }

bool reader_io::writable() const { return reader.write_bytes != nullptr; }

date_time decode_time(u32 stamp, u32 epoch) {
    date_time when;
    when.year = epoch + (stamp >> 25);
    when.month = (stamp >> 21) & 15;
    when.day = (stamp >> 16) & 31;
    when.hour = (stamp >> 11) & 31;
    when.minute = (stamp >> 5) & 63;
    when.second = (stamp & 31) * 2;
    return when;
}

u32 encode_time(const date_time &when, u32 epoch) {
    const u32 year = std::clamp<u32>(when.year, epoch, epoch + 127) - epoch;
    return year << 25 | (when.month & 15) << 21 | (when.day & 31) << 16 | (when.hour & 31) << 11 |
           (when.minute & 63) << 5 | ((when.second / 2) & 31);
}

std::string time_text(u32 stamp, u32 epoch) {
    const date_time when = decode_time(stamp, epoch);
    char text[32];
    std::snprintf(text, sizeof text, "%04u-%02u-%02u %02u:%02u:%02u", when.year, when.month, when.day, when.hour,
                  when.minute, when.second);
    return text;
}

const xbox360_partition *find_xbox360_partition(std::string_view name) {
    for (const xbox360_partition &p : xbox360_partitions)
        if (same_name(p.name, name)) return &p;
    return nullptr;
}

const partition *find_partition(char letter) {
    const char upper = (letter >= 'a' && letter <= 'z') ? static_cast<char>(letter - 32) : letter;
    for (const partition &p : retail_partitions)
        if (p.letter == upper) return &p;
    return nullptr;
}

bool valid_name(std::string_view name) {
    if (name.empty() || name.size() > max_name || name == "." || name == "..") return false;
    for (const char c : name) {
        const u8 b = static_cast<u8>(c);
        if (b < 0x20 || b > 0x7E) return false;
        if (std::strchr("\"*/:<>?\\|", c)) return false;
    }
    return true;
}

bool same_name(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t n = 0; n < a.size(); ++n) {
        char x = a[n], y = b[n];
        if (x >= 'a' && x <= 'z') x = static_cast<char>(x - 32);
        if (y >= 'a' && y <= 'z') y = static_cast<char>(y - 32);
        if (x != y) return false;
    }
    return true;
}

bool split_path(std::string_view path, std::vector<std::string> &names) {
    names.clear();
    size_t at = 0;
    while (at < path.size()) {
        size_t end = path.find_first_of("/\\", at);
        if (end == std::string_view::npos) end = path.size();
        if (end > at) {
            const std::string_view name = path.substr(at, end - at);
            if (!valid_name(name)) return false;
            names.emplace_back(name);
        }
        at = end + 1;
    }
    return true;
}

} // namespace fatx

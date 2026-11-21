#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include "helpers/fatx/fatx.h"

#include "xbox_memory_unit.h"

namespace XBOX::USB {
using ::USB::handshake;
namespace {
constexpr u8 device_descriptor[18]{
    18, 1, 0x10, 0x01, // USB 1.1
    0, 0, 0, 64, // class per interface, endpoint 0 of 64 bytes
    0x5e, 0x04, 0x80, 0x02, 0x00, 0x01, // Microsoft, Xbox memory unit 0280h, 1.00
    0, 0, 0, 1};
constexpr u8 configuration_descriptor[32]{
    9, 2, 32, 0, 1, 1, 0, 0x80, 50, // one interface, bus powered, 100 mA
    9, 4, 0, 0, 2, 0x08, 0x42, 0x50, 0, // mass storage, the Xbox's subclass 42h, bulk-only transport
    7, 5, 0x81, 2, 64, 0, 0, // data and status to the host: bulk IN, 64 bytes
    7, 5, 0x02, 2, 64, 0, 0}; // commands and data from it: bulk OUT, 64 bytes
constexpr u32 command_signature = 0x43425355, status_signature = 0x53425355; // "USBC", "USBS"
constexpr u32 command_size = 31, status_size = 13;
// Sense keys and additional sense codes.
constexpr u8 not_ready = 2, illegal_request = 5;
constexpr u8 invalid_opcode = 0x20, lba_out_of_range = 0x21, invalid_field = 0x24, medium_not_present = 0x3a;
u32 le32(const u8 *p) { return static_cast<u32>(p[0]) | static_cast<u32>(p[1]) << 8 | static_cast<u32>(p[2]) << 16 | static_cast<u32>(p[3]) << 24; }
u32 be32(const u8 *p) { return static_cast<u32>(p[0]) << 24 | static_cast<u32>(p[1]) << 16 | static_cast<u32>(p[2]) << 8 | p[3]; }
u16 be16(const u8 *p) { return static_cast<u16>(p[0] << 8 | p[1]); }

void put_le32(u8 *p, u32 v) {
    p[0] = static_cast<u8>(v);
    p[1] = static_cast<u8>(v >> 8);
    p[2] = static_cast<u8>(v >> 16);
    p[3] = static_cast<u8>(v >> 24);
}

void put_be32(u8 *p, u32 v) {
    p[0] = static_cast<u8>(v >> 24);
    p[1] = static_cast<u8>(v >> 16);
    p[2] = static_cast<u8>(v >> 8);
    p[3] = static_cast<u8>(v);
}
}

memory_unit::memory_unit(u32 instance) {
    storage.init(HID_REMOVABLE_STORAGE, false, false, true, true);
    std::snprintf(storage.removable_storage.name, sizeof storage.removable_storage.name, "Memory Unit");
    storage.id = instance;
    persistent_store &card = storage.removable_storage.store;
    card.persistent = true;
    card.requested_size = card_size;
    card.fill_value = 0;
    std::snprintf(card.ext, sizeof card.ext, "bin");
    // The volume's serial number is when it was formatted, as the Xbox's own format takes it.
    fatx::piece_io blank(card_size);
    fatx::format_options options;
    options.volume_id = static_cast<u32>(std::time(nullptr)) ^ (instance * 0x9e3779b9u);
    options.sector_bytes = page_size;
    options.sectors_per_cluster = cluster_size / page_size;
    options.zeroed = true;
    std::string error;
    if (!fatx::format(blank, 0, card_size, options, error)) std::fprintf(stderr, "[xbox-mu] the new card was not formatted: %s\n", error.c_str());
    for (const disk_piece &piece : blank.pieces())
        if (piece.offset + piece.bytes.size() <= formatted.size())
            std::copy(piece.bytes.begin(), piece.bytes.end(), formatted.begin() + static_cast<std::ptrdiff_t>(piece.offset));
    card.init_data = formatted.data();
    card.init_data_size = formatted.size();
}

bool memory_unit::mounted() const {
    const persistent_store &card = storage.removable_storage.store;
    return storage.connected && card.ready_to_use && card.data && card.actual_size >= sector_size;
}

u64 memory_unit::sectors() const {
    return mounted() ? storage.removable_storage.store.actual_size / sector_size : 0;
}

void memory_unit::bus_reset() {
    device::bus_reset();
    stage = phase::command;
    buffer.clear();
    moved = 0;
    sense = {};
}

std::span<const u8> memory_unit::descriptor(u8 type, u8) const {
    if (type == 1) return device_descriptor;
    if (type == 2) return configuration_descriptor;
    return {};
}

// Bulk-only transport's class requests: a reset of the transport (it waits for a command again) and
// the highest logical unit, 0.
bool memory_unit::request(const ::USB::setup_packet &s, std::span<const u8>, std::vector<u8> &reply) {
    if (s.request_type == 0x21 && s.request == 0xff && !s.length) {
        stage = phase::command;
        buffer.clear();
        return true;
    }
    if (s.request_type == 0xa1 && s.request == 0xfe) {
        reply = {0};
        return true;
    }
    return false;
}

void memory_unit::fail(u8 key, u8 code, u8 qualifier) {
    status = 1;
    sense = {key, code, qualifier};
}

void memory_unit::execute(bool to_host) {
    status = 0;
    residue = 0;
    moved = 0;
    write_bytes = 0;
    buffer.clear();
    std::vector<u8> reply;
    bool reads = false, writes = false;
    u64 first = 0, count = 0;
    const bool ready = mounted();
    const u8 op = block[0];
    switch (op) {
        case 0x00: // TEST UNIT READY
        case 0x1b: // START STOP UNIT
        case 0x1e: // PREVENT ALLOW MEDIUM REMOVAL
        case 0x2f: // VERIFY(10)
        case 0x35: // SYNCHRONIZE CACHE(10)
            if (!ready) fail(not_ready, medium_not_present);
            break;
        case 0x03: // REQUEST SENSE: fixed-format sense data, which it clears
            reply.assign(18, 0);
            reply[0] = 0x70;
            reply[2] = sense.key;
            reply[7] = 10;
            reply[12] = sense.code;
            reply[13] = sense.qualifier;
            reply.resize(std::min<size_t>(reply.size(), block[4]));
            break;
        case 0x12: { // INQUIRY: a removable direct-access device; no vital product data pages
            if (block[1] & 1) {
                fail(illegal_request, invalid_field);
                break;
            }
            static constexpr char identity[] = "Emusyne Memory Unit     1.00"; // vendor 8, product 16, revision 4
            reply.assign(36, 0);
            reply[1] = 0x80;
            reply[2] = 2;
            reply[3] = 2;
            reply[4] = 31;
            std::memcpy(reply.data() + 8, identity, 28);
            reply.resize(std::min<size_t>(reply.size(), block[4]));
            break;
        }
        case 0x1a: // MODE SENSE(6): the header alone, writable
            reply = {3, 0, 0, 0};
            reply.resize(std::min<size_t>(reply.size(), block[4]));
            break;
        case 0x5a: // MODE SENSE(10)
            reply = {0, 6, 0, 0, 0, 0, 0, 0};
            reply.resize(std::min<size_t>(reply.size(), be16(&block[7])));
            break;
        case 0x23: // READ FORMAT CAPACITIES: the formatted capacity
            if (!ready) {
                fail(not_ready, medium_not_present);
                break;
            }
            reply.assign(12, 0);
            reply[3] = 8;
            put_be32(&reply[4], static_cast<u32>(sectors()));
            reply[8] = 2;
            reply[10] = static_cast<u8>(sector_size >> 8);
            reply[11] = static_cast<u8>(sector_size);
            reply.resize(std::min<size_t>(reply.size(), be16(&block[7])));
            break;
        case 0x25: // READ CAPACITY(10): the last sector and the sector size
            if (!ready) {
                fail(not_ready, medium_not_present);
                break;
            }
            reply.assign(8, 0);
            put_be32(&reply[0], static_cast<u32>(sectors() - 1));
            put_be32(&reply[4], sector_size);
            break;
        case 0x08: case 0x0a: // READ(6), WRITE(6): a 21-bit sector; a length of 0 is 256
            first = static_cast<u32>(block[1] & 0x1f) << 16 | be16(&block[2]);
            count = block[4] ? block[4] : 256;
            (op == 0x08 ? reads : writes) = true;
            break;
        case 0x28: case 0x2a: // READ(10), WRITE(10)
            first = be32(&block[2]);
            count = be16(&block[7]);
            (op == 0x28 ? reads : writes) = true;
            break;
        case 0xa8: case 0xaa: // READ(12), WRITE(12)
            first = be32(&block[2]);
            count = be32(&block[6]);
            (op == 0xa8 ? reads : writes) = true;
            break;
        default: {
            static std::array<bool, 256> reported{};
            if (!reported[op]) {
                reported[op] = true;
                std::fprintf(stderr, "[xbox-mu] SCSI command %02xh is not supported\n", op);
            }
            fail(illegal_request, invalid_opcode);
        }
    }
    if (reads || writes) {
        if (!ready) fail(not_ready, medium_not_present);
        else if (first + count > sectors()) fail(illegal_request, lba_out_of_range);
        else if (reads) {
            const u8 *card = static_cast<const u8 *>(storage.removable_storage.store.data);
            reply.assign(card + first * sector_size, card + (first + count) * sector_size);
        } else {
            write_at = first;
            write_bytes = static_cast<u32>(count * sector_size);
        }
    }
    if (!status && op != 0x03) sense = {};
    // A data phase the other way from the command's is a phase error.
    if ((reads && !to_host && expected) || (writes && to_host && expected)) status = 2;
    if (to_host) {
        residue = expected - static_cast<u32>(std::min<size_t>(reply.size(), expected));
        buffer = std::move(reply);
        buffer.resize(expected, 0);
        stage = expected ? phase::data_in : phase::status;
        return;
    }
    if (status) write_bytes = 0;
    // Fewer bytes coming than the write needs is a phase error.
    if (write_bytes > expected) {
        status = 2;
        write_bytes = 0;
    }
    residue = expected - write_bytes;
    stage = expected ? phase::data_out : phase::status;
}

void memory_unit::store_written() {
    persistent_store &card = storage.removable_storage.store;
    if (write_bytes && mounted() && (write_at + write_bytes / sector_size) <= sectors()) {
        std::memcpy(static_cast<u8 *>(card.data) + write_at * sector_size, buffer.data(), write_bytes);
        card.dirty = true;
    }
    buffer.clear();
    write_bytes = 0;
}

handshake memory_unit::data_out(u8 endpoint, std::span<const u8> data) {
    if (endpoint != 2) return handshake::stall;
    if (stage == phase::command) {
        // A block that is not a command block stalls the pipe: the host's reset recovery follows.
        if (data.size() != command_size || le32(data.data()) != command_signature) return handshake::stall;
        tag = le32(&data[4]);
        expected = le32(&data[8]);
        block = {};
        std::copy_n(data.begin() + 15, std::min<u32>(data[14] & 0x1f, 16), block.begin());
        execute(data[12] & 0x80);
        return handshake::ack;
    }
    if (stage != phase::data_out) return handshake::stall;
    const size_t keep = std::min<size_t>(data.size(), write_bytes > buffer.size() ? write_bytes - buffer.size() : 0);
    buffer.insert(buffer.end(), data.begin(), data.begin() + keep);
    moved += static_cast<u32>(data.size());
    if (moved >= expected) {
        store_written();
        stage = phase::status;
    }
    return handshake::ack;
}

handshake memory_unit::data_in(u8 endpoint, std::span<u8> data, u32 &count) {
    if (endpoint != 1) return handshake::stall;
    if (stage == phase::data_in) {
        count = static_cast<u32>(std::min<size_t>(data.size(), buffer.size() - moved));
        std::copy_n(buffer.begin() + moved, count, data.begin());
        moved += count;
        if (moved >= buffer.size()) {
            buffer.clear();
            stage = phase::status;
        }
        return handshake::ack;
    }
    if (stage == phase::status) {
        u8 block_out[status_size]{};
        put_le32(block_out, status_signature);
        put_le32(block_out + 4, tag);
        put_le32(block_out + 8, residue);
        block_out[12] = status;
        count = static_cast<u32>(std::min<size_t>(data.size(), status_size));
        std::copy_n(block_out, count, data.begin());
        stage = phase::command;
        return handshake::ack;
    }
    return handshake::nak;
}

namespace DEVICE {
void *create_memory_unit(void *, device_instance_id instance_id) {
    return new memory_unit(static_cast<u32>(instance_id));
}

void release_memory_unit(void *, void *device) {
    delete static_cast<memory_unit *>(device);
}

void power_on_memory_unit(void *device) {
    auto &unit = *static_cast<memory_unit *>(device);
    unit.storage.enabled = unit.storage.connected;
}

void power_off_memory_unit(void *device) {
    auto &unit = *static_cast<memory_unit *>(device);
    unit.bus_reset();
    unit.storage.enabled = false;
}

attachment_endpoint_binding bind_memory_unit_endpoint(void *device) {
    return {.object = device, .operations = &memory_unit_operations};
}

void *bind_memory_unit_storage(void *device) {
    return &static_cast<memory_unit *>(device)->storage;
}
}
}

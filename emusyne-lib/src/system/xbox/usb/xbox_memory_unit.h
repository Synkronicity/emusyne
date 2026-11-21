#pragma once
#include "component/usb/device.h"
#include "helpers/hardware_catalog.h"
#include "helpers/physical_io.h"
#include <array>
#include <vector>

namespace XBOX::USB {
// An Xbox memory unit: an 8 MB flash card in a controller's expansion slot. It is a USB mass-storage
// function, class 08h, subclass 42h, bulk-only transport: a 31-byte command block on endpoint 2 OUT,
// the command's data on endpoint 1 IN or 2 OUT, then its 13-byte status on 1 IN. It answers the SCSI
// block commands over 512-byte sectors of its card.
struct memory_unit final : ::USB::device {
    static constexpr u32 sector_size = 512;
    static constexpr u64 card_size = static_cast<u64>(8) << 20;
    // A new card comes formatted: a FATX volume over the whole card, with 16 KB clusters, the FAT in
    // the page after the 4 KB superblock, then the root directory in cluster 1, empty. The Xbox's
    // driver gives the file system the card in 4 KB pages; it reads and writes 8 sectors at a time,
    // and the superblock counts a cluster in those: 4 of them.
    static constexpr u32 page_size = 4096, cluster_size = 4 * page_size, fat_offset = 0x1000, root_offset = 0x2000;
    std::array<u8, root_offset + cluster_size> formatted{};
    physical_io_device storage{};

    explicit memory_unit(u32 instance);
    [[nodiscard]] bool mounted() const;
    void bus_reset() override;
protected:
    u8 control_packet_size() const override { return 64; }
    std::span<const u8> descriptor(u8 type, u8 index) const override;
    bool request(const ::USB::setup_packet &setup, std::span<const u8> data, std::vector<u8> &reply) override;
    ::USB::handshake data_in(u8 endpoint, std::span<u8> data, u32 &count) override;
    ::USB::handshake data_out(u8 endpoint, std::span<const u8> data) override;
private:
    enum class phase : u8 { command, data_in, data_out, status };
    void execute(bool to_host);
    void store_written();
    // REQUEST SENSE reports this sense.
    void fail(u8 key, u8 code, u8 qualifier = 0);
    [[nodiscard]] u64 sectors() const;
    phase stage{phase::command};
    u32 tag{}, expected{}, residue{};
    u8 status{}; // the status block's: 0 passed, 1 failed, 2 phase error
    std::array<u8, 16> block{}; // the SCSI command
    std::vector<u8> buffer;
    u32 moved{};
    u64 write_at{};
    u32 write_bytes{};
    struct { u8 key{}, code{}, qualifier{}; } sense{};
};
struct endpoint_operations {};
inline constexpr endpoint_operations memory_unit_operations{};
namespace DEVICE {
void *create_memory_unit(void *context, device_instance_id instance_id);
void release_memory_unit(void *context, void *device);
void power_on_memory_unit(void *device);
void power_off_memory_unit(void *device);
attachment_endpoint_binding bind_memory_unit_endpoint(void *device);
void *bind_memory_unit_storage(void *device);
}
}

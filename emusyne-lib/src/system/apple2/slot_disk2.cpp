#include "apple2_bus.h"
#include "slot_disk2.h"

namespace apple2 {
namespace slot {

namespace
{

bool attach_drive(void *port_object, const attachment_endpoint_binding &endpoint) {
    return port_object && port_object == endpoint.object;
}

void detach_drive(void *port_object, const attachment_endpoint_binding &endpoint) {
}

}

disk2::disk2(core *bus, u32 slot_in)
    : iwm(bus, 2)
{
    slot_num = slot_in;
}

bool disk2::has_rom() const
{
    return !!rom.ptr;
}

u8 disk2::rom_read(u32 addr, u8 old_val)
{
    return rom.ptr ? rom.ptr[addr & rom.mask] : old_val;
}

u8 disk2::io_read(u32 addr, u8 old_val, bool has_effect)
{
    return static_cast<u8>(iwm.do_read(addr, 0xFF, old_val, has_effect));
}

void disk2::io_write(u32 addr, u8 val)
{
    iwm.do_write(addr, 0xFF, val);
}

void disk2::cycle()
{
    iwm.clock();
}

void disk2::reset()
{
    iwm.reset();
}

attachment_port_binding bind_drive_port(void *device, catalog_id port_id) {
    auto *card = static_cast<disk2 *>(device);
    APPLE_IWM::FDD<APPLE_IWM::apple2, core, floppy::apple2::DISC> *drive = nullptr;
    if (port_id == catalog_id{"drive.1"}) drive = &card->iwm.drive[0];
    if (port_id == catalog_id{"drive.2"}) drive = &card->iwm.drive[1];
    static constexpr attachment_port_operations operations{
        .attach = attach_drive,
        .detach = detach_drive,
    };
    return {
        .object = drive,
        .operations = drive ? &operations : nullptr,
    };
}

} }

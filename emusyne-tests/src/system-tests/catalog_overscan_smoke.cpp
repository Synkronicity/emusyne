// A mode's catalog overscan flag says what its display declares: a CRT with an overscan border. Every mode
// that constructs as an ordinary process is built (not run) and its main display read.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "helpers/hardware_catalog.h"
#include "helpers/hardware_configuration.h"
#include "helpers/hardware_session.h"
#include "helpers/machine_instance.h"
#include "helpers/physical_io.h"

int main() {
    const hardware_catalog &catalog = get_hardware_catalog();
    int checked = 0, failures = 0;
    for (const core_family_description *family : catalog.core_families()) {
        for (const core_mode_description &mode : family->modes) {
            // These run their CPU in a VM of the host's: their machines are not built here.
            if (mode.system == jsm::systems::XBOX || mode.system == jsm::systems::DREAMCAST || jsm::pc_system(mode.system))
                continue;
            machine_construction_request request;
            configuration_error error;
            if (!make_machine_construction_request(catalog, family->id, mode.id, {}, request, error)) {
                std::fprintf(stderr, "%.*s: %s\n", int(mode.id.value.size()), mode.id.value.data(), error.message.c_str());
                ++failures;
                continue;
            }
            std::unique_ptr<machine_instance> machine = construct_machine(request, error);
            if (!machine || !machine->devices) {
                std::fprintf(stderr, "%.*s: cannot construct: %s\n", int(mode.id.value.size()), mode.id.value.data(),
                             error.message.c_str());
                ++failures;
                continue;
            }
            const JSM_DISPLAY *display = nullptr;
            for (const physical_io_device *pio : machine->devices->physical_io_devices(HID_DISPLAY))
                if (!pio->display.auxiliary) { display = &pio->display; break; }
            if (!display) continue;
            const auto &o = display->pixelometry.overscan;
            const bool declared = display->kind == jsm::CRT && (o.left || o.right || o.top || o.bottom);
            if (declared != mode.overscan) {
                std::fprintf(stderr, "%.*s: the display %s an overscan border, the catalog says it %s\n",
                             int(mode.id.value.size()), mode.id.value.data(), declared ? "declares" : "declares no",
                             mode.overscan ? "has one" : "has none");
                ++failures;
            }
            ++checked;
        }
    }
    std::printf("catalog overscan: %d modes checked, %d failures\n", checked, failures);
    return failures ? 1 : 0;
}

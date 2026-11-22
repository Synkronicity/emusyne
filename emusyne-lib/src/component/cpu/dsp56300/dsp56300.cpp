#include "dsp56300.h"

namespace DSP56300 {
void core::reset() {
    const auto image = encoder_rom;
    const auto compiled = jit;
    const auto watching = observer;
    const auto counting = dma_counter;
    const auto skipping = skip_ac3_encoder;
    const auto y_image = y_rom_image;
    const u64 revision = program_revision;
    u8 *const kept_window = window, *const kept_unmapped = window_unmapped;
    const bool tried = window_tried;
    *this = core{model};
    encoder_rom = image;
    observer = watching;
    dma_counter = counting;
    skip_ac3_encoder = skipping;
    restore_encoder_rom();
    y_rom_image = y_image;
    if (y_rom_image) y_rom = *y_rom_image;
    program_revision = image ? revision + 1 : 0;
    window = kept_window;
    window_unmapped = kept_unmapped;
    window_tried = tried;
    jit = compiled;
    if (jit) jit_program_changed(~0u);
}
}

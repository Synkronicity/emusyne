#include <cmath>
#include <cstdio>

#include "component/audio/ymf262/ymf262.h"

namespace {
void write_reg(YMF262::core &chip, u8 bank, u8 reg, u8 value) {
    chip.write(bank * 2, reg);
    chip.write(bank * 2 + 1, value);
}

void program_operator(YMF262::core &chip, u8 bank, u8 offset) {
    write_reg(chip, bank, 0x20 + offset, 0x01);
    write_reg(chip, bank, 0x40 + offset, 0x00);
    write_reg(chip, bank, 0x60 + offset, 0xF4);
    write_reg(chip, bank, 0x80 + offset, 0x04);
}

u64 render_energy(YMF262::core &chip, u32 samples, bool &stereo_equal) {
    u64 energy = 0;
    stereo_equal = true;
    for (u32 sample = 0; sample < samples; ++sample) {
        f32 left, right;
        chip.generate(left, right);
        const i32 l = static_cast<i32>(left * 32768.0f);
        const i32 r = static_cast<i32>(right * 32768.0f);
        energy += static_cast<u64>(l * l) + static_cast<u64>(r * r);
        stereo_equal &= std::abs(l - r) <= 1;
    }
    return energy;
}
}

int main() {
    YMF262::core chip;

    // Canonical AdLib timer probe: timer 1 overflow raises timer A and IRQ status bits.
    write_reg(chip, 0, 4, 0x60);
    write_reg(chip, 0, 4, 0x80);
    const u8 status_before = chip.read(0);
    write_reg(chip, 0, 2, 0xFF);
    write_reg(chip, 0, 4, 0x21);
    chip.timer_overflow(0);
    const u8 status_after = chip.read(0);
    if ((status_before & 0xE0) != 0 || (status_after & 0xE0) != 0xC0) return 1;

    // OPL3 two-operator tone, routed to both outputs.
    chip.reset();
    write_reg(chip, 1, 5, 1);
    program_operator(chip, 0, 0); program_operator(chip, 0, 3);
    write_reg(chip, 0, 0xC0, 0x31);
    write_reg(chip, 0, 0xA0, 0x98); write_reg(chip, 0, 0xB0, 0x31);
    bool stereo_equal;
    const u64 two_op_energy = render_energy(chip, 4096, stereo_equal);
    if (two_op_energy < 100'000 || !stereo_equal) return 2;

    // Four-operator pairing must produce a live stream through channels 0+3.
    chip.reset();
    write_reg(chip, 1, 5, 1); write_reg(chip, 1, 4, 1);
    for (u8 offset : {u8(0), u8(3), u8(8), u8(11)}) program_operator(chip, 0, offset);
    write_reg(chip, 0, 0xC0, 0x30); write_reg(chip, 0, 0xC3, 0x31);
    write_reg(chip, 0, 0xA0, 0x98); write_reg(chip, 0, 0xB0, 0x31);
    write_reg(chip, 0, 0xA3, 0x98); write_reg(chip, 0, 0xB3, 0x31);
    const u64 four_op_energy = render_energy(chip, 4096, stereo_equal);
    if (four_op_energy < 100'000 || !stereo_equal) return 3;

    // Rhythm mode with bass drum, snare, tom, cymbal, and hi-hat keyed.
    chip.reset();
    for (u8 offset : {u8(16), u8(19), u8(17), u8(20), u8(18), u8(21)}) program_operator(chip, 0, offset);
    for (u8 channel = 6; channel < 9; ++channel) {
        write_reg(chip, 0, 0xA0 + channel, 0x80);
        write_reg(chip, 0, 0xB0 + channel, 0x11);
    }
    write_reg(chip, 0, 0xBD, 0x3F);
    const u64 rhythm_energy = render_energy(chip, 4096, stereo_equal);
    if (rhythm_energy < 100'000) return 4;

    std::printf("YMF262 integer smoke: timer=%02X two=%llu four=%llu rhythm=%llu\n",
                status_after, static_cast<unsigned long long>(two_op_energy),
                static_cast<unsigned long long>(four_op_energy), static_cast<unsigned long long>(rhythm_energy));
    return 0;
}

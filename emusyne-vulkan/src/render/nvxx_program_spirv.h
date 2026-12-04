#pragma once
#include <array>
#include <span>
#include <string_view>
#include <vector>
#include "helpers/int.h"

class nvxx_program_generator {
public:
    explicit nvxx_program_generator(std::span<const u32> skeleton);
    [[nodiscard]] bool usable() const { return good; }
    [[nodiscard]] std::vector<u32> module(std::span<const u32> words) const;

private:
    enum function : u32 {
        attribute, row, row_by_a0,
        mac_mul, mac_add, mac_mad, mac_dp3, mac_dph, mac_dp4, mac_dst, mac_min, mac_max, mac_slt, mac_sge, mac_arl,
        ilu_rcp, ilu_rcc, ilu_rsq, ilu_exp, ilu_log, ilu_lit, point_size,
        generated, functions
    };
    static constexpr u32 outputs = 9;
    std::span<const u32> skeleton;
    std::vector<u32> declarations;
    std::array<u32, functions> ids{};
    std::array<u32, outputs> output_ids{};
    std::array<u32, 3> parameters{};
    u32 type_float{}, type_vec4{}, type_uint{}, declarations_end{}, body{}, body_end{};
    bool good{};
};

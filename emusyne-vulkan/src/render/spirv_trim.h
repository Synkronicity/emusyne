#pragma once
#include <span>
#include <vector>
#include "helpers/int.h"

// A SPIR-V module with its specialization constants, 32-bit ones by SpecId, set: without the branches they decide
// against and the functions left uncalled. Empty where it could not be done.
std::vector<u32> spirv_trim(std::span<const u32> code, std::span<const u32> constants);

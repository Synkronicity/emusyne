#pragma once
#include <string>
#include <vector>

#include "helpers/int.h"

// A disc put together from files, each with its bytes from a place of its own on: what simplebuf8::map_layout maps as one piece of
// memory (a game's folder: emusyne-frontend's folder_disc). What lies between them reads as zeros.
struct disc_layout {
    // Every file begins at a multiple of this: the largest page a host has, so that each can be mapped where it lies.
    static constexpr u64 ALIGNMENT = 0x4000;
    struct file {
        u64 at{}, bytes{}; // (bytes: never 0)
        std::string path;
    };
    std::vector<u8> head; // the disc's first bytes, in no file
    std::vector<file> files; // by their places
    u64 bytes{};
};

#pragma once
#include "helpers/int.h"
#include <memory>
#include <string>

// A game disc's image as its plain bytes, whatever file holds them: an .iso as it is, or one compressed a block at
// a time, whose blocks it decompresses as they are read.
//   CCI (CCIM): 2048-byte blocks, each LZ4 or stored; split ones as NAME.1.cci, NAME.2.cci, ... each its own image.
//   CSO (CISO, version 1): blocks deflated (raw deflate) or stored.
//   ZSO (ZISO): CSO's layout with LZ4 blocks.
class disc_image {
public:
    virtual ~disc_image() = default;
    // The plain image's bytes.
    [[nodiscard]] virtual u64 size() const = 0;
    // From any thread, as many at once as like.
    virtual bool read(u64 offset, void *out, u64 bytes) const = 0;
    // Reads made to fill a cache, behind the machine's own.
    virtual void low_priority() const {}
    // "ISO", "CCI", "CSO" or "ZSO".
    [[nodiscard]] virtual const char *kind() const = 0;
};

std::unique_ptr<disc_image> open_disc_image(const char *path, std::string &error);
// Whether the name is a compressed image's (.cci, .cso, .zso): the extensions an Xbox disc may have besides .iso.
bool compressed_disc_name(const char *path);
// LZ4's block format into out; false unless it decodes exactly out_bytes. For tests.
bool lz4_block_decode(const u8 *in, u64 in_bytes, u8 *out, u64 out_bytes);

#pragma once
#include "helpers/int.h"
#include <memory>
#include <string>

struct disc_layout;

// A game disc's image as its plain bytes, whatever file holds them: an .iso as it is, or one compressed a block at
// a time, whose blocks it decompresses as they are read.
//   CCI (CCIM): 2048-byte blocks, each LZ4 or stored; split ones as NAME.1.cci, NAME.2.cci, ... each its own image.
//   CSO (CISO, version 1): blocks deflated (raw deflate) or stored.
//   ZSO (ZISO): CSO's layout with LZ4 blocks.
//   CHD (chdman createdvd): a DVD's 2048-byte sectors in hunks, each compressed (LZMA, deflate, Huffman, FLAC or
//   Zstandard), stored, or a copy of another; it carries "DVD " metadata. One of a CD's tracks is refused.
class disc_image {
public:
    virtual ~disc_image() = default;
    // The plain image's bytes.
    [[nodiscard]] virtual u64 size() const = 0;
    // From any thread, as many at once as like.
    virtual bool read(u64 offset, void *out, u64 bytes) const = 0;
    // Reads made to fill a cache, behind the machine's own.
    virtual void low_priority() const {}
    // Decompresses ahead of where it was last read, on a thread of its own, into memory of its own (`most_bytes` at
    // most). False when the system's cache of the file serves as well: a plain image, or a block one whose blocks are
    // quick to decompress again.
    virtual bool read_ahead(u64 most_bytes) const {
        (void)most_bytes;
        return false;
    }
    // Where its bytes are, for one that is files side by side (a folder's): none for the others.
    [[nodiscard]] virtual std::shared_ptr<const disc_layout> layout() const { return {}; }
    // "ISO", "CCI", "CSO", "ZSO", "CHD" or "folder".
    [[nodiscard]] virtual const char *kind() const = 0;
};

// What a .chd holds, by its metadata: a CD's tracks (or a GD-ROM's), a DVD, something else (a hard disk, a
// LaserDisc), or nothing that opens.
enum class chd_holds { unreadable, cd, dvd, other };
chd_holds chd_contents(const char *path);

std::unique_ptr<disc_image> open_disc_image(const char *path, std::string &error);
// Whether the name is a compressed image's (.cci, .cso, .zso): the extensions an Xbox disc may have besides .iso.
bool compressed_disc_name(const char *path);
// LZ4's block format into out; false unless it decodes exactly out_bytes. For tests.
bool lz4_block_decode(const u8 *in, u64 in_bytes, u8 *out, u64 out_bytes);

#pragma once

#include <functional>
#include <memory>
#include <string>

#include "helpers/buf.h"
#include "helpers/int.h"

// A folder of songs as an audio CD: a song a track, in the order of their file names, each as 44.1 kHz 16-bit stereo
// (CD-DA), for a drive that plays and rips CDs (the Xbox's).
namespace audio_cd {

// One song, as 44.1 kHz 16-bit stereo frames.
struct song_decoder {
    virtual ~song_decoder() = default;
    virtual u64 frames() const = 0;
    virtual bool seek(u64 frame) = 0;
    // Interleaved left and right; fewer than asked only at its end.
    virtual u64 read(i16 *out, u64 frames) = 0;
};
// A song for its file, or none, and why (error).
using opener = std::function<std::unique_ptr<song_decoder>(const std::string &path, std::string &error)>;

// WAV (PCM, 8 to 32 bits) and FLAC at 44.1 kHz, mono or stereo. The GUI's opener converts other rates and reads MP3.
std::unique_ptr<song_decoder> open_builtin(const std::string &path, std::string &error);

// The file names a folder's songs may have: .wav, .flac, .mp3.
bool is_song_name(const std::string &name);

// The folder's songs as a CD in mfs: up to 99 tracks and 99 minutes. A song no opener reads is passed over, and
// named in note; error when none is left.
bool from_folder(const std::string &folder, const opener &open, multi_file_set &mfs, std::string &error, std::string &note);

} // namespace audio_cd

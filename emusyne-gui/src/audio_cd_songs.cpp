#include "audio_cd_songs.h"

#include <filesystem>

#include "../vendor/miniaudio/miniaudio.h" // audiowrap.cpp holds the implementation

namespace {

// A song through miniaudio's decoder, converted to 44.1 kHz 16-bit stereo: WAV, FLAC and MP3 at any rate.
struct miniaudio_song final : audio_cd::song_decoder {
    ma_decoder decoder{};
    bool open = false;
    u64 count = 0;
    ~miniaudio_song() override {
        if (open) ma_decoder_uninit(&decoder);
    }
    u64 frames() const override { return count; }
    bool seek(u64 frame) override { return ma_decoder_seek_to_pcm_frame(&decoder, frame) == MA_SUCCESS; }
    u64 read(i16 *out, u64 wanted) override {
        ma_uint64 got = 0;
        if (ma_decoder_read_pcm_frames(&decoder, out, wanted, &got) != MA_SUCCESS && !got) return 0;
        return got;
    }
};

} // namespace

std::string &audio_cd_last_note() {
    static std::string note;
    return note;
}

std::unique_ptr<audio_cd::song_decoder> open_song_miniaudio(const std::string &path, std::string &error) {
    auto song = std::make_unique<miniaudio_song>();
    const ma_decoder_config config = ma_decoder_config_init(ma_format_s16, 2, 44100);
#if defined(_WIN32)
    const std::filesystem::path wide(std::u8string(path.begin(), path.end()));
    const ma_result opened = ma_decoder_init_file_w(wide.c_str(), &config, &song->decoder);
#else
    const ma_result opened = ma_decoder_init_file(path.c_str(), &config, &song->decoder);
#endif
    if (opened != MA_SUCCESS) {
        error = "it is not a WAV, FLAC or MP3 file the decoder reads";
        return nullptr;
    }
    song->open = true;
    ma_uint64 length = 0;
    if (ma_decoder_get_length_in_pcm_frames(&song->decoder, &length) != MA_SUCCESS || !length) {
        error = "its length cannot be read";
        return nullptr;
    }
    song->count = length;
    return song;
}

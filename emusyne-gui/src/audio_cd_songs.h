#pragma once

#include <memory>
#include <string>

#include "audio_cd_folder.h"

// The GUI's songs for an audio CD made of a folder: WAV, FLAC and MP3 at any rate, through miniaudio.
std::unique_ptr<audio_cd::song_decoder> open_song_miniaudio(const std::string &path, std::string &error);

// What the last folder made into a CD left out, or why none was made: for the window that put it in.
std::string &audio_cd_last_note();

#pragma once
#include "helpers/buf.h"
#include <string>

// Xbox and Xbox 360 game discs. The drive reads an authenticated disc's game partition: an XDVDFS
// volume whose descriptor, sector 32, carries "MICROSOFT*XBOX*MEDIA" at both ends. An XISO holds
// that partition alone; a full image (a Redump dump: XGD1, XGD2 or XGD3) holds the video partition
// first.

bool xiso_game_partition(const char *path, u64 &offset, u64 &length);
// Why the Xbox's drive does not take the file, a phrase for the user ("it is ..."); empty when it does.
std::string xiso_refusal(const char *path);
// A .chd an Xbox disc is in: a DVD's (chdman createdvd) holding the game partition.
bool xiso_chd(const char *path);
bool mfs_add_xiso_path(multi_file_set *ROMs, const char *path);
// A DVD-Video disc's image: a UDF volume (its NSR descriptor among sectors 16 to 31) with a VIDEO_TS directory.
bool dvd_video_image(const char *path);
// default.xbe's certificate gives the title, forty UTF-16 characters at most.
std::string xiso_title(const char *path);
// The certificate's title id (the number the disc's saves and quirks go by); 0 if none is found.
u32 xiso_title_id(const char *path);

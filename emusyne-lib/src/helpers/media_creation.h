#pragma once

#include <string>
#include <string_view>

#include "helpers/hardware_catalog.h"

bool create_blank_media_file(std::string_view path, const blank_media_profile_description &profile, std::string &error);

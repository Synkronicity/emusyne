#pragma once

#include <algorithm>

#include "physical_io.h"

struct display_scale {
    f64 x{1.0};
    f64 y{1.0};
};

inline display_scale display_scale_to_geometry(f64 pixel_width, f64 pixel_height,
    const JSM_DISPLAY_GEOMETRY &geometry) {
    if (pixel_width <= 0.0 || pixel_height <= 0.0) return {};

    f64 width = geometry.native_reference.width ? geometry.native_reference.width : pixel_width;
    f64 height = geometry.native_reference.height ? geometry.native_reference.height : pixel_height;
    const f64 aspect_width = geometry.physical_aspect_ratio.width;
    const f64 aspect_height = geometry.physical_aspect_ratio.height;
    if (aspect_width > 0.0 && aspect_height > 0.0) {
        const f64 target_aspect = aspect_width / aspect_height;
        if (geometry.aspect_anchor == DAA_X) {
            height = width / target_aspect;
        } else if (geometry.aspect_anchor == DAA_Y) {
            width = height * target_aspect;
        } else {
            const f64 pixel_aspect = width / height;
            if (pixel_aspect > target_aspect) height = width / target_aspect;
            else if (pixel_aspect < target_aspect) width = height * target_aspect;
        }
    }

    f64 minimum_scale = 1.0;
    if (geometry.native_minimum.width)
        minimum_scale = std::max(minimum_scale, geometry.native_minimum.width / width);
    if (geometry.native_minimum.height)
        minimum_scale = std::max(minimum_scale, geometry.native_minimum.height / height);
    return {
        .x = width * minimum_scale / pixel_width,
        .y = height * minimum_scale / pixel_height,
    };
}

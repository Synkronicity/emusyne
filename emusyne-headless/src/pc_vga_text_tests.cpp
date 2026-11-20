// Directed VGA checks: text scanout (clock width, CRTC geometry, line graphics, cursor) and
// CPU access to display memory (latches, odd/even, chain4, the ET4000 segment register).
#include "system/pc/pc_vga.h"

#include <cstdio>
#include <memory>
#include <vector>

namespace {
constexpr u8 guard = 0xa5;
unsigned checks{}, failures{};

void expect(bool condition, const char *description) {
    ++checks;
    if (!condition) {
        ++failures;
        std::fprintf(stderr, "VGA: %s\n", description);
    }
}

void mode3(PC::VGA &vga) {
    vga.crtc[1] = 79;       // 80 displayed characters
    vga.crtc[7] = 0x02;    // vertical display end bit 8
    vga.crtc[9] = 15;      // 16 scanlines per character
    vga.crtc[0x12] = 0x8f; // last visible scanline is 0x18f (400 lines)
    vga.crtc[0x13] = 40;   // 80-character row pitch in word units
    vga.crtc[0x0A] = 0x20; // disable cursor except in cursor checks
}

struct drawing {
    std::vector<u8> pixels;
    u32 width{}, height{}, stride{};
    [[nodiscard]] u8 at(u32 x, u32 y) const { return pixels[y * stride + x]; }
};

drawing draw(const PC::VGA &vga, bool cursor = false, u32 bounded_width = 0,
             u32 bounded_height = 0) {
    const u32 width = bounded_width ? bounded_width : vga.text_pixel_width();
    const u32 height = bounded_height ? bounded_height : vga.text_pixel_height();
    const u32 stride = width + 13;
    drawing result{std::vector<u8>((height + 1) * stride, guard), width, height, stride};
    vga.render_text(result.pixels.data(), stride, width, height, cursor);
    bool bounds_clean = true;
    for (u32 y = 0; y < height; ++y) {
        bounds_clean &= result.at(width - 1, y) != guard;
        for (u32 x = width; x < stride; ++x)
            bounds_clean &= result.at(x, y) == guard;
    }
    for (u32 x = 0; x < stride; ++x)
        bounds_clean &= result.at(x, height) == guard;
    expect(bounds_clean, "text scanout writes exactly its bounded visible rectangle");
    return result;
}

void glyph_and_line_graphics(PC::VGA &vga) {
    mode3(vga);
    vga.plane[0][0] = 0xc4;
    vga.plane[1][0] = 0x1e; // foreground 14, background 1
    vga.plane[2][0xc4 * 32] = 0x01; // glyph right edge lit
    vga.plane[0][1] = 'A';
    vga.plane[1][1] = 0x13; // foreground 3, background 1
    vga.plane[2]['A' * 32] = 0x80; // next glyph left edge lit

    vga.seq[1] = 1;
    vga.attr[0x10] = 0x04;
    expect(vga.text_cell_width() == 8 && vga.text_pixel_width() == 640 &&
           vga.text_pixel_height() == 400, "mode 3 CRTC reports 640x400 in 8-dot mode");
    auto eight = draw(vga);
    expect(eight.at(7, 0) == 14 && eight.at(8, 0) == 3 && eight.at(9, 0) == 1,
           "8-dot mode joins custom glyphs without an inserted pixel");

    vga.seq[1] = 0;
    vga.attr[0x10] = 0;
    expect(vga.text_cell_width() == 9 && vga.text_pixel_width() == 720,
           "Sequencer 9-dot mode reports a 720-pixel text row");
    auto nine_plain = draw(vga);
    expect(nine_plain.at(7, 0) == 14 && nine_plain.at(8, 0) == 1 && nine_plain.at(9, 0) == 3,
           "9-dot mode leaves pixel nine at background when line graphics is disabled");

    vga.attr[0x10] = 0x04;
    auto nine_lines = draw(vga);
    expect(nine_lines.at(7, 0) == 14 && nine_lines.at(8, 0) == 14 && nine_lines.at(9, 0) == 3,
           "line-graphics enable duplicates the C4 glyph edge into pixel nine");

    const u8 chars[] = {0xbf, 0xc0, 0xdf, 0xe0};
    for (u32 cell = 0; cell < 4; ++cell) {
        vga.plane[0][cell] = chars[cell];
        vga.plane[1][cell] = 0x27;
        vga.plane[2][chars[cell] * 32] = 0x01;
    }
    auto boundaries = draw(vga);
    expect(boundaries.at(8, 0) == 2 && boundaries.at(17, 0) == 7 &&
           boundaries.at(26, 0) == 7 && boundaries.at(35, 0) == 2,
           "only C0 through DF duplicate the ninth pixel");
}

void cursor_width(PC::VGA &vga) {
    mode3(vga);
    vga.attr[0x10] = 0;
    vga.plane[0][0] = 0;
    vga.plane[1][0] = 0x17;
    vga.plane[2][0] = 0;
    vga.plane[0][1] = 0;
    vga.plane[1][1] = 0x13;
    vga.crtc[0x0E] = vga.crtc[0x0F] = 0;
    vga.crtc[0x0A] = vga.crtc[0x0B] = 0; // cursor on scanline zero

    vga.seq[1] = 1;
    auto eight = draw(vga, true);
    expect(eight.at(0, 0) == 7 && eight.at(7, 0) == 7 && eight.at(8, 0) == 1 &&
           eight.at(7, 1) == 1, "8-dot cursor fills only its selected cell and scanline");

    vga.seq[1] = 0;
    auto nine = draw(vga, true);
    expect(nine.at(0, 0) == 7 && nine.at(8, 0) == 7 && nine.at(9, 0) == 1 &&
           nine.at(8, 1) == 1, "9-dot cursor fills pixel nine without touching next cell");
}

void cursor_shape(PC::VGA &vga) {
    mode3(vga);
    vga.seq[1] = 1;
    vga.plane[0][0] = 0;
    vga.plane[1][0] = 0x17;
    vga.crtc[0x0E] = vga.crtc[0x0F] = 0;

    vga.crtc[0x0A] = 14;
    vga.crtc[0x0B] = 1; // end line above the start line
    auto inverted = draw(vga, true);
    expect(inverted.at(0, 0) == 1 && inverted.at(0, 1) == 1 && inverted.at(0, 14) == 1 &&
           inverted.at(0, 15) == 1, "VGA draws no cursor when its end line precedes its start line");

    vga.crtc[0x0A] = 13;
    vga.crtc[0x0B] = 31; // end line below the 16-line cell
    auto tall = draw(vga, true);
    expect(tall.at(0, 12) == 1 && tall.at(0, 13) == 7 && tall.at(0, 15) == 7,
           "an end line past the cell draws the cursor to the cell's last line");

    vga.crtc[0x0A] = 16;
    vga.crtc[0x0B] = 20; // start line below the cell
    auto below = draw(vga, true);
    expect(below.at(0, 15) == 1, "a start line past the cell draws no cursor");
}

void fourteen_scanline_font(PC::VGA &vga) {
    mode3(vga);
    vga.seq[1] = 1;
    vga.crtc[9] = 13;       // 14 scanlines per character
    vga.crtc[0x12] = 0x5d; // last visible scanline 0x15d (350 lines)
    vga.plane[0][0] = 'X';
    vga.plane[1][0] = 0x17;
    vga.plane[2]['X' * 32 + 13] = 0x80;
    vga.plane[2]['X' * 32 + 14] = 0xff; // padding must not become a 15th scanline
    vga.plane[0][80] = 'Y';
    vga.plane[1][80] = 0x12;
    vga.plane[2]['Y' * 32] = 0x80;
    expect(vga.text_font_height() == 14 && vga.text_pixel_height() == 350,
           "CRTC registers report a 350-line text mode");
    auto image = draw(vga);
    expect(image.at(0, 13) == 7 && image.at(1, 13) == 1 &&
           image.at(0, 14) == 2 && image.at(1, 14) == 1,
           "row one starts at scanline 14 and skips glyph padding");
}

void columns_pitch_and_clipped_row(PC::VGA &vga) {
    mode3(vga);
    vga.seq[1] = 1;
    vga.crtc[1] = 39;       // 40 visible columns
    vga.crtc[9] = 13;       // 14-line font
    vga.crtc[7] = 0;
    vga.crtc[0x12] = 18;   // 19 visible scanlines: second row clipped to five
    vga.crtc[0x13] = 50;   // 100-character row pitch, not 40
    vga.plane[0][0] = 'P';
    vga.plane[1][0] = 0x13;
    vga.plane[2]['P' * 32] = 0x80;
    vga.plane[0][40] = 'W'; // wrong pitch: must not appear in the next row
    vga.plane[1][40] = 0x14;
    vga.plane[2]['W' * 32] = 0x80;
    vga.plane[0][100] = 'Q';
    vga.plane[1][100] = 0x17;
    vga.plane[2]['Q' * 32] = 0x80;
    expect(vga.text_columns() == 40 && vga.text_pixel_width() == 320 &&
           vga.text_pixel_height() == 19,
           "text dimensions follow CRTC columns and vertical display end");
    auto image = draw(vga);
    expect(image.at(0, 0) == 3 && image.at(0, 14) == 7 && image.at(1, 14) == 1,
           "second row starts from CRTC row pitch, not visible column count");

    // The scheduler may clip malformed CRTC dimensions to its output buffer.
    auto clipped = draw(vga, false, 8, 3);
    expect(clipped.at(0, 0) == 3 && clipped.at(7, 2) == 1,
           "bounded scanout draws only the supplied cell and scanlines");
}

void extreme_crtc_bounds(PC::VGA &vga) {
    mode3(vga);
    vga.crtc[1] = 255;
    vga.crtc[7] = 0x42;    // vertical display end bits 8 and 9
    vga.crtc[0x12] = 0xff; // 1024 visible scanlines
    u32 width, height;
    vga.seq[1] = 0;
    vga.bounded_text_dimensions(1024, 768, width, height);
    expect(width == 1017 && height == 768,
           "9-dot text dimensions clip to whole cells and surface height");
    draw(vga, false, width, height);
    vga.seq[1] = 1;
    vga.bounded_text_dimensions(1024, 768, width, height);
    expect(width == 1024 && height == 768,
           "8-dot text dimensions fill the bounded surface width exactly");
    draw(vga, false, width, height);
}

void gc_write(PC::VGA &vga, u8 index, u8 value) {
    vga.io_write(0x3CE, index);
    vga.io_write(0x3CF, value);
}

void odd_even_reads() {
    auto vga = std::make_unique<PC::VGA>();
    gc_write(*vga, 6, 0x0E); // text: B8000 map, odd/even chain
    for (u8 p = 0; p < 4; ++p) vga->plane[p][0] = static_cast<u8>(0x10 + p);
    expect(vga->mem_read(0xB8001) == 0x11, "odd/even: an odd address reads plane 1");
    expect(vga->latch[0] == 0x10 && vga->latch[1] == 0x11 && vga->latch[2] == 0x12 &&
           vga->latch[3] == 0x13, "odd/even: a read loads all four latches");
    gc_write(*vga, 4, 2);
    expect(vga->mem_read(0xB8000) == 0x12 && vga->mem_read(0xB8001) == 0x13,
           "odd/even: Read Map Select bit 1 selects planes 2 and 3");
}

void chain4_access() {
    auto vga = std::make_unique<PC::VGA>();
    vga->seq[4] = 0x0E;      // chain4
    vga->seq[2] = 0x0F;
    gc_write(*vga, 5, 0x40);
    gc_write(*vga, 6, 0x05); // graphics, A0000 64K map
    gc_write(*vga, 8, 0xFF);
    vga->mem_write(0xA0005, 0x77);
    expect(vga->plane[1][1] == 0x77 && vga->mem_read(0xA0005) == 0x77,
           "chain4: address bits 1:0 pick the plane for writes and reads");

    vga->plane[0][1] = 0x33;
    vga->seq[2] = 0x0E; // plane 0 masked off
    vga->mem_write(0xA0004, 0x55);
    expect(vga->plane[0][1] == 0x33 && vga->mem_read(0xA0004) == 0x33,
           "chain4: the map mask still gates the addressed plane");

    vga->seq[2] = 0x0F;
    vga->io_write(0x3CD, 0x11); // ET4000: read and write segment 1
    vga->mem_write(0xA0000, 0x99);
    expect(vga->plane[0][0x4000] == 0x99 && vga->plane[0][0] != 0x99 &&
           vga->mem_read(0xA0000) == 0x99, "chain4: the segment register selects the next 64K");
}

void et4000_segment_gate() {
    auto vga = std::make_unique<PC::VGA>();
    vga->seq[2] = 0x03;
    gc_write(*vga, 6, 0x0E); // text map: GC6 bit 3 set
    vga->io_write(0x3CD, 0x11);
    vga->mem_write(0xB8000, 'A');
    expect(vga->plane[0][0] == 'A' && vga->mem_read(0xB8000) == 'A',
           "the segment register is ignored while GC6 bit 3 is set");

    vga->seq[2] = 0x0F;
    gc_write(*vga, 5, 0x00);
    gc_write(*vga, 6, 0x05); // planar graphics at A0000: the segment applies
    gc_write(*vga, 8, 0xFF);
    vga->mem_write(0xA0000, 0x42);
    expect(vga->plane[0][0x10000] == 0x42, "planar: the segment register moves the window");

    vga->io_write(0x3D4, 0x36);
    vga->io_write(0x3D5, 0x10); // CRTC 36h bit 4: no banking
    vga->mem_write(0xA0000, 0x24);
    expect(vga->plane[0][0] == 0x24, "the segment register is ignored while CRTC 36h bit 4 is set");
}
} // namespace

int main() {
    auto vga = std::make_unique<PC::VGA>();
    glyph_and_line_graphics(*vga);
    cursor_width(*vga);
    cursor_shape(*vga);
    fourteen_scanline_font(*vga);
    columns_pitch_and_clipped_row(*vga);
    extreme_crtc_bounds(*vga);
    odd_even_reads();
    chain4_access();
    et4000_segment_gate();
    std::printf("VGA: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}

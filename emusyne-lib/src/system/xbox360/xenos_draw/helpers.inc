// RB_MODECONTROL's EDRAM modes (Xenia's ModeControl).
constexpr u32 MODE_COLOR_DEPTH = 4, MODE_DEPTH = 5, MODE_COPY = 6;
// VGT_DRAW_INITIATOR: the primitive (bits 0-5), where indices come from (6-7: 2 generated).
constexpr u32 SOURCE_DMA = 0, SOURCE_AUTO_INDEX = 2;
// Vertex formats (Xenia's VertexFormat) the renderer fetches.
constexpr u32 VF_8_8_8_8 = 6, VF_32_FLOAT = 36, VF_32_32_FLOAT = 37, VF_32_32_32_32_FLOAT = 38, VF_32_32_32_FLOAT = 57;

bool fail(char *why, size_t why_size, const char *what, u32 value) {
    std::snprintf(why, why_size, "Xenos draw: %s (%08x): not modelled yet", what, value);
    return false;
}

u32 swap(u32 v, u32 mode) {
    switch (mode & 3) {
        case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
        case 2: return std::byteswap(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

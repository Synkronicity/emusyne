namespace {

// PM4 type-3 opcodes (Xenia's xenos.h names, after AMD's).
enum : u32 {
    ME_INIT = 0x48, NOP = 0x10, INDIRECT_BUFFER = 0x3f, INDIRECT_BUFFER_PFD = 0x37, WAIT_FOR_IDLE = 0x26,
    WAIT_REG_MEM = 0x3c, REG_RMW = 0x21, REG_TO_MEM = 0x3e, MEM_WRITE = 0x3d, COND_WRITE = 0x45,
    EVENT_WRITE = 0x46, EVENT_WRITE_SHD = 0x58, EVENT_WRITE_EXT = 0x5a, EVENT_WRITE_ZPD = 0x5b,
    DRAW_INDX = 0x22, DRAW_INDX_2 = 0x36, VIZ_QUERY = 0x23, SET_CONSTANT = 0x2d, SET_CONSTANT2 = 0x55,
    SET_SHADER_CONSTANTS = 0x56, LOAD_ALU_CONSTANT = 0x2f, IM_LOAD = 0x27, IM_LOAD_IMMEDIATE = 0x2b,
    INVALIDATE_STATE = 0x3b, CONTEXT_UPDATE = 0x5e, INTERRUPT = 0x54, SET_BIN_MASK = 0x50, SET_BIN_SELECT = 0x51,
    SET_BIN_MASK_LO = 0x60, SET_BIN_MASK_HI = 0x61, SET_BIN_SELECT_LO = 0x62, SET_BIN_SELECT_HI = 0x63,
};

// An endian mode's swap (Xenia's GpuSwap).
u32 gpu_swap(u32 v, u32 mode) {
    switch (mode & 3) {
        case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
        case 2: return std::byteswap(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

// SET_CONSTANT's and LOAD_ALU_CONSTANT's types: where each starts in the register file.
bool constant_base(u32 type, u32 &base) {
    static constexpr u32 bases[] = {0x4000, 0x4800, 0x4900, 0x4908, 0x2000}; // ALU, fetch, bool, loop, registers
    if (type >= 5) return false;
    base = bases[type];
    return true;
}

} // namespace

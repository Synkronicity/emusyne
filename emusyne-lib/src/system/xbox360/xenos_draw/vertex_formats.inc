bool vertex_format_known(u32 f) {
    // Xenia's VertexFormat numbers (xenos.vert's xenos_vertex_fetch decodes each): 8:8:8:8, the
    // packed 2:10:10:10, 10:11:11 and 11:11:10, 16:16 and 16:16:16:16 (integer and half float), the
    // whole 32-bit integers, and the 32-bit floats.
    switch (f) {
        case VF_8_8_8_8: case 7: case 16: case 17: case 25: case 26: case 31: case 32: case 33: case 34: case 35:
        case VF_32_FLOAT: case VF_32_32_FLOAT: case VF_32_32_32_32_FLOAT: case VF_32_32_32_FLOAT: return true;
        default: return false;
    }
}

// Whether every vertex fetch's index is the vertex's own: r0.x as the vertex shader starts
// (xenos_shader_spirv.cpp), nothing written to it before the fetch, and no fetch in a loop (a later
// iteration's may follow a write). Then a draw's fetches reach only its index range of each buffer.
bool fetches_by_vertex_index(const UCODE::program &p, u64 met) {
    bool intact = true;
    u32 depth = 0;
    for (const auto &st : p.steps) {
        if (!UCODE::runs(st, met)) continue;
        switch (st.what) {
            case UCODE::step::kind::vertex_fetch:
                if (!intact || depth || st.vfetch.src_reg != 0 || st.vfetch.src_component != 0) return false;
                if (st.vfetch.dst_reg == 0 && st.vfetch.dst_swizzle[0] != UCODE::KEEP) intact = false;
                break;
            case UCODE::step::kind::texture_fetch:
                if (st.tfetch.dst_reg == 0 && st.tfetch.dst_swizzle[0] != UCODE::KEEP) intact = false;
                break;
            case UCODE::step::kind::alu:
                if (!st.op.exporting && ((st.op.vector_dest == 0 && (st.op.vector_mask & 1)) || (st.op.scalar_dest == 0 && (st.op.scalar_mask & 1))))
                    intact = false;
                break;
            case UCODE::step::kind::loop_start: ++depth; break;
            case UCODE::step::kind::loop_end: --depth; break;
            case UCODE::step::kind::export_end:
            case UCODE::step::kind::save_predicate: break;
        }
    }
    return true;
}

// YUV-data converter (sec. 3.8): stream YUV420/422 macroblocks from system RAM, output YUV422 texels into
// VRAM at TA_YUV_TEX_BASE (the pixel_format 3 layout sample_texture reads: even px [Y|U], odd [Y|V]).
void core::yuv_dma(u32 src_addr, u32 len) {
    const u8 *src = static_cast<u8 *>(bus->RAM);
    const u32 mb_bytes = ((TA_YUV_TEX_CTRL >> 24) & 1) ? 512u : 384u; // 420 = 384, 422 = 512
    for (u32 i = 0; i < len; i++) {
        yuv_buf[yuv_buf_len++] = src[((src_addr + i) & 0xFFFFFF)];
        if (yuv_buf_len >= mb_bytes) {
            yuv_emit_macroblock();
            yuv_buf_len = 0;
        }
    }
}

// CPU/SQ path: the guest writes YUV macroblock data directly into the input FIFO (0x10800000-0x10FFFFFF)
// instead of DMAing it. Stream the written bytes (LE) through the same accumulator as yuv_dma. Rune Jade's
// Sofdec FMV feeds the converter this way; without it the writes were dropped -> no YUV_DMA irq -> hang.
void core::yuv_fifo_write(u64 val, u8 size) {
    const u32 mb_bytes = ((TA_YUV_TEX_CTRL >> 24) & 1) ? 512u : 384u;
    for (u32 b = 0; b < size; b++) {
        yuv_buf[yuv_buf_len++] = static_cast<u8>(val >> (b * 8));
        if (yuv_buf_len >= mb_bytes) {
            yuv_emit_macroblock();
            yuv_buf_len = 0;
        }
    }
}

void core::yuv_emit_macroblock() {
    const u32 form = (TA_YUV_TEX_CTRL >> 24) & 1; // 0 = YUV420, 1 = YUV422
    const u32 u_mbs = (TA_YUV_TEX_CTRL & 0x3F) + 1; // grid width
    const u32 v_mbs = ((TA_YUV_TEX_CTRL >> 8) & 0x3F) + 1; // grid height
    const u32 tex_w = u_mbs * 16; // YUV422 texture width in pixels
    const u32 mb_x = yuv_mb % u_mbs, mb_y = yuv_mb / u_mbs;
    const u32 base = TA_YUV_TEX_BASE & 0x7FFFFF;
    const u32 first = ((mb_y * 16) * tex_w + (mb_x * 16)) * 2;
    const u32 last = ((mb_y * 16 + 15) * tex_w + (mb_x * 16 + 15)) * 2 + 1;
    touch_linear(base + first, base + last + 1);
    for (u32 py = 0; py < 16; py++) {
        for (u32 px = 0; px < 16; px++) {
            u32 Y, U, V;
            if (form == 0) { // YUV420: U[8x8] V[8x8] then Y as four 8x8 blocks Y0/Y1/Y2/Y3 (sec. 3.8.1)
                u32 uv_index = (py >> 1) * 8 + (px >> 1);
                u32 yblk = ((py >> 3) * 2 + (px >> 3)) * 64; // Y0=TL, Y1=TR, Y2=BL, Y3=BR
                U = yuv_buf[uv_index];
                V = yuv_buf[64 + uv_index];
                Y = yuv_buf[128 + yblk + (py & 7) * 8 + (px & 7)];
            } else { // YUV422: U0 V0 Y0 Y1 U1 V1 Y2 Y3, each 8x8 (sec. 3.8.1)
                u32 half_base = (py >> 3) * 256, block_row = py & 7, uv_index = block_row * 8 + (px >> 1);
                U = yuv_buf[half_base + uv_index];
                V = yuv_buf[half_base + 64 + uv_index];
                Y = yuv_buf[half_base + 128 + (px >> 3) * 64 + block_row * 8 + (px & 7)];
            }
            u16 texel = static_cast<u16>((Y << 8) | ((px & 1) ? V : U));
            u32 off = ((mb_y * 16 + py) * tex_w + (mb_x * 16 + px)) * 2;
            cW16(RAM, (base + off) & 0x7FFFFF, texel);
        }
    }
    // Invalidate the texcache over this macroblock. The converter writes VRAM behind the CPU's back, so
    // without this the renderer keeps serving the texture it decoded before any video arrived -- an FMV
    // shows as a solid black quad on the HW renderer while the SW rasterizer (which samples VRAM live)
    // plays it fine. Bounding-box, and page granularity is 4KB anyway, so over-marking costs nothing.
    mark_vram_written((base + first) & 0x7FFFFF, last - first + 1);
    if (++yuv_mb >= u_mbs * v_mbs) { // sec. 3.8: full grid output -> reset to base + interrupt
        yuv_mb = 0;
        bus->sb.raise_interrupt(hirq_YUV_DMA, 200);
    }
}

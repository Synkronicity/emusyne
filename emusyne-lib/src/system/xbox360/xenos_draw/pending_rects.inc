strip_place place_strip(std::span<const pending_surface> pending, const pending_surface &p) {
    // A tiled surface of 4-byte texels lies in memory by whole 32x32 tiles of 4 KB, row by row, and a texel's place in its tile
    // hangs on its x and y within the tile alone: an address whole tiles past a surface's is its texel (32 * tx, 32 * ty).
    strip_place at;
    if (!p.picture || !p.pitch) return at;
    const u32 across = (p.pitch + 31) / 32;
    for (const auto &q : pending) {
        if (!q.picture || q.hollow || q.begin >= p.begin || q.pitch != p.pitch || q.endian != p.endian || q.is_float != p.is_float || q.depth != p.depth ||
            q.swap != p.swap || q.source != p.source || ((p.begin - q.begin) & 4095) || (at.of && q.begin >= at.of - 1))
            continue;
        const u32 tiles = (p.begin - q.begin) >> 12, x = tiles % across * 32, y = tiles / across * 32;
        if (x + p.rect_x + p.rect_w <= q.pitch && y + p.rect_y + p.rect_h <= q.height) at = {q.begin + 1, x, y};
    }
    return at;
}

static void add_rect(pending_surface &to, u32 x, u32 y, u32 w, u32 h, u32 end) {
    // One within another adds nothing, and those within it go: a game that resolves a whole surface and then small parts of it again,
    // more of them than the list holds, had the whole one dropped as the oldest, and its texture made from the bytes (Far Cry 3).
    const auto within = [](const std::array<u16, 4> &a, const std::array<u16, 4> &b) {
        return a[0] >= b[0] && a[1] >= b[1] && a[0] + a[2] <= b[0] + b[2] && a[1] + a[3] <= b[1] + b[3];
    };
    const std::array<u16, 4> own{static_cast<u16>(x), static_cast<u16>(y), static_cast<u16>(w), static_cast<u16>(h)};
    to.rects_end = std::max(to.rects_end, end);
    if (std::any_of(to.rects.begin(), to.rects.begin() + to.rects_n, [&](const auto &r) { return within(own, r); })) return;
    to.rects_n = static_cast<u8>(std::remove_if(to.rects.begin(), to.rects.begin() + to.rects_n, [&](const auto &r) { return within(r, own); }) - to.rects.begin());
    if (to.rects_n == to.rects.size()) {
        std::copy(to.rects.begin() + 1, to.rects.end(), to.rects.begin());
        --to.rects_n;
    }
    to.rects[to.rects_n++] = own;
}

static void drop_rects(pending_surface &q, u32 begin, u32 end) {
    if (q.begin < end && q.rects_end > begin) q.rects_n = 0, q.rects_end = 0;
}

void note_rects(std::vector<pending_surface> &pending, pending_surface &p, const strip_place &strip) {
    // The end of the rectangle's last tile, of 4 KB: `end` may be its whole last band's.
    const u32 written = p.begin + ((((p.rect_y + p.rect_h - 1) >> 5) * ((p.pitch + 31) / 32) + ((p.rect_x + p.rect_w - 1) >> 5) + 1) << 12);
    const auto one_picture = [&](const pending_surface &q) {
        return p.picture && q.picture && q.begin == p.begin && q.pitch == p.pitch && q.height == p.height && q.endian == p.endian &&
               q.is_float == p.is_float && q.depth == p.depth && q.swap == p.swap;
    };
    pending_surface *prior = nullptr, *whole = nullptr;
    for (auto &q : pending) {
        if (q.begin == p.begin) prior = &q;
        if (strip.of && q.begin == strip.of - 1) whole = q.picture && !q.hollow ? &q : nullptr;
    }
    for (auto &q : pending)
        if (&q != whole && !one_picture(q)) drop_rects(q, p.begin, p.end);
    if (whole) {
        add_rect(*whole, strip.x + p.rect_x, strip.y + p.rect_y, p.rect_w, p.rect_h, written);
        whole->unlike |= p.unlike;
    }
    p.rects_n = 0, p.rects_end = 0;
    if (prior && one_picture(*prior)) p.rects = prior->rects, p.rects_n = prior->rects_n, p.rects_end = prior->rects_end, p.unlike |= prior->unlike, p.mixed |= prior->mixed;
    if (p.picture) add_rect(p, p.rect_x, p.rect_y, p.rect_w, p.rect_h, written);
}

void written_over(std::vector<pending_surface> &pending, u32 begin, u32 end) {
    for (auto &q : pending) drop_rects(q, begin, end);
}

bool rects_cover(const pending_surface &q, u32 width, u32 height) {
    // Their union over [0, width) x [0, height): each cell between their edges covered.
    std::array<u32, 18> xs{}, ys{};
    u32 nx = 0, ny = 0;
    xs[nx++] = 0, xs[nx++] = width, ys[ny++] = 0, ys[ny++] = height;
    for (u32 i = 0; i < q.rects_n; ++i) {
        const auto &r = q.rects[i];
        xs[nx++] = std::min<u32>(r[0], width), xs[nx++] = std::min<u32>(r[0] + r[2], width);
        ys[ny++] = std::min<u32>(r[1], height), ys[ny++] = std::min<u32>(r[1] + r[3], height);
    }
    std::sort(xs.begin(), xs.begin() + nx);
    std::sort(ys.begin(), ys.begin() + ny);
    for (u32 i = 0; i + 1 < nx; ++i) {
        if (xs[i] == xs[i + 1]) continue;
        for (u32 j = 0; j + 1 < ny; ++j) {
            if (ys[j] == ys[j + 1]) continue;
            const u32 cx = xs[i], cy = ys[j];
            if (std::none_of(q.rects.begin(), q.rects.begin() + q.rects_n, [&](const auto &r) {
                    return cx >= r[0] && cx < u32{r[0]} + r[2] && cy >= r[1] && cy < u32{r[1]} + r[3];
                }))
                return false;
        }
    }
    return true;
}

bool rest_is_anothers(std::span<const pending_surface> pending, const pending_surface &q) {
    if (q.mixed || !q.pitch || !q.height) return false;
    const auto tiles = [](const pending_surface &p) { return u64{(p.pitch + 31) / 32} * ((p.height + 31) / 32); }; // (4 KB each, of 4-byte texels)
    const u64 end = q.begin + (tiles(q) << 12);
    const pending_surface *under = nullptr;
    for (const auto &p : pending)
        if (p.begin != q.begin && p.begin < end && p.end > q.begin && (!under || p.serial > under->serial)) under = &p;
    if (!under || under->hollow || under->exported || under->mixed || under->serial >= q.serial || under->begin >= q.begin || under->end < end) return false;
    const pending_surface &u = *under;
    return !u.rect_x && !u.rect_y && u.rect_w >= u.pitch && u.rect_h >= u.height && (u.pitch != q.pitch || u.end - u.begin != tiles(u) << 12);
}

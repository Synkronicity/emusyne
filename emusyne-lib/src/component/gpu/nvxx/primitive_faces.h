#pragma once
#include "helpers/int.h"

namespace NVxx {
// The triangles of a BEGIN of `count` vertices, in the card's order: face(a, b, c, provoking), with `provoking` the
// vertex a flat face takes its colors from (SET_PROVOKING_VERTEX 1: the first of the primitive, 0: the last). A
// polygon takes its first vertex's, and a quad, of a strip too, its last one's whatever that setting (a console, Quad_Flat_First),
// which its first half as the card cuts it lacks. Of a flat one in the draw's own order (flat_quads::in_order) that half has
// the quad's first vertex, whose shader hands on the color three vertices on (nvxx.vert); others are cut the other way.
enum class flat_quads : u8 { none, in_order, cut };
template<class Face> inline void primitive_faces(u32 prim, u32 count, bool first, flat_quads flat, Face &&face) {
    switch (prim) {
        case 5: for (u32 i = 0; i + 2 < count; i += 3) face(i, i + 1, i + 2, first ? i : i + 2); break;
        case 6: for (u32 i = 0; i + 2 < count; ++i)
                    if (i & 1) face(i + 1, i, i + 2, first ? i : i + 2); else face(i, i + 1, i + 2, first ? i : i + 2);
                break;
        case 7: for (u32 i = 1; i + 1 < count; ++i) face(0, i, i + 1, first ? i : i + 1); break;
        case 10: for (u32 i = 1; i + 1 < count; ++i) face(0, i, i + 1, 0); break;
        case 8: for (u32 i = 0; i + 3 < count; i += 4) {
                    if (flat == flat_quads::in_order) {
                        face(i, i + 1, i + 2, i);
                        face(i, i + 2, i + 3, i + 3);
                        continue;
                    }
                    if (flat == flat_quads::cut) {
                        face(i, i + 1, i + 3, i + 3);
                        face(i + 1, i + 2, i + 3, i + 3);
                        continue;
                    }
                    face(i, i + 1, i + 2, first ? i : i + 2);
                    face(i, i + 2, i + 3, first ? i : i + 3);
                }
                break;
        case 9: for (u32 i = 0; i + 3 < count; i += 2) {
                    if (flat == flat_quads::in_order) {
                        face(i, i + 1, i + 2, i);
                        face(i + 1, i + 3, i + 2, i + 3);
                        continue;
                    }
                    if (flat == flat_quads::cut) {
                        face(i, i + 1, i + 3, i + 3);
                        face(i, i + 3, i + 2, i + 3);
                        continue;
                    }
                    face(i, i + 1, i + 2, first ? i : i + 2);
                    face(i + 1, i + 3, i + 2, first ? i + 1 : i + 3);
                }
                break;
        default: break;
    }
}

inline u32 primitive_triangles(u32 prim, u32 count) {
    switch (prim) {
        case 5: return count / 3;
        case 6: case 7: case 10: return count >= 2 ? count - 2 : 0;
        case 8: return count / 4 * 2;
        case 9: return count >= 4 ? ((count - 4) / 2 + 1) * 2 : 0;
        default: return 0;
    }
}

inline bool triangle_family(u32 prim) { return prim >= 5 && prim <= 7; }
}

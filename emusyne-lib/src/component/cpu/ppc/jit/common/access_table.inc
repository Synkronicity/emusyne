struct access {
    u32 size{};
    bool sign{}, rev{}, store{}, ds{}, indexed{}, update{};
};
bool access_of(op_id id, access &k) {
    struct row { op_id id; u32 size; bool sign, rev, store, ds, indexed, update; };
    static constexpr row rows[] = {
        {op_id::lbz, 1, false, false, false, false, false, false}, {op_id::lbzu, 1, false, false, false, false, false, true},
        {op_id::lbzx, 1, false, false, false, false, true, false}, {op_id::lbzux, 1, false, false, false, false, true, true},
        {op_id::lhz, 2, false, false, false, false, false, false}, {op_id::lhzu, 2, false, false, false, false, false, true},
        {op_id::lhzx, 2, false, false, false, false, true, false}, {op_id::lhzux, 2, false, false, false, false, true, true},
        {op_id::lha, 2, true, false, false, false, false, false}, {op_id::lhau, 2, true, false, false, false, false, true},
        {op_id::lhax, 2, true, false, false, false, true, false}, {op_id::lhaux, 2, true, false, false, false, true, true},
        {op_id::lwz, 4, false, false, false, false, false, false}, {op_id::lwzu, 4, false, false, false, false, false, true},
        {op_id::lwzx, 4, false, false, false, false, true, false}, {op_id::lwzux, 4, false, false, false, false, true, true},
        {op_id::lwa, 4, true, false, false, true, false, false}, {op_id::lwax, 4, true, false, false, false, true, false},
        {op_id::lwaux, 4, true, false, false, false, true, true},
        {op_id::ld, 8, false, false, false, true, false, false}, {op_id::ldu, 8, false, false, false, true, false, true},
        {op_id::ldx, 8, false, false, false, false, true, false}, {op_id::ldux, 8, false, false, false, false, true, true},
        {op_id::lhbrx, 2, false, true, false, false, true, false}, {op_id::lwbrx, 4, false, true, false, false, true, false},
        {op_id::ldbrx, 8, false, true, false, false, true, false},
        {op_id::stb, 1, false, false, true, false, false, false}, {op_id::stbu, 1, false, false, true, false, false, true},
        {op_id::stbx, 1, false, false, true, false, true, false}, {op_id::stbux, 1, false, false, true, false, true, true},
        {op_id::sth, 2, false, false, true, false, false, false}, {op_id::sthu, 2, false, false, true, false, false, true},
        {op_id::sthx, 2, false, false, true, false, true, false}, {op_id::sthux, 2, false, false, true, false, true, true},
        {op_id::stw, 4, false, false, true, false, false, false}, {op_id::stwu, 4, false, false, true, false, false, true},
        {op_id::stwx, 4, false, false, true, false, true, false}, {op_id::stwux, 4, false, false, true, false, true, true},
        {op_id::std, 8, false, false, true, true, false, false}, {op_id::stdu, 8, false, false, true, true, false, true},
        {op_id::stdx, 8, false, false, true, false, true, false}, {op_id::stdux, 8, false, false, true, false, true, true},
        {op_id::sthbrx, 2, false, true, true, false, true, false}, {op_id::stwbrx, 4, false, true, true, false, true, false},
        {op_id::stdbrx, 8, false, true, true, false, true, false},
    };
    for (const row &r : rows)
        if (id == r.id) {
            k = {r.size, r.sign, r.rev, r.store, r.ds, r.indexed, r.update};
            return true;
        }
    return false;
}

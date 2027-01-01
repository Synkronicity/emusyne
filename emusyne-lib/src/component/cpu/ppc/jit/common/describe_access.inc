bool describe_access(u32 op, access_desc &d) {
    const op_entry *e = PPC::decode(op);
    access k;
    if (!e || !access_of(e->id, k)) return false;
    d = {k.size, k.sign, k.rev, k.store, k.ds, k.indexed, k.update};
    return true;
}

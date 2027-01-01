// A VMX op the interpreter's handler may run from native code: computation only (not a load or a
// store, not mtvscr, which changes the context; not the D3D packs, whose unknown types stop).
bool pure_vmx(std::string_view n) {
    if (n.empty() || n[0] != 'v') return false;
    return n.substr(0, 4) != "vpkd" && n.substr(0, 5) != "vupkd";
}

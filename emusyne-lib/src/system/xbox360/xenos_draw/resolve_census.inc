// XBOX360_RESOLVE_CENSUS_AT=address: only that address's resolves and reads, a line a frame
// (census_tokens, gathered here and by the command processor, printed by it).
// "all": every address a resolve wrote (census_dests), each read as address:path.
u32 census_at = [] {
    const char *e = test_env("XBOX360_RESOLVE_CENSUS_AT");
    return !e ? 0u : std::strcmp(e, "all") == 0 ? ~0u : static_cast<u32>(std::strtoul(e, nullptr, 16));
}();
std::vector<std::string> census_tokens;
std::set<u32> census_dests;

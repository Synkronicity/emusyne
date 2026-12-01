#pragma once

struct window_context;

struct context_set : policy_context_set {
    std::vector<window_context *> all;
    window_context *current{};
    u32 token_clock{};
    u64 clock{};
    u8 *window_pool{};
    u8 *read_window{};
    u8 *write_window{};
    u32 *physical_page{};
    u32 *mapped_linear_page{};
    u8 *mapping_flags{};
    u8 *listed_page{};
    u32 mapped_linear_pages{};
    u32 *alias_head{}, *alias_next{}, *alias_prev{}, *alias_listed{};
    std::vector<u8> write_alias_possible;
};
static context_set g_context_set;

struct window_geometry : policy_geometry {
    u64 window_bytes{};
    u64 window_span{};
    u64 window_pool_bytes{};
    size_t window_leading_guard{};
};
static window_geometry g_geometry;

struct window_context : policy_context {
    u64 key{~0ull};
    u32 token{};
    u8 *pool{}, *read{}, *write{};
    u32 *physical_page{}, *mapped_linear_page{};
    u8 *mapping_flags{}, *listed_page{};
    u32 *alias_head{}, *alias_next{}, *alias_prev{}, *alias_listed{};
    u32 mapped_linear_pages{};
    u64 last_use{};
    u8 *dispatch{};
    std::unordered_map<u32, u32> dispatch_pages;
    struct dispatch_alias_page {
        u32 physical_page{};
        std::vector<dispatch_publication> published;
    };
    std::unordered_map<u32, dispatch_alias_page> dispatch_alias_pages;
};

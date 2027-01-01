// The resolves not in RAM yet that this capture sees, and the renderer's textures as counted
// (capture sets them).
std::span<const pending_surface> unsettled;
// The same list with what is worked out from it (pending_list: its slim copies, the granules it covers); null: none pending.
const pending_list *unsettled_list{};
const std::vector<pending_list::slim> no_slims;
const std::vector<pending_list::slim> &slims() { return unsettled_list ? unsettled_list->slims() : no_slims; }
// False: nothing pending reaches into [from, to) (exact); true: something may.
bool pending_covers(u64 from, u64 to) { return unsettled_list && unsettled_list->covers(from, to); }
bool unsettled_unkept{}; // any of them not kept on the GPU
u64 unkept_lo{}, unkept_hi{}; // the span of those
const std::atomic<u64> *kept_bitmap{};

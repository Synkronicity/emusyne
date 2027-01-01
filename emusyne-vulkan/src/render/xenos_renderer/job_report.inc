void xenos_renderer::job_ended(u64 ns) {
    static const u64 limit = [] {
        const char *e = test_env("XBOX360_JOB_MS");
        return (e ? std::strtoull(e, nullptr, 0) : 100) * 1'000'000ull;
    }();
    if (!limit || ns < limit || job_lines >= 2000) return;
    ++job_lines;
    char stamp[16];
    wall_stamp(stamp);
    const job_account &j = job_now;
    const u64 known = j.fence_ns + j.parts_ns + j.results_ns + j.built_ns + j.waited_ns + j.moment_ns + j.state_ns + j.helpers_ns;
    const auto ms = [](u64 t) { return static_cast<double>(t) / 1e6; };
    std::fprintf(stderr,
                 "[xenos] %s a render job took %.0f ms: %.0f ms for the GPU to end %u earlier batches (interpreted draws in them at cost %llu, in %u "
                 "further parts), %.0f ms for its own earlier parts, %.0f ms taking results into RAM; %.0f ms building %u pipelines here, %.0f ms "
                 "waiting for %u, %.0f ms in %u moments for pipelines a compile thread had (%u ended without), %.0f ms for %u of the interpreter's "
                 "states; %.0f ms for the textures' helpers; the rest %.0f ms. %u commands, %u draws by the interpreter at cost %llu in %u further parts, %u "
                 "too costly for it, %u left out. Its phases: %.0f ms before recording, %.0f ms textures, %.0f ms looking ahead for pipelines, %.0f ms "
                 "for %u a thread had in some ms, %.0f ms passes and draws, %.0f ms making %u pipelines for copies between targets\n",
                 stamp, ms(ns), ms(j.fence_ns), j.fences, static_cast<unsigned long long>(j.fence_cost), j.fence_parts, ms(j.parts_ns), ms(j.results_ns),
                 ms(j.built_ns), j.built, ms(j.waited_ns), j.waited, ms(j.moment_ns), j.moments, j.moments_without, ms(j.state_ns), j.states,
                 ms(j.helpers_ns), ms(ns > known ? ns - known : 0), j.commands, j.interpreted, static_cast<unsigned long long>(j.cost), j.parts, j.costly,
                 j.left_out, ms(j.before_ns), ms(j.textures_ns), ms(j.ahead_ns), ms(j.settle_ns), j.settled, ms(j.draws_ns), ms(j.copies_ns), j.copies);
}

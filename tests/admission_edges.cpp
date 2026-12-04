#include <cstdint>

namespace {
thread_local std::uint64_t edges;
}

extern "C" void __sanitizer_cov_trace_pc_guard_init(std::uint32_t* begin, std::uint32_t* end) {
    while (begin != end)
        *begin++ = 1;
}

extern "C" void __sanitizer_cov_trace_pc_guard(std::uint32_t*) {
    ++edges;
}

std::uint64_t admission_edges() {
    return edges;
}

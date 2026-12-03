#include <cstddef>
#include <cstdint>
#include <cstring>

// Keep this sink in a separate translation unit so the mixer benchmark cannot
// optimize away unobserved output writes. It samples a few deterministic slots
// while the separate consumer-copy mode still measures a full 3,840-byte copy.
extern "C" __declspec(noinline) uint64_t audio_mixer_benchmark_consume_samples(
    const float* samples, size_t count) noexcept {
    if (!samples || count == 0) return 0;
    constexpr size_t indices[] = {0, 127, 239, 480, 719, 959};
    uint64_t hash = 1469598103934665603ULL;
    for (const size_t index : indices) {
        if (index >= count) continue;
        uint32_t bits = 0;
        std::memcpy(&bits, samples + index, sizeof(bits));
        hash ^= bits;
        hash *= 1099511628211ULL;
    }
    return hash;
}

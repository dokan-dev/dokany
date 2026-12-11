// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dokan_bench {

// Deterministic SplitMix64 generator producing identical sequences across
// compilers and standard libraries (unlike std::uniform_int_distribution).
class SplitMix64 {
 public:
  explicit constexpr SplitMix64(uint64_t seed) noexcept : state_(seed) {}

  constexpr uint64_t Next() noexcept {
    uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }

  // Returns a uniform index in [0, bound). Returns 0 if bound <= 1.
  constexpr uint64_t NextBounded(uint64_t bound) noexcept {
    if (bound <= 1U) {
      return 0U;
    }
    const uint64_t threshold = (0ULL - bound) % bound;
    for (;;) {
      const uint64_t r = Next();
      if (r >= threshold) {
        return r % bound;
      }
    }
  }

  void FillBytes(uint8_t *dst, size_t size) noexcept {
    size_t offset = 0;
    while (offset + sizeof(uint64_t) <= size) {
      const uint64_t word = Next();
      std::memcpy(dst + offset, &word, sizeof(word));
      offset += sizeof(uint64_t);
    }
    if (offset < size) {
      const uint64_t tail = Next();
      std::memcpy(dst + offset, &tail, size - offset);
    }
  }

 private:
  uint64_t state_;
};

// Derives an independent stream seed from a base seed and two salt integers.
constexpr uint64_t DeriveSeed(uint64_t base_seed, uint64_t salt_a,
                              uint64_t salt_b = 0) noexcept {
  SplitMix64 mix(base_seed ^ (salt_a * 0x9E3779B97F4A7C15ULL) ^
                 (salt_b * 0xBF58476D1CE4E5B9ULL));
  return mix.Next();
}

}  // namespace dokan_bench

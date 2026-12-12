#pragma once
#include <cstdint>

class NoiseOscillator {
 private:
  uint32_t counter = 0;

  static inline float randomHash(uint32_t x) noexcept {
    x ^= x >> 16;
    x *= 0x45d9f3b;
    x ^= x >> 16;
    x *= 0x45d9f3b;
    x ^= x >> 16;

    // Maps [0, 2^32 - 1] to [0.0f, 1.0f]
    return (static_cast<float>(x) * 0x1.0p-32f);
  }

 public:
  NoiseOscillator() = default;

  void setSeed(uint32_t newSeed) noexcept {
    // Scramble the seed once
    newSeed ^= newSeed >> 16;
    newSeed *= 0x85ebca6b;
    newSeed ^= newSeed >> 13;
    counter = newSeed;
  }

  inline float nextSample() noexcept {
    return (randomHash(counter++) * 2.0f) - 1.0f;
  }

  inline float nextUnipolar() noexcept {
    return randomHash(counter++);
  }
};

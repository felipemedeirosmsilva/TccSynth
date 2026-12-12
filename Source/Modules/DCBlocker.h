#pragma once

#include <array>
#include <cmath>

class DCBlocker {
 public:
  // ------ Exposed Parameters ------ //
  float cutoffFreq = 5.f;

  explicit DCBlocker() {
    updateParams();
  }

  void setSampleRate(float newSampleRate) {
    sampleRate = newSampleRate;
    updateParams();
  }

  void updateParams() {
    if (sampleRate <= 0.0f) return;

    constexpr float cascadeCorrection = 0.5098245f;  // sqrt(2^(1/3) - 1)
    const float stageCutoff = cutoffFreq / cascadeCorrection;

    constexpr float twoPi = 6.2831853f;
    const float rc = 1.0f / (twoPi * stageCutoff);
    const float dt = 1.0f / sampleRate;

    // Standard discrete-time RC high-pass coefficient: alpha = RC / (RC + dt)
    alpha = rc / (rc + dt);

    reset();
  }

  void reset() {
    x1.fill(0.0f);
    y1.fill(0.0f);
  }

  // TRC Filter
  inline float nextSample(float input) {
    float sig = input;

    for (int stage = 0; stage < 3; ++stage) {
      // y[n] = alpha * (y[n-1] + x[n] - x[n-1])
      float out = alpha * (y1[stage] + sig - x1[stage]);

      // Prevent denormal CPU spikes during silence
      if (std::abs(out) < 1.0e-15f) {
        out = 0.0f;
      }

      x1[stage] = sig;
      y1[stage] = out;
      sig = out;
    }

    return sig;
  }

 private:
  float sampleRate = 44100.0f;
  float alpha = 0.995f;
  std::array<float, 3> x1{0.0f, 0.0f, 0.0f};
  std::array<float, 3> y1{0.0f, 0.0f, 0.0f};
};

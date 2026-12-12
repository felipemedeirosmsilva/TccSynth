#pragma once

#include <JuceHeader.h>

#include <cstdint>

#include "SynthParams.h"
#include "Voice.h"

constexpr int MAX_VOICES = 8;
const float POLY_ATTENUATION = 1.0f / sqrt(MAX_VOICES);

void protectYourEars(float* buffer, int sampleCount);

class Synth {
 public:
  void allocateResources(double sampleRateNew, int samplesPerBlock);
  void deallocateResources();

  void reset();
  void updateVoicesParams();

  // ------ Per sample ------ //
  void render(float** outputBuffers, int sampleCount);

  // ------ MIDI ------ //
  void receiveMidi(uint8_t data0, uint8_t data1, uint8_t data2);

  SynthParams p;

 private:
  int polyphony = 8;
  Voice voices[MAX_VOICES];

  int controlCounter = 1;  // Keeps track of when the LFO should update

  // ------ MIDI ------ //
  void controlChange(uint8_t data1, uint8_t data2);
  void noteOn(float note, float velocity);
  void noteOff(float note);

  // ------ Polyphony Stuff ------ //
  int findNewVoice(float note) const;
  // Reset unused voices when polyphony changes and update its params
  void setPolyphony(int newVoiceCount);
};
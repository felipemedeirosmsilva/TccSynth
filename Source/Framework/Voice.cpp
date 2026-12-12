#include "Voice.h"

#include <JuceHeader.h>

#include <algorithm>
#include <cmath>

#include "../Constants.h"
#include "../Utils.h"

namespace {
inline float applyShapeDeadZone(float s) {
  // Remaps the raw shape parameter so a perfect saw exists in a small window
  // around zero, and the morph ramps in smoothly outside it.
  //
  //   |shape| <= 0.05       -> 0 (perfect saw)
  //   0.05 < |shape| < 0.25 -> cubic Hermite ramp
  //   |shape| >= 0.25       -> input unchanged
  //
  // Cubic Hermite matches value and slope at both endpoints, so there is no
  // audible kick-in at ±0.05 or at ±0.25.
  constexpr float deadZone = 0.05f;
  constexpr float rampEnd = 0.25f;
  constexpr float rampWidth = rampEnd - deadZone;

  const float a = std::abs(s);
  if (a <= deadZone) return 0.0f;
  if (a >= rampEnd) return s;

  const float sign = (s > 0.0f) ? 1.0f : -1.0f;
  const float t = (a - deadZone) / rampWidth;
  const float t2 = t * t;
  const float t3 = t2 * t;

  // Cubic Hermite: f(0)=0, f(1)=rampEnd, f'(0)=0, f'(1)=rampWidth
  const float h = (-2.0f * t3 + 3.0f * t2) * rampEnd + (t3 - t2) * rampWidth;

  return sign * h;
}
}  // namespace

void Voice::reset() {
  note = 0;
  velocityNorm = 0.0f;
  osc1period = 0.0f;
  osc2period = 0.0f;
  pitchModOctaves = 0.0f;

  filter.reset();
  dcBlocker.reset();

  envAmp.reset();
  envFilter.reset();
  envMod.reset();

  envAmpOut = 0.0f;
  envFilterOut = 0.0f;
  envModOut = 0.0f;

  lfo1Out = 0.0f;
  lfo2Out = 0.0f;
}

// ------ Parameter Stuff ------ //
void Voice::importParams(const SynthParams& newParams) {
  p = newParams;
}

void Voice::updateStaticParams() {
  // --- Oscillators ---
  osc1period = periodFromNote(note, p.osc1.semitones, p.osc1.cents);
  osc1ShapeSmoother.setTargetValue(applyShapeDeadZone(p.osc1.shapePct * 0.01f));
  osc1VolSmoother.setTargetValue(p.osc1.volPct * 0.01f);
  // osc1.shape modulated in updateControlRate

  osc2period = periodFromNote(note, p.osc2.semitones, p.osc2.cents);
  osc2ShapeSmoother.setTargetValue(applyShapeDeadZone(p.osc2.shapePct * 0.01f));
  osc2VolSmoother.setTargetValue(p.osc2.volPct * 0.01f);
  // osc2.shape modulated in updateControlRate

  // --- Filter ---
  filterCutoffSmoother.setTargetValue(p.filter.cutoffHz);
  filterResSmoother.setTargetValue(p.filter.resonancePct * 0.01f);

  envFilter.attackMs = p.filter.attackSecs * 1000;
  envFilter.decayMs = p.filter.decaySecs * 1000;
  envFilter.sustain = p.filter.sustainFctr;
  envFilter.releaseMs = p.filter.releaseSecs * 1000;
  envFilter.updateParams();

  // --- Amp ---
  ampVolSmoother.setTargetValue(p.amp.volPct * 0.01f);
  envAmp.velocitySens = p.amp.velSensPct * 0.01f;
  envAmp.attackFromZero = p.amp.doAttackFromZero;

  envAmp.attackMs = p.amp.attackSecs * 1000;
  envAmp.decayMs = p.amp.decaySecs * 1000;
  envAmp.sustain = p.amp.sustainFctr;
  envAmp.releaseMs = p.amp.releaseSecs * 1000;
  envAmp.updateParams();

  // --- Mod Envelope ---
  envMod.attackMs = p.modEnv.attackSecs * 1000;
  envMod.decayMs = p.modEnv.decaySecs * 1000;
  envMod.sustain = p.modEnv.sustainFctr;
  envMod.releaseMs = p.modEnv.releaseSecs * 1000;
  envMod.updateParams();

  // --- LFOs ---
  lfo1.freq = p.lfo1.hz;
  lfo1.shape = p.lfo1.waveformId;
  lfo1.keytrig = p.lfo1.doKeytrig;
  lfo1VolSmoother.setTargetValue(p.lfo1.volPct * 0.01f);
  lfo1.updateParams();

  lfo2.freq = p.lfo2.hz;
  lfo2.shape = p.lfo2.waveformId;
  lfo2.keytrig = p.lfo2.doKeytrig;
  lfo2VolSmoother.setTargetValue(p.lfo2.volPct * 0.01f);
  lfo2.updateParams();

  // --- Global ---

  if (p.global.glideSecs != oldGlideSecs) {
    const float savedCurrent = pitchSmoother.getCurrentValue();
    const float savedTarget = pitchSmoother.getTargetValue();
    pitchSmoother.reset(sampleRate, p.global.glideSecs);
    pitchSmoother.setCurrentAndTargetValue(savedCurrent);  // restore position
    pitchSmoother.setTargetValue(savedTarget);             // restore destination
    oldGlideSecs = p.global.glideSecs;
  }

  // Used to tune the keytracked filter to same hz as oscillators
  // 20.0f is the lowest filter cutoff, make sure to update it
  // if ParamaterList changes
  trackingCallibration = p.global.tuningA4Hz / (20.0f * std::exp2(69.0f / 12.0f));
}

// ------ ------ ------ //
void Voice::setSeeds(int seed) {
  // LFO phase
  lfo1.setPhase(randomHash(seed));
  // Offset so no two voices have same seed
  lfo2.setPhase(randomHash(seed + 128));

  // Noise
  noiseOsc.setSeed(seed * 982931);
}

void Voice::setSampleRate(float newSampleRate) {
  sampleRate = newSampleRate;

  // Control-rate smoothers — consumed in updateControlRate / advanceLfos
  const float controlRate = newSampleRate / static_cast<float>(CONTROL_RATE_SAMPLES);
  ampVolSmoother.reset(controlRate, 0.010f);
  osc1VolSmoother.reset(controlRate, 0.010f);
  osc2VolSmoother.reset(controlRate, 0.010f);
  osc1ShapeSmoother.reset(controlRate, 0.010f);
  osc2ShapeSmoother.reset(controlRate, 0.010f);
  filterCutoffSmoother.reset(controlRate, 0.020f);
  filterResSmoother.reset(controlRate, 0.010f);
  lfo1VolSmoother.reset(controlRate, 0.010f);
  lfo2VolSmoother.reset(controlRate, 0.010f);

  pitchSmoother.reset(sampleRate, p.global.glideSecs);

  ampVolSmoother.setCurrentAndTargetValue(p.amp.volPct * 0.01f);
  osc1VolSmoother.setCurrentAndTargetValue(p.osc1.volPct * 0.01f);
  osc2VolSmoother.setCurrentAndTargetValue(p.osc2.volPct * 0.01f);
  osc1ShapeSmoother.setCurrentAndTargetValue(applyShapeDeadZone(p.osc1.shapePct * 0.01f));
  osc2ShapeSmoother.setCurrentAndTargetValue(applyShapeDeadZone(p.osc1.shapePct * 0.01f));
  filterCutoffSmoother.setCurrentAndTargetValue(p.filter.cutoffHz);
  filterResSmoother.setCurrentAndTargetValue(p.filter.resonancePct * 0.01f);
  lfo1VolSmoother.setCurrentAndTargetValue(p.lfo1.volPct * 0.01f);
  lfo2VolSmoother.setCurrentAndTargetValue(p.lfo2.volPct * 0.01f);

  filter.setSampleRate(newSampleRate);
  dcBlocker.setSampleRate(newSampleRate);
  lfo1.setSampleRate(newSampleRate);
  lfo2.setSampleRate(newSampleRate);
  envAmp.setSampleRate(newSampleRate);
  envFilter.setSampleRate(controlRate);
  envMod.setSampleRate(controlRate);
}

// ------ Control Rate ------ //

void Voice::advanceLfos() {
  lfo1.amplitude = lfo1VolSmoother.getNextValue();
  lfo2.amplitude = lfo2VolSmoother.getNextValue();
  lfo1Out = lfo1.nextSample();
  lfo2Out = lfo2.nextSample();
}

void Voice::advanceModEnvs() {
  envFilterOut = envFilter.nextSample();
  envModOut = envMod.nextSample();
}

void Voice::applyModulations() {
  // --- Advance base-value smoothers ---
  const float ampVolBase = ampVolSmoother.getNextValue();
  const float osc1VolBase = osc1VolSmoother.getNextValue();
  const float osc2VolBase = osc2VolSmoother.getNextValue();
  const float osc1ShapeBase = osc1ShapeSmoother.getNextValue();
  const float osc2ShapeBase = osc2ShapeSmoother.getNextValue();
  const float cutoffBase = filterCutoffSmoother.getNextValue();
  const float resonanceBase = filterResSmoother.getNextValue();

  // --- Osc 1 shape ---
  const float osc1ShapeModSum = (p.modEnv.shape1Pct * envModOut +
                                 p.lfo1.shape1Pct * lfo1Out +
                                 p.lfo2.shape1Pct * lfo2Out +
                                 p.vel.shape1Pct * velocityNorm) *
                                0.01f;
  osc1.shape = std::clamp(osc1ShapeBase + osc1ShapeModSum, -1.0f, 1.0f);
  osc1.amplitude = osc1VolBase;  // Not modualted, kept here for consistency

  // --- Osc 2 shape + volume ---
  const float osc2ShapeModSum = (p.modEnv.shape2Pct * envModOut +
                                 p.lfo2.shape2Pct * lfo2Out +
                                 p.vel.shape2Pct * velocityNorm) *
                                0.01f;
  const float osc2VolModSum = p.modEnv.osc2VolPct * 0.01f * envModOut;

  osc2.shape = std::clamp(osc2ShapeBase + osc2ShapeModSum, -1.0f, 1.0f);
  osc2.amplitude = std::clamp(osc2VolBase + osc2VolModSum, 0.0f, 1.0f);

  // --- Filter cutoff + resonance ---
  const float k = p.filter.keytrackPct * 0.01f;
  const float cutoffKeytracked = cutoffBase * std::exp2(k * note / 12.0f) * trackingCallibration;

  const float cutoffModSum = (p.filter.envAmountHz * envFilterOut +
                              p.lfo1.cutoffHz * lfo1Out +
                              p.lfo2.cutoffHz * lfo2Out +
                              p.vel.cutoffHz * velocityNorm);
  const float resonanceModSum = p.vel.resonancePct * 0.01f * envModOut;

  filter.cutoffFreq = std::clamp(cutoffKeytracked + cutoffModSum, 20.0f, 20000.0f);
  filter.resonance = std::clamp(resonanceBase + resonanceModSum, 0.0f, 1.0f);

  filter.updateParams();

  // --- Amp volume ---
  amp.volume = ampVolBase;

  // --- Voice pitch ---
  constexpr float LFO_OCT_PER_UNIT = 0.001667f;
  constexpr float ENV_OCT_PER_UNIT = 0.01f;
  pitchModOctaves =
      p.lfo1.voiceFreqPct * LFO_OCT_PER_UNIT * lfo1Out +
      p.lfo2.voiceFreqPct * LFO_OCT_PER_UNIT * lfo2Out +
      p.modEnv.voiceFreqPct * ENV_OCT_PER_UNIT * envModOut;
}

void Voice::tickControlRate() {
  // DO even in inactive voices
  advanceLfos();
  advanceModEnvs();

  if (isActive()) {
    applyModulations();
  }
}

// ------ Note lifecycle ------ //
void Voice::startNote(float newNote, float newVelocity) {
  note = newNote;
  velocityNorm = newVelocity / 127.0f;
  envAmp.velocityNorm = velocityNorm;

  // Prevent retrigger without release from retriggering
  // Might happen if it receives two MIDI note ons witohut a note off in between
  if (envAmp.isReleased()) {
    pitchSmoother.setCurrentAndTargetValue(note);
    if (p.osc1.doKeytrig) osc1.setPhase(0.0f);
    if (p.osc2.doKeytrig) osc2.setPhase(0.0f);
    if (lfo1.keytrig) lfo1.setPhase(0.0f);
    if (lfo2.keytrig) lfo2.setPhase(0.0f);
  } else {
    pitchSmoother.setTargetValue(note);  // Glide = Fingered portamento
  }

  envAmp.start();
  envFilter.start();
  envMod.start();

  applyModulations();
}

void Voice::release() {
  envAmp.release();
  envFilter.release();
  envMod.release();
}

// ------ Every Sample ------ //
float Voice::render() {
  const float note = pitchSmoother.getNextValue();

  osc1period = periodFromNote(note, p.osc1.semitones, p.osc1.cents);
  osc2period = periodFromNote(note, p.osc2.semitones, p.osc2.cents);

  // If pitchRatio = 1, then frequency doesnt change from midi note's
  const float pitchRatio = std::exp2(pitchModOctaves);

  // phaseInc = 1 * pitchRatio / osc1period; where 1 is a full cycle
  osc1.phaseInc = pitchRatio / osc1period;
  osc2.phaseInc = pitchRatio / osc2period;

  float oscMix = osc1.nextSample() + osc2.nextSample() + noiseOsc.nextSample() * 0.1f;
  oscMix = oscMix;

  float filterOut = dcBlocker.nextSample(filter.nextSample(oscMix));

  envAmpOut = envAmp.nextSample();

  float ampOut = amp.nextSample(filterOut, (envAmpOut - ((lfo1Out + 1.f) * p.lfo1.ampVolPct * 0.002f)));

  return ampOut;
}

// ------ Envelope getters ------ //
bool Voice::isAttack() const {
  return envAmp.isAttack();
}

bool Voice::isActive() const {
  return envAmp.isActive();
}

// ------ Helpers ------ //
float Voice::periodFromNote(float note, float semitones, float cents) const {
  const float semitonesFromA4 = (note - 69.0f) + semitones + (cents / 100.0f);
  const float noteFrequencyHz = p.global.tuningA4Hz * std::exp2(semitonesFromA4 / 12.0f);

  return sampleRate / noteFrequencyHz;
}

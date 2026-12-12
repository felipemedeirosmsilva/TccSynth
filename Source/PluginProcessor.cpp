#include "PluginProcessor.h"

#include <JucePluginDefines.h>
#include <math.h>

#include "PluginEditor.h"

// Constructor
TccSynthAudioProcessor::TccSynthAudioProcessor()
#ifndef JucePlugin_PreferredChannelConfigurations
    : AudioProcessor(BusesProperties()
#if !JucePlugin_IsMidiEffect
#if !JucePlugin_IsSynth
                         .withInput("Input", juce::AudioChannelSet::stereo(), true)
#endif
                         .withOutput("Output", juce::AudioChannelSet::stereo(), true)
#endif
      )
#endif
{
  // All parameter construction, registration and casting is done by
  // ParameterHandler's own constructor.

  // Initialize CC pending array: -1 = "no pending update"
  for (auto& a : pendingCC) a.store(-1.0f);

  setupCCMapping();
}

void TccSynthAudioProcessor::setupCCMapping() {
  for (const auto& e : CCtable) {
    if (e.cc < 0 || e.cc > 127) continue;  // skip placeholders
    if (e.paramId == nullptr || e.paramId[0] == '\0') continue;
    if (auto* p = params.apvts.getParameter(e.paramId)) {
      ccParamMap[e.cc] = p;
      ccIsBool[e.cc] = (dynamic_cast<juce::AudioParameterBool*>(p) != nullptr);
    } else {
      DBG("setupCCMapping: parameter not found: " << e.paramId);
    }
  }
}

// Destructor
// TccSynthAudioProcessor::~TccSynthAudioProcessor() = default;

// ------ Plugin Settings ------ //
const juce::String TccSynthAudioProcessor::getName() const { return JucePlugin_Name; }

bool TccSynthAudioProcessor::acceptsMidi() const {
#if JucePlugin_WantsMidiInput
  return true;
#else
  return false;
#endif
}

bool TccSynthAudioProcessor::producesMidi() const {
#if JucePlugin_ProducesMidiOutput
  return true;
#else
  return false;
#endif
}

bool TccSynthAudioProcessor::isMidiEffect() const {
#if JucePlugin_IsMidiEffect
  return true;
#else
  return false;
#endif
}

double TccSynthAudioProcessor::getTailLengthSeconds() const { return 0.0; }

// ------ Programs (presets) ------ //
int TccSynthAudioProcessor::getNumPrograms() { return 1; }
int TccSynthAudioProcessor::getCurrentProgram() { return 0; }
void TccSynthAudioProcessor::setCurrentProgram(int) {}
const juce::String TccSynthAudioProcessor::getProgramName(int) { return {}; }
void TccSynthAudioProcessor::changeProgramName(int, const juce::String&) {}

// ------ ------ ------ //
void TccSynthAudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock) {
  synth.allocateResources(sampleRate, samplesPerBlock);

  // Force a full parameter push on the first processBlock, so the synth
  // starts with the correct values rather than its hardcoded defaults.
  params.parametersChanged.store(true);

  lastTimestampMs = 0.0;

  startTimerHz(60);
}

void TccSynthAudioProcessor::releaseResources() {
  stopTimer();
  synth.deallocateResources();
}

#ifndef JucePlugin_PreferredChannelConfigurations
bool TccSynthAudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const {
#if JucePlugin_IsMidiEffect
  juce::ignoreUnused(layouts);
  return true;
#else
  if (layouts.getMainOutputChannelSet() != juce::AudioChannelSet::mono() &&
      layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo())
    return false;
#if !JucePlugin_IsSynth
  if (layouts.getMainOutputChannelSet() != layouts.getMainInputChannelSet())
    return false;
#endif
  return true;
#endif
}
#endif

// ------ Audio Processing ------ //
void TccSynthAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer,
                                          juce::MidiBuffer& midiMessages) {
  juce::ScopedNoDenormals noDenormals;

  // Clear any output channels that don't have input data.
  for (auto i = getTotalNumInputChannels(); i < getTotalNumOutputChannels(); ++i)
    buffer.clear(i, 0, buffer.getNumSamples());

  // Apply parameter changes once per block, before rendering.
  bool expected = true;
  if (params.parametersChanged.compare_exchange_strong(expected, false)) {
    params.applyToSynth(synth);  // Takes values and writes to synth
    synth.updateVoicesParams();  // From synth to voices
  }

  // Get write pointers for the synth's output. The synth works in-place
  // on the buffer.
  float* outputBuffers[2] = {nullptr, nullptr};
  outputBuffers[0] = buffer.getWritePointer(0);
  if (getTotalNumOutputChannels() > 1)
    outputBuffers[1] = buffer.getWritePointer(1);

  // Render audio and dispatch MIDI.
  splitBufferByEvents(buffer, midiMessages);
}

void TccSynthAudioProcessor::handleMIDI(uint8_t data0, uint8_t data1, uint8_t data2) {
  constexpr int BANK_SWITCH_CC = 97;
  constexpr int RELATIVE_CC_START = 100;
  constexpr int RELATIVE_CC_END = 107;
  constexpr int CCS_PER_BANK = RELATIVE_CC_END - RELATIVE_CC_START + 1;

  // Print out the MIDI message:
  // char s[64];
  // uint8_t status = data0 & 0xF0;         // Upper nibble (command)
  // uint8_t channel = (data0 & 0x0F) + 1;  // Lower nibble (1-16)

  // if (status == 0xB0) {
  //   snprintf(s, sizeof(s), "CC | Ch:%d Num:%d Val:%d (%02hhX %02hhX %02hhX)",
  //            channel, data1, data2, data0, data1, data2);
  // } else {
  //   snprintf(s, sizeof(s), "Ch:%d (%02hhX %02hhX %02hhX)",
  //            channel, data0, data1, data2);
  // }

  juce::MidiMessage msg(data0, data1, data2);

  if (msg.isController()) {
    // Get timestamp in ms since previous CC message
    const double currentTimestampMs = juce::Time::getMillisecondCounterHiRes();
    deltaMs[deltaHistoryIdx] = (lastTimestampMs > 0.0) ? (currentTimestampMs - lastTimestampMs) : 0.0;
    deltaHistoryIdx = (deltaHistoryIdx + 1) % DELTA_HISTORY_SIZE;
    lastTimestampMs = currentTimestampMs;

    if (msg.getControllerNumber() == BANK_SWITCH_CC) {
      int ccVal = msg.getControllerValue();
      if (ccVal >= 1) {
        bank = ccVal - 1;
      }
    }

    // CC mapped to a parameter -> store pending value, consume the message.
    // Unmapped CCs fall through to synth.receiveMidi (no-op today, useful later).
    const int cc = data1 & 0x7F;
    const int value = data2 & 0x7F;
    if (cc >= RELATIVE_CC_START && cc <= RELATIVE_CC_END) {
      // Binary offset
      int CCid = (cc - RELATIVE_CC_START) + bank * CCS_PER_BANK;

      if (value > 64) {
        nudgeParameter(CCtable[CCid].cc, +1, deltaMs);
      } else if (value < 64) {
        nudgeParameter(CCtable[CCid].cc, -1, deltaMs);
      }
    } else {
      // All other CCs: absolute
      if (ccIsBool[cc]) {
        pendingCC[cc].store(value >= 64 ? 1.0f : 0.0f);
      } else {
        float normalizedVal = value <= 64 ? value / 128.0f : 0.5f + (value - 64) / 126.0f;
        DBG(normalizedVal);
        pendingCC[cc].store(normalizedVal);
      }
    }
    return;
  }

  synth.receiveMidi(data0, data1, data2);
}

void TccSynthAudioProcessor::nudgeParameter(int cc, int steps, std::array<double, DELTA_HISTORY_SIZE>& deltaMs) {
  if (cc < 0 || cc > 127 || steps == 0) return;
  auto* baseParam = ccParamMap[cc];
  if (baseParam == nullptr) return;

  float baseNorm = pendingCC[cc].load();
  if (baseNorm < 0.0f) baseNorm = baseParam->getValue();

  if (ccIsBool[cc]) {
    const float newVal = std::clamp(baseNorm + (steps > 0 ? 1.0f : -1.0f), 0.0f, 1.0f);
    pendingCC[cc].store(newVal);
    return;
  }

  constexpr float STEP_MIN = 1.f / 200.f;
  constexpr float STEP_MAX = 1.f / 40.f;
  constexpr float SLOW_THRESH_MS = 120.0f;
  constexpr float FAST_THRESH_MS = 10.0f;

  // If the most recent tick happened after a pause, reset the buffer so we start slow
  const size_t lastIdx = (deltaHistoryIdx + DELTA_HISTORY_SIZE - 1) % DELTA_HISTORY_SIZE;
  if (deltaMs[lastIdx] <= 0.0 || deltaMs[lastIdx] > SLOW_THRESH_MS)
    deltaMs.fill(SLOW_THRESH_MS);

  double sum = 0.0;
  for (double dt : deltaMs)
    sum += dt;

  const double avgDeltaMs = sum / static_cast<double>(DELTA_HISTORY_SIZE);

  // Normalize avgDeltaMs to 0.0 - 1.0, apply quadratic curve, and scale step
  const float k = std::fmax(0.0f, std::fmin(1.0f, static_cast<float>((SLOW_THRESH_MS - avgDeltaMs) / (SLOW_THRESH_MS - FAST_THRESH_MS))));

  const float NORM_STEP = std::round((STEP_MIN + (STEP_MAX - STEP_MIN) * (k * k)) / STEP_MIN) * STEP_MIN;

  DBG("Step " << NORM_STEP);

  if (auto* rangedParam = dynamic_cast<juce::RangedAudioParameter*>(baseParam)) {
    const auto& range = rangedParam->getNormalisableRange();

    const float currentReal = range.convertFrom0to1(baseNorm);
    const float targetNorm = std::clamp(baseNorm + static_cast<float>(steps) * NORM_STEP, 0.0f, 1.0f);
    float targetReal = range.convertFrom0to1(targetNorm);

    // Prevent skew + interval snapping from rounding a single tick back to 0 change
    if (range.interval > 0.0f && std::abs(targetReal - currentReal) < range.interval) {
      targetReal = currentReal + static_cast<float>(steps) * range.interval;
    }

    targetReal = std::clamp(targetReal, range.start, range.end);
    pendingCC[cc].store(range.convertTo0to1(targetReal));
  } else {
    // Fallback for custom non-ranged parameters
    const float newVal = std::clamp(baseNorm + static_cast<float>(steps) * NORM_STEP, 0.0f, 1.0f);
    pendingCC[cc].store(newVal);
  }
}

void TccSynthAudioProcessor::timerCallback() {
  for (int cc = 0; cc < 128; ++cc) {
    if (ccParamMap[cc] == nullptr) continue;

    const float v = pendingCC[cc].load();
    if (v < 0.0f) continue;

    pendingCC[cc].store(-1.0f);                // consume
    ccParamMap[cc]->setValueNotifyingHost(v);  // notify host + UI + param pipeline
  }
}

void TccSynthAudioProcessor::splitBufferByEvents(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) {
  int bufferOffset = 0;

  // Loop through the MIDI messages, which are sorted by samplePosition,
  // the relative timestamp inside the current audio buffer.
  for (const auto metadata : midiMessages) {
    // Render the audio that happens before this event (if any).
    int samplesThisSegment = metadata.samplePosition - bufferOffset;
    if (samplesThisSegment > 0) {
      render(buffer, samplesThisSegment, bufferOffset);
      bufferOffset += samplesThisSegment;
    }

    // Render the event (ignore sysex messages which have > 3 bytes)
    if (metadata.numBytes <= 3) {
      uint8_t data1 = (metadata.numBytes >= 2) ? metadata.data[1] : 0;
      uint8_t data2 = (metadata.numBytes == 3) ? metadata.data[2] : 0;
      handleMIDI(metadata.data[0], data1, data2);
    }
  }

  // Render the audio after the last MIDI event. If there were no
  // MIDI events at all, this renders the entire buffer.
  int samplesLastSegment = buffer.getNumSamples() - bufferOffset;
  if (samplesLastSegment > 0) {
    render(buffer, samplesLastSegment, bufferOffset);
  }

  midiMessages.clear();
}

void TccSynthAudioProcessor::render(juce::AudioBuffer<float>& buffer, int sampleCount, int bufferOffset) {
  float* outputBuffers[2] = {nullptr, nullptr};
  outputBuffers[0] = buffer.getWritePointer(0) + bufferOffset;
  if (getTotalNumOutputChannels() > 1) {
    outputBuffers[1] = buffer.getWritePointer(1) + bufferOffset;
  }

  synth.render(outputBuffers, sampleCount);
}

// ------ Creates UI editor if it has one ------ //
bool TccSynthAudioProcessor::hasEditor() const { return true; }

juce::AudioProcessorEditor* TccSynthAudioProcessor::createEditor() {
  return new TccSynthAudioProcessorEditor(*this);
}

// ------ Save and load plugin state ------ //
void TccSynthAudioProcessor::getStateInformation(juce::MemoryBlock& destData) {
  copyXmlToBinary(*params.apvts.copyState().createXml(), destData);
}

void TccSynthAudioProcessor::setStateInformation(const void* data, int sizeInBytes) {
  std::unique_ptr<juce::XmlElement> xml(getXmlFromBinary(data, sizeInBytes));
  if (xml.get() != nullptr && xml->hasTagName(params.apvts.state.getType())) {
    params.apvts.replaceState(juce::ValueTree::fromXml(*xml));
    params.parametersChanged.store(true);
  }
}

// ------ ------ ------ //
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() {
  return new TccSynthAudioProcessor();
}
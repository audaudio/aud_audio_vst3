// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

#include "aud_vst3_midi.hpp"

#include <algorithm>
#include <cmath>

namespace aud_vst3 {

// #############################################################################
uint32_t midiParamId(uint32_t channel, uint32_t controller, uint32_t bus) {
  return kMidiParamBase + bus * kMidiParamsPerBus + channel * kMidiControllers +
         controller;
}

// #############################################################################
bool midiParamOf(uint32_t id, uint32_t* channel, uint32_t* controller,
                 uint32_t* bus) {
  if (id < kMidiParamBase ||
      id >= kMidiParamBase + kMidiParamBuses * kMidiParamsPerBus) {
    return false;
  }
  const uint32_t index = (id - kMidiParamBase) % kMidiParamsPerBus;
  if (channel != nullptr) *channel = index / kMidiControllers;
  if (controller != nullptr) *controller = index % kMidiControllers;
  if (bus != nullptr) *bus = (id - kMidiParamBase) / kMidiParamsPerBus;
  return true;
}

// #############################################################################
uint8_t midiParamBytes(uint32_t channel, uint32_t controller, double normalized,
                       uint8_t bytes[3]) {
  const uint8_t ch = static_cast<uint8_t>(channel & 0x0F);
  if (controller == kMidiPitchBend) {
    const double clamped = std::min(1.0, std::max(0.0, normalized));
    const uint32_t bend = static_cast<uint32_t>(std::lround(clamped * 16383.0));
    bytes[0] = static_cast<uint8_t>(0xE0 | ch);
    bytes[1] = static_cast<uint8_t>(bend & 0x7F);
    bytes[2] = static_cast<uint8_t>(bend >> 7);
    return 3;
  }
  if (controller == kMidiChannelPressure) {
    bytes[0] = static_cast<uint8_t>(0xD0 | ch);
    bytes[1] = static_cast<uint8_t>(sevenBits(normalized));
    bytes[2] = 0;
    return 2;
  }
  bytes[0] = static_cast<uint8_t>(0xB0 | ch);
  bytes[1] = static_cast<uint8_t>(controller & 0x7F);
  bytes[2] = static_cast<uint8_t>(sevenBits(normalized));
  return 3;
}

// #############################################################################
AudEvent midiParamEvent(uint32_t channel, uint32_t controller,
                        double normalized, uint32_t offset) {
  if (controller == kMidiPitchBend) {
    return pitchBendEvent(channel, normalized, offset);
  }
  if (controller == kMidiChannelPressure) {
    return channelPressureEvent(channel, normalized, offset);
  }
  return controlChangeEvent(channel, controller, sevenBits(normalized),
                            offset);
}

}  // namespace aud_vst3

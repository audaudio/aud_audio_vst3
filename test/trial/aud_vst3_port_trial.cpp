// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// A test instrument for a look in a DAW: what a host does with many MIDI
// outputs, a second MIDI input and many audio inputs of an instrument. It is
// no part of the shell and calls nothing of a platform; scripts/trial.js
// builds it for macOS and Windows.
//
// - Buses: "MIDI Out" and 64 further outputs, "Port 01" to "Port 64";
//   "MIDI In" and two more inputs, "Trial Remote A" as an auxiliary and
//   "Trial Remote B" as a main bus, so that one look shows which kind a host
//   offers. The variants with inputs add that many stereo side-chain inputs
// - Switches, as parameters in the generic view of the host and in the
//   state: new names for all outputs, a note per beat at every output, a
//   controller and a pitch bend per beat at every output, the tail; in the
//   variants with inputs the output that plays a note every second and new
//   names for the inputs
// - Read-outs: the level of every audio input, as parameters the host cannot
//   set
// - The log, AudPortTrial.log in the home folder of the user: every question
//   of the host for buses, names, mappings and the tail, every bus it
//   switches, every announcement and its answer; per second the calls of
//   process and the events per bus in and out; the frames between a note and
//   the first level at an input

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "base/source/fstreamer.h"
#include "base/source/timer.h"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/base/ustring.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstmidimapping2.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/vsttypes.h"
#include "public.sdk/source/main/pluginfactory.h"
#include "public.sdk/source/vst/vstsinglecomponenteffect.h"

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace aud_vst3_trial {

// #############################################################################
// The numbers of the trial.

constexpr int32 kPorts = 64;
constexpr int32 kRemoteBuses = 2;
constexpr int32 kChannels = 16;
// Controllers 0 to 127, channel pressure, pitch bend.
constexpr int32 kControllers = 130;

enum ParamIds : ParamID {
  kRename = 0,
  kNotes = 1,
  kCcs = 2,
  kTail = 3,
  kNoteOutput = 4,
  kRenameInputs = 5,
  kLevel0 = 100,
  kRemote0 = 10000,
};

// The hidden parameter of a controller at a remote input; bus 1 or 2.
ParamID remoteParam(int32 bus, int32 channel, int32 controller) {
  return kRemote0 +
         static_cast<ParamID>(((bus - 1) * kChannels + channel) * kControllers +
                              controller);
}

std::string utf8(const String128 text) {
  std::string out;
  for (int i = 0; i < 128 && text[i] != 0; ++i) {
    out.push_back(text[i] < 128 ? static_cast<char>(text[i]) : '?');
  }
  return out;
}

std::u16string utf16(const std::string& text) {
  return std::u16string(text.begin(), text.end());
}

const char* directionOf(BusDirection dir) { return dir == kInput ? "in" : "out"; }
const char* typeOf(MediaType type) { return type == kAudio ? "audio" : "event"; }

// #############################################################################
// The log: lines from any thread, written by a thread of its own. The
// realtime thread never waits for it; what it cannot put in is counted.
//
// The thread runs while an instance lives: the first one that is initialized
// starts it, the last one that terminates ends it. So it is never joined
// while the module is unloaded, which Windows does under its loader lock.
class Log {
 public:
  Log() {
    const char* home = std::getenv("USERPROFILE");
    if (home == nullptr) home = std::getenv("HOME");
    path_ = std::string(home != nullptr ? home : ".") + "/AudPortTrial.log";
  }

  // An instance begins.
  void acquire() {
    std::lock_guard<std::mutex> lock(users_);
    if (count_++ == 0) {
      stop_ = false;
      writer_ = std::thread([this] { run(); });
    }
  }

  // An instance ends; the last one writes what is left.
  void release() {
    std::lock_guard<std::mutex> lock(users_);
    if (count_ == 0 || --count_ > 0) return;
    {
      std::lock_guard<std::mutex> inner(mutex_);
      stop_ = true;
    }
    wake_.notify_one();
    writer_.join();
  }

  // Any thread but the realtime one.
  void line(const std::string& text) {
    std::lock_guard<std::mutex> lock(mutex_);
    lines_.push_back(stamp() + text);
  }

  // The realtime thread: never waits.
  void tryLine(const std::string& text) {
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
      lost_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    lines_.push_back(stamp() + text);
  }

 private:
  static std::string stamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now.time_since_epoch())
                        .count() %
                    1000;
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &seconds);
#else
    localtime_r(&seconds, &local);
#endif
    char text[32];
    std::snprintf(text, sizeof(text), "%02d:%02d:%02d.%03d ", local.tm_hour,
                  local.tm_min, local.tm_sec, static_cast<int>(ms));
    return text;
  }

  void run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
      wake_.wait_for(lock, std::chrono::milliseconds(250));
      std::vector<std::string> lines;
      lines.swap(lines_);
      const bool stop = stop_;
      lock.unlock();
      const uint32_t lost = lost_.exchange(0, std::memory_order_relaxed);
      if (!lines.empty() || lost > 0) {
        if (std::FILE* file = std::fopen(path_.c_str(), "a")) {
          for (const std::string& text : lines) {
            std::fprintf(file, "%s\n", text.c_str());
          }
          if (lost > 0) {
            std::fprintf(file, "%s(%u lines of the audio thread lost)\n",
                         stamp().c_str(), lost);
          }
          std::fclose(file);
        }
      }
      lock.lock();
      if (stop) return;
    }
  }

  std::string path_;
  std::mutex users_;
  int count_ = 0;
  std::mutex mutex_;
  std::condition_variable wake_;
  std::vector<std::string> lines_;
  std::atomic<uint32_t> lost_{0};
  bool stop_ = false;
  std::thread writer_;
};

Log& trialLog() {
  static Log instance;
  return instance;
}

// #############################################################################
// The instrument. `inputs` stereo side-chain inputs; 0 for the first variant.
class Trial : public SingleComponentEffect,
              public IMidiMapping,
              public IMidiMapping2,
              public ITimerCallback {
 public:
  // The outputs are active until the host switches one off.
  Trial(const char* name, int32 inputs) : name_(name), inputs_(inputs) {
    for (std::atomic<bool>& on : outputOn_) on.store(true);
  }

  // ...........................................................................
  tresult PLUGIN_API initialize(FUnknown* context) SMTG_OVERRIDE {
    const tresult result = SingleComponentEffect::initialize(context);
    if (result != kResultOk) return result;
    if (!logging_) trialLog().acquire();
    logging_ = true;
    say("initialize");
    addAudioOutput(STR16("Stereo Out"), SpeakerArr::kStereo);
    for (int32 k = 0; k < inputs_; ++k) {
      addAudioInput(reinterpret_cast<const TChar*>(inputName(k).c_str()),
                    SpeakerArr::kStereo, kAux, BusInfo::kDefaultActive);
    }
    addEventInput(STR16("MIDI In"), kChannels);
    addEventInput(STR16("Trial Remote A"), kChannels, kAux,
                  BusInfo::kDefaultActive);
    addEventInput(STR16("Trial Remote B"), kChannels, kMain,
                  BusInfo::kDefaultActive);
    addEventOutput(STR16("MIDI Out"), kChannels);
    for (int32 port = 1; port <= kPorts; ++port) {
      addEventOutput(reinterpret_cast<const TChar*>(portName(port).c_str()),
                     kChannels, kAux, BusInfo::kDefaultActive);
    }
    addParameters();
    return kResultOk;
  }

  tresult PLUGIN_API terminate() SMTG_OVERRIDE {
    say("terminate");
    if (timer_ != nullptr) {
      timer_->stop();
      timer_->release();
      timer_ = nullptr;
    }
    const tresult result = SingleComponentEffect::terminate();
    if (logging_) trialLog().release();
    logging_ = false;
    return result;
  }

  // ...........................................................................
  // What a host asks of the buses.

  int32 PLUGIN_API getBusCount(MediaType type, BusDirection dir) SMTG_OVERRIDE {
    const int32 count = SingleComponentEffect::getBusCount(type, dir);
    say(std::string("getBusCount ") + typeOf(type) + " " + directionOf(dir) +
        " = " + std::to_string(count));
    return count;
  }

  tresult PLUGIN_API getBusInfo(MediaType type, BusDirection dir, int32 index,
                                BusInfo& info) SMTG_OVERRIDE {
    const tresult result =
        SingleComponentEffect::getBusInfo(type, dir, index, info);
    say(std::string("getBusInfo ") + typeOf(type) + " " + directionOf(dir) +
        " " + std::to_string(index) + " = " +
        (result == kResultOk
             ? "\"" + utf8(info.name) + "\" " +
                   (info.busType == kMain ? "main" : "aux") +
                   ((info.flags & BusInfo::kDefaultActive) ? " active" : "")
             : std::string("refused")));
    return result;
  }

  tresult PLUGIN_API activateBus(MediaType type, BusDirection dir, int32 index,
                                 TBool state) SMTG_OVERRIDE {
    say(std::string("activateBus ") + typeOf(type) + " " + directionOf(dir) +
        " " + std::to_string(index) + (state ? " on" : " off"));
    if (type == kEvent && dir == kOutput && index >= 0 && index <= kPorts) {
      outputOn_[index].store(state != 0, std::memory_order_relaxed);
    }
    return SingleComponentEffect::activateBus(type, dir, index, state);
  }

  tresult PLUGIN_API setBusArrangements(SpeakerArrangement* inputs,
                                        int32 numIns,
                                        SpeakerArrangement* outputs,
                                        int32 numOuts) SMTG_OVERRIDE {
    say("setBusArrangements " + std::to_string(numIns) + " in, " +
        std::to_string(numOuts) + " out");
    if (numIns != inputs_ || numOuts != 1) return kResultFalse;
    for (int32 i = 0; i < numIns; ++i) {
      if (inputs[i] != SpeakerArr::kStereo) return kResultFalse;
    }
    return outputs[0] == SpeakerArr::kStereo ? kResultOk : kResultFalse;
  }

  // ...........................................................................
  // The life of an instance.

  tresult PLUGIN_API setActive(TBool state) SMTG_OVERRIDE {
    say(state ? "setActive on" : "setActive off");
    return SingleComponentEffect::setActive(state);
  }

  tresult PLUGIN_API setProcessing(TBool state) SMTG_OVERRIDE {
    say(state ? "setProcessing on" : "setProcessing off");
    return kResultOk;
  }

  tresult PLUGIN_API setupProcessing(ProcessSetup& setup) SMTG_OVERRIDE {
    sampleRate_ = setup.sampleRate;
    say("setupProcessing " + std::to_string(static_cast<int>(setup.sampleRate)) +
        " Hz, " + std::to_string(setup.maxSamplesPerBlock) + " frames, " +
        (setup.processMode == kOffline ? "offline" : "realtime"));
    return SingleComponentEffect::setupProcessing(setup);
  }

  tresult PLUGIN_API canProcessSampleSize(int32 size) SMTG_OVERRIDE {
    return size == kSample32 ? kResultTrue : kResultFalse;
  }

  uint32 PLUGIN_API getTailSamples() SMTG_OVERRIDE {
    const bool infinite = tail_.load(std::memory_order_relaxed);
    say(std::string("getTailSamples = ") + (infinite ? "infinite" : "none"));
    return infinite ? kInfiniteTail : kNoTail;
  }

  // ...........................................................................
  // The mappings of controllers: those of the remote inputs, through either
  // interface.

  tresult PLUGIN_API getMidiControllerAssignment(
      int32 busIndex, int16 channel, CtrlNumber controller,
      ParamID& id) SMTG_OVERRIDE {
    const bool mapped = busIndex >= 1 && busIndex <= kRemoteBuses &&
                        channel >= 0 && channel < kChannels &&
                        controller >= 0 && controller < kControllers;
    // Asked for every bus, channel and controller: one line per bus and
    // channel at the first controller.
    if (controller == 0) {
      say("IMidiMapping bus " + std::to_string(busIndex) + " channel " +
          std::to_string(channel) + (mapped ? " mapped" : " not mapped"));
    }
    if (!mapped) return kResultFalse;
    id = remoteParam(busIndex, channel, controller);
    return kResultTrue;
  }

  uint32 PLUGIN_API getNumMidi1ControllerAssignments(
      BusDirections direction) SMTG_OVERRIDE {
    const uint32 count = direction == BusDirections::kInput
                             ? kRemoteBuses * kChannels * kControllers
                             : 0;
    say(std::string("IMidiMapping2 count ") +
        (direction == BusDirections::kInput ? "in" : "out") + " = " +
        std::to_string(count));
    return count;
  }

  tresult PLUGIN_API getMidi1ControllerAssignments(
      BusDirections direction,
      const Midi1ControllerParamIDAssignmentList& list) SMTG_OVERRIDE {
    say(std::string("IMidiMapping2 list ") +
        (direction == BusDirections::kInput ? "in" : "out") + " of " +
        std::to_string(list.count));
    if (direction != BusDirections::kInput) return kResultFalse;
    uint32 i = 0;
    for (int32 bus = 1; bus <= kRemoteBuses; ++bus) {
      for (int32 channel = 0; channel < kChannels; ++channel) {
        for (int32 controller = 0; controller < kControllers; ++controller) {
          if (i >= list.count) return kResultTrue;
          list.map[i++] = {remoteParam(bus, channel, controller), bus,
                           static_cast<MidiChannel>(channel),
                           static_cast<CtrlNumber>(controller)};
        }
      }
    }
    return kResultTrue;
  }

  uint32 PLUGIN_API getNumMidi2ControllerAssignments(BusDirections) SMTG_OVERRIDE {
    return 0;
  }

  tresult PLUGIN_API getMidi2ControllerAssignments(
      BusDirections, const Midi2ControllerParamIDAssignmentList&) SMTG_OVERRIDE {
    return kResultFalse;
  }

  // ...........................................................................
  // The switches: a host sets them on the side of the controller, too.

  tresult PLUGIN_API setParamNormalized(ParamID id,
                                        ParamValue value) SMTG_OVERRIDE {
    const tresult result = SingleComponentEffect::setParamNormalized(id, value);
    const bool on = value > 0.5;
    if (id == kRename && on != renamed_) {
      renamed_ = on;
      applyNames();
      announce("outputs renamed by the switch");
    } else if (id == kRenameInputs && on != inputsRenamed_) {
      inputsRenamed_ = on;
      applyNames();
      announce("inputs renamed by the switch");
    } else if (id == kTail) {
      tail_.store(on, std::memory_order_relaxed);
    }
    return result;
  }

  // ...........................................................................
  // The state: the switches. Names a state sets are announced behind the call.

  tresult PLUGIN_API setState(IBStream* state) SMTG_OVERRIDE {
    IBStreamer streamer(state, kLittleEndian);
    int32 version = 0;
    if (!streamer.readInt32(version) || version != 1) {
      say("setState refused");
      return kResultFalse;
    }
    for (ParamID id : switches()) {
      double value = 0;
      if (!streamer.readDouble(value)) return kResultFalse;
      if (Parameter* parameter = parameters.getParameter(id)) {
        parameter->setNormalized(value);
      }
    }
    renamed_ = getParamNormalized(kRename) > 0.5;
    inputsRenamed_ = getParamNormalized(kRenameInputs) > 0.5;
    tail_.store(getParamNormalized(kTail) > 0.5, std::memory_order_relaxed);
    applyNames();
    say(std::string("setState, outputs ") + (renamed_ ? "renamed" : "default"));
    // Behind the call, as a host may not take an announcement inside it.
    if (timer_ == nullptr) timer_ = Timer::create(this, 1);
    return kResultOk;
  }

  tresult PLUGIN_API getState(IBStream* state) SMTG_OVERRIDE {
    IBStreamer streamer(state, kLittleEndian);
    streamer.writeInt32(1);
    for (ParamID id : switches()) streamer.writeDouble(getParamNormalized(id));
    say("getState");
    return kResultOk;
  }

  void onTimer(Timer* timer) SMTG_OVERRIDE {
    timer->stop();
    timer_ = nullptr;
    timer->release();
    announce("names of a state");
  }

  // ...........................................................................
  // The block.

  tresult PLUGIN_API process(ProcessData& data) SMTG_OVERRIDE {
    const int32 frames = data.numSamples;
    takeParams(data);
    takeEvents(data);
    if (frames > 0) {
      measureInputs(data, frames);
      silence(data, frames);
      play(data, frames);
      position_ += frames;
    }
    ++calls_;
    summarize();
    return kResultOk;
  }

  OBJ_METHODS(Trial, SingleComponentEffect)
  DEFINE_INTERFACES
  DEF_INTERFACE(IMidiMapping)
  DEF_INTERFACE(IMidiMapping2)
  END_DEFINE_INTERFACES(SingleComponentEffect)
  REFCOUNT_METHODS(SingleComponentEffect)

 private:
  // ...........................................................................
  void say(const std::string& text) { trialLog().line(name_ + ": " + text); }

  std::vector<ParamID> switches() const {
    return {kRename, kNotes, kCcs, kTail, kNoteOutput, kRenameInputs};
  }

  std::u16string portName(int32 port) const {
    // Two digits, so that a host which sorts the names keeps the order.
    return utf16((renamed_ ? "Track " : "Port ") + std::string(port < 10 ? "0" : "") +
                 std::to_string(port));
  }

  std::u16string inputName(int32 k) const {
    return utf16((inputsRenamed_ ? "Sample In " : "In ") + std::to_string(k + 1));
  }

  void addParameters() {
    parameters.addParameter(STR16("Rename outputs"), nullptr, 1, 0,
                            ParameterInfo::kCanAutomate, kRename);
    parameters.addParameter(STR16("Note per beat"), nullptr, 1, 0,
                            ParameterInfo::kCanAutomate, kNotes);
    parameters.addParameter(STR16("Controllers per beat"), nullptr, 1, 0,
                            ParameterInfo::kCanAutomate, kCcs);
    parameters.addParameter(STR16("Infinite tail"), nullptr, 1, 1,
                            ParameterInfo::kCanAutomate, kTail);
    // 0 is off, n the output n - 1: 1 is "MIDI Out".
    parameters.addParameter(STR16("Note every second at output"), nullptr,
                            kPorts + 1, 0, ParameterInfo::kCanAutomate,
                            kNoteOutput);
    parameters.addParameter(STR16("Rename inputs"), nullptr, 1, 0,
                            ParameterInfo::kCanAutomate, kRenameInputs);
    for (int32 k = 0; k < inputs_; ++k) {
      const std::u16string title = utf16("Level In " + std::to_string(k + 1));
      parameters.addParameter(reinterpret_cast<const TChar*>(title.c_str()),
                              nullptr, 0, 0, ParameterInfo::kIsReadOnly,
                              kLevel0 + k);
    }
    for (int32 bus = 1; bus <= kRemoteBuses; ++bus) {
      for (int32 channel = 0; channel < kChannels; ++channel) {
        for (int32 controller = 0; controller < kControllers; ++controller) {
          parameters.addParameter(STR16("Remote"), nullptr, 0, 0,
                                  ParameterInfo::kIsHidden |
                                      ParameterInfo::kIsReadOnly,
                                  remoteParam(bus, channel, controller));
        }
      }
    }
  }

  void applyNames() {
    if (BusList* outputs = getBusList(kEvent, kOutput)) {
      for (int32 port = 1; port <= kPorts && port < int32(outputs->size()); ++port) {
        (*outputs)[port]->setName(portName(port));
      }
    }
    if (BusList* inputs = getBusList(kAudio, kInput)) {
      for (int32 k = 0; k < inputs_ && k < int32(inputs->size()); ++k) {
        (*inputs)[k]->setName(inputName(k));
      }
    }
  }

  void announce(const char* why) {
    const tresult result = componentHandler != nullptr
                               ? componentHandler->restartComponent(kIoTitlesChanged)
                               : kNotInitialized;
    say(std::string("restartComponent(kIoTitlesChanged), ") + why + " = " +
        (result == kResultOk ? "ok" : std::to_string(result)));
  }

  // ...........................................................................
  // The realtime thread.

  void takeParams(ProcessData& data) {
    IParameterChanges* changes = data.inputParameterChanges;
    if (changes == nullptr) return;
    for (int32 i = 0; i < changes->getParameterCount(); ++i) {
      IParamValueQueue* queue = changes->getParameterData(i);
      if (queue == nullptr || queue->getPointCount() <= 0) continue;
      const ParamID id = queue->getParameterId();
      int32 offset = 0;
      ParamValue value = 0;
      queue->getPoint(queue->getPointCount() - 1, offset, value);
      if (id == kNotes) notes_ = value > 0.5;
      else if (id == kCcs) ccs_ = value > 0.5;
      else if (id == kTail) tail_.store(value > 0.5, std::memory_order_relaxed);
      else if (id == kNoteOutput) noteOutput_ = int32(std::lround(value * (kPorts + 1)));
      else if (id >= kRemote0) {
        const int32 index = int32(id - kRemote0);
        const int32 controller = index % kControllers;
        const int32 channel = index / kControllers % kChannels;
        const int32 bus = index / kControllers / kChannels + 1;
        ++eventsIn_[std::min(bus, 2) + 1];
        if (detail()) {
          trialLog().tryLine(name_ + ": in remote bus " + std::to_string(bus) +
                        " ch " + std::to_string(channel + 1) + " " +
                        (controller == kAfterTouch   ? std::string("pressure")
                         : controller == kPitchBend ? std::string("pitch bend")
                                                    : "cc " + std::to_string(controller)) +
                        " = " + std::to_string(value) + " at frame " +
                        std::to_string(offset) + " (as parameter, " +
                        std::to_string(queue->getPointCount()) + " points)");
        }
      }
    }
  }

  void takeEvents(ProcessData& data) {
    IEventList* events = data.inputEvents;
    if (events == nullptr) return;
    for (int32 i = 0; i < events->getEventCount(); ++i) {
      Event e{};
      if (events->getEvent(i, e) != kResultOk) continue;
      const int32 bus = std::clamp<int32>(e.busIndex, 0, 2);
      ++eventsIn_[bus];
      if (!detail()) continue;
      std::string what;
      switch (e.type) {
        case Event::kNoteOnEvent:
          what = "note on ch " + std::to_string(e.noteOn.channel + 1) + " key " +
                 std::to_string(e.noteOn.pitch) + " vel " +
                 std::to_string(e.noteOn.velocity);
          break;
        case Event::kNoteOffEvent:
          what = "note off ch " + std::to_string(e.noteOff.channel + 1) +
                 " key " + std::to_string(e.noteOff.pitch);
          break;
        case Event::kPolyPressureEvent:
          what = "poly pressure ch " + std::to_string(e.polyPressure.channel + 1);
          break;
        case Event::kLegacyMIDICCOutEvent:
          what = "legacy cc " + std::to_string(e.midiCCOut.controlNumber);
          break;
        default:
          what = "event of type " + std::to_string(e.type);
      }
      trialLog().tryLine(name_ + ": in bus " + std::to_string(e.busIndex) + " " +
                    what + " at frame " + std::to_string(e.sampleOffset));
    }
  }

  // The level of every input; the frames from the last note every second to
  // the first sound at an input.
  void measureInputs(ProcessData& data, int32 frames) {
    IParameterChanges* out = data.outputParameterChanges;
    for (int32 k = 0; k < inputs_ && k < data.numInputs; ++k) {
      const AudioBusBuffers& bus = data.inputs[k];
      float peak = 0;
      int32 first = -1;
      for (int32 c = 0; c < bus.numChannels; ++c) {
        const float* samples = bus.channelBuffers32 ? bus.channelBuffers32[c] : nullptr;
        if (samples == nullptr) continue;
        for (int32 f = 0; f < frames; ++f) {
          const float level = std::fabs(samples[f]);
          peak = std::max(peak, level);
          if (level > 0.01f && (first < 0 || f < first)) first = f;
        }
      }
      if (first >= 0 && waiting_[k] >= 0) {
        trialLog().tryLine(name_ + ": In " + std::to_string(k + 1) + " sounds " +
                      std::to_string(position_ + first - waiting_[k]) +
                      " frames after the note");
        waiting_[k] = -1;
      }
      if (out != nullptr && std::fabs(peak - levels_[k]) > 0.001f) {
        int32 index = 0;
        if (IParamValueQueue* queue = out->addParameterData(kLevel0 + k, index)) {
          queue->addPoint(0, std::min(1.0f, peak), index);
        }
        levels_[k] = peak;
      }
    }
  }

  static void silence(ProcessData& data, int32 frames) {
    for (int32 b = 0; b < data.numOutputs; ++b) {
      AudioBusBuffers& bus = data.outputs[b];
      for (int32 c = 0; c < bus.numChannels; ++c) {
        if (bus.channelBuffers32 && bus.channelBuffers32[c]) {
          std::memset(bus.channelBuffers32[c], 0, sizeof(float) * frames);
        }
      }
      bus.silenceFlags = (uint64(1) << bus.numChannels) - 1;
    }
  }

  // A note per beat, a controller and a pitch bend per beat at every output;
  // a note every second at one output.
  void play(ProcessData& data, int32 frames) {
    IEventList* out = data.outputEvents;
    if (out == nullptr) return;
    double tempo = 120;
    if (data.processContext != nullptr &&
        (data.processContext->state & ProcessContext::kTempoValid)) {
      tempo = data.processContext->tempo;
    }
    const int64 beat = std::max<int64>(1, int64(sampleRate_ * 60 / tempo));
    const int64 second = std::max<int64>(1, int64(sampleRate_));
    for (int32 f = 0; f < frames; ++f) {
      const int64 at = position_ + f;
      if (at % beat == 0) {
        ++beats_;
        for (int32 bus = 0; bus <= kPorts; ++bus) {
          if (!outputOn_[bus].load(std::memory_order_relaxed)) continue;
          if (notes_) send(*out, note(bus, f, true));
          if (ccs_) {
            send(*out, controller(bus, f, 1, int8(beats_ % 128), 0));
            send(*out, controller(bus, f, kPitchBend, 0, int8(beats_ % 128)));
          }
        }
      }
      if (notes_ && at % beat == beat / 2) {
        for (int32 bus = 0; bus <= kPorts; ++bus) {
          if (outputOn_[bus].load(std::memory_order_relaxed)) {
            send(*out, note(bus, f, false));
          }
        }
      }
      const int32 noteBus = noteOutput_ - 1;
      if (noteBus >= 0 && noteBus <= kPorts) {
        if (at % second == 0) {
          send(*out, note(noteBus, f, true));
          for (int32 k = 0; k < inputs_; ++k) waiting_[k] = at;
        } else if (at % second == second / 2) {
          send(*out, note(noteBus, f, false));
        }
      }
    }
  }

  static Event note(int32 bus, int32 offset, bool on) {
    Event e{};
    e.busIndex = bus;
    e.sampleOffset = offset;
    if (on) {
      e.type = Event::kNoteOnEvent;
      e.noteOn = {0, 60, 0, 100 / 127.0f, 0, -1};
    } else {
      e.type = Event::kNoteOffEvent;
      e.noteOff = {0, 60, 0, -1, 0};
    }
    return e;
  }

  static Event controller(int32 bus, int32 offset, int32 number, int8 value,
                          int8 value2) {
    Event e{};
    e.busIndex = bus;
    e.sampleOffset = offset;
    e.type = Event::kLegacyMIDICCOutEvent;
    e.midiCCOut.controlNumber = uint8(number);
    e.midiCCOut.channel = 0;
    e.midiCCOut.value = value;
    e.midiCCOut.value2 = value2;
    return e;
  }

  void send(IEventList& out, const Event& e) {
    if (out.addEvent(const_cast<Event&>(e)) == kResultOk) {
      ++eventsOut_[std::min<int32>(e.busIndex, kPorts)];
    } else {
      ++refused_;
    }
  }

  // At most 100 lines of events a second.
  bool detail() { return detailed_++ < 100; }

  // A line a second.
  void summarize() {
    if (position_ - summarized_ < int64(sampleRate_)) return;
    summarized_ = position_;
    std::string text = name_ + ": " + std::to_string(calls_) + " calls";
    text += ", in";
    for (int32 bus = 0; bus < 4; ++bus) text += " " + std::to_string(eventsIn_[bus]);
    text += " (MIDI In, Remote A, Remote B, remote parameters)";
    int32 busy = 0;
    uint32 total = 0;
    for (int32 bus = 0; bus <= kPorts; ++bus) {
      if (eventsOut_[bus] > 0) ++busy;
      total += eventsOut_[bus];
    }
    text += ", out " + std::to_string(total) + " at " + std::to_string(busy) +
            " outputs (MIDI Out " + std::to_string(eventsOut_[0]) + ", Port 01 " +
            std::to_string(eventsOut_[1]) + ", Port 64 " +
            std::to_string(eventsOut_[kPorts]) + "), refused " +
            std::to_string(refused_);
    trialLog().tryLine(text);
    calls_ = 0;
    refused_ = 0;
    detailed_ = 0;
    eventsIn_.fill(0);
    eventsOut_.fill(0);
  }

  std::string name_;
  int32 inputs_ = 0;
  Timer* timer_ = nullptr;
  // Whether this instance holds the log.
  bool logging_ = false;
  bool renamed_ = false;
  bool inputsRenamed_ = false;
  std::atomic<bool> tail_{true};
  std::array<std::atomic<bool>, kPorts + 1> outputOn_{};
  double sampleRate_ = 48000;

  // The realtime thread.
  bool notes_ = false;
  bool ccs_ = false;
  int32 noteOutput_ = 0;
  int64 position_ = 0;
  int64 beats_ = 0;
  int64 summarized_ = 0;
  uint32 calls_ = 0;
  uint32 refused_ = 0;
  uint32 detailed_ = 0;
  std::array<uint32, 4> eventsIn_{};
  std::array<uint32, kPorts + 1> eventsOut_{};
  std::array<float, 64> levels_{};
  std::array<int64, 64> waiting_ = [] {
    std::array<int64, 64> none{};
    none.fill(-1);
    return none;
  }();
};

// The variants: a host counts buses before it loads a state.
template <int32 kInputs>
FUnknown* create(void*) {
  static const char* const kNames[] = {"Aud Port Trial", "Aud Port Trial 2 In",
                                       "Aud Port Trial 16 In",
                                       "Aud Port Trial 64 In"};
  const int index = kInputs == 0 ? 0 : kInputs == 2 ? 1 : kInputs == 16 ? 2 : 3;
  return static_cast<IAudioProcessor*>(new Trial(kNames[index], kInputs));
}

}  // namespace aud_vst3_trial

// #############################################################################
// The factory: the four variants in one bundle.
BEGIN_FACTORY_DEF("Audanika", "", "")

DEF_CLASS2(INLINE_UID(0x41756450, 0x6F727454, 0x7269616C, 0x00000000),
           PClassInfo::kManyInstances, kVstAudioEffectClass, "Aud Port Trial",
           0, "Instrument", "1.0.0", kVstVersionString,
           aud_vst3_trial::create<0>)
DEF_CLASS2(INLINE_UID(0x41756450, 0x6F727454, 0x7269616C, 0x00000002),
           PClassInfo::kManyInstances, kVstAudioEffectClass,
           "Aud Port Trial 2 In", 0, "Instrument", "1.0.0", kVstVersionString,
           aud_vst3_trial::create<2>)
DEF_CLASS2(INLINE_UID(0x41756450, 0x6F727454, 0x7269616C, 0x00000010),
           PClassInfo::kManyInstances, kVstAudioEffectClass,
           "Aud Port Trial 16 In", 0, "Instrument", "1.0.0", kVstVersionString,
           aud_vst3_trial::create<16>)
DEF_CLASS2(INLINE_UID(0x41756450, 0x6F727454, 0x7269616C, 0x00000040),
           PClassInfo::kManyInstances, kVstAudioEffectClass,
           "Aud Port Trial 64 In", 0, "Instrument", "1.0.0", kVstVersionString,
           aud_vst3_trial::create<64>)

END_FACTORY

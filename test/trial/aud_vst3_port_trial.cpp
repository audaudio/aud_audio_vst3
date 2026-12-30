// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// A plugin that asks a DAW questions: a VST3 instrument with 64 MIDI outputs
// behind "MIDI Out" and two further MIDI inputs, which writes down what the DAW
// does with them. It is no part of the shell and shares no code with it.
// scripts/trial.js builds it for macOS and Windows and installs it.
//
// It is there four times, as a DAW counts the buses of a plugin before it loads
// a state: "Aud Port Trial" without an audio input, and "Aud Port Trial 2 In",
// "16 In" and "64 In" with as many stereo side-chain inputs.
//
// Its inputs are "MIDI In", "Trial Remote A" (an auxiliary bus) and "Trial
// Remote B" (a main one); one look shows which kind a DAW offers.
//
// It has no window. Its switches are parameters, which the generic view of a
// DAW shows, and all of them are in the state:
// - Names: other names for all outputs, told to the DAW while it runs
// - Notes: a note per beat at every output, its pitch 35 + the output
// - Controllers: a CC 1 and a pitch bend per beat at every output
// - Controller Way: these leave as events, or as parameters IMidiMapping2
//   assigns to controllers of an output
// - Tail: infinite or none, asked by a DAW that saves work on a silent plugin
// - Ping Output, with audio inputs only: this output plays a note a second
// - Input Names, with audio inputs only: other names for them
// The parameters "Level <n>" show what arrives at audio input n.
//
// It is silent. The log is AudPortTrial.log in the home folder of the user, or
// the file AUD_PORT_TRIAL_LOG names.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "base/source/fstreamer.h"
#include "base/source/timer.h"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstmidimapping2.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "public.sdk/source/main/pluginfactory.h"
#include "public.sdk/source/vst/vstsinglecomponenteffect.h"

namespace aud_vst3_trial {

using namespace Steinberg;
using namespace Steinberg::Vst;

// The outputs behind "MIDI Out", and the event inputs.
constexpr int32 kOutputs = 64;
constexpr int32 kEventInputs = 3;

constexpr int32 kChannels = 16;
constexpr int32 kControllers = 130;

// A level below this is silence.
constexpr float kAudible = 0.001f;

// The parameters: the switches, the levels, the controllers of the inputs A and
// B, and two controllers per output for the way through parameters.
enum Param : ParamID {
  kNames = 1,
  kNotes = 2,
  kControllersOn = 3,
  kControllerWay = 4,
  kTail = 5,
  kPingOutput = 6,
  kInputNames = 7,
  kLevels = 100,
  kInputControllers = 0x10000,
  kOutputControllers = 0x20000,
};

// The states a switch has at most.
constexpr int32 kNameSets = 3;

// #############################################################################
// The log all instances of the process share.
class Log {
 public:
  // ...........................................................................
  // The log of the process.
  static Log& shared() {
    static Log log;
    return log;
  }

  // ...........................................................................
  // Writes a line with the seconds since the first one.
  void write(const std::string& line) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_ == nullptr) return;
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start_)
            .count();
    std::fprintf(file_, "%10.3f  %s\n", seconds, line.c_str());
    std::fflush(file_);
  }

 private:
  Log() : start_(std::chrono::steady_clock::now()) {
    std::string path;
    if (const char* named = std::getenv("AUD_PORT_TRIAL_LOG")) {
      path = named;
    } else {
      const char* home = std::getenv("USERPROFILE");
      if (home == nullptr) home = std::getenv("HOME");
      if (home != nullptr) path = std::string(home) + "/AudPortTrial.log";
    }
    if (!path.empty()) file_ = std::fopen(path.c_str(), "a");
    if (file_ != nullptr) std::fputs("---- the plugin is loaded\n", file_);
  }

  std::mutex mutex_;
  std::FILE* file_ = nullptr;
  std::chrono::steady_clock::time_point start_;
};

// #############################################################################
// What the realtime thread tells the log: an event that came in, or an audio
// input that hears a note.
struct Record {
  enum Kind : uint8_t { kEvent, kParameter, kHeard };
  Kind kind = kEvent;
  int32 bus = 0;
  uint8_t status = 0;
  int32 channel = 0;
  int32 data = 0;
  double value = 0;
  int64 frame = 0;
};

// #############################################################################
// A ring of one writer and one reader; what finds no room is counted.
class Records {
 public:
  // ...........................................................................
  // [realtime]
  void push(const Record& record) {
    const uint32_t tail = tail_.load(std::memory_order_relaxed);
    if (tail - head_.load(std::memory_order_acquire) >= kSize) {
      lost_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    slots_[tail % kSize] = record;
    tail_.store(tail + 1, std::memory_order_release);
  }

  // ...........................................................................
  // The next record; false when there is none.
  bool pop(Record* record) {
    const uint32_t head = head_.load(std::memory_order_relaxed);
    if (head == tail_.load(std::memory_order_acquire)) return false;
    *record = slots_[head % kSize];
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

  // ...........................................................................
  // What was lost since the last call.
  uint32_t takeLost() { return lost_.exchange(0, std::memory_order_relaxed); }

 private:
  static constexpr uint32_t kSize = 1024;
  std::array<Record, kSize> slots_{};
  std::atomic<uint32_t> head_{0};
  std::atomic<uint32_t> tail_{0};
  std::atomic<uint32_t> lost_{0};
};

// #############################################################################
// ASCII as the names of the SDK.
std::u16string wide(const std::string& text) {
  return std::u16string(text.begin(), text.end());
}

std::string narrow(const TChar* text) {
  std::string result;
  for (int32 i = 0; i < 128 && text[i] != 0; ++i) {
    result += text[i] < 128 ? static_cast<char>(text[i]) : '?';
  }
  return result;
}

const char* yes(bool value) { return value ? "yes" : "no"; }

// #############################################################################
// The plugin; see above.
class PortTrial : public SingleComponentEffect,
                  public IMidiMapping,
                  public IMidiMapping2,
                  public ITimerCallback {
 public:
  // ...........................................................................
  // Creates the plugin with `inputs` stereo inputs.
  explicit PortTrial(int32 inputs) : inputs_(inputs) {
    static std::atomic<int32> next{1};
    name_ = "#" + std::to_string(next.fetch_add(1)) + " (" +
            std::to_string(inputs) + " in)";
    processContextRequirements.needTempo().needTransportState();
  }

  // ...........................................................................
  // Creates the variant for the factory: `context` is the number of its audio
  // inputs.
  static FUnknown* create(void* context) {
    return static_cast<IAudioProcessor*>(
        new PortTrial(static_cast<int32>(reinterpret_cast<intptr_t>(context))));
  }

  // ###########################################################################
  // IPluginBase

  tresult PLUGIN_API initialize(FUnknown* context) SMTG_OVERRIDE {
    const tresult result = SingleComponentEffect::initialize(context);
    if (result != kResultOk) return result;
    addAudioOutput(STR16("Stereo Out"), SpeakerArr::kStereo);
    for (int32 i = 0; i < inputs_; ++i) {
      addAudioInput(inputName(i).c_str(), SpeakerArr::kStereo, kAux, 0);
    }
    addEventInput(STR16("MIDI In"), kChannels);
    addEventInput(STR16("Trial Remote A"), kChannels, kAux,
                  BusInfo::kDefaultActive);
    addEventInput(STR16("Trial Remote B"), kChannels, kMain,
                  BusInfo::kDefaultActive);
    addEventOutput(STR16("MIDI Out"), kChannels);
    for (int32 i = 1; i <= kOutputs; ++i) {
      addEventOutput(outputName(i).c_str(), kChannels, kAux,
                     BusInfo::kDefaultActive);
    }
    addSwitches();
    addControllers();
    log("initialize");
    writer_ = std::thread([this] { writeRecords(); });
    return kResultOk;
  }

  tresult PLUGIN_API terminate() SMTG_OVERRIDE {
    log("terminate");
    if (timer_ != nullptr) {
      timer_->stop();
      timer_->release();
      timer_ = nullptr;
    }
    {
      std::lock_guard<std::mutex> lock(writerMutex_);
      stopping_ = true;
    }
    writerWakes_.notify_all();
    if (writer_.joinable()) writer_.join();
    return SingleComponentEffect::terminate();
  }

  // ###########################################################################
  // IComponent

  int32 PLUGIN_API getBusCount(MediaType type, BusDirection dir) SMTG_OVERRIDE {
    const int32 count = SingleComponentEffect::getBusCount(type, dir);
    log(std::string("asks for the number of ") + kindOf(type, dir) + ": " +
        std::to_string(count));
    return count;
  }

  tresult PLUGIN_API getBusInfo(MediaType type, BusDirection dir, int32 index,
                                BusInfo& bus) SMTG_OVERRIDE {
    const tresult result =
        SingleComponentEffect::getBusInfo(type, dir, index, bus);
    log(std::string("asks for ") + kindOf(type, dir) + " " +
        std::to_string(index) + ": " +
        (result == kResultOk ? narrow(bus.name) : std::string("none")));
    return result;
  }

  tresult PLUGIN_API activateBus(MediaType type, BusDirection dir, int32 index,
                                 TBool state) SMTG_OVERRIDE {
    log(std::string("switches ") + kindOf(type, dir) + " " +
        std::to_string(index) + (state ? " on" : " off"));
    return SingleComponentEffect::activateBus(type, dir, index, state);
  }

  tresult PLUGIN_API setActive(TBool state) SMTG_OVERRIDE {
    log(state ? "is set active" : "is set inactive");
    return SingleComponentEffect::setActive(state);
  }

  tresult PLUGIN_API setState(IBStream* state) SMTG_OVERRIDE {
    if (state == nullptr) return kInvalidArgument;
    IBStreamer streamer(state, kLittleEndian);
    uint32 magic = 0;
    if (!streamer.readInt32u(magic) || magic != kStateMagic) return kResultFalse;
    for (const ParamID id : switches()) {
      double value = 0;
      if (!streamer.readDouble(value)) return kResultFalse;
      setParamNormalized(id, value);
    }
    // The names are the new ones when the call returns; the DAW is told behind
    // it.
    const bool isOther = renameOutputs() | renameInputs();
    log(std::string("gets a state; the names are others: ") + yes(isOther));
    if (isOther) announceLater();
    return kResultOk;
  }

  tresult PLUGIN_API getState(IBStream* state) SMTG_OVERRIDE {
    if (state == nullptr) return kInvalidArgument;
    IBStreamer streamer(state, kLittleEndian);
    if (!streamer.writeInt32u(kStateMagic)) return kResultFalse;
    for (const ParamID id : switches()) {
      if (!streamer.writeDouble(getParamNormalized(id))) return kResultFalse;
    }
    log("is asked for its state");
    return kResultOk;
  }

  // ###########################################################################
  // IAudioProcessor

  tresult PLUGIN_API setBusArrangements(SpeakerArrangement* inputs, int32 numIns,
                                        SpeakerArrangement* outputs,
                                        int32 numOuts) SMTG_OVERRIDE {
    log("is asked to take " + std::to_string(numIns) + " audio inputs and " +
        std::to_string(numOuts) + " audio outputs");
    const bool fits =
        numIns <= inputs_ && numOuts == 1 &&
        std::all_of(inputs, inputs + numIns,
                    [](SpeakerArrangement a) { return a == SpeakerArr::kStereo; }) &&
        outputs[0] == SpeakerArr::kStereo;
    return fits ? kResultTrue : kResultFalse;
  }

  tresult PLUGIN_API setupProcessing(ProcessSetup& setup) SMTG_OVERRIDE {
    log("is set up for " + std::to_string(setup.sampleRate) + " Hz, blocks of " +
        std::to_string(setup.maxSamplesPerBlock));
    sampleRate_ = setup.sampleRate;
    return SingleComponentEffect::setupProcessing(setup);
  }

  tresult PLUGIN_API setProcessing(TBool state) SMTG_OVERRIDE {
    log(state ? "starts processing" : "stops processing");
    return kResultOk;
  }

  uint32 PLUGIN_API getTailSamples() SMTG_OVERRIDE {
    tailAsked_.fetch_add(1, std::memory_order_relaxed);
    return tail_.load(std::memory_order_relaxed) ? kInfiniteTail : kNoTail;
  }

  tresult PLUGIN_API process(ProcessData& data) SMTG_OVERRIDE {
    calls_.fetch_add(1, std::memory_order_relaxed);
    takeParameters(data);
    takeEvents(data);
    if (data.numSamples <= 0) return kResultOk;
    listen(data);
    play(data);
    for (int32 b = 0; b < data.numOutputs; ++b) {
      AudioBusBuffers& bus = data.outputs[b];
      for (int32 c = 0; c < bus.numChannels; ++c) {
        if (bus.channelBuffers32 == nullptr || bus.channelBuffers32[c] == nullptr) {
          continue;
        }
        std::memset(bus.channelBuffers32[c], 0,
                    sizeof(float) * static_cast<size_t>(data.numSamples));
      }
      bus.silenceFlags = (uint64{1} << bus.numChannels) - 1;
    }
    position_ += data.numSamples;
    return kResultOk;
  }

  // ###########################################################################
  // IEditController

  tresult PLUGIN_API setComponentState(IBStream*) SMTG_OVERRIDE { return kResultOk; }

  tresult PLUGIN_API setComponentHandler(IComponentHandler* handler) SMTG_OVERRIDE {
    return SingleComponentEffect::setComponentHandler(handler);
  }

  tresult PLUGIN_API setParamNormalized(ParamID tag,
                                        ParamValue value) SMTG_OVERRIDE {
    const tresult result = SingleComponentEffect::setParamNormalized(tag, value);
    if (hasOtherNames()) announceLater();
    applySwitch(tag, value);
    return result;
  }

  // ###########################################################################
  // IMidiMapping

  tresult PLUGIN_API getMidiControllerAssignment(int32 bus, int16 channel,
                                                 CtrlNumber controller,
                                                 ParamID& id) SMTG_OVERRIDE {
    if (bus >= 0 && bus < kEventInputs) {
      mappingAsked_[static_cast<size_t>(bus)].fetch_add(1);
    }
    if (bus < 1 || bus >= kEventInputs || channel < 0 || channel >= kChannels ||
        controller < 0 || controller >= kControllers) {
      return kResultFalse;
    }
    id = inputController(bus, channel, controller);
    return kResultTrue;
  }

  // ###########################################################################
  // IMidiMapping2

  uint32 PLUGIN_API getNumMidi2ControllerAssignments(BusDirections dir) SMTG_OVERRIDE {
    log(std::string("asks IMidiMapping2 for controllers of MIDI 2.0, ") +
        (dir == kInput ? "in" : "out"));
    return 0;
  }

  tresult PLUGIN_API getMidi2ControllerAssignments(
      BusDirections, const Midi2ControllerParamIDAssignmentList&) SMTG_OVERRIDE {
    return kResultFalse;
  }

  uint32 PLUGIN_API getNumMidi1ControllerAssignments(BusDirections dir) SMTG_OVERRIDE {
    const uint32 count = dir == kInput
                             ? (kEventInputs - 1) * kChannels * kControllers
                             : 2 * kOutputs;
    log(std::string("asks IMidiMapping2 for controllers of MIDI 1.0, ") +
        (dir == kInput ? "in: " : "out: ") + std::to_string(count));
    return count;
  }

  tresult PLUGIN_API getMidi1ControllerAssignments(
      BusDirections dir,
      const Midi1ControllerParamIDAssignmentList& list) SMTG_OVERRIDE {
    uint32 count = 0;
    const auto add = [&](ParamID id, int32 bus, int32 channel, int32 controller) {
      if (count >= list.count) return;
      Midi1ControllerParamIDAssignment& entry = list.map[count++];
      entry.pId = id;
      entry.busIndex = bus;
      entry.channel = static_cast<MidiChannel>(channel);
      entry.controller = static_cast<CtrlNumber>(controller);
    };
    if (dir == kInput) {
      for (int32 bus = 1; bus < kEventInputs; ++bus) {
        for (int32 channel = 0; channel < kChannels; ++channel) {
          for (int32 controller = 0; controller < kControllers; ++controller) {
            add(inputController(bus, channel, controller), bus, channel, controller);
          }
        }
      }
    } else {
      for (int32 bus = 1; bus <= kOutputs; ++bus) {
        add(outputController(bus, false), bus, 0, kCtrlModWheel);
        add(outputController(bus, true), bus, 0, kPitchBend);
      }
    }
    log("takes " + std::to_string(count) + " assignments of IMidiMapping2, " +
        (dir == kInput ? "in" : "out"));
    return count == list.count ? kResultTrue : kResultFalse;
  }

  // ###########################################################################
  // ITimerCallback

  // [UI thread] Renames what the switches ask for and tells the DAW.
  void onTimer(Timer*) SMTG_OVERRIDE {
    timer_->stop();
    timer_->release();
    timer_ = nullptr;
    renameOutputs();
    renameInputs();
    IComponentHandler* handler = getComponentHandler();
    if (handler == nullptr) {
      log("has nobody to tell about its names");
      return;
    }
    const tresult result = handler->restartComponent(kIoTitlesChanged);
    log("told the DAW that names changed: " + std::to_string(result));
  }

  // ###########################################################################
  // FUnknown

  OBJ_METHODS(PortTrial, SingleComponentEffect)
  tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE {
    if (FUnknownPrivate::iidEqual(_iid, IMidiMapping::iid)) {
      logOnce(&askedMapping_, "asks for IMidiMapping");
    }
    if (FUnknownPrivate::iidEqual(_iid, IMidiMapping2::iid)) {
      logOnce(&askedMapping2_, "asks for IMidiMapping2");
    }
    DEF_INTERFACE(IMidiMapping)
    DEF_INTERFACE(IMidiMapping2)
    return SingleComponentEffect::queryInterface(_iid, obj);
  }
  REFCOUNT_METHODS(SingleComponentEffect)

 private:
  static constexpr uint32 kStateMagic = 0x52545041;  // "APTR"

  // ...........................................................................
  // Names and logs

  static const char* kindOf(MediaType type, BusDirection dir) {
    if (type == kAudio) return dir == kInput ? "audio input" : "audio output";
    return dir == kInput ? "MIDI input" : "MIDI output";
  }

  void log(const std::string& line) const {
    Log::shared().write(name_ + " " + line);
  }

  void logOnce(std::atomic<bool>* done, const char* line) const {
    if (!done->exchange(true)) log(line);
  }

  // The name of output `index`, from 1, in the set the switch names.
  std::u16string outputName(int32 index) const {
    static const char* const kSets[kNameSets] = {"Port ", "Node ", "Voice "};
    return wide(kSets[nameSet_] + std::to_string(index));
  }

  std::u16string inputName(int32 index) const {
    return wide((inputNameSet_ == 0 ? "In " : "Record ") + std::to_string(index + 1));
  }

  // ...........................................................................
  // Parameters

  static ParamID inputController(int32 bus, int32 channel, int32 controller) {
    return kInputControllers +
           static_cast<ParamID>(((bus - 1) * kChannels + channel) * kControllers +
                                controller);
  }

  static ParamID outputController(int32 bus, bool isBend) {
    return kOutputControllers + static_cast<ParamID>(bus * 2 + (isBend ? 1 : 0));
  }

  // What the state holds, in its order.
  static const std::array<ParamID, 7>& switches() {
    static const std::array<ParamID, 7> ids = {
        kNames, kNotes, kControllersOn, kControllerWay, kTail, kPingOutput,
        kInputNames};
    return ids;
  }

  void addList(const TChar* title, ParamID id,
               std::initializer_list<const TChar*> values, int32 first,
               int32 flags = 0) {
    auto* list = new StringListParameter(
        title, id, nullptr, ParameterInfo::kCanAutomate | ParameterInfo::kIsList | flags);
    for (const TChar* value : values) list->appendString(value);
    list->getInfo().defaultNormalizedValue = list->toNormalized(first);
    list->setNormalized(list->getInfo().defaultNormalizedValue);
    parameters.addParameter(list);
  }

  void addSwitches() {
    addList(STR16("Names"), kNames, {STR16("Port"), STR16("Node"), STR16("Voice")}, 0);
    addList(STR16("Notes"), kNotes, {STR16("Off"), STR16("On")}, 0);
    addList(STR16("Controllers"), kControllersOn, {STR16("Off"), STR16("On")}, 0);
    addList(STR16("Controller Way"), kControllerWay,
            {STR16("Events"), STR16("Parameters")}, 0);
    addList(STR16("Tail"), kTail, {STR16("None"), STR16("Infinite")}, 1);
    // They are there without an input as well, so that all states are alike.
    const int32 hidden = inputs_ > 0 ? 0 : ParameterInfo::kIsHidden;
    parameters.addParameter(STR16("Ping Output"), nullptr, kOutputs, 0,
                            ParameterInfo::kCanAutomate | hidden, kPingOutput);
    addList(STR16("Input Names"), kInputNames, {STR16("In"), STR16("Record")}, 0,
            hidden);
    for (int32 i = 0; i < inputs_; ++i) {
      const std::u16string title = wide("Level " + std::to_string(i + 1));
      parameters.addParameter(title.c_str(), nullptr, 0, 0, ParameterInfo::kIsReadOnly,
                              kLevels + static_cast<ParamID>(i));
    }
  }

  // The hidden parameters a DAW maps controllers to.
  void addControllers() {
    for (int32 bus = 1; bus < kEventInputs; ++bus) {
      for (int32 channel = 0; channel < kChannels; ++channel) {
        for (int32 controller = 0; controller < kControllers; ++controller) {
          const std::u16string title =
              wide(std::string(bus == 1 ? "A" : "B") + " CC " +
                   std::to_string(controller) + " channel " +
                   std::to_string(channel + 1));
          parameters.addParameter(title.c_str(), nullptr, 0,
                                  controller == kPitchBend ? 0.5 : 0,
                                  ParameterInfo::kIsHidden,
                                  inputController(bus, channel, controller));
        }
      }
    }
    for (int32 bus = 1; bus <= kOutputs; ++bus) {
      for (const bool isBend : {false, true}) {
        const std::u16string title =
            wide("Output " + std::to_string(bus) + (isBend ? " Bend" : " CC 1"));
        parameters.addParameter(title.c_str(), nullptr, 0, isBend ? 0.5 : 0,
                                ParameterInfo::kIsHidden,
                                outputController(bus, isBend));
      }
    }
  }

  // [any thread] Takes a switch over for the realtime thread.
  void applySwitch(ParamID id, ParamValue value) {
    const bool isOn = value >= 0.5;
    switch (id) {
      case kNotes:
        notes_.store(isOn, std::memory_order_relaxed);
        break;
      case kControllersOn:
        controllers_.store(isOn, std::memory_order_relaxed);
        break;
      case kControllerWay:
        asParameters_.store(isOn, std::memory_order_relaxed);
        break;
      case kTail:
        tail_.store(isOn, std::memory_order_relaxed);
        break;
      case kPingOutput:
        ping_.store(static_cast<int32>(std::lround(value * kOutputs)),
                    std::memory_order_relaxed);
        break;
      default:
        break;
    }
  }

  // The sets of names the switches ask for.
  int32 wantedNames() {
    return static_cast<int32>(
        std::lround(getParamNormalized(kNames) * (kNameSets - 1)));
  }

  int32 wantedInputNames() { return getParamNormalized(kInputNames) >= 0.5 ? 1 : 0; }

  bool hasOtherNames() {
    return wantedNames() != nameSet_ ||
           (inputs_ > 0 && wantedInputNames() != inputNameSet_);
  }

  // [UI thread] Gives the outputs the names of the switch; false when they have
  // them.
  bool renameOutputs() {
    const int32 set = wantedNames();
    if (set == nameSet_) return false;
    nameSet_ = set;
    for (int32 i = 1; i <= kOutputs; ++i) {
      eventOutputs[static_cast<size_t>(i)]->setName(outputName(i));
    }
    return true;
  }

  bool renameInputs() {
    const int32 set = wantedInputNames();
    if (set == inputNameSet_) return false;
    inputNameSet_ = set;
    for (int32 i = 0; i < inputs_; ++i) {
      audioInputs[static_cast<size_t>(i)]->setName(inputName(i));
    }
    return inputs_ > 0;
  }

  // [UI thread] Behind the call that is running.
  void announceLater() {
    if (timer_ == nullptr) timer_ = Timer::create(this, 20);
  }

  // ...........................................................................
  // [realtime] What comes in

  void takeParameters(ProcessData& data) {
    IParameterChanges* changes = data.inputParameterChanges;
    if (changes == nullptr) return;
    for (int32 i = 0; i < changes->getParameterCount(); ++i) {
      IParamValueQueue* queue = changes->getParameterData(i);
      if (queue == nullptr) continue;
      const ParamID id = queue->getParameterId();
      for (int32 p = 0; p < queue->getPointCount(); ++p) {
        int32 offset = 0;
        ParamValue value = 0;
        if (queue->getPoint(p, offset, value) != kResultTrue) continue;
        applySwitch(id, value);
        if (id < kInputControllers || id >= kOutputControllers) continue;
        const int32 index = static_cast<int32>(id - kInputControllers);
        Record record;
        record.kind = Record::kParameter;
        record.bus = 1 + index / (kChannels * kControllers);
        record.channel = index / kControllers % kChannels;
        record.data = index % kControllers;
        record.value = value;
        record.frame = position_ + offset;
        cameIn(record);
      }
    }
  }

  void takeEvents(ProcessData& data) {
    IEventList* events = data.inputEvents;
    if (events == nullptr) return;
    for (int32 i = 0; i < events->getEventCount(); ++i) {
      Event e{};
      if (events->getEvent(i, e) != kResultOk) continue;
      Record record;
      record.bus = e.busIndex;
      record.frame = position_ + e.sampleOffset;
      if (e.type == Event::kNoteOnEvent) {
        record.status = 0x90;
        record.channel = e.noteOn.channel;
        record.data = e.noteOn.pitch;
        record.value = e.noteOn.velocity;
      } else if (e.type == Event::kNoteOffEvent) {
        record.status = 0x80;
        record.channel = e.noteOff.channel;
        record.data = e.noteOff.pitch;
        record.value = e.noteOff.velocity;
      } else if (e.type == Event::kPolyPressureEvent) {
        record.status = 0xA0;
        record.channel = e.polyPressure.channel;
        record.data = e.polyPressure.pitch;
        record.value = e.polyPressure.pressure;
      } else {
        record.status = 0;
        record.data = e.type;
      }
      cameIn(record);
    }
  }

  void cameIn(const Record& record) {
    if (record.bus >= 0 && record.bus < kEventInputs) {
      eventsIn_[static_cast<size_t>(record.bus)].fetch_add(1, std::memory_order_relaxed);
    }
    records_.push(record);
  }

  // The level of every audio input, and when it first hears a ping.
  void listen(ProcessData& data) {
    for (int32 b = 0; b < std::min(data.numInputs, inputs_); ++b) {
      const AudioBusBuffers& bus = data.inputs[b];
      float peak = 0;
      int32 first = -1;
      for (int32 c = 0; c < bus.numChannels; ++c) {
        const float* samples =
            bus.channelBuffers32 != nullptr ? bus.channelBuffers32[c] : nullptr;
        for (int32 i = 0; samples != nullptr && i < data.numSamples; ++i) {
          const float level = std::fabs(samples[i]);
          peak = std::max(peak, level);
          if (level > kAudible && (first < 0 || i < first)) first = i;
        }
      }
      const size_t input = static_cast<size_t>(b);
      if (first >= 0 && isWaiting_[input] && position_ + first >= pingFrame_) {
        isWaiting_[input] = false;
        Record record;
        record.kind = Record::kHeard;
        record.bus = b;
        record.frame = position_ + first - pingFrame_;
        records_.push(record);
      }
      levels_[input] = std::max(peak, levels_[input] * 0.8f);
    }
    levelFrames_ += data.numSamples;
    if (inputs_ == 0 || levelFrames_ < sampleRate_ / 20 ||
        data.outputParameterChanges == nullptr) {
      return;
    }
    levelFrames_ = 0;
    for (int32 b = 0; b < inputs_; ++b) {
      const size_t input = static_cast<size_t>(b);
      const float shown = std::min(1.0f, levels_[input]);
      if (std::fabs(shown - shownLevels_[input]) < 0.005f) continue;
      shownLevels_[input] = shown;
      setOutput(data, kLevels + static_cast<ParamID>(b), 0, shown);
    }
  }

  // ...........................................................................
  // [realtime] What goes out

  static void setOutput(ProcessData& data, ParamID id, int32 offset, double value) {
    if (data.outputParameterChanges == nullptr) return;
    int32 index = 0;
    IParamValueQueue* queue =
        data.outputParameterChanges->addParameterData(id, index);
    if (queue != nullptr) queue->addPoint(offset, value, index);
  }

  void send(ProcessData& data, Event& e, int32 bus, int32 offset) {
    e.busIndex = bus;
    e.sampleOffset = offset;
    if (data.outputEvents == nullptr) return;
    if (data.outputEvents->addEvent(e) == kResultOk) {
      eventsOut_[static_cast<size_t>(bus)].fetch_add(1, std::memory_order_relaxed);
    } else {
      refused_.fetch_add(1, std::memory_order_relaxed);
    }
  }

  void sendNote(ProcessData& data, bool isOn, int32 bus, int16 pitch, int32 offset) {
    Event e{};
    if (isOn) {
      e.type = Event::kNoteOnEvent;
      e.noteOn.pitch = pitch;
      e.noteOn.velocity = 0.8f;
      e.noteOn.noteId = -1;
    } else {
      e.type = Event::kNoteOffEvent;
      e.noteOff.pitch = pitch;
      e.noteOff.noteId = -1;
    }
    send(data, e, bus, offset);
  }

  void sendController(ProcessData& data, int32 bus, bool isBend, int32 value,
                      int32 offset) {
    if (asParameters_.load(std::memory_order_relaxed)) {
      if (bus == 0) return;
      setOutput(data, outputController(bus, isBend), offset, value / 127.0);
      return;
    }
    Event e{};
    e.type = Event::kLegacyMIDICCOutEvent;
    e.midiCCOut.controlNumber = static_cast<uint8>(isBend ? kPitchBend : kCtrlModWheel);
    e.midiCCOut.value = static_cast<int8>(isBend ? 0 : value);
    e.midiCCOut.value2 = static_cast<int8>(isBend ? value : 0);
    send(data, e, bus, offset);
  }

  // The notes and controllers of the beats and the ping of this block. The
  // beats run on while the DAW is stopped.
  void play(ProcessData& data) {
    double tempo = 120;
    if (const ProcessContext* context = data.processContext) {
      if ((context->state & ProcessContext::kTempoValid) != 0 && context->tempo > 1) {
        tempo = context->tempo;
      }
    }
    const int64 half = std::max<int64>(1, std::llround(sampleRate_ * 30 / tempo));
    const int64 end = position_ + data.numSamples;
    if (nextHalf_ < position_) nextHalf_ = position_;
    while (nextHalf_ < end) {
      const int32 offset = static_cast<int32>(nextHalf_ - position_);
      if (isBeat_) {
        beat_ += 1;
        sounds_ = notes_.load(std::memory_order_relaxed);
        for (int32 bus = 0; bus <= kOutputs; ++bus) {
          if (controllers_.load(std::memory_order_relaxed)) {
            // Each output has a value of its own, which moves with the beats.
            const int32 value = (bus + beat_) % 128;
            sendController(data, bus, false, value, offset);
            sendController(data, bus, true, value, offset);
          }
          if (sounds_) sendNote(data, true, bus, pitchOf(bus), offset);
        }
      } else if (sounds_) {
        for (int32 bus = 0; bus <= kOutputs; ++bus) {
          sendNote(data, false, bus, pitchOf(bus), offset);
        }
        sounds_ = false;
      }
      isBeat_ = !isBeat_;
      nextHalf_ += half;
    }
    playPing(data, end);
  }

  static int16 pitchOf(int32 bus) { return static_cast<int16>(35 + bus); }

  void playPing(ProcessData& data, int64 end) {
    if (pingEnd_ >= position_ && pingEnd_ < end) {
      sendNote(data, false, pinged_, 60, static_cast<int32>(pingEnd_ - position_));
      pingEnd_ = -1;
    }
    const int32 output = ping_.load(std::memory_order_relaxed);
    if (nextPing_ < position_) nextPing_ = position_;
    if (nextPing_ >= end) return;
    const int32 offset = static_cast<int32>(nextPing_ - position_);
    if (output > 0 && output <= kOutputs && pingEnd_ < 0) {
      sendNote(data, true, output, 60, offset);
      pinged_ = output;
      pingFrame_ = nextPing_;
      pingEnd_ = nextPing_ + std::llround(sampleRate_ / 4);
      std::fill(isWaiting_.begin(), isWaiting_.end(), true);
    }
    nextPing_ += std::llround(sampleRate_);
  }

  // ...........................................................................
  // [thread of the log] Writes a summary per second.

  void writeRecords() {
    std::unique_lock<std::mutex> lock(writerMutex_);
    while (!stopping_) {
      writerWakes_.wait_for(lock, std::chrono::seconds(1));
      writeSummary();
    }
  }

  void writeSummary() {
    std::string line;
    const uint32_t calls = calls_.exchange(0);
    if (calls != lastCalls_ || calls > 0) {
      line = "processes " + std::to_string(calls) + " blocks a second";
    }
    lastCalls_ = calls;
    for (size_t bus = 0; bus < eventsIn_.size(); ++bus) {
      const uint32_t count = eventsIn_[bus].exchange(0);
      if (count > 0) {
        line += "; in " + std::to_string(bus) + ": " + std::to_string(count);
      }
    }
    // Outputs side by side that sent the same number are one entry.
    std::array<uint32_t, kOutputs + 1> sent{};
    for (size_t bus = 0; bus < sent.size(); ++bus) sent[bus] = eventsOut_[bus].exchange(0);
    for (size_t bus = 0; bus < sent.size();) {
      size_t last = bus;
      while (last + 1 < sent.size() && sent[last + 1] == sent[bus]) ++last;
      if (sent[bus] > 0) {
        line += "; out " + std::to_string(bus) +
                (last > bus ? " to " + std::to_string(last) : std::string()) + ": " +
                std::to_string(sent[bus]);
      }
      bus = last + 1;
    }
    if (const uint32_t refused = refused_.exchange(0)) {
      line += "; the DAW refused " + std::to_string(refused);
    }
    if (!line.empty()) log(line);
    if (const uint32_t asked = tailAsked_.exchange(0)) {
      log("asked for the tail " + std::to_string(asked) + " times: " +
          (tail_.load() ? "infinite" : "none"));
    }
    for (size_t bus = 0; bus < mappingAsked_.size(); ++bus) {
      if (const uint32_t asked = mappingAsked_[bus].exchange(0)) {
        log("asked IMidiMapping for MIDI input " + std::to_string(bus) + ", " +
            std::to_string(asked) + " times");
      }
    }
    Record record;
    // What comes in faster than this is in the counts above.
    for (int i = 0; i < 100 && records_.pop(&record); ++i) writeRecord(record);
    uint32_t left = records_.takeLost();
    while (records_.pop(&record)) ++left;
    if (left > 0) log("... and " + std::to_string(left) + " more");
  }

  void writeRecord(const Record& record) const {
    char text[160];
    if (record.kind == Record::kHeard) {
      std::snprintf(text, sizeof(text), "audio input %d hears the ping after %lld frames",
                    record.bus + 1, static_cast<long long>(record.frame));
    } else if (record.kind == Record::kParameter) {
      std::snprintf(text, sizeof(text),
                    "MIDI input %d, channel %d, controller %d = %.4f at frame %lld",
                    record.bus, record.channel + 1, record.data, record.value,
                    static_cast<long long>(record.frame));
    } else {
      std::snprintf(text, sizeof(text),
                    "MIDI input %d, channel %d, status %02x, %d = %.3f at frame %lld",
                    record.bus, record.channel + 1, record.status, record.data,
                    record.value, static_cast<long long>(record.frame));
    }
    log(text);
  }

  const int32 inputs_;
  std::string name_;
  double sampleRate_ = 48000;
  std::atomic<bool> askedMapping_{false};
  std::atomic<bool> askedMapping2_{false};

  // The names the buses have (UI thread).
  int32 nameSet_ = 0;
  int32 inputNameSet_ = 0;
  Timer* timer_ = nullptr;

  // The switches.
  std::atomic<bool> notes_{false};
  std::atomic<bool> controllers_{false};
  std::atomic<bool> asParameters_{false};
  std::atomic<bool> tail_{true};
  std::atomic<int32> ping_{0};

  // The realtime thread.
  int64 position_ = 0;
  int64 nextHalf_ = 0;
  bool isBeat_ = true;
  int32 beat_ = 0;
  bool sounds_ = false;
  int64 nextPing_ = 0;
  int64 pingFrame_ = 0;
  int64 pingEnd_ = -1;
  int32 pinged_ = 0;
  std::array<bool, 64> isWaiting_{};
  std::array<float, 64> levels_{};
  std::array<float, 64> shownLevels_{};
  double levelFrames_ = 0;

  // What the log writes.
  Records records_;
  std::atomic<uint32_t> calls_{0};
  uint32_t lastCalls_ = 0;
  std::array<std::atomic<uint32_t>, kEventInputs> eventsIn_{};
  std::array<std::atomic<uint32_t>, kOutputs + 1> eventsOut_{};
  std::atomic<uint32_t> refused_{0};
  mutable std::atomic<uint32_t> tailAsked_{0};
  std::array<std::atomic<uint32_t>, kEventInputs> mappingAsked_{};
  std::mutex writerMutex_;
  std::condition_variable writerWakes_;
  bool stopping_ = false;
  std::thread writer_;
};

}  // namespace aud_vst3_trial

// #############################################################################
// The factory: the four variants, each with an id of its own.
#define AUD_TRIAL_CLASS(number, name, inputs)                                  \
  {                                                                            \
    const TUID cid = INLINE_UID(0x41554450u, 0x4F525454u, 0x5249414Cu, number); \
    static const PClassInfo2 info(cid, PClassInfo::kManyInstances,             \
                                  kVstAudioEffectClass, name, 0,               \
                                  "Instrument|Tools", nullptr, "1.0.0",        \
                                  kVstVersionString);                          \
    gPluginFactory->registerClass(&info, aud_vst3_trial::PortTrial::create,    \
                                  reinterpret_cast<void*>(intptr_t{inputs}));  \
  }

BEGIN_FACTORY_DEF("audaudio", "https://github.com/audaudio/aud_audio_vst3", "")

AUD_TRIAL_CLASS(1u, "Aud Port Trial", 0)
AUD_TRIAL_CLASS(2u, "Aud Port Trial 2 In", 2)
AUD_TRIAL_CLASS(3u, "Aud Port Trial 16 In", 16)
AUD_TRIAL_CLASS(4u, "Aud Port Trial 64 In", 64)

END_FACTORY

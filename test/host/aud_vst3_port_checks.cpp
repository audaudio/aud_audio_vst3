// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

#include "aud_vst3_port_checks.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

constexpr double kSampleRate = 48000;
constexpr int32 kOutputs = 65;
constexpr int32 kGraphInput = 0;
constexpr int32 kRemote = 1;
// The channel whose controllers the editor takes as orders, from 0.
constexpr int32 kOrders = 15;
// What is left of a note in the filter of the graph is silence.
constexpr float kSilence = 1e-5f;
// The most events one block carries.
constexpr int32 kMaxEvents = 20000;

using Clock = std::chrono::steady_clock;

double secondsSince(Clock::time_point start) {
  return std::chrono::duration<double>(Clock::now() - start).count();
}

// A MIDI message at an event bus and a frame.
struct Midi {
  int64 frame = 0;
  int32 bus = 0;
  int32 status = 0;
  int32 data1 = 0;
  int32 data2 = 0;

  bool operator==(const Midi& other) const {
    return frame == other.frame && bus == other.bus && status == other.status &&
           data1 == other.data1 && data2 == other.data2;
  }
};

int32 sevenBits(double value) { return static_cast<int32>(std::lround(value * 127)); }

// What a DAW hears of the plugin.
class Handler : public IComponentHandler, public IComponentHandler2 {
 public:
  tresult PLUGIN_API beginEdit(ParamID) override { return kResultOk; }
  tresult PLUGIN_API performEdit(ParamID, ParamValue) override { return kResultOk; }
  tresult PLUGIN_API endEdit(ParamID) override { return kResultOk; }
  tresult PLUGIN_API restartComponent(int32 flags) override {
    for (int32 bit = 0; bit < 31; ++bit) {
      if ((flags & (1 << bit)) != 0) restarts[1 << bit] += 1;
    }
    return kResultOk;
  }
  tresult PLUGIN_API setDirty(TBool state) override {
    dirty += state ? 1 : 0;
    return kResultOk;
  }
  tresult PLUGIN_API requestOpenEditor(FIDString) override { return kResultOk; }
  tresult PLUGIN_API startGroupEdit() override { return kResultOk; }
  tresult PLUGIN_API finishGroupEdit() override { return kResultOk; }
  tresult PLUGIN_API queryInterface(const TUID iid, void** object) override {
    QUERY_INTERFACE(iid, object, FUnknown::iid, IComponentHandler)
    QUERY_INTERFACE(iid, object, IComponentHandler::iid, IComponentHandler)
    QUERY_INTERFACE(iid, object, IComponentHandler2::iid, IComponentHandler2)
    *object = nullptr;
    return kNoInterface;
  }
  uint32 PLUGIN_API addRef() override { return 1; }
  uint32 PLUGIN_API release() override { return 1; }

  // How often the plugin told that new names are there.
  int titles() { return restarts[kIoTitlesChanged]; }

  std::map<int32, int> restarts;
  int dirty = 0;
};

// An instance with all its buses on, whose blocks a thread renders in realtime.
class PortInstance {
 public:
  explicit PortInstance(const PortHost& host) : host_(host) {
    component_ = host.factory->createInstance<IComponent>(host.cid);
    if (!component_ || component_->initialize(host.host) != kResultOk) {
      component_ = nullptr;
      return;
    }
    processor_ = FUnknownPtr<IAudioProcessor>(component_);
    controller_ = FUnknownPtr<IEditController>(component_);
    mapping_ = FUnknownPtr<IMidiMapping>(component_);
    controller_->setComponentHandler(&handler);
  }

  ~PortInstance() { end(); }

  // Ends the instance, as a DAW that removes the plugin.
  void end() {
    stop();
    if (!component_) return;
    controller_->setComponentHandler(nullptr);
    component_->terminate();
    mapping_ = nullptr;
    controller_ = nullptr;
    processor_ = nullptr;
    component_ = nullptr;
  }

  bool isValid() const { return component_ && processor_ && controller_ && mapping_; }
  IComponent* component() const { return component_; }
  IEditController* controller() const { return controller_; }
  IAudioProcessor* processor() const { return processor_; }
  IMidiMapping* mapping() const { return mapping_; }

  // The names of the event buses; "?" for one that is no auxiliary bus the DAW
  // switches on by itself, behind the first.
  std::vector<std::string> names(BusDirection direction) const {
    std::vector<std::string> names;
    const int32 count = component_->getBusCount(kEvent, direction);
    for (int32 i = 0; i < count; ++i) {
      BusInfo info{};
      const bool ok =
          component_->getBusInfo(kEvent, direction, i, info) == kResultOk &&
          info.channelCount == 16 && (info.flags & BusInfo::kDefaultActive) != 0 &&
          info.busType == (i == 0 ? kMain : kAux);
      std::string name;
      for (int c = 0; ok && c < 128 && info.name[c] != 0; ++c) {
        name += static_cast<char>(info.name[c]);
      }
      names.push_back(ok ? name : "?");
    }
    return names;
  }

  std::vector<char> state() const {
    MemoryStream stream;
    if (component_->getState(&stream) != kResultOk) return {};
    return {stream.getData(), stream.getData() + stream.getSize()};
  }

  bool setState(const std::vector<char>& state) const {
    MemoryStream stream(const_cast<char*>(state.data()),
                        static_cast<TSize>(state.size()));
    return component_->setState(&stream) == kResultOk;
  }

  // Renders blocks of `frames` frames in realtime until stop().
  void start(int32 frames) {
    frames_ = frames;
    ProcessSetup setup{kRealtime, kSample32, frames, kSampleRate};
    processor_->setupProcessing(setup);
    component_->activateBus(kAudio, kOutput, 0, true);
    for (const BusDirection direction : {kInput, kOutput}) {
      for (int32 i = 0; i < component_->getBusCount(kEvent, direction); ++i) {
        component_->activateBus(kEvent, direction, i, true);
      }
    }
    component_->setActive(true);
    processor_->setProcessing(true);
    stopping_ = false;
    thread_ = std::thread([this] { run(); });
  }

  void stop() {
    if (!thread_.joinable()) return;
    stopping_ = true;
    thread_.join();
    processor_->setProcessing(false);
    component_->setActive(false);
  }

  // The frame a message sent now is at, at the earliest.
  int64 soon() {
    std::lock_guard<std::mutex> lock(mutex_);
    return position_ + 2 * frames_;
  }

  // Sends messages to the inputs, each at its frame: notes and poly pressure as
  // events, the rest as the parameters the mapping names.
  void send(const std::vector<Midi>& messages) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const Midi& message : messages) arriving_.push_back(message);
  }

  // Tells the editor what to do, through the second input. Of two values of a
  // parameter at the same frame a DAW sends the last one only: each order has a
  // frame of its own.
  void order(int32 number, int32 value) {
    lastOrder_ = std::max(soon(), lastOrder_ + 1);
    send({{lastOrder_, kRemote, 0xB0 | kOrders, number, value}});
  }

  // What left since the last call, and how loud it was.
  std::vector<Midi> take(float* peak = nullptr) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Midi> left;
    left.swap(left_);
    if (peak != nullptr) *peak = peak_;
    peak_ = 0;
    return left;
  }

  Handler handler;

  // The most events the list of the DAW takes with one block; set before start().
  int32 roomOfDaw = kMaxEvents;

 private:
  void run() {
    const double period = frames_ / kSampleRate;
    if (host_.becomeRealtime) host_.becomeRealtime(period);
    std::vector<float> left(static_cast<size_t>(frames_));
    std::vector<float> right(static_cast<size_t>(frames_));
    float* channels[2] = {left.data(), right.data()};
    EventList in(kMaxEvents);
    EventList out(roomOfDaw);
    ParameterChanges changes(256);
    const auto start = Clock::now();
    for (int64 block = 0; !stopping_; ++block) {
      takeArriving(in, changes);
      AudioBusBuffers output{};
      output.numChannels = 2;
      output.channelBuffers32 = channels;
      ProcessContext context{};
      context.state = ProcessContext::kTempoValid;
      context.tempo = 120;
      context.sampleRate = kSampleRate;
      ProcessData data{};
      data.processMode = kRealtime;
      data.symbolicSampleSize = kSample32;
      data.numSamples = frames_;
      data.numOutputs = 1;
      data.outputs = &output;
      data.inputParameterChanges = &changes;
      data.inputEvents = &in;
      data.outputEvents = &out;
      data.processContext = &context;
      processor_->process(data);
      in.clear();
      changes.clearQueue();
      keepLeft(out, left);
      out.clear();
      const auto due = start + std::chrono::duration_cast<Clock::duration>(
                                   std::chrono::duration<double>(period * (block + 1)));
      std::this_thread::sleep_until(due);
    }
  }

  // [audio thread] The messages of the next block.
  void takeArriving(EventList& events, ParameterChanges& changes) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Midi> later;
    for (const Midi& m : arriving_) {
      if (m.frame >= position_ + frames_) {
        later.push_back(m);
        continue;
      }
      const int32 offset = static_cast<int32>(std::max<int64>(0, m.frame - position_));
      const int16 channel = static_cast<int16>(m.status & 0x0F);
      Event e{};
      e.busIndex = m.bus;
      e.sampleOffset = offset;
      switch (m.status & 0xF0) {
        case 0x90:
          e.type = Event::kNoteOnEvent;
          e.noteOn.channel = channel;
          e.noteOn.pitch = static_cast<int16>(m.data1);
          e.noteOn.velocity = static_cast<float>(m.data2) / 127;
          e.noteOn.noteId = -1;
          events.addEvent(e);
          break;
        case 0x80:
          e.type = Event::kNoteOffEvent;
          e.noteOff.channel = channel;
          e.noteOff.pitch = static_cast<int16>(m.data1);
          e.noteOff.velocity = static_cast<float>(m.data2) / 127;
          e.noteOff.noteId = -1;
          events.addEvent(e);
          break;
        case 0xA0:
          e.type = Event::kPolyPressureEvent;
          e.polyPressure.channel = channel;
          e.polyPressure.pitch = static_cast<int16>(m.data1);
          e.polyPressure.pressure = static_cast<float>(m.data2) / 127;
          e.polyPressure.noteId = -1;
          events.addEvent(e);
          break;
        default:
          setController(changes, m, channel, offset);
          break;
      }
    }
    arriving_.swap(later);
  }

  void setController(ParameterChanges& changes, const Midi& m, int16 channel,
                     int32 offset) {
    CtrlNumber controller = static_cast<CtrlNumber>(m.data1);
    double value = m.data2 / 127.0;
    if ((m.status & 0xF0) == 0xD0) {
      controller = kAfterTouch;
      value = m.data1 / 127.0;
    } else if ((m.status & 0xF0) == 0xE0) {
      controller = kPitchBend;
      value = (m.data1 | (m.data2 << 7)) / 16383.0;
    }
    ParamID id = 0;
    if (mapping_->getMidiControllerAssignment(m.bus, channel, controller, id) !=
        kResultTrue) {
      return;
    }
    int32 index = 0;
    if (IParamValueQueue* queue = changes.addParameterData(id, index)) {
      queue->addPoint(offset, value, index);
    }
  }

  // [audio thread] Keeps what left with a block.
  void keepLeft(EventList& events, const std::vector<float>& samples) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (int32 i = 0; i < events.getEventCount(); ++i) {
      Event e{};
      if (events.getEvent(i, e) != kResultOk) continue;
      Midi m;
      m.frame = position_ + e.sampleOffset;
      m.bus = e.busIndex;
      switch (e.type) {
        case Event::kNoteOnEvent:
          m.status = 0x90 | e.noteOn.channel;
          m.data1 = e.noteOn.pitch;
          m.data2 = sevenBits(e.noteOn.velocity);
          break;
        case Event::kNoteOffEvent:
          m.status = 0x80 | e.noteOff.channel;
          m.data1 = e.noteOff.pitch;
          m.data2 = sevenBits(e.noteOff.velocity);
          break;
        case Event::kPolyPressureEvent:
          m.status = 0xA0 | e.polyPressure.channel;
          m.data1 = e.polyPressure.pitch;
          m.data2 = sevenBits(e.polyPressure.pressure);
          break;
        case Event::kLegacyMIDICCOutEvent:
          m.status = e.midiCCOut.channel;
          m.data1 = e.midiCCOut.value;
          m.data2 = e.midiCCOut.value2;
          if (e.midiCCOut.controlNumber == kAfterTouch) {
            m.status |= 0xD0;
          } else if (e.midiCCOut.controlNumber == kPitchBend) {
            m.status |= 0xE0;
          } else {
            m.status |= 0xB0;
            m.data1 = e.midiCCOut.controlNumber;
            m.data2 = e.midiCCOut.value;
          }
          break;
        default:
          m.status = -1;
          break;
      }
      left_.push_back(m);
    }
    for (const float sample : samples) peak_ = std::max(peak_, std::fabs(sample));
    position_ += frames_;
  }

  const PortHost& host_;
  IPtr<IComponent> component_;
  FUnknownPtr<IAudioProcessor> processor_;
  FUnknownPtr<IEditController> controller_;
  FUnknownPtr<IMidiMapping> mapping_;
  int32 frames_ = 128;
  int64 lastOrder_ = 0;
  std::atomic<bool> stopping_{false};
  std::thread thread_;

  std::mutex mutex_;
  int64 position_ = 0;
  std::vector<Midi> arriving_;
  std::vector<Midi> left_;
  float peak_ = 0;
};

// #############################################################################
// What the runs share: reports, and the lines the editor prints.
class Checks {
 public:
  explicit Checks(const PortHost& host) : host_(host) {}

 protected:
  void report(const std::string& check, bool ok, const std::string& detail) const {
    host_.report(check, ok, detail);
  }

  static std::string truth(bool value) { return value ? "true" : "false"; }

  static std::string milliseconds(int64 frames) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f",
                  static_cast<double>(frames) / kSampleRate * 1000);
    return text;
  }

  static bool contains(const std::vector<char>& bytes, const std::string& text) {
    return std::search(bytes.begin(), bytes.end(), text.begin(), text.end()) !=
           bytes.end();
  }

  // The messages as text, for a check that failed: the first ones.
  static std::string shown(const std::vector<Midi>& messages) {
    std::string text;
    for (size_t i = 0; i < std::min<size_t>(20, messages.size()); ++i) {
      const Midi& m = messages[i];
      char one[80];
      std::snprintf(one, sizeof(one), "%s%lld:%d %02x %d %d", i > 0 ? ", " : "",
                    static_cast<long long>(m.frame), static_cast<int>(m.bus),
                    static_cast<unsigned>(m.status), static_cast<int>(m.data1),
                    static_cast<int>(m.data2));
      text += one;
    }
    return "\"" + text + "\"";
  }

  // Reports a check of messages, which it lists when it failed.
  void reportMidi(const std::string& check, bool ok, const std::string& detail,
                  const std::vector<Midi>& got,
                  const std::vector<Midi>& expected) const {
    report(check, ok,
           ok ? detail
              : detail + ",\"got\":" + shown(got) + ",\"wanted\":" + shown(expected));
  }

  static std::vector<Midi> sorted(std::vector<Midi> messages) {
    std::sort(messages.begin(), messages.end(), [](const Midi& a, const Midi& b) {
      return std::tie(a.frame, a.bus, a.status, a.data1, a.data2) <
             std::tie(b.frame, b.bus, b.status, b.data1, b.data2);
    });
    return messages;
  }

  static double numberIn(const std::string& line, const std::string& key) {
    const size_t at = line.find("\"" + key + "\":");
    return at == std::string::npos ? -1
                                   : std::atof(line.c_str() + at + key.size() + 3);
  }

  // What the log has so far.
  std::string logged() const {
    std::string text;
    if (std::FILE* file = std::fopen(host_.log.c_str(), "rb")) {
      char chunk[4096];
      size_t got = 0;
      while ((got = std::fread(chunk, 1, sizeof(chunk), file)) > 0) text.append(chunk, got);
      std::fclose(file);
    }
    return text;
  }

  // The last line the editor printed for `step`; empty when it is not there.
  std::string lineOf(const std::string& step) const {
    const std::string text = logged();
    const size_t at = text.rfind("{\"editor\":\"" + step + "\"");
    if (at == std::string::npos) return {};
    const size_t end = text.find('\n', at);
    return end == std::string::npos ? std::string() : text.substr(at, end - at);
  }

  void waitUntil(const std::function<bool()>& done, double seconds) {
    const auto start = Clock::now();
    while (!done() && secondsSince(start) < seconds) host_.pump(0.01);
  }

  // The line of `step` as soon as the editor prints it; empty after `seconds`.
  // Every step prints a line of its own once.
  std::string waitFor(const std::string& step, double seconds) {
    std::string line;
    waitUntil([&] { return !(line = lineOf(step)).empty(); }, seconds);
    return line;
  }

  // How often the editor printed a line for `step`.
  size_t countOf(const std::string& step) const {
    const std::string text = logged();
    const std::string start = "{\"editor\":\"" + step + "\"";
    size_t count = 0;
    for (size_t at = text.find(start); at != std::string::npos;
         at = text.find(start, at + 1)) {
      ++count;
    }
    return count;
  }

  // The `count`th line of `step`, as soon as the editor prints it; empty after
  // `seconds`.
  std::string waitForCount(const std::string& step, size_t count, double seconds) {
    waitUntil([&] { return countOf(step) >= count; }, seconds);
    return countOf(step) >= count ? lineOf(step) : std::string();
  }

  const PortHost& host_;
};

// #############################################################################
// The run: one instance with its editor, and what the checks share.
class PortChecks : private Checks {
 public:
  explicit PortChecks(const PortHost& host) : Checks(host), a_(host) {}

  void run() {
    if (!a_.isValid()) {
      report("ports", false, "\"error\":\"no instance\"");
      return;
    }
    checkBuses();
    a_.start(128);
    // The oscillator of the graph sounds until its first note, and is gated from
    // then on.
    a_.send({{a_.soon(), kGraphInput, 0x90, 60, 100},
             {a_.soon() + 480, kGraphInput, 0x80, 60, 0}});
    IPtr<IPlugView> view = owned(a_.controller()->createView(ViewType::kEditor));
    if (!view || !host_.attach(view)) {
      report("portEditor", false, "\"error\":\"no view\"");
      return;
    }
    const std::string welcome = waitFor("welcome", 10);
    report("portEditor",
           numberIn(welcome, "version") >= 5 && numberIn(welcome, "ports") == 64 &&
               numberIn(welcome, "remote") == 1,
           "");
    if (welcome.empty()) {
      host_.detach();
      return;
    }
    checkNames();
    checkState();
    checkNotes();
    checkSilence();
    const int64 way = checkWay();
    checkRemote(way);
    checkRoom();
    checkFullList();
    checkHeld();
    host_.detach();
  }

 private:
  // ...........................................................................
  // The buses of an instance nobody named, and what a DAW asks of it.
  void checkBuses() {
    const std::vector<std::string> outputs = a_.names(kOutput);
    const std::vector<std::string> inputs = a_.names(kInput);
    bool ok = outputs.size() == static_cast<size_t>(kOutputs) &&
              outputs[0] == "MIDI Out" &&
              inputs == std::vector<std::string>{"MIDI In", "Aud Remote"};
    for (size_t i = 1; ok && i < outputs.size(); ++i) {
      ok = outputs[i] == "Port " + std::to_string(i);
    }
    // Each input has parameters of its own for its controllers.
    ParamID first = 0, second = 0, none = 0;
    const bool isMapped =
        a_.mapping()->getMidiControllerAssignment(0, 3, 74, first) == kResultTrue &&
        a_.mapping()->getMidiControllerAssignment(1, 3, 74, second) == kResultTrue &&
        a_.mapping()->getMidiControllerAssignment(2, 3, 74, none) != kResultTrue &&
        first != second;
    report("ports", ok && isMapped,
           "\"outputs\":" + std::to_string(outputs.size()) + ",\"inputs\":" +
               std::to_string(inputs.size()) + ",\"mapped\":" + truth(isMapped));
    report("tail", a_.processor()->getTailSamples() == kInfiniteTail, "");
    // A project of an instance nobody named an output of says nothing of them.
    report("portsUnnamed", !contains(a_.state(), "\"ports\""), "");
  }

  // ...........................................................................
  // The editor names the outputs: the DAW hears of it once, and of the same names
  // never.
  void checkNames() {
    const auto areNamed = [&](const std::string& what) {
      const std::vector<std::string> names = a_.names(kOutput);
      return names.size() == static_cast<size_t>(kOutputs) && names[0] == "MIDI Out" &&
             names[1] == what + " 1" && names[64] == what + " 64";
    };
    waitUntil([&] { return a_.handler.titles() > 0; }, 5);
    const bool isFirst = areNamed("Part") && a_.handler.titles() == 1;
    const int dirty = a_.handler.dirty;
    a_.order(1, 1);
    host_.pump(0.3);
    const bool isSame = a_.handler.titles() == 1 && a_.handler.dirty == dirty;
    a_.order(1, 2);
    waitUntil([&] { return a_.handler.titles() > 1; }, 5);
    const bool isSecond = areNamed("Voice") && a_.handler.titles() == 2;
    report("portNames", isFirst && isSame && isSecond && dirty > 0,
           "\"told\":" + std::to_string(a_.handler.titles()) + ",\"first\":" +
               truth(isFirst) + ",\"sameUntold\":" + truth(isSame) + ",\"second\":" +
               truth(isSecond));
  }

  // ...........................................................................
  // The names are in the project, and there without an editor.
  void checkState() {
    const std::vector<char> state = a_.state();
    PortInstance b(host_);
    const bool isSet = b.isValid() && b.setState(state);
    const bool isNamed = b.names(kOutput) == a_.names(kOutput);
    // The DAW hears of it behind the call.
    const int within = b.handler.titles();
    host_.pump(0.2);
    const int behind = b.handler.titles();
    const bool isSame = b.state() == state;
    b.setState(state);
    host_.pump(0.2);
    report("portState",
           isSet && isNamed && within == 0 && behind == 1 && isSame &&
               b.handler.titles() == 1,
           "\"told\":" + std::to_string(b.handler.titles()) + ",\"within\":" +
               std::to_string(within) + ",\"sameState\":" + truth(isSame));
  }

  // ...........................................................................
  // Everything the editor plays at an output leaves there at its frame, and
  // nowhere else; the graph hears none of it.
  void checkNotes() {
    a_.take();
    a_.order(3, 1);
    const int64 at = static_cast<int64>(numberIn(waitFor("notes", 5), "at"));
    host_.pump(1.5);
    float peak = 1;
    const std::vector<Midi> left = a_.take(&peak);
    std::vector<Midi> expected;
    for (const int32 port : {2, 40}) {
      const int64 from = at + port;
      expected.insert(expected.end(), {{from, port, 0x91, 60, 100},
                                       {from + 100, port, 0xB1, 74, 11},
                                       {from + 200, port, 0xA1, 60, 12},
                                       {from + 300, port, 0xD1, 13, 0},
                                       {from + 400, port, 0xE1, 14, 15},
                                       {from + 500, port, 0x81, 60, 0}});
    }
    reportMidi("portNotes", at > 0 && sorted(left) == sorted(expected) && peak < kSilence,
               "\"events\":" + std::to_string(left.size()) + ",\"peak\":" +
                   std::to_string(peak),
               sorted(left), sorted(expected));
  }

  // ...........................................................................
  // A note at "MIDI In" is for the graph, one at the second input for the editor.
  void checkSilence() {
    a_.order(7, 1);
    const double before = numberIn(waitFor("status1", 5), "heard");
    a_.take();
    int64 at = a_.soon();
    a_.send({{at, kGraphInput, 0x90, 60, 100},
             {at + 100, kGraphInput, 0xB0, 74, 5},
             {at + 4800, kGraphInput, 0x80, 60, 0}});
    host_.pump(0.6);
    float loud = 0;
    const std::vector<Midi> answered = a_.take(&loud);
    a_.order(7, 2);
    const double after = numberIn(waitFor("status2", 5), "heard");
    a_.take();
    at = a_.soon();
    a_.send({{at, kRemote, 0x90, 60, 100}, {at + 4800, kRemote, 0x80, 60, 0}});
    host_.pump(0.6);
    float quiet = 1;
    const std::vector<Midi> answers = a_.take(&quiet);
    reportMidi("silent",
           loud > 0.01f && answered.empty() && before == after &&
               quiet < kSilence &&
               answers.size() == 2 && answers[0].bus == 17,
           "\"graph\":" + std::to_string(loud) + ",\"remote\":" +
               std::to_string(quiet) + ",\"answers\":" + std::to_string(answers.size()),
           answered, answers);
  }

  // ...........................................................................
  // How long the way from the second input to the editor and back takes, in
  // frames: the longest one while the UI thread is idle.
  int64 checkWay() {
    int64 longest = 0;
    bool ok = true;
    a_.order(2, 0);
    waitFor("delay0", 5);
    for (const int32 frames : {128, 512}) {
      a_.stop();
      a_.start(frames);
      for (const bool isBusy : {false, true}) {
        std::vector<int64> ways = waysOf(1000, isBusy);
        ok = ok && ways.size() == 1000;
        if (ways.empty()) continue;
        std::sort(ways.begin(), ways.end());
        if (!isBusy) longest = std::max(longest, ways.back());
        report("remoteWay", ways.size() == 1000,
               "\"block\":" + std::to_string(frames) + ",\"uiBusy\":" + truth(isBusy) +
                   ",\"messages\":" + std::to_string(ways.size()) +
                   ",\"medianMs\":" + milliseconds(ways[ways.size() / 2]) +
                   ",\"p99Ms\":" + milliseconds(ways[ways.size() * 99 / 100]) +
                   ",\"longestMs\":" + milliseconds(ways.back()));
      }
    }
    a_.stop();
    a_.start(128);
    return ok ? longest : 9600;
  }

  // Sends `count` messages, 5 ms apart, and gives the frames until the answer of
  // each.
  std::vector<int64> waysOf(int count, bool isBusy) {
    a_.take();
    const int64 from = a_.soon() + 4800;
    std::vector<Midi> sent;
    std::map<std::pair<int32, int32>, std::vector<int64>> causes;
    for (int i = 0; i < count; ++i) {
      Midi m;
      m.frame = from + i * 240 + i % 7;
      m.bus = kRemote;
      // A note on, then its end.
      m.status = (i % 2 == 0 ? 0x90 : 0x80) | (i / 2 / 128 % 15);
      m.data1 = i / 2 % 128;
      m.data2 = i % 2 == 0 ? 100 : 0;
      sent.push_back(m);
      causes[{m.status, m.data1}].push_back(m.frame);
    }
    a_.send(sent);
    const double seconds = 240.0 * count / kSampleRate + 0.5;
    const auto start = Clock::now();
    while (secondsSince(start) < seconds) {
      if (isBusy) {
        // As a DAW that draws: 10 ms of work between two looks at its messages.
        const auto work = Clock::now();
        while (secondsSince(work) < 0.010) {
        }
        host_.pump(0);
      } else {
        host_.pump(0.02);
      }
    }
    std::vector<int64> ways;
    for (const Midi& answer : a_.take()) {
      auto& frames = causes[{answer.status, answer.data1}];
      if (frames.empty() || answer.bus != 17 + (answer.status & 0x0F)) continue;
      ways.push_back(answer.frame - frames.front());
      frames.erase(frames.begin());
    }
    return ways;
  }

  // ...........................................................................
  // An answer a fixed time behind its cause leaves at exactly that frame, for
  // every kind of message; with too short a time it leaves at once and counts as
  // late.
  void checkRemote(int64 way) {
    const int32 steps =
        static_cast<int32>(std::min<int64>(126, (way + 2400) / 256 + 1));
    const int64 delay = steps * 256;
    a_.order(2, steps);
    waitFor("delay" + std::to_string(steps), 5);
    a_.order(7, 3);
    const double lateBefore = numberIn(waitFor("status3", 5), "late");
    a_.take();
    const int64 from = a_.soon() + 4800;
    std::vector<Midi> sent;
    for (int i = 0; i < 200; ++i) {
      const int64 at = from + i * 128;
      const int32 channel = i % 15;
      // The first frame of a block, one in its middle and its last. The controllers
      // stay below the pedals, whose end is a message of its own.
      sent.push_back({at, kRemote, 0x90 | channel, 60, 1 + i % 127});
      sent.push_back({at + 64, kRemote, 0xB0 | channel, 1 + i % 60, i % 128});
      sent.push_back({at + 65, kRemote, 0xB0 | channel, 1 + i % 60, (i + 1) % 128});
      sent.push_back({at + 66, kRemote, 0xA0 | channel, 60, i % 128});
      sent.push_back({at + 67, kRemote, 0xD0 | channel, i % 128, 0});
      sent.push_back({at + 68, kRemote, 0xE0 | channel, i % 128, (i * 3) % 128});
      sent.push_back({at + 127, kRemote, 0x80 | channel, 60, 0});
    }
    a_.send(sent);
    host_.pump(200 * 128 / kSampleRate + static_cast<double>(delay) / kSampleRate + 0.6);
    std::vector<Midi> expected = sent;
    for (Midi& m : expected) {
      m.frame += delay;
      m.bus = 17 + (m.status & 0x0F);
    }
    const std::vector<Midi> answers = a_.take();
    a_.order(7, 4);
    const std::string status = waitFor("status4", 5);
    const double late = numberIn(status, "late") - lateBefore;
    report("remote",
           sorted(answers) == sorted(expected) && late == 0 &&
               numberIn(status, "remoteLost") == 0,
           "\"sent\":" + std::to_string(sent.size()) + ",\"answers\":" +
               std::to_string(answers.size()) + ",\"delay\":" + std::to_string(delay) +
               ",\"late\":" + std::to_string(static_cast<int>(late)));

    // Too short: a frame is over before the editor has the message.
    a_.order(2, 127);
    waitFor("delay127", 5);
    a_.take();
    std::vector<Midi> hasty;
    const int64 then = a_.soon() + 480;
    for (int32 key = 0; key < 100; ++key) {
      hasty.push_back({then + key, kRemote, 0x90, key, 100});
      hasty.push_back({then + key, kRemote, 0x80, key, 0});
    }
    a_.send(hasty);
    host_.pump(0.6);
    const size_t left = a_.take().size();
    a_.order(7, 5);
    const double counted = numberIn(waitFor("status5", 5), "late") - lateBefore;
    report("remoteLate", left == hasty.size() && counted > 0,
           "\"answers\":" + std::to_string(left) + ",\"late\":" +
               std::to_string(static_cast<int>(counted)));
  }

  // ...........................................................................
  // 64 outputs take a hundred timed controllers each; what is beyond the room is
  // counted, and the editor reads the count.
  void checkRoom() {
    a_.take();
    a_.order(4, 100);
    waitFor("controllers100", 10);
    host_.pump(1.8);
    const std::vector<Midi> left = a_.take();
    std::vector<int> counts(static_cast<size_t>(kOutputs), 0);
    for (const Midi& m : left) counts[static_cast<size_t>(m.bus)] += 1;
    const bool isEven =
        counts[0] == 0 && std::all_of(counts.begin() + 1, counts.end(),
                                      [](int count) { return count == 100; });
    a_.order(7, 6);
    const double refused = numberIn(waitFor("status6", 5), "refused");
    // 127 and 10 for each are 576 more than half of 16384.
    a_.order(4, 127);
    a_.order(4, 10);
    waitFor("controllers10", 10);
    a_.order(7, 7);
    const double beyond = numberIn(waitFor("status7", 5), "refused");
    host_.pump(2);
    const size_t taken = a_.take().size();
    report("portRoom",
           isEven && refused == 0 && beyond == 576 && taken == 8192,
           "\"events\":" + std::to_string(left.size()) + ",\"refused\":" +
               std::to_string(static_cast<int>(refused)) + ",\"beyond\":" +
               std::to_string(static_cast<int>(beyond)) + ",\"taken\":" +
               std::to_string(taken));
  }

  // ...........................................................................
  // A DAW whose list of events takes 50 of a block gets all of them, one block after
  // the other.
  void checkFullList() {
    a_.stop();
    a_.roomOfDaw = 50;
    a_.start(128);
    a_.take();
    a_.order(4, 20);
    waitFor("controllers20", 5);
    host_.pump(2);
    std::vector<int> next(static_cast<size_t>(kOutputs), 0);
    bool isOrdered = true;
    const std::vector<Midi> left = a_.take();
    for (const Midi& m : left) {
      isOrdered = isOrdered && m.data2 == next[static_cast<size_t>(m.bus)]++;
    }
    a_.stop();
    a_.roomOfDaw = kMaxEvents;
    a_.start(128);
    report("portFullList", left.size() == 1280 && isOrdered,
           "\"events\":" + std::to_string(left.size()) + ",\"ordered\":" +
               truth(isOrdered));
  }

  // ...........................................................................
  // An editor that ends while it holds notes at several outputs leaves none open.
  void checkHeld() {
    a_.take();
    a_.order(5, 1);
    waitFor("holds", 5);
    host_.pump(0.3);
    const std::vector<Midi> held = a_.take();
    a_.order(6, 1);
    host_.pump(1);
    std::vector<Midi> ended = a_.take();
    bool ok = held.size() == 3 && ended.size() == 3;
    for (const Midi& note : held) {
      ok = ok && std::any_of(ended.begin(), ended.end(), [&](const Midi& end) {
             return end.status == 0x80 && end.bus == note.bus && end.data1 == note.data1;
           });
    }
    reportMidi("portHeld", ok,
               "\"held\":" + std::to_string(held.size()) + ",\"ended\":" +
                   std::to_string(ended.size()),
               ended, held);
  }

  PortInstance a_;
};

// #############################################################################
// The editor of an instance that keeps it.
class StayChecks : private Checks {
 public:
  explicit StayChecks(const PortHost& host) : Checks(host) {}

  void run() {
    checkUntouched();
    if (!checkFirstView()) return;
    PortInstance b(host_);
    if (!start(b)) return;
    checkRemote("staysRemote", b);
    checkRestored(b);
    checkViews(b);
    checkUnanswered(b);
    checkRestart(b);
    checkGivesUp(b);
    checkEnd(b);
  }

  // Starts an editor without a view and waits for the end.
  void hang() {
    if (!checkFirstView()) return;
    PortInstance b(host_);
    if (!start(b)) return;
    report("staysHangs", true, "\"pid\":" + std::to_string(pid_));
    for (;;) host_.pump(1);
  }

 private:
  // ...........................................................................
  // An instance nobody changed starts no editor by itself: neither with a scan nor
  // with a new track.
  void checkUntouched() {
    PortInstance fresh(host_);
    fresh.start(128);
    host_.pump(1.5);
    report("staysUntouched", countOf("welcome") == 0, "");
  }

  // ...........................................................................
  // The first view starts the editor; it plays on when the view has gone. Keeps the
  // state with the graph it made.
  bool checkFirstView() {
    PortInstance a(host_);
    a.start(128);
    const size_t before = countOf("welcome");
    IPtr<IPlugView> view = owned(a.controller()->createView(ViewType::kEditor));
    const bool isShown = view && host_.attach(view);
    const std::string welcome = waitForCount("welcome", before + 1, 10);
    a.order(8, 1);
    const bool isEdited = !waitFor("edited", 5).empty();
    host_.pump(0.3);
    state_ = a.state();
    host_.detach();
    view = nullptr;
    host_.pump(0.3);
    const size_t answers = answersOf(a, 10);
    const bool ok = isShown && isEdited && numberIn(welcome, "stays") == 1 &&
                    contains(state_, "\"document\"") && answers == 20 &&
                    countOf("welcome") == before + 1;
    report("staysFirstView", ok,
           "\"answersWithoutView\":" + std::to_string(answers) + ",\"edited\":" +
               truth(isEdited));
    return ok;
  }

  // ...........................................................................
  // A project with a graph of an editor is loaded and the instance set active: the
  // editor says hello within five seconds, and nobody opened a view.
  bool start(PortInstance& b) {
    const size_t before = countOf("welcome");
    const bool isSet = b.isValid() && b.setState(state_);
    host_.pump(0.5);
    const bool isEarly = countOf("welcome") > before;
    const auto since = Clock::now();
    b.start(128);
    const std::string welcome = waitForCount("welcome", before + 1, 5);
    const double seconds = secondsSince(since);
    pid_ = static_cast<int64>(numberIn(welcome, "pid"));
    const bool ok = isSet && !isEarly && !welcome.empty() && numberIn(welcome, "stays") == 1;
    report("staysStarted", ok, "\"seconds\":" + std::to_string(seconds));
    return ok;
  }

  // ...........................................................................
  // Notes at the second input are answered.
  void checkRemote(const std::string& check, PortInstance& b) {
    const size_t answers = answersOf(b, 50);
    report(check, answers == 100, "\"answers\":" + std::to_string(answers));
  }

  // The answers to `count` notes and their ends, 10 ms apart.
  size_t answersOf(PortInstance& b, int count) {
    b.take();
    b.send(notes(b.soon(), count));
    host_.pump(count * 0.01 + 0.5);
    return b.take().size();
  }

  // `count` notes with their ends, one every 480 frames.
  static std::vector<Midi> notes(int64 from, int count) {
    std::vector<Midi> notes;
    for (int i = 0; i < count; ++i) {
      const int32 key = i % 128;
      const int32 channel = i / 128 % 15;
      notes.push_back({from + i * 480, kRemote, 0x90 | channel, key, 100});
      notes.push_back({from + i * 480 + 240, kRemote, 0x80 | channel, key, 0});
    }
    return notes;
  }

  // ...........................................................................
  // A state that comes while the editor runs, as with an undo or a preset of the DAW,
  // reaches it: the same editor gets a new welcome, and plays on.
  void checkRestored(PortInstance& b) {
    const size_t before = countOf("welcome");
    const bool isSet = b.setState(state_);
    const std::string welcome = waitForCount("welcome", before + 1, 5);
    const size_t answers = answersOf(b, 10);
    report("staysRestored",
           isSet && numberIn(welcome, "pid") == static_cast<double>(pid_) &&
               countOf("welcome") == before + 1 && answers == 20,
           "\"answers\":" + std::to_string(answers));
  }

  // ...........................................................................
  // Ten views open and close on the running editor while notes go: none is lost,
  // none hangs, and it is the same editor all the time.
  void checkViews(PortInstance& b) {
    const size_t before = countOf("welcome");
    constexpr int kNotes = 500;
    b.take();
    b.send(notes(b.soon(), kNotes));
    int shown = 0;
    double longest = 0;
    for (int i = 0; i < 10; ++i) {
      IPtr<IPlugView> view = owned(b.controller()->createView(ViewType::kEditor));
      if (view && host_.attach(view)) ++shown;
      host_.pump(0.2);
      const auto start = Clock::now();
      host_.detach();
      longest = std::max(longest, secondsSince(start));
      view = nullptr;
      host_.pump(0.2);
    }
    host_.pump(kNotes * 0.01 + 0.5 - 10 * 0.4);
    std::map<std::pair<int32, int32>, int> open;
    size_t answers = 0;
    for (const Midi& m : b.take()) {
      ++answers;
      open[{m.bus, m.data1}] += (m.status & 0xF0) == 0x90 ? 1 : -1;
    }
    const bool isClosed = std::all_of(open.begin(), open.end(),
                                      [](const auto& entry) { return entry.second == 0; });
    report("staysViews",
           shown == 10 && answers == 2 * kNotes && isClosed &&
               countOf("welcome") == before && host_.isRunning(pid_),
           "\"answers\":" + std::to_string(answers) + ",\"closed\":" +
               truth(isClosed) + ",\"restarts\":" +
               std::to_string(countOf("welcome") - before) + ",\"longestCloseMs\":" +
               std::to_string(static_cast<int>(longest * 1000)));
  }

  // ...........................................................................
  // An editor that does not leave the window of a view is started again.
  void checkUnanswered(PortInstance& b) {
    if (!host_.sharesWindows) return;
    const size_t before = countOf("welcome");
    b.order(9, 1);
    waitFor("silent", 5);
    IPtr<IPlugView> view = owned(b.controller()->createView(ViewType::kEditor));
    const bool isShown = view && host_.attach(view);
    host_.pump(0.2);
    host_.detach();
    view = nullptr;
    const std::string welcome = waitForCount("welcome", before + 1, 5);
    const bool isOther = numberIn(welcome, "pid") != static_cast<double>(pid_);
    const bool isGone = !host_.isRunning(pid_);
    if (!welcome.empty()) pid_ = static_cast<int64>(numberIn(welcome, "pid"));
    report("staysUnanswered", isShown && !welcome.empty() && isOther && isGone, "");
  }

  // ...........................................................................
  // The editor ends by itself: its notes end, and it is back within three seconds.
  void checkRestart(PortInstance& b) {
    b.take();
    const size_t before = countOf("welcome");
    const size_t holding = countOf("holds");
    b.order(5, 1);
    waitForCount("holds", holding + 1, 5);
    host_.pump(0.3);
    const std::vector<Midi> held = b.take();
    const auto start = Clock::now();
    b.order(6, 1);
    const std::string welcome = waitForCount("welcome", before + 1, 5);
    const double seconds = secondsSince(start);
    const std::vector<Midi> ended = b.take();
    const bool isEnded =
        held.size() == 3 && ended.size() == 3 &&
        std::all_of(ended.begin(), ended.end(),
                    [](const Midi& m) { return (m.status & 0xF0) == 0x80; });
    if (!welcome.empty()) pid_ = static_cast<int64>(numberIn(welcome, "pid"));
    host_.pump(0.2);
    const size_t answers = answersOf(b, 10);
    reportMidi("staysRestart",
               !welcome.empty() && seconds < 3 && isEnded && answers == 20,
               "\"seconds\":" + std::to_string(seconds) + ",\"answers\":" +
                   std::to_string(answers),
               ended, held);
  }

  // ...........................................................................
  // An editor that ends again and again right after its hello, with no window open,
  // is not started for ever; a view starts it again.
  void checkGivesUp(PortInstance& b) {
    int starts = 0;
    for (; starts < 8; ++starts) {
      const size_t before = countOf("welcome");
      b.order(6, 1);
      if (waitForCount("welcome", before + 1, 4).empty()) break;
    }
    const size_t before = countOf("welcome");
    IPtr<IPlugView> view = owned(b.controller()->createView(ViewType::kEditor));
    const bool isShown = view && host_.attach(view);
    const std::string welcome = waitForCount("welcome", before + 1, 5);
    host_.detach();
    view = nullptr;
    if (!welcome.empty()) pid_ = static_cast<int64>(numberIn(welcome, "pid"));
    report("staysGivesUp", starts >= 3 && starts <= 5 && isShown && !welcome.empty(),
           "\"starts\":" + std::to_string(starts));
  }

  // ...........................................................................
  // The editor lives through an instance that is switched off and on, and ends with
  // it.
  void checkEnd(PortInstance& b) {
    const size_t before = countOf("welcome");
    b.stop();
    host_.pump(0.5);
    const bool isKept = host_.isRunning(pid_);
    b.start(128);
    host_.pump(0.5);
    const size_t answers = answersOf(b, 10);
    const bool isSame = countOf("welcome") == before && isKept && answers == 20;
    b.end();
    const auto start = Clock::now();
    waitUntil([&] { return !host_.isRunning(pid_); }, 3);
    report("staysEnd", isSame && !host_.isRunning(pid_),
           "\"keptWhileOff\":" + truth(isSame) + ",\"seconds\":" +
               std::to_string(secondsSince(start)));
  }

  std::vector<char> state_;
  // The process of the editor.
  int64 pid_ = 0;
};

}  // namespace

// #############################################################################
void checkPorts(const PortHost& host) { PortChecks(host).run(); }

// #############################################################################
void checkStays(const PortHost& host) { StayChecks(host).run(); }

// #############################################################################
void hangWithEditor(const PortHost& host) { StayChecks(host).hang(); }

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
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/hosting/processdata.h"

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace aud_vst3_test {

namespace {

constexpr int32 kFrames = 512;
constexpr double kSampleRate = 48000;
// What the test editor names; see port_editor.dart.
constexpr int64_t kEchoFrames = 9600;
constexpr int kRoomPerOutput = 100;
constexpr int kRemoteNotes = 200;
// The hidden parameters of the plugin's MIDI (aud_vst3_midi.hpp).
constexpr uint32 kMidiParamBase = 0x7E000000u;
constexpr uint32 kMidiParamsPerBus = 16 * 130;

int failures = 0;

void expect(const std::string& what, bool ok, const std::string& detail = {}) {
  std::printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", what.c_str(),
              detail.empty() ? "" : ": ", detail.c_str());
  std::fflush(stdout);
  if (!ok) ++failures;
}

std::string utf8(const String128 text) {
  std::string out;
  for (int i = 0; i < 128 && text[i] != 0; ++i) {
    out.push_back(text[i] < 128 ? static_cast<char>(text[i]) : '?');
  }
  return out;
}

uint32 midiParamId(uint32 bus, uint32 channel, uint32 controller) {
  return kMidiParamBase + bus * kMidiParamsPerBus + channel * 130 + controller;
}

// #############################################################################
// Counts the announcements of the plugin; they come on the UI thread.
class Handler : public IComponentHandler {
 public:
  tresult PLUGIN_API beginEdit(ParamID) SMTG_OVERRIDE { return kResultOk; }
  tresult PLUGIN_API performEdit(ParamID, ParamValue) SMTG_OVERRIDE { return kResultOk; }
  tresult PLUGIN_API endEdit(ParamID) SMTG_OVERRIDE { return kResultOk; }
  tresult PLUGIN_API restartComponent(int32 flags) SMTG_OVERRIDE {
    if (flags & kIoTitlesChanged) ++titles;
    return kResultOk;
  }
  tresult PLUGIN_API queryInterface(const TUID iid, void** obj) SMTG_OVERRIDE {
    QUERY_INTERFACE(iid, obj, FUnknown::iid, IComponentHandler)
    QUERY_INTERFACE(iid, obj, IComponentHandler::iid, IComponentHandler)
    *obj = nullptr;
    return kNoInterface;
  }
  uint32 PLUGIN_API addRef() SMTG_OVERRIDE { return 1; }
  uint32 PLUGIN_API release() SMTG_OVERRIDE { return 1; }

  std::atomic<int> titles{0};
};

HostApplication host;
Handler handler;

struct Instance {
  Instance(const VST3::Hosting::ClassInfo& info, const VST3::Hosting::PluginFactory& factory) {
    component = factory.createInstance<IComponent>(info.ID());
    if (!component || component->initialize(&host) != kResultOk) {
      std::printf("FAIL the class does not initialize\n");
      std::exit(100);
    }
    controller = FUnknownPtr<IEditController>(component);
    if (controller) controller->setComponentHandler(&handler);
    processor = FUnknownPtr<IAudioProcessor>(component);
  }

  ~Instance() {
    if (controller) controller->setComponentHandler(nullptr);
    component->terminate();
  }

  std::vector<std::string> names(MediaType type, BusDirection dir) const {
    std::vector<std::string> out;
    for (int32 i = 0; i < component->getBusCount(type, dir); ++i) {
      BusInfo info{};
      component->getBusInfo(type, dir, i, info);
      out.push_back(utf8(info.name));
    }
    return out;
  }

  IPtr<IComponent> component;
  IPtr<IEditController> controller;
  IPtr<IAudioProcessor> processor;
};

// #############################################################################
// An event that left the plugin, at the frame of the graph.
struct Left {
  int32 bus = 0;
  int64_t frame = 0;
  Event event{};
};

// An event or a parameter point for the plugin at a frame of the graph.
struct Planned {
  int64_t frame = 0;
  bool isParam = false;
  Event event{};
  ParamID id = 0;
  ParamValue value = 0;
};

// #############################################################################
// Blocks at the pace of a sound card on a thread of their own.
class Player {
 public:
  explicit Player(Instance& instance) : instance_(instance) {}

  ~Player() { stop(); }

  void start() {
    IComponent& component = *instance_.component;
    for (MediaType type : {kAudio, kEvent}) {
      for (BusDirection dir : {kInput, kOutput}) {
        for (int32 i = 0; i < component.getBusCount(type, dir); ++i) {
          component.activateBus(type, dir, i, true);
        }
      }
    }
    ProcessSetup setup{kRealtime, kSample32, kFrames, kSampleRate};
    instance_.processor->setupProcessing(setup);
    component.setActive(true);
    instance_.processor->setProcessing(true);
    thread_ = std::thread([this] { run(); });
  }

  void stop() {
    if (!thread_.joinable()) return;
    stopping_ = true;
    thread_.join();
    instance_.processor->setProcessing(false);
    instance_.component->setActive(false);
  }

  int64_t position() const { return position_.load(); }

  void plan(const Planned& planned) {
    std::lock_guard<std::mutex> lock(mutex_);
    planned_.push_back(planned);
  }

  std::vector<Left> left() {
    std::lock_guard<std::mutex> lock(mutex_);
    return left_;
  }

  // The loudest sample of the frames from `from` on.
  float peakSince(int64_t from) {
    std::lock_guard<std::mutex> lock(mutex_);
    float peak = 0;
    for (const auto& [start, value] : peaks_) {
      if (start + kFrames > from) peak = std::max(peak, value);
    }
    return peak;
  }

 private:
  void run() {
    HostProcessData data;
    data.prepare(*instance_.component, kFrames, kSample32);
    data.numSamples = kFrames;
    EventList in(4096);
    EventList out(65536);
    ParameterChanges changes(64);
    ParameterChanges outChanges(256);
    ProcessContext context{};
    context.sampleRate = kSampleRate;
    context.tempo = 120;
    context.state = ProcessContext::kTempoValid | ProcessContext::kPlaying;
    data.inputEvents = &in;
    data.outputEvents = &out;
    data.inputParameterChanges = &changes;
    data.outputParameterChanges = &outChanges;
    data.processContext = &context;
    auto next = std::chrono::steady_clock::now();
    const auto period = std::chrono::microseconds(
        static_cast<int64_t>(1e6 * kFrames / kSampleRate));
    while (!stopping_) {
      const int64_t start = position_.load();
      in.clear();
      out.clear();
      changes.clearQueue();
      outChanges.clearQueue();
      {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = planned_.begin(); it != planned_.end();) {
          if (it->frame >= start + kFrames) {
            ++it;
            continue;
          }
          const int32 offset =
              static_cast<int32>(std::max<int64_t>(0, it->frame - start));
          if (it->isParam) {
            int32 index = 0;
            if (IParamValueQueue* queue = changes.addParameterData(it->id, index)) {
              queue->addPoint(offset, it->value, index);
            }
          } else {
            Event e = it->event;
            e.sampleOffset = offset;
            in.addEvent(e);
          }
          it = planned_.erase(it);
        }
      }
      instance_.processor->process(data);
      float peak = 0;
      for (int32 bus = 0; bus < data.numOutputs; ++bus) {
        for (int32 c = 0; c < data.outputs[bus].numChannels; ++c) {
          const float* channel = data.outputs[bus].channelBuffers32[c];
          for (int32 f = 0; channel != nullptr && f < kFrames; ++f) {
            peak = std::max(peak, std::fabs(channel[f]));
          }
        }
      }
      {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int32 i = 0; i < out.getEventCount(); ++i) {
          Left left;
          out.getEvent(i, left.event);
          left.bus = left.event.busIndex;
          left.frame = start + left.event.sampleOffset;
          left_.push_back(left);
        }
        peaks_.emplace_back(start, peak);
      }
      context.projectTimeSamples += kFrames;
      position_.store(start + kFrames);
      next += period;
      std::this_thread::sleep_until(next);
    }
  }

  Instance& instance_;
  std::thread thread_;
  std::atomic<bool> stopping_{false};
  std::atomic<int64_t> position_{0};
  std::mutex mutex_;
  std::vector<Planned> planned_;
  std::vector<Left> left_;
  std::vector<std::pair<int64_t, float>> peaks_;
};

// #############################################################################
// The lines the test editor printed into the log.
class EditorLog {
 public:
  EditorLog(std::string path, const PortPlatform& platform)
      : path_(std::move(path)), platform_(platform) {}

  // The last line of `step`, waiting `ms` at most while the UI thread runs;
  // empty when it does not come.
  std::string waitFor(const std::string& step, int ms, size_t nth = 1) {
    const std::string key = "{\"editor\":\"" + step + "\"";
    for (int waited = 0; waited <= ms; waited += 20) {
      std::ifstream file(path_, std::ios::binary);
      std::string line;
      size_t found = 0;
      std::string last;
      while (std::getline(file, line)) {
        if (line.rfind(key, 0) == 0) {
          ++found;
          last = line;
        }
        if (line.rfind("{\"editor\":\"failed\"", 0) == 0 && !failedSeen_) {
          failedSeen_ = true;
          expect("the editor runs", false, line);
        }
      }
      if (found >= nth) return last;
      platform_.pump(20);
    }
    return {};
  }

  // Every line of `step`.
  std::vector<std::string> all(const std::string& step) {
    const std::string key = "{\"editor\":\"" + step + "\"";
    std::ifstream file(path_, std::ios::binary);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(file, line)) {
      if (line.rfind(key, 0) == 0) lines.push_back(line);
    }
    return lines;
  }

 private:
  std::string path_;
  const PortPlatform& platform_;
  bool failedSeen_ = false;
};

// The number after "key": in a line of the editor; -1 without.
long long numberIn(const std::string& line, const std::string& key) {
  const size_t at = line.find("\"" + key + "\":");
  if (at == std::string::npos) return -1;
  const std::string rest = line.substr(at + key.size() + 3);
  if (rest.rfind("true", 0) == 0) return 1;
  if (rest.rfind("false", 0) == 0) return 0;
  return std::atoll(rest.c_str());
}

Event noteEvent(int32 bus, bool on, int16 channel, int16 pitch) {
  Event e{};
  e.busIndex = bus;
  if (on) {
    e.type = Event::kNoteOnEvent;
    e.noteOn = {channel, pitch, 0, 0.8f, 0, -1};
  } else {
    e.type = Event::kNoteOffEvent;
    e.noteOff = {channel, pitch, 0, -1, 0};
  }
  return e;
}

bool isNote(const Event& e, bool on, int16 pitch) {
  return on ? e.type == Event::kNoteOnEvent && e.noteOn.pitch == pitch
            : e.type == Event::kNoteOffEvent && e.noteOff.pitch == pitch;
}

// Waits on the UI thread until the player is past `frame`.
void playUntil(Player& player, const PortPlatform& platform, int64_t frame) {
  while (player.position() <= frame) platform.pump(10);
}

// Asks the editor for its next step: controller 3 of channel 16 at the second
// input, with the number of the step.
void askEditor(Player& player, int step) {
  Planned planned;
  planned.frame = player.position();
  planned.isParam = true;
  planned.id = midiParamId(1, 15, 3);
  planned.value = step / 127.0;
  player.plan(planned);
}

std::string list(const std::vector<std::string>& names) {
  std::string out;
  for (size_t i = 0; i < names.size(); ++i) {
    if (i < 3 || i + 1 == names.size()) out += (out.empty() ? "" : ", ") + names[i];
    else if (i == 3) out += ", ...";
  }
  return out;
}

}  // namespace

// #############################################################################
int runPortChecks(const std::string& bundle, const std::string& log,
                  const PortPlatform& platform) {
  std::string error;
  auto module = VST3::Hosting::Module::create(bundle, error);
  if (!module) {
    std::printf("FAIL the bundle does not load: %s\n", error.c_str());
    return 100;
  }
  const VST3::Hosting::PluginFactory& factory = module->getFactory();
  std::vector<VST3::Hosting::ClassInfo> infos = factory.classInfos();
  const VST3::Hosting::ClassInfo* chosen = nullptr;
  for (const auto& info : infos) {
    if (info.category() == kVstAudioEffectClass) {
      chosen = &info;
      break;
    }
  }
  if (chosen == nullptr) {
    std::printf("FAIL the bundle has no plugin\n");
    return 100;
  }
  auto instance = std::make_unique<Instance>(*chosen, factory);

  // ports
  std::vector<std::string> outputs = instance->names(kEvent, kOutput);
  const std::vector<std::string> inputs = instance->names(kEvent, kInput);
  expect("ports: 65 event outputs", outputs.size() == 65, list(outputs));
  expect("ports: the first two are MIDI Out and Port 1",
         outputs.size() > 1 && outputs[0] == "MIDI Out" && outputs[1] == "Port 1");
  expect("ports: MIDI In and the second input", inputs.size() == 2 && inputs[0] == "MIDI In",
         list(inputs));
  if (outputs.size() != 65 || inputs.size() != 2) return failures;

  Player player(*instance);
  // The oscillator of the graph sounds until its first note; one at MIDI In
  // makes it wait for the next.
  Planned gate;
  gate.event = noteEvent(0, true, 0, 60);
  player.plan(gate);
  gate.frame = 256;
  gate.event = noteEvent(0, false, 0, 60);
  player.plan(gate);
  player.start();
  EditorLog editor(log, platform);
  IPtr<IPlugView> view = owned(instance->controller->createView(ViewType::kEditor));
  expect("the plugin has a view", view != nullptr);
  if (!view || !platform.attach(view)) {
    expect("the view attaches", false);
    return failures;
  }

  const std::string welcome = editor.waitFor("welcome", 60000);
  expect("the editor starts and hears of 64 outputs and a second input",
         numberIn(welcome, "midiPorts") == 64 && numberIn(welcome, "hasRemoteInput") == 1 &&
             numberIn(welcome, "version") >= 5,
         welcome);
  if (welcome.empty()) return failures;

  // portNames
  expect("portNames: the editor names the outputs", !editor.waitFor("named", 10000).empty());
  platform.pump(500);
  outputs = instance->names(kEvent, kOutput);
  expect("portNames: one announcement for two lists of the same names", handler.titles == 1,
         std::to_string(handler.titles.load()));
  expect("portNames: the host reads the new names",
         outputs[0] == "MIDI Out" && outputs[1] == "Out 1" && outputs[64] == "Out 64",
         list(outputs));

  // portNotes
  const std::string notes = editor.waitFor("notes", 10000);
  const int64_t at = numberIn(notes, "at");
  expect("portNotes: the editor plays", at > 0, notes);
  playUntil(player, platform, at + 24000 + 64 + kFrames);
  {
    int wrong = 0;
    std::string firstWrong;
    for (int32 port = 1; port <= 64; ++port) {
      const int16 channel = static_cast<int16>((port - 1) % 16);
      int found = 0;
      for (const Left& left : player.left()) {
        if (left.frame < at || left.frame > at + 24000 + 64) continue;
        if (left.bus != port) continue;
        const Event& e = left.event;
        const bool onTime = left.frame == at + port;
        if (e.type == Event::kNoteOnEvent && e.noteOn.pitch == 60 &&
            e.noteOn.channel == channel && onTime) {
          ++found;
        } else if (e.type == Event::kLegacyMIDICCOutEvent && onTime &&
                   e.midiCCOut.channel == channel &&
                   ((e.midiCCOut.controlNumber == 7 && e.midiCCOut.value == 100) ||
                    (e.midiCCOut.controlNumber == kAfterTouch && e.midiCCOut.value == 50) ||
                    (e.midiCCOut.controlNumber == kPitchBend && e.midiCCOut.value == 0 &&
                     e.midiCCOut.value2 == 96))) {
          ++found;
        } else if (e.type == Event::kNoteOffEvent && e.noteOff.pitch == 60 &&
                   left.frame == at + 24000 + port) {
          ++found;
        } else {
          found += 100;
        }
      }
      if (found != 5) {
        ++wrong;
        if (firstWrong.empty()) {
          firstWrong = "output " + std::to_string(port) + ": " + std::to_string(found);
        }
      }
    }
    int elsewhere = 0;
    for (const Left& left : player.left()) {
      if (left.frame >= at && left.frame <= at + 24000 + 64 && (left.bus < 1 || left.bus > 64)) {
        ++elsewhere;
      }
    }
    expect("portNotes: note, controller, pressure, bend and end at each output and frame",
           wrong == 0, firstWrong);
    expect("portNotes: nothing at MIDI Out", elsewhere == 0, std::to_string(elsewhere));
    const float peak = player.peakSince(at);
    // Below -80 dB: what is left of the filter of the gated oscillator.
    expect("portNotes: the audio stays silent", peak < 1e-4f, std::to_string(peak));
  }

  // remote: notes at the second input at the start, middle and end of blocks,
  // a controller as two points of one block, a note at MIDI In.
  const int64_t first = player.position() + 4 * kFrames;
  std::vector<int64_t> sent;
  for (int i = 0; i < kRemoteNotes; ++i) {
    const int64_t frame = first + i * 1200 + (i % 3 == 0 ? 0 : i % 3 == 1 ? 255 : 511);
    Planned on;
    on.frame = frame;
    on.event = noteEvent(1, true, 0, static_cast<int16>(20 + i % 80));
    player.plan(on);
    Planned off = on;
    off.frame = frame + 600;
    off.event = noteEvent(1, false, 0, static_cast<int16>(20 + i % 80));
    player.plan(off);
    sent.push_back(frame);
  }
  const int64_t controlBlock = first + 10 * kFrames - (first % kFrames);
  for (const auto& [offset, value] : {std::pair<int64_t, double>{10, 0.25}, {300, 0.75}}) {
    Planned point;
    point.frame = controlBlock + offset;
    point.isParam = true;
    point.id = midiParamId(1, 2, 74);
    point.value = value;
    player.plan(point);
  }
  Planned inNote;
  inNote.frame = first + 100;
  inNote.event = noteEvent(0, true, 0, 110);
  player.plan(inNote);
  Planned inOff = inNote;
  inOff.frame = first + 2000;
  inOff.event = noteEvent(0, false, 0, 110);
  player.plan(inOff);
  playUntil(player, platform, first + kRemoteNotes * 1200 + kEchoFrames + 4 * kFrames);
  platform.pump(200);
  {
    const std::vector<Left> left = player.left();
    int onTime = 0;
    std::vector<int64_t> ways;
    std::string firstMiss;
    for (int i = 0; i < kRemoteNotes; ++i) {
      const int16 pitch = static_cast<int16>(20 + i % 80);
      bool timed = false;
      int64_t way = -1;
      for (const Left& l : left) {
        if (!isNote(l.event, true, pitch)) continue;
        if (l.bus == 1 && l.frame == sent[i] + kEchoFrames) timed = true;
        if (l.bus == 2 && l.frame >= sent[i] && way < 0) way = l.frame - sent[i];
      }
      if (timed) ++onTime;
      else if (firstMiss.empty()) firstMiss = "note " + std::to_string(i);
      if (way >= 0) ways.push_back(way);
    }
    expect("remote: each note answered at its frame plus " + std::to_string(kEchoFrames),
           onTime == kRemoteNotes, std::to_string(onTime) + " of " +
                                       std::to_string(kRemoteNotes) + " " + firstMiss);
    std::sort(ways.begin(), ways.end());
    if (!ways.empty()) {
      std::printf("     the way there and back in frames at %d per block: middle %lld, longest %lld"
                  " (%.1f ms)\n",
                  kFrames, static_cast<long long>(ways[ways.size() / 2]),
                  static_cast<long long>(ways.back()), ways.back() * 1000.0 / kSampleRate);
    }
    expect("remote: every note answered at once", ways.size() == kRemoteNotes,
           std::to_string(ways.size()));
    int controls = 0;
    for (const Left& l : left) {
      if (l.bus == 1 && l.event.type == Event::kLegacyMIDICCOutEvent &&
          l.event.midiCCOut.channel == 2 && l.event.midiCCOut.controlNumber == 74 &&
          (l.frame == controlBlock + 10 + kEchoFrames || l.frame == controlBlock + 300 + kEchoFrames)) {
        ++controls;
      }
    }
    expect("remote: both points of a controller reach the editor at their frames", controls == 2,
           std::to_string(controls));
    int answeredIn = 0;
    for (const Left& l : left) answeredIn += isNote(l.event, true, 110) ? 1 : 0;
    expect("remote: a note at MIDI In does not reach the editor", answeredIn == 0);
    expect("remote: a note at MIDI In reaches the graph", player.peakSince(first) > 0.01f);
  }

  // portRoom
  askEditor(player, 1);
  const std::string room = editor.waitFor("room", 10000);
  const int64_t roomAt = numberIn(room, "at");
  expect("portRoom: the editor fills the room", roomAt > 0, room);
  playUntil(player, platform, roomAt + kRoomPerOutput + kFrames);
  {
    int full = 0;
    const std::vector<Left> left = player.left();
    for (int32 port = 1; port <= 64; ++port) {
      int count = 0;
      for (const Left& l : left) {
        if (l.bus == port && l.frame >= roomAt && l.frame < roomAt + kRoomPerOutput &&
            l.event.type == Event::kLegacyMIDICCOutEvent && l.event.midiCCOut.controlNumber == 1) {
          ++count;
        }
      }
      full += count == kRoomPerOutput ? 1 : 0;
    }
    expect("portRoom: 100 timed controllers leave at each of the 64 outputs", full == 64,
           std::to_string(full) + " outputs");
    const std::vector<std::string> statuses = editor.all("status");
    const long long refused = statuses.empty() ? 0 : numberIn(statuses.back(), "refused");
    expect("portRoom: none refused", refused == 0, std::to_string(refused));
  }
  askEditor(player, 2);
  expect("portRoom: the editor sends more than there is room for",
         !editor.waitFor("overflowed", 20000).empty());
  {
    long long refused = 0;
    for (int waited = 0; waited < 5000 && refused <= 0; waited += 100) {
      const std::vector<std::string> statuses = editor.all("status");
      refused = statuses.empty() ? 0 : numberIn(statuses.back(), "refused");
      platform.pump(100);
    }
    expect("portRoom: what is beyond the room is counted and the editor hears it", refused > 0,
           std::to_string(refused));
  }

  // portHeld
  askEditor(player, 3);
  expect("portHeld: the editor holds notes", !editor.waitFor("holding", 10000).empty());
  playUntil(player, platform, player.position() + 4 * kFrames);
  const int64_t held = player.position();
  platform.detach(view);
  view = nullptr;
  playUntil(player, platform, held + 48000);
  {
    int ended = 0;
    for (const Left& l : player.left()) {
      if (l.frame >= held && isNote(l.event, false, 70) &&
          (l.bus == 1 || l.bus == 17 || l.bus == 64)) {
        ++ended;
      }
    }
    expect("portHeld: the notes end at outputs 1, 17 and 64 when the editor goes", ended == 3,
           std::to_string(ended));
  }
  player.stop();

  // portState
  MemoryStream stream;
  instance->component->getState(&stream);
  stream.seek(0, IBStream::kIBSeekSet, nullptr);
  Instance other(*chosen, factory);
  other.component->setState(&stream);
  const std::vector<std::string> restored = other.names(kEvent, kOutput);
  expect("portState: a new instance without an editor has the names",
         restored.size() == 65 && restored[1] == "Out 1" && restored[64] == "Out 64",
         list(restored));
  platform.pump(200);
  instance.reset();
  return failures;
}

}  // namespace aud_vst3_test

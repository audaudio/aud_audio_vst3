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
#include <mutex>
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

#include "aud_vst3_test_instance.hpp"

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace aud_vst3_test {

namespace {

constexpr int32 kFrames = 512;
constexpr double kSampleRate = 48000;
constexpr int32 kOutputs = 64;
// MIDI Out and the outputs.
constexpr size_t kEventOutputs = kOutputs + 1;
// What the test editor does; see port_editor.dart.
constexpr int64_t kNoteLength = 24000;
constexpr int64_t kEchoFrames = 9600;
constexpr int kRoomPerOutput = 100;
// The notes the checks send to the second input.
constexpr int kRemoteNotes = 200;
constexpr int64_t kRemoteSpacing = 1200;
// The hidden parameters of the plugin's MIDI (aud_vst3_midi.hpp).
constexpr uint32 kMidiParamBase = 0x7E000000u;
constexpr uint32 kMidiParamsPerBus = 16 * 130;

int failures = 0;

HostApplication host;
Handler handler;

void expect(const std::string& what, bool ok, const std::string& detail = {}) {
  std::printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", what.c_str(),
              detail.empty() ? "" : ": ", detail.c_str());
  std::fflush(stdout);
  if (!ok) ++failures;
}

uint32 midiParamId(uint32 bus, uint32 channel, uint32 controller) {
  return kMidiParamBase + bus * kMidiParamsPerBus + channel * 130 + controller;
}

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
      feed(start, in, changes);
      instance_.processor->process(data);
      collect(start, data, out);
      context.projectTimeSamples += kFrames;
      position_.store(start + kFrames);
      next += period;
      std::this_thread::sleep_until(next);
    }
  }

  // Moves what is planned before the end of the block at `start` into `in`
  // and `changes`.
  void feed(int64_t start, EventList& in, ParameterChanges& changes) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = planned_.begin(); it != planned_.end();) {
      if (it->frame >= start + kFrames) {
        ++it;
        continue;
      }
      const int32 offset = static_cast<int32>(std::max<int64_t>(0, it->frame - start));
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

  // Keeps what left in the block at `start` and its loudest sample.
  void collect(int64_t start, const HostProcessData& data, EventList& out) {
    float peak = 0;
    for (int32 bus = 0; bus < data.numOutputs; ++bus) {
      for (int32 c = 0; c < data.outputs[bus].numChannels; ++c) {
        const float* channel = data.outputs[bus].channelBuffers32[c];
        for (int32 f = 0; channel != nullptr && f < kFrames; ++f) {
          peak = std::max(peak, std::fabs(channel[f]));
        }
      }
    }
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

// #############################################################################
// What the checks with the editor share.
struct Rig {
  Instance& instance;
  Player& player;
  EditorLog& editor;
  const PortPlatform& platform;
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

// The refused messages of the last status the editor heard; 0 before one.
long long lastRefused(EditorLog& editor) {
  const std::vector<std::string> statuses = editor.all("status");
  return statuses.empty() ? 0 : numberIn(statuses.back(), "refused");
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

// Plans a note `pitch` of channel 1 at `bus` from `on` to `off`.
void planNote(Player& player, int32 bus, int16 pitch, int64_t on, int64_t off) {
  Planned planned;
  planned.frame = on;
  planned.event = noteEvent(bus, true, 0, pitch);
  player.plan(planned);
  planned.frame = off;
  planned.event = noteEvent(bus, false, 0, pitch);
  player.plan(planned);
}

// Plans the point `value` of the parameter `id` at `frame`.
void planParam(Player& player, int64_t frame, ParamID id, ParamValue value) {
  Planned planned;
  planned.frame = frame;
  planned.isParam = true;
  planned.id = id;
  planned.value = value;
  player.plan(planned);
}

// Waits on the UI thread until the player is past `frame`.
void playUntil(const Rig& rig, int64_t frame) {
  while (rig.player.position() <= frame) rig.platform.pump(10);
}

// Asks the editor for its next step: controller 3 of channel 16 at the second
// input, with the number of the step.
void askEditor(Player& player, int step) {
  planParam(player, player.position(), midiParamId(1, 15, 3), step / 127.0);
}

std::string list(const std::vector<std::string>& names) {
  std::string out;
  for (size_t i = 0; i < names.size(); ++i) {
    if (i < 3 || i + 1 == names.size()) out += (out.empty() ? "" : ", ") + names[i];
    else if (i == 3) out += ", ...";
  }
  return out;
}

// #############################################################################
// ports: 65 event outputs and two event inputs under their names; false when
// they are not there to check the rest.
bool checkPorts(const Instance& instance) {
  const std::vector<std::string> outputs = instance.names(kEvent, kOutput);
  const std::vector<std::string> inputs = instance.names(kEvent, kInput);
  const bool counted = outputs.size() == kEventOutputs && inputs.size() == 2;
  expect("ports: 65 event outputs", outputs.size() == kEventOutputs, list(outputs));
  expect("ports: MIDI Out, then Port 01 to Port 64",
         counted && outputs[0] == "MIDI Out" && outputs[1] == "Port 01" &&
             outputs[kOutputs] == "Port 64",
         list(outputs));
  expect("ports: MIDI In and the second input", inputs.size() == 2 && inputs[0] == "MIDI In",
         list(inputs));
  return counted;
}

// The oscillator of the graph sounds until its first note; one at MIDI In
// makes it wait for the next.
void gateOscillator(Player& player) { planNote(player, 0, 60, 0, 256); }

// The editor starts and hears of the outputs and the second input; false
// when it does not start.
bool checkWelcome(EditorLog& editor) {
  const std::string welcome = editor.waitFor("welcome", 60000);
  expect("the editor starts and hears of 64 outputs and a second input",
         numberIn(welcome, "midiPorts") == kOutputs &&
             numberIn(welcome, "mergesSources") == 1 &&
             numberIn(welcome, "hasRemoteInput") == 1 && numberIn(welcome, "version") >= 5,
         welcome);
  return !welcome.empty();
}

// #############################################################################
// portNames: the editor names the outputs, the host hears of it once.
void checkPortNames(const Rig& rig) {
  expect("portNames: the editor names the outputs", !rig.editor.waitFor("named", 10000).empty());
  rig.platform.pump(500);
  const std::vector<std::string> outputs = rig.instance.names(kEvent, kOutput);
  expect("portNames: one announcement for two lists of the same names", handler.titles == 1,
         std::to_string(handler.titles.load()));
  expect("portNames: the host reads the new names",
         outputs[0] == "MIDI Out" && outputs[1] == "Out 1" && outputs[kOutputs] == "Out 64",
         list(outputs));
}

// #############################################################################
// Whether `left` is one of the five events the editor plays at `port` from
// `at` on: a note, a controller, pressure and bend at `at` plus the port, and
// the end of the note one note length later.
bool playedAt(const Left& left, int32 port, int64_t at) {
  const Event& e = left.event;
  const int16 channel = static_cast<int16>((port - 1) % 16);
  const bool onTime = left.frame == at + port;
  if (e.type == Event::kNoteOffEvent) {
    return e.noteOff.pitch == 60 && left.frame == at + kNoteLength + port;
  }
  if (e.type == Event::kNoteOnEvent) {
    return onTime && e.noteOn.pitch == 60 && e.noteOn.channel == channel;
  }
  if (e.type != Event::kLegacyMIDICCOutEvent || !onTime) return false;
  const LegacyMIDICCOutEvent& cc = e.midiCCOut;
  return cc.channel == channel &&
         ((cc.controlNumber == 7 && cc.value == 100) ||
          (cc.controlNumber == kAfterTouch && cc.value == 50) ||
          (cc.controlNumber == kPitchBend && cc.value == 0 && cc.value2 == 96));
}

// The outputs at which not exactly the five events left from `at` on; the
// first of them in `first`.
int wrongOutputs(const std::vector<Left>& left, int64_t at, std::string& first) {
  int wrong = 0;
  for (int32 port = 1; port <= kOutputs; ++port) {
    int score = 0;
    for (const Left& l : left) {
      if (l.bus != port || l.frame < at || l.frame > at + kNoteLength + kOutputs) continue;
      score += playedAt(l, port, at) ? 1 : 100;
    }
    if (score == 5) continue;
    if (wrong++ == 0) first = "output " + std::to_string(port) + ": " + std::to_string(score);
  }
  return wrong;
}

// portNotes: notes, controllers, pressure and bend leave at their output and
// frame and nowhere else, and the audio stays silent.
void checkPortNotes(const Rig& rig) {
  const std::string notes = rig.editor.waitFor("notes", 10000);
  const int64_t at = numberIn(notes, "at");
  const int64_t end = at + kNoteLength + kOutputs;
  expect("portNotes: the editor plays", at > 0, notes);
  playUntil(rig, end + kFrames);
  const std::vector<Left> left = rig.player.left();
  std::string firstWrong;
  const int wrong = wrongOutputs(left, at, firstWrong);
  expect("portNotes: note, controller, pressure, bend and end at each output and frame",
         wrong == 0, firstWrong);
  const auto elsewhere = std::count_if(left.begin(), left.end(), [&](const Left& l) {
    return l.frame >= at && l.frame <= end && (l.bus < 1 || l.bus > kOutputs);
  });
  expect("portNotes: nothing at MIDI Out", elsewhere == 0, std::to_string(elsewhere));
  const float peak = rig.player.peakSince(at);
  // Below -80 dB: what is left of the filter of the gated oscillator.
  expect("portNotes: the audio stays silent", peak < 1e-4f, std::to_string(peak));
}

// #############################################################################
// What the remote check sends.
struct RemotePlan {
  // The frame of the first note at the second input.
  int64_t first = 0;
  // The frame of each note at the second input.
  std::vector<int64_t> notes;
  // The block with the two points of the controller at the second input.
  int64_t controlBlock = 0;
};

int16 remotePitch(int note) { return static_cast<int16>(20 + note % 80); }

// Plans notes at the second input at the start, middle and end of blocks, a
// controller as two points of one block, and a note at MIDI In.
RemotePlan planRemote(Player& player) {
  RemotePlan plan;
  plan.first = player.position() + 4 * kFrames;
  for (int i = 0; i < kRemoteNotes; ++i) {
    const int64_t inBlock = i % 3 == 0 ? 0 : i % 3 == 1 ? 255 : 511;
    const int64_t frame = plan.first + i * kRemoteSpacing + inBlock;
    planNote(player, 1, remotePitch(i), frame, frame + 600);
    plan.notes.push_back(frame);
  }
  plan.controlBlock = plan.first + 10 * kFrames - (plan.first % kFrames);
  planParam(player, plan.controlBlock + 10, midiParamId(1, 2, 74), 0.25);
  planParam(player, plan.controlBlock + 300, midiParamId(1, 2, 74), 0.75);
  planNote(player, 0, 110, plan.first + 100, plan.first + 2000);
  return plan;
}

// Whether a note `pitch` began at `bus` at `frame`.
bool beganAt(const std::vector<Left>& left, int16 pitch, int32 bus, int64_t frame) {
  return std::any_of(left.begin(), left.end(), [&](const Left& l) {
    return l.bus == bus && l.frame == frame && isNote(l.event, true, pitch);
  });
}

// The first frame from `from` on at which a note `pitch` began at `bus`; -1
// without.
int64_t firstBegin(const std::vector<Left>& left, int16 pitch, int32 bus, int64_t from) {
  for (const Left& l : left) {
    if (l.bus == bus && l.frame >= from && isNote(l.event, true, pitch)) return l.frame;
  }
  return -1;
}

// Prints the middle and the longest of `ways`.
void printWays(std::vector<int64_t> ways) {
  if (ways.empty()) return;
  std::sort(ways.begin(), ways.end());
  std::printf("     the way there and back in frames at %d per block: middle %lld, longest %lld"
              " (%.1f ms)\n",
              kFrames, static_cast<long long>(ways[ways.size() / 2]),
              static_cast<long long>(ways.back()), ways.back() * 1000.0 / kSampleRate);
}

// Each note at the second input comes back at output 1 at its frame plus the
// echo, and at once at output 2; the way of the latter is measured.
void checkRemoteNotes(const std::vector<Left>& left, const RemotePlan& plan) {
  int onTime = 0;
  std::vector<int64_t> ways;
  std::string firstMiss;
  for (int i = 0; i < kRemoteNotes; ++i) {
    const int64_t sent = plan.notes[i];
    if (beganAt(left, remotePitch(i), 1, sent + kEchoFrames)) ++onTime;
    else if (firstMiss.empty()) firstMiss = "note " + std::to_string(i);
    const int64_t answer = firstBegin(left, remotePitch(i), 2, sent);
    if (answer >= 0) ways.push_back(answer - sent);
  }
  expect("remote: each note answered at its frame plus " + std::to_string(kEchoFrames),
         onTime == kRemoteNotes,
         std::to_string(onTime) + " of " + std::to_string(kRemoteNotes) + " " + firstMiss);
  printWays(ways);
  expect("remote: every note answered at once", ways.size() == kRemoteNotes,
         std::to_string(ways.size()));
}

// Both points of the controller come back at their frames plus the echo.
void checkRemoteControls(const std::vector<Left>& left, const RemotePlan& plan) {
  const auto controls = std::count_if(left.begin(), left.end(), [&](const Left& l) {
    if (l.bus != 1 || l.event.type != Event::kLegacyMIDICCOutEvent) return false;
    const LegacyMIDICCOutEvent& cc = l.event.midiCCOut;
    return cc.channel == 2 && cc.controlNumber == 74 &&
           (l.frame == plan.controlBlock + 10 + kEchoFrames ||
            l.frame == plan.controlBlock + 300 + kEchoFrames);
  });
  expect("remote: both points of a controller reach the editor at their frames", controls == 2,
         std::to_string(controls));
}

// remote: what arrives at the second input reaches the editor with its frame,
// a note at "MIDI In" does not; the way there and back is measured.
void checkRemote(const Rig& rig) {
  const RemotePlan plan = planRemote(rig.player);
  playUntil(rig, plan.first + kRemoteNotes * kRemoteSpacing + kEchoFrames + 4 * kFrames);
  rig.platform.pump(200);
  const std::vector<Left> left = rig.player.left();
  checkRemoteNotes(left, plan);
  checkRemoteControls(left, plan);
  const auto answeredIn = std::count_if(left.begin(), left.end(),
                                        [](const Left& l) { return isNote(l.event, true, 110); });
  expect("remote: a note at MIDI In does not reach the editor", answeredIn == 0,
         std::to_string(answeredIn));
  expect("remote: a note at MIDI In reaches the graph", rig.player.peakSince(plan.first) > 0.01f);
}

// #############################################################################
// The outputs at which exactly the room of timed controllers left from `at`
// on.
int fullOutputs(const std::vector<Left>& left, int64_t at) {
  int full = 0;
  for (int32 port = 1; port <= kOutputs; ++port) {
    const auto count = std::count_if(left.begin(), left.end(), [&](const Left& l) {
      return l.bus == port && l.frame >= at && l.frame < at + kRoomPerOutput &&
             l.event.type == Event::kLegacyMIDICCOutEvent &&
             l.event.midiCCOut.controlNumber == 1;
    });
    full += count == kRoomPerOutput ? 1 : 0;
  }
  return full;
}

// The notes of the key 60 that left `bus` from `at` on, in their order, as
// "<frame behind at> on <velocity>".
std::vector<std::string> notesLeft(const std::vector<Left>& left, int32 bus, int64_t at) {
  std::vector<std::string> notes;
  for (const Left& l : left) {
    const bool isOn = isNote(l.event, true, 60);
    if (l.bus != bus || l.frame < at || !(isOn || isNote(l.event, false, 60))) continue;
    const float velocity = isOn ? l.event.noteOn.velocity : l.event.noteOff.velocity;
    notes.push_back(std::to_string(l.frame - at) + (isOn ? " on " : " off ") +
                    std::to_string(std::lround(velocity * 127)));
  }
  return notes;
}

// portMerge: a tone two sources play at one output is one note there, from the
// first note on to the last note off. Without their names it is two.
void checkPortMerge(const Rig& rig) {
  askEditor(rig.player, 4);
  const std::string merges = rig.editor.waitFor("merges", 10000);
  const int64_t at = numberIn(merges, "at");
  expect("portMerge: the editor plays one tone from two sources", at > 0, merges);
  playUntil(rig, at + 1000);
  const std::vector<Left> left = rig.player.left();
  using Notes = std::vector<std::string>;
  const auto check = [&](const std::string& what, int32 port, const Notes& expected) {
    const Notes notes = notesLeft(left, port, at + port);
    std::string heard;
    for (const std::string& note : notes) heard += (heard.empty() ? "" : ", ") + note;
    expect("portMerge: " + what, notes == expected, heard);
  };
  check("one note from the first on to the last off", 7, {"0 on 100", "300 off 5"});
  check("struck again, the note off in front of the note on", 8,
        {"0 on 100", "100 off 64", "100 on 90", "300 off 5"});
  check("two notes without the names of the sources", 9,
        {"0 on 100", "100 on 90", "200 off 4", "300 off 5"});
}

// portRoom: 100 timed controllers at each output and none refused.
void checkPortRoom(const Rig& rig) {
  askEditor(rig.player, 1);
  const std::string room = rig.editor.waitFor("room", 10000);
  const int64_t at = numberIn(room, "at");
  expect("portRoom: the editor fills the room", at > 0, room);
  playUntil(rig, at + kRoomPerOutput + kFrames);
  const int full = fullOutputs(rig.player.left(), at);
  expect("portRoom: 100 timed controllers leave at each of the 64 outputs", full == kOutputs,
         std::to_string(full) + " outputs");
  const long long refused = lastRefused(rig.editor);
  expect("portRoom: none refused", refused == 0, std::to_string(refused));
}

// portRoom: what is beyond the room is counted, and the editor hears the
// count.
void checkPortOverflow(const Rig& rig) {
  askEditor(rig.player, 2);
  expect("portRoom: the editor sends more than there is room for",
         !rig.editor.waitFor("overflowed", 20000).empty());
  long long refused = 0;
  for (int waited = 0; waited < 5000 && refused <= 0; waited += 100) {
    refused = lastRefused(rig.editor);
    rig.platform.pump(100);
  }
  expect("portRoom: what is beyond the room is counted and the editor hears it", refused > 0,
         std::to_string(refused));
}

// #############################################################################
// portHeld: an editor that goes ends the notes it holds at its outputs; takes
// `view` away.
void checkPortHeld(const Rig& rig, IPtr<IPlugView>& view) {
  askEditor(rig.player, 3);
  expect("portHeld: the editor holds notes", !rig.editor.waitFor("holding", 10000).empty());
  playUntil(rig, rig.player.position() + 4 * kFrames);
  const int64_t held = rig.player.position();
  rig.platform.detach(view);
  view = nullptr;
  playUntil(rig, held + 48000 + rig.platform.warmMs * static_cast<int64_t>(kSampleRate) / 1000);
  const std::vector<Left> left = rig.player.left();
  const auto ended = std::count_if(left.begin(), left.end(), [&](const Left& l) {
    return l.frame >= held && isNote(l.event, false, 70) &&
           (l.bus == 1 || l.bus == 17 || l.bus == kOutputs);
  });
  expect("portHeld: the notes end at outputs 1, 17 and 64 when the editor goes", ended == 3,
         std::to_string(ended));
}

// Opens the view and runs the checks that need the editor; closes the view in
// the end. False when the editor does not run.
bool checkWithEditor(const Rig& rig) {
  IPtr<IPlugView> view = owned(rig.instance.controller->createView(ViewType::kEditor));
  expect("the plugin has a view", view != nullptr);
  if (!view || !rig.platform.attach(view)) {
    expect("the view attaches", false);
    return false;
  }
  if (!checkWelcome(rig.editor)) {
    rig.platform.detach(view);
    return false;
  }
  checkPortNames(rig);
  checkPortNotes(rig);
  checkRemote(rig);
  checkPortMerge(rig);
  checkPortRoom(rig);
  checkPortOverflow(rig);
  checkPortHeld(rig, view);
  return true;
}

// #############################################################################
// portState: a state of `instance` keeps the names for a new instance of
// `info` without an editor.
void checkPortState(const Instance& instance, const VST3::Hosting::ClassInfo& info,
                    const VST3::Hosting::PluginFactory& factory, const PortPlatform& platform) {
  MemoryStream stream;
  instance.component->getState(&stream);
  stream.seek(0, IBStream::kIBSeekSet, nullptr);
  Instance other(info, factory, &host, &handler);
  other.component->setState(&stream);
  const std::vector<std::string> restored = other.names(kEvent, kOutput);
  expect("portState: a new instance without an editor has the names",
         restored.size() == kEventOutputs && restored[1] == "Out 1" &&
             restored[kOutputs] == "Out 64",
         list(restored));
  platform.pump(200);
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
  const std::vector<VST3::Hosting::ClassInfo> infos = factory.classInfos();
  const VST3::Hosting::ClassInfo* chosen = audioClass(infos);
  if (chosen == nullptr) {
    std::printf("FAIL the bundle has no plugin\n");
    return 100;
  }
  Instance instance(*chosen, factory, &host, &handler);
  if (!checkPorts(instance)) return failures;
  Player player(instance);
  gateOscillator(player);
  player.start();
  EditorLog editor(log, platform);
  const bool ran = checkWithEditor(Rig{instance, player, editor, platform});
  player.stop();
  if (ran) checkPortState(instance, *chosen, factory, platform);
  return failures;
}

}  // namespace aud_vst3_test

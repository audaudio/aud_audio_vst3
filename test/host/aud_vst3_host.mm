// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The test host of the shell (ticket 37): loads a plugin bundle as a DAW
// does, through the hosting classes of the VST3 SDK, and checks what a DAW
// relies on - without a DAW, so that it runs in scripts and on CI:
//
// - every preset sounds: chosen through the parameter "Preset", a note on
//   each of the MIDI channels 1 to 4 renders offline above -60 dBFS, and
//   the note offs let it fade
// - the program list has a program per preset, IMidiMapping assigns the
//   control changes, channel pressure and pitch bend of channel 1
// - a state saved by one instance reads back the same from a second one
// - rendered in realtime mode at 128 frames, the longest block stays
//   within the block's time
// - with --graph the graph an editor changes, with --ports the MIDI outputs and
//   the second MIDI input (aud_vst3_port_checks.hpp), with --inputs, --older-editor
//   and --project the audio inputs (aud_vst3_input_checks.hpp), with --stays an editor
//   without a view (aud_vst3_stay_checks.hpp)
//
// Every preset's sound can go to WAV files (--wav <dir>), 32-bit float, to
// listen to or to compare with the app. One JSON line per check goes to
// stdout; the exit code is 1 when a check fails.
//
// With --editor s the host also shows the plugin's editor, in a window
// that does not take the focus, for at most s seconds: the editor's frames
// arrive (written as PNG with --snapshot <png>), and a click at --click x,y
// (points of the view) sends the editor's notes to the DAW on the plugin's
// event output and lets the editor draw the pressed button; --clicks n
// repeats it, --click-pause s waits between the clicks, and --cover lays the
// host's window over the editor's own window first, as a DAW's plugin
// window does. --hold-surfaces keeps every surface the view showed in use,
// as another process may, for --hold-seconds s (until the end without): the
// editor has to replace its surfaces to go on. --resize-steps n resizes the
// view live in n steps: the editor lives on and draws. --kill-editor ends
// the editor while a note is held: the plugin ends the note itself.
// --reframe resizes the view without onSize, as Cubase's full screen mode
// does: the editor follows. --occlude covers the plugin's window: the
// editor still draws. --loopback is a synthesizer behind the plugin: for the
// whole s seconds the notes the plugin sends come back as tones at its input,
// `kLoopFrames` later, so that an editor can record them.
//
//   aud_vst3_host <bundle.vst3> [--wav <dir>] [--presets n]
//     [--realtime-seconds s] [--editor s [--snapshot <png>] [--click x,y]
//     [--clicks n] [--click-pause s] [--cover] [--hold-surfaces
//     [--hold-seconds s]] [--resize-steps n] [--kill-editor] [--reframe]
//     [--occlude] [--loopback]]

#import <Cocoa/Cocoa.h>
#import <ImageIO/ImageIO.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <cstdio>
#include <cstring>
#include <mach/thread_policy.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/ivstunits.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"

#include "aud_vst3_input_checks.hpp"
#include "aud_vst3_port_checks.hpp"
#include "aud_vst3_stay_checks.hpp"

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

constexpr double kSampleRate = 48000;
constexpr int32 kBlock = 512;
constexpr int32 kRealtimeBlock = 128;
// A preset sounds when its notes peak above this.
constexpr double kAudiblePeak = 0.001;  // -60 dBFS

int failures = 0;

void report(const std::string& check, bool ok, const std::string& detail) {
  std::printf("{\"check\":\"%s\",\"ok\":%s%s%s}\n", check.c_str(),
              ok ? "true" : "false", detail.empty() ? "" : ",", detail.c_str());
  std::fflush(stdout);
  if (!ok) failures += 1;
}

double nowSeconds() {
  static mach_timebase_info_data_t timebase = [] {
    mach_timebase_info_data_t info;
    mach_timebase_info(&info);
    return info;
  }();
  return static_cast<double>(mach_absolute_time()) * timebase.numer /
         timebase.denom / 1e9;
}

std::string text(const String128 value) {
  std::string out;
  for (int i = 0; i < 128 && value[i] != 0; ++i) {
    out += value[i] < 128 ? static_cast<char>(value[i]) : '?';
  }
  return out;
}

// Writes interleaved stereo float frames as a WAV file.
void writeWav(const std::string& path, const std::vector<float>& left,
              const std::vector<float>& right) {
  FILE* file = std::fopen(path.c_str(), "wb");
  if (file == nullptr) return;
  const uint32_t frames = static_cast<uint32_t>(left.size());
  const uint32_t dataBytes = frames * 2 * 4;
  auto u32 = [&](uint32_t v) { std::fwrite(&v, 4, 1, file); };
  auto u16 = [&](uint16_t v) { std::fwrite(&v, 2, 1, file); };
  std::fwrite("RIFF", 1, 4, file);
  u32(36 + dataBytes);
  std::fwrite("WAVEfmt ", 1, 8, file);
  u32(16);
  u16(3);  // IEEE float
  u16(2);
  u32(static_cast<uint32_t>(kSampleRate));
  u32(static_cast<uint32_t>(kSampleRate) * 8);
  u16(8);
  u16(32);
  std::fwrite("data", 1, 4, file);
  u32(dataBytes);
  for (uint32_t i = 0; i < frames; ++i) {
    std::fwrite(&left[i], 4, 1, file);
    std::fwrite(&right[i], 4, 1, file);
  }
  std::fclose(file);
}

// What a DAW hears from the controller.
class Handler : public IComponentHandler, public IComponentHandler2 {
 public:
  tresult PLUGIN_API beginEdit(ParamID) override { return kResultOk; }
  tresult PLUGIN_API performEdit(ParamID id, ParamValue value) override {
    edits.push_back({id, value});
    return kResultOk;
  }
  tresult PLUGIN_API endEdit(ParamID) override { return kResultOk; }
  tresult PLUGIN_API restartComponent(int32) override { return kResultOk; }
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
  // It lives on the stack of the test.
  uint32 PLUGIN_API addRef() override { return 1; }
  uint32 PLUGIN_API release() override { return 1; }

  std::vector<std::pair<ParamID, ParamValue>> edits;
  int dirty = 0;
};

// One plugin instance and the buffers of its process calls.
class Instance {
 public:
  Instance(VST3::Hosting::PluginFactory& factory, const VST3::UID& cid,
           FUnknown* host) {
    component_ = factory.createInstance<IComponent>(cid);
    if (!component_ || component_->initialize(host) != kResultOk) {
      component_ = nullptr;
      return;
    }
    processor_ = FUnknownPtr<IAudioProcessor>(component_);
    controller_ = FUnknownPtr<IEditController>(component_);
    midi_ = FUnknownPtr<IMidiMapping>(component_);
    units_ = FUnknownPtr<IUnitInfo>(component_);
  }

  ~Instance() {
    if (!component_) return;
    if (active_) stop();
    component_->terminate();
  }

  bool valid() const { return component_ && processor_ && controller_; }
  IComponent* component() { return component_; }
  IEditController* controller() { return controller_; }
  IMidiMapping* midi() { return midi_; }
  IUnitInfo* units() { return units_; }

  bool start(int32 mode, int32 block) {
    block_ = block;
    ProcessSetup setup{mode, kSample32, block, kSampleRate};
    if (processor_->setupProcessing(setup) != kResultOk) return false;
    component_->activateBus(kAudio, kOutput, 0, true);
    component_->activateBus(kEvent, kInput, 0, true);
    component_->activateBus(kEvent, kOutput, 0, true);
    if (loopsBack) component_->activateBus(kAudio, kInput, 0, true);
    if (component_->setActive(true) != kResultOk) return false;
    processor_->setProcessing(true);
    left_.assign(block, 0);
    right_.assign(block, 0);
    mode_ = mode;
    active_ = true;
    return true;
  }

  void stop() {
    processor_->setProcessing(false);
    component_->setActive(false);
    active_ = false;
  }

  // The tempo of the host, and what it feeds the input: a sine of a quarter of
  // full scale, or nothing.
  double tempo = 120;
  bool feedsInput = false;

  // Whether the notes the plugin sends come back as tones at its input, and how
  // many have.
  bool loopsBack = false;
  int loopedNotes = 0;

  // Whether the output is off: its channels have no buffers then.
  bool hasOutput = true;

  // The frames rendered so far.
  int64 position() const { return position_; }

  // The parameter changes and events of the next block.
  ParameterChanges& changes() { return changes_; }
  EventList& events() { return events_; }

  // Renders one block; appends it to `left` and `right` when given.
  // Returns the time process() took in seconds.
  double process(std::vector<float>* left = nullptr,
                 std::vector<float>* right = nullptr) {
    float* channels[2] = {left_.data(), right_.data()};
    AudioBusBuffers output{};
    output.numChannels = 2;
    float* none[2] = {nullptr, nullptr};
    output.channelBuffers32 = hasOutput ? channels : none;
    ProcessContext context{};
    context.state = ProcessContext::kTempoValid | ProcessContext::kTimeSigValid;
    context.tempo = tempo;
    context.timeSigNumerator = 4;
    context.timeSigDenominator = 4;
    context.sampleRate = kSampleRate;
    context.projectTimeSamples = position_;
    ProcessData data{};
    data.processMode = mode_;
    data.symbolicSampleSize = kSample32;
    data.numSamples = block_;
    // The DAW hands the same buffers for the input and the output.
    AudioBusBuffers input{};
    input.numChannels = 2;
    input.channelBuffers32 = channels;
    for (int32 i = 0; feedsInput && i < block_; ++i) {
      left_[i] = right_[i] = inputAt(position_ + i);
    }
    for (int32 i = 0; loopsBack && i < block_; ++i) {
      left_[i] = right_[i] = toneAt(position_ + i);
    }
    const bool hasInput = feedsInput || loopsBack;
    data.numInputs = hasInput ? 1 : 0;
    data.inputs = hasInput ? &input : nullptr;
    data.numOutputs = 1;
    data.outputs = &output;
    data.inputParameterChanges = &changes_;
    data.inputEvents = &events_;
    data.outputEvents = &output_;
    data.processContext = &context;
    const double start = nowSeconds();
    processor_->process(data);
    const double elapsed = nowSeconds() - start;
    if (loopsBack) loopNotes();
    position_ += block_;
    if (left != nullptr) left->insert(left->end(), left_.begin(), left_.end());
    if (right != nullptr) right->insert(right->end(), right_.begin(), right_.end());
    changes_.clearQueue();
    events_.clear();
    return elapsed;
  }

  // The sample of the input at a frame.
  static float inputAt(int64 frame) {
    return static_cast<float>(
        0.25 * std::sin(2 * M_PI * 440 * static_cast<double>(frame) / kSampleRate));
  }

  // The synthesizer of loopsBack: what sounds at a frame.
  float toneAt(int64 frame) const {
    double sample = 0;
    for (const Tone& tone : tones_) {
      if (frame < tone.from || frame >= tone.to) continue;
      const double hertz = 440 * std::pow(2, (tone.pitch - 69) / 12.0);
      sample += 0.25 * std::sin(2 * M_PI * hertz *
                                static_cast<double>(frame - tone.from) / kSampleRate);
    }
    return static_cast<float>(sample);
  }

  // The notes the plugin sent to the DAW with the last block, as
  // {frame, pitch, on}; call it after every block.
  struct Note {
    int64 frame;
    int pitch;
    bool on;
  };
  void takeNotes(std::vector<Note>* notes) {
    for (int32 i = 0; i < output_.getEventCount(); ++i) {
      Event e{};
      if (output_.getEvent(i, e) != kResultOk) continue;
      const int64 frame = position_ - block_ + e.sampleOffset;
      if (e.type == Event::kNoteOnEvent) {
        notes->push_back({frame, e.noteOn.pitch, true});
      } else if (e.type == Event::kNoteOffEvent) {
        notes->push_back({frame, e.noteOff.pitch, false});
      }
    }
    output_.clear();
  }

  // The notes the plugin sent to the DAW since the last call, as
  // "channel:pitch" with channels from 1; the note offs go to `offs`.
  std::vector<std::string> takeNoteOns(std::vector<std::string>* offs = nullptr) {
    std::vector<std::string> notes;
    for (int32 i = 0; i < output_.getEventCount(); ++i) {
      Event e{};
      if (output_.getEvent(i, e) != kResultOk) continue;
      if (e.type == Event::kNoteOnEvent) {
        notes.push_back(std::to_string(e.noteOn.channel + 1) + ":" +
                        std::to_string(e.noteOn.pitch));
      } else if (e.type == Event::kNoteOffEvent && offs != nullptr) {
        offs->push_back(std::to_string(e.noteOff.channel + 1) + ":" +
                        std::to_string(e.noteOff.pitch));
      }
    }
    output_.clear();
    return notes;
  }

  // Sets parameter `id` to `normalized` at the start of the next block.
  void setParam(ParamID id, ParamValue normalized) {
    int32 index = 0;
    if (IParamValueQueue* queue = changes_.addParameterData(id, index)) {
      int32 point = 0;
      queue->addPoint(0, normalized, point);
    }
    controller_->setParamNormalized(id, normalized);
  }

  void note(bool on, int16 channel, int16 pitch, int32 offset) {
    Event e{};
    e.busIndex = 0;
    e.sampleOffset = offset;
    if (on) {
      e.type = Event::kNoteOnEvent;
      e.noteOn.channel = channel;
      e.noteOn.pitch = pitch;
      e.noteOn.velocity = 0.8f;
      e.noteOn.noteId = -1;
    } else {
      e.type = Event::kNoteOffEvent;
      e.noteOff.channel = channel;
      e.noteOff.pitch = pitch;
      e.noteOff.velocity = 0;
      e.noteOff.noteId = -1;
    }
    events_.addEvent(e);
  }

 private:
  // A note that comes back: from one frame to another.
  struct Tone {
    int pitch;
    int64 from;
    int64 to;
  };
  static constexpr int64 kLoopFrames = 1200;

  void loopNotes() {
    for (int32 i = 0; i < output_.getEventCount(); ++i) {
      Event e{};
      if (output_.getEvent(i, e) != kResultOk) continue;
      const int64 frame = position_ + e.sampleOffset + kLoopFrames;
      if (e.type == Event::kNoteOnEvent) {
        tones_.push_back({e.noteOn.pitch, frame, INT64_MAX});
        loopedNotes += 1;
      } else if (e.type == Event::kNoteOffEvent) {
        for (Tone& tone : tones_) {
          if (tone.pitch == e.noteOff.pitch) tone.to = std::min(tone.to, frame);
        }
      }
    }
    tones_.erase(std::remove_if(tones_.begin(), tones_.end(),
                                [&](const Tone& tone) { return tone.to < position_; }),
                 tones_.end());
  }

  IPtr<IComponent> component_;
  FUnknownPtr<IAudioProcessor> processor_;
  FUnknownPtr<IEditController> controller_;
  FUnknownPtr<IMidiMapping> midi_;
  FUnknownPtr<IUnitInfo> units_;
  ParameterChanges changes_{64};
  EventList events_{256};
  EventList output_{256};
  std::vector<Tone> tones_;
  std::vector<float> left_;
  std::vector<float> right_;
  int32 block_ = kBlock;
  int32 mode_ = kOffline;
  int64 position_ = 0;
  bool active_ = false;
};

// The parameter "Preset": the one with the program change flag.
bool presetParam(IEditController* controller, ParameterInfo* out) {
  for (int32 i = 0; i < controller->getParameterCount(); ++i) {
    ParameterInfo info{};
    if (controller->getParameterInfo(i, info) == kResultOk &&
        (info.flags & ParameterInfo::kIsProgramChange) != 0) {
      *out = info;
      return true;
    }
  }
  return false;
}

double peakOf(const std::vector<float>& left, const std::vector<float>& right,
              size_t from, size_t to) {
  double peak = 0;
  for (size_t i = from; i < std::min(to, left.size()); ++i) {
    peak = std::max(peak, static_cast<double>(std::fabs(left[i])));
    peak = std::max(peak, static_cast<double>(std::fabs(right[i])));
  }
  return peak;
}

bool finite(const std::vector<float>& samples) {
  return std::all_of(samples.begin(), samples.end(),
                     [](float s) { return std::isfinite(s); });
}

// The parameter titled `title`.
ParamID paramTitled(IEditController* controller, const std::string& title) {
  for (int32 i = 0; i < controller->getParameterCount(); ++i) {
    ParameterInfo info{};
    if (controller->getParameterInfo(i, info) == kResultOk &&
        text(info.title) == title) {
      return info.id;
    }
  }
  return kNoParamId;
}

bool writeBytes(const std::string& path, const void* data, size_t size) {
  FILE* file = std::fopen(path.c_str(), "wb");
  if (file == nullptr) return false;
  const bool ok = std::fwrite(data, 1, size, file) == size;
  std::fclose(file);
  return ok;
}

std::vector<char> readBytes(const std::string& path) {
  std::vector<char> bytes;
  if (FILE* file = std::fopen(path.c_str(), "rb")) {
    char chunk[4096];
    size_t got = 0;
    while ((got = std::fread(chunk, 1, sizeof(chunk), file)) > 0) {
      bytes.insert(bytes.end(), chunk, chunk + got);
    }
    std::fclose(file);
  }
  return bytes;
}

// A new instance with the state in `bytes`; a tenth of a second of a note as
// it renders offline, empty when it refuses the state.
std::vector<float> renderState(VST3::Hosting::PluginFactory& factory,
                               const VST3::UID& cid, FUnknown* host,
                               const std::vector<char>& bytes) {
  Instance instance(factory, cid, host);
  MemoryStream state(const_cast<char*>(bytes.data()),
                     static_cast<TSize>(bytes.size()));
  if (!instance.valid() ||
      instance.component()->setState(&state) != kResultOk ||
      !instance.start(kOffline, 480)) {
    return {};
  }
  // The changes of the state are over before the note starts.
  for (int32 b = 0; b < 10; ++b) instance.process();
  std::vector<float> left;
  std::vector<float> right;
  instance.note(true, 0, 60, 0);
  for (int32 b = 0; b < 10; ++b) instance.process(&left, &right);
  return left;
}

// Writes the state of an instance with changed values and what it renders:
// how test/host/fixtures was made with version 1.0.0 of the shell.
bool writeFixture(VST3::Hosting::PluginFactory& factory, const VST3::UID& cid,
                  FUnknown* host, const std::string& directory) {
  Instance instance(factory, cid, host);
  ParameterInfo preset{};
  if (!instance.valid() || !presetParam(instance.controller(), &preset) ||
      !instance.start(kOffline, 480)) {
    return false;
  }
  instance.setParam(preset.id, 1.0);
  for (int32 b = 0; b < 4; ++b) instance.process();
  instance.setParam(paramTitled(instance.controller(), "Cutoff"), 0.625);
  instance.setParam(paramTitled(instance.controller(), "Volume"), 0.75);
  instance.setParam(paramTitled(instance.controller(), "Brightness"), 0.25);
  for (int32 b = 0; b < 4; ++b) instance.process();
  MemoryStream state;
  if (instance.component()->getState(&state) != kResultOk) return false;
  const std::vector<char> bytes(state.getData(),
                                state.getData() + state.getSize());
  const std::vector<float> sound = renderState(factory, cid, host, bytes);
  return !sound.empty() &&
         writeBytes(directory + "/state.vststate", bytes.data(), bytes.size()) &&
         writeBytes(directory + "/state.f32", sound.data(),
                    sound.size() * sizeof(float));
}

// A state of version 1.0.0 still sounds as it did.
void checkOldState(VST3::Hosting::PluginFactory& factory, const VST3::UID& cid,
                   FUnknown* host, const std::string& directory) {
  const std::vector<float> now = renderState(
      factory, cid, host, readBytes(directory + "/state.vststate"));
  const std::vector<char> bytes = readBytes(directory + "/state.f32");
  std::vector<float> then(bytes.size() / sizeof(float));
  if (!then.empty()) std::memcpy(then.data(), bytes.data(), bytes.size());
  double furthest = then.empty() || then.size() != now.size() ? 1 : 0;
  for (size_t i = 0; i < then.size() && i < now.size(); ++i) {
    furthest = std::max(furthest, std::fabs(double(then[i]) - now[i]));
  }
  report("oldState", furthest < 1e-5 && peakOf(now, now, 0, now.size()) > 0.01,
         "\"furthest\":" + std::to_string(furthest));
}

// The state of an instance; empty when it gives none.
std::vector<char> stateOf(Instance& instance) {
  MemoryStream state;
  if (instance.component()->getState(&state) != kResultOk) return {};
  return {state.getData(), state.getData() + state.getSize()};
}

// The line of the editor's log for `step`, empty while it is not there.
std::string editorLine(const std::string& log, const std::string& step) {
  const std::vector<char> bytes = readBytes(log);
  const std::string text(bytes.begin(), bytes.end());
  const size_t at = text.find("{\"editor\":\"" + step + "\"");
  if (at == std::string::npos) return {};
  return text.substr(at, text.find('\n', at) - at);
}

double numberIn(const std::string& line, const std::string& key) {
  const size_t at = line.find("\"" + key + "\":");
  return at == std::string::npos ? -1 : std::atof(line.c_str() + at + key.size() + 3);
}

// Gives the calling thread the scheduling of an audio thread, so that what is
// late is the plugin's fault.
void becomeRealtime(double period) {
  mach_timebase_info_data_t timebase;
  mach_timebase_info(&timebase);
  const double ticks = 1e9 * timebase.denom / timebase.numer;
  thread_time_constraint_policy_data_t policy{};
  policy.period = static_cast<uint32_t>(period * ticks);
  policy.computation = static_cast<uint32_t>(period * 0.5 * ticks);
  policy.constraint = static_cast<uint32_t>(period * ticks);
  policy.preemptible = 1;
  thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY,
                    reinterpret_cast<thread_policy_t>(&policy),
                    THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

// The plugin of test/host/graph with its editor: the editor changes the graph
// while blocks of 128 frames render in realtime, and what it built is in the
// state. `log` is the file AUD_VST3_LOG names.
void checkGraph(VST3::Hosting::PluginFactory& factory, const VST3::UID& cid,
                FUnknown* host, const std::string& log) {
  Handler handler;
  Instance a(factory, cid, host);
  a.controller()->setComponentHandler(&handler);
  a.tempo = 97;
  a.start(kRealtime, kRealtimeBlock);
  [NSApplication sharedApplication];
  [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
  [NSApp finishLaunching];
  IPtr<IPlugView> view = owned(a.controller()->createView(ViewType::kEditor));
  if (!view) {
    report("graphEditor", false, "\"error\":\"no view\"");
    return;
  }
  ViewRect size{};
  view->getSize(&size);
  NSWindow* window =
      [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, size.getWidth(), size.getHeight())
                                  styleMask:NSWindowStyleMaskTitled
                                    backing:NSBackingStoreBuffered
                                      defer:NO];
  window.releasedWhenClosed = NO;
  view->attached((__bridge void*)window.contentView, kPlatformTypeNSView);

  std::atomic<bool> stop{false};
  std::vector<Instance::Note> notes;
  std::vector<float> left;
  std::vector<float> right;
  left.reserve(30 * static_cast<size_t>(kSampleRate));
  right.reserve(30 * static_cast<size_t>(kSampleRate));
  double longest = 0;
  int late = 0;
  const double budget = kRealtimeBlock / kSampleRate;
  std::thread audio([&] {
    becomeRealtime(budget);
    double due = nowSeconds();
    while (!stop) {
      const double elapsed = a.process(&left, &right);
      a.takeNotes(&notes);
      longest = std::max(longest, elapsed);
      late += elapsed > budget ? 1 : 0;
      due += budget;
      const double wait = due - nowSeconds();
      if (wait > 0) std::this_thread::sleep_for(std::chrono::duration<double>(wait));
    }
  });
  const double end = nowSeconds() + 20;
  const auto over = [&] {
    return !editorLine(log, "done").empty() || !editorLine(log, "failed").empty();
  };
  int settled = -1;
  while (nowSeconds() < end && !over()) {
    [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
    if (settled < 0 && !editorLine(log, "settled").empty()) settled = handler.dirty;
  }
  // The timed notes are half a second ahead and take a third.
  [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:1.2]];
  stop = true;
  audio.join();

  const std::string welcome = editorLine(log, "welcome");
  report("graphEditor",
         numberIn(welcome, "version") >= 4 && !editorLine(log, "done").empty() &&
             editorLine(log, "error").empty() && editorLine(log, "failed").empty(),
         "\"failed\":\"" + std::string(editorLine(log, "failed").empty() ? "" : "see log") + "\"");
  report("graphAdopted", numberIn(editorLine(log, "adopted"), "ms") > 0 && late == 0,
         "\"ms\":" + std::to_string(numberIn(editorLine(log, "adopted"), "ms")) +
             ",\"blocks\":" + std::to_string(left.size() / kRealtimeBlock) +
             ",\"late\":" + std::to_string(late) + ",\"maxMs\":" +
             std::to_string(longest * 1000) + ",\"budgetMs\":" +
             std::to_string(budget * 1000));
  report("transport", numberIn(editorLine(log, "transport"), "tempo") == 97, "");

  // The notes arrive at their frames; the one for the host only is not heard.
  const int64 at = static_cast<int64>(numberIn(editorLine(log, "notes"), "at"));
  const auto isNote = [&](size_t i, int64 frame, int pitch, bool on) {
    return notes.size() > i && notes[i].frame == frame &&
           notes[i].pitch == pitch && notes[i].on == on;
  };
  report("timedNotes",
         at > 0 && notes.size() == 4 && isNote(0, at, 64, true) &&
             isNote(1, at + 4800, 64, false) && isNote(2, at + 9600, 65, true) &&
             isNote(3, at + 14400, 65, false),
         "\"count\":" + std::to_string(notes.size()));
  const size_t from = static_cast<size_t>(std::max<int64>(0, at));
  const double heard = peakOf(left, right, from + 480, from + 4800);
  const double unheard = peakOf(left, right, from + 9600, from + 14400);
  report("hostOnlyNote", heard > 0.05 && unheard < 1e-6,
         "\"heard\":" + std::to_string(heard) + ",\"unheard\":" +
             std::to_string(unheard));

  // The DAW heard of the change, and of the parameter it shows.
  const ParamID volume = paramTitled(a.controller(), "Volume");
  const bool edited =
      std::any_of(handler.edits.begin(), handler.edits.end(),
                  [&](const auto& edit) { return edit.first == volume; });
  // Its settings, which change the project too, are one change only.
  report("dawHears", handler.dirty > 10 && edited,
         "\"dirty\":" + std::to_string(handler.dirty) + ",\"edits\":" +
             std::to_string(handler.edits.size()));
  view->removed();
  [window close];
  a.stop();

  // Without an editor another instance sounds the same, sample for sample.
  const std::vector<char> state = stateOf(a);
  // What the editor added for itself is no change and in no project, although
  // it is still there: on a Mac the editor lives on without a view.
  const auto isSaved = [&](const std::string& node) {
    return std::search(state.begin(), state.end(), node.begin(), node.end()) !=
           state.end();
  };
  report("temporaryNode",
         numberIn(editorLine(log, "done"), "temporary") == 1 &&
             handler.dirty == settled && isSaved("voice") && !isSaved("only-tried"),
         "\"dirtyBefore\":" + std::to_string(settled) + ",\"dirty\":" +
             std::to_string(handler.dirty));
  const std::vector<float> first = renderState(factory, cid, host, state);
  Instance b(factory, cid, host);
  MemoryStream stream(const_cast<char*>(state.data()), static_cast<TSize>(state.size()));
  const bool set = b.component()->setState(&stream) == kResultOk;
  const auto render = [](Instance& instance) {
    // The oscillator sounds until its first note and is gated from then on:
    // both have had one, then a stop sets both back.
    instance.start(kOffline, 480);
    instance.note(true, 0, 60, 0);
    for (int32 i = 0; i < 10; ++i) instance.process();
    instance.note(false, 0, 60, 0);
    for (int32 i = 0; i < 100; ++i) instance.process();
    instance.stop();
    instance.start(kOffline, 480);
    for (int32 i = 0; i < 20; ++i) instance.process();
    std::vector<float> l;
    std::vector<float> r;
    instance.note(true, 0, 60, 0);
    for (int32 i = 0; i < 50; ++i) instance.process(&l, &r);
    instance.note(false, 0, 60, 0);
    for (int32 i = 0; i < 50; ++i) instance.process(&l, &r);
    instance.stop();
    return l;
  };
  const std::vector<float> ofA = render(a);
  const std::vector<float> ofB = render(b);
  double apart = 0;
  for (size_t i = 0; i < ofA.size(); ++i) {
    apart = std::max(apart, std::fabs(double(ofA[i]) - ofB[i]));
  }
  const bool sameState = stateOf(b) == state;
  report("graphState",
         set && !first.empty() && apart == 0 && peakOf(ofB, ofB, 0, ofB.size()) > 0.05 &&
             sameState && state.size() > (1u << 20),
         "\"bytes\":" + std::to_string(state.size()) + ",\"sameState\":" +
             (sameState ? "true" : "false") + ",\"furthest\":" +
             std::to_string(apart * 1e6) + "e-6");

  // A graph this version cannot load, like one with a missing file: the rest of
  // the state counts, and the project saved again is the same.
  std::vector<char> strange = state;
  const std::string type = "aud.graph.filter";
  const std::string unknown = "aud.graph.nofilt";
  for (auto found = std::search(strange.begin(), strange.end(), type.begin(), type.end());
       found != strange.end();
       found = std::search(found, strange.end(), type.begin(), type.end())) {
    std::copy(unknown.begin(), unknown.end(), found);
  }
  Instance kept(factory, cid, host);
  MemoryStream strangeStream(strange.data(), static_cast<TSize>(strange.size()));
  const bool taken = kept.component()->setState(&strangeStream) == kResultOk;
  const double master =
      kept.controller()->getParamNormalized(volume);
  report("projectKept",
         taken && strange != state && stateOf(kept) == strange &&
             master == a.controller()->getParamNormalized(volume),
         "\"volume\":" + std::to_string(master));

  // A preset the DAW chose while no block ran is in the graph it saves.
  ParameterInfo preset{};
  presetParam(a.controller(), &preset);
  Instance chosen(factory, cid, host);
  MemoryStream before(const_cast<char*>(state.data()), static_cast<TSize>(state.size()));
  chosen.component()->setState(&before);
  chosen.controller()->setParamNormalized(preset.id, 1);
  const std::vector<char> quiet = stateOf(chosen);
  Instance reopened(factory, cid, host);
  MemoryStream after(const_cast<char*>(quiet.data()), static_cast<TSize>(quiet.size()));
  reopened.component()->setState(&after);
  const double level = reopened.controller()->getParamNormalized(volume);
  const std::vector<float> ofQuiet = render(reopened);
  const double ratio = peakOf(ofQuiet, ofQuiet, 0, ofQuiet.size()) /
                       peakOf(ofA, ofA, 0, ofA.size());
  report("chosenPreset",
         reopened.controller()->getParamNormalized(preset.id) == 1 &&
             std::fabs(ratio - 0.5) < 1e-3,
         "\"volume\":" + std::to_string(level) + ",\"ratio\":" + std::to_string(ratio));

  // A state restored before the preset of the save reached the controller.
  chosen.controller()->setParamNormalized(preset.id, 0);
  [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
  MemoryStream again(const_cast<char*>(state.data()), static_cast<TSize>(state.size()));
  chosen.component()->setState(&again);
  chosen.controller()->setParamNormalized(preset.id, 1);
  stateOf(chosen);
  MemoryStream last(const_cast<char*>(state.data()), static_cast<TSize>(state.size()));
  chosen.component()->setState(&last);
  [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
  report("restoredLast",
         chosen.controller()->getParamNormalized(preset.id) == 0 &&
             chosen.controller()->getParamNormalized(volume) == master &&
             stateOf(chosen) == state,
         "\"volume\":" + std::to_string(chosen.controller()->getParamNormalized(volume)));

  // An output that is off has no buffers; the graph goes on.
  Instance off(factory, cid, host);
  off.hasOutput = false;
  off.start(kOffline, 480);
  for (int32 i = 0; i < 10; ++i) off.process();
  FUnknownPtr<IProcessContextRequirements> asks(off.component());
  report("outputOff",
         asks && (asks->getProcessContextRequirements() &
                  IProcessContextRequirements::kNeedTempo) != 0,
         "");

  // The input: off it is silence, on what the DAW sends comes out.
  Instance c(factory, cid, host);
  BusInfo bus{};
  const bool isAux =
      c.component()->getBusCount(kAudio, kInput) == 1 &&
      c.component()->getBusInfo(kAudio, kInput, 0, bus) == kResultOk &&
      bus.busType == kAux && (bus.flags & BusInfo::kDefaultActive) == 0;
  std::vector<float> silent;
  std::vector<float> loud;
  std::vector<float> rest;
  c.start(kOffline, 480);
  for (int32 i = 0; i < 10; ++i) c.process(&silent, &rest);
  c.stop();
  c.component()->activateBus(kAudio, kInput, 0, true);
  c.feedsInput = true;
  c.start(kOffline, 480);
  for (int32 i = 0; i < 10; ++i) c.process();
  const int64 begin = c.position();
  for (int32 i = 0; i < 10; ++i) c.process(&loud, &rest);
  double furthest = 0;
  for (size_t i = 0; i < loud.size(); ++i) {
    furthest = std::max(
        furthest, std::fabs(double(loud[i]) -
                            Instance::inputAt(begin + static_cast<int64>(i))));
  }
  report("input", isAux && peakOf(silent, silent, 0, silent.size()) == 0 && furthest < 1e-6,
         "\"furthest\":" + std::to_string(furthest));
}

// A window for the view of the checks that both platforms share.
class ViewWindow {
 public:
  ViewWindow() {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
  }

  bool attach(IPlugView* view) {
    ViewRect size{};
    view->getSize(&size);
    window_ = [[NSWindow alloc]
        initWithContentRect:NSMakeRect(0, 0, size.getWidth(), size.getHeight())
                  styleMask:NSWindowStyleMaskTitled
                    backing:NSBackingStoreBuffered
                      defer:NO];
    window_.releasedWhenClosed = NO;
    shown_ = view;
    return view->attached((__bridge void*)window_.contentView, kPlatformTypeNSView) ==
           kResultTrue;
  }

  void detach() {
    if (shown_ != nullptr) shown_->removed();
    shown_ = nullptr;
    [window_ close];
    window_ = nil;
  }

  static void pump(double seconds) {
    [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]];
  }

 private:
  NSWindow* window_ = nil;
  IPlugView* shown_ = nullptr;
};

// What the checks of aud_vst3_port_checks.hpp and aud_vst3_input_checks.hpp need of
// this platform; `window` outlives it.
aud_vst3_test::CheckPlatform checkPlatform(ViewWindow& window) {
  aud_vst3_test::CheckPlatform platform;
  platform.pump = [](int ms) { ViewWindow::pump(ms / 1000.0); };
  platform.attach = [&](IPlugView* view) { return window.attach(view); };
  platform.detach = [&](IPlugView*) { window.detach(); };
  // kWarmSeconds of aud_vst3_editor.mm.
  platform.warmMs = 10'000;
  return platform;
}

// Runs `run`, one of the runs of aud_vst3_stay_checks.hpp. `log` is the file
// AUD_VST3_LOG names.
void runStays(VST3::Hosting::PluginFactory& factory, const VST3::UID& cid,
              FUnknown* host, const std::string& log, void (*run)(const StayHost&)) {
  ViewWindow window;
  StayHost checks;
  checks.factory = &factory;
  checks.cid = cid;
  checks.host = host;
  checks.log = log;
  checks.attach = [&](IPlugView* view) { return window.attach(view); };
  checks.detach = [&] { window.detach(); };
  checks.pump = ViewWindow::pump;
  checks.becomeRealtime = becomeRealtime;
  checks.isRunning = [](int64_t pid) {
    return pid > 0 && kill(static_cast<pid_t>(pid), 0) == 0;
  };
  checks.report = report;
  run(checks);
}

// The frame the plugin's view shows: the IOSurface its layer holds, nil
// before the first frame.
IOSurfaceRef shownSurface(NSWindow* window) {
  NSView* view = window.contentView.subviews.firstObject;
  CALayer* surface = view.layer.sublayers.firstObject;
  id contents = surface.contents;
  if (contents == nil ||
      CFGetTypeID((__bridge CFTypeRef)contents) != IOSurfaceGetTypeID()) {
    return nullptr;
  }
  return (__bridge IOSurfaceRef)contents;
}

// Whether the frame shows more than one color: the editor drew its widgets.
bool drawn(IOSurfaceRef surface) {
  IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
  const auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surface));
  const size_t rowBytes = IOSurfaceGetBytesPerRow(surface);
  const size_t width = IOSurfaceGetWidth(surface);
  const size_t height = IOSurfaceGetHeight(surface);
  uint32_t first = 0;
  std::memcpy(&first, base, 4);
  bool varied = false;
  for (size_t y = 0; y < height && !varied; y += 4) {
    const auto* row = reinterpret_cast<const uint32_t*>(base + y * rowBytes);
    for (size_t x = 0; x < width; x += 4) {
      if (row[x] != first) {
        varied = true;
        break;
      }
    }
  }
  IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
  return varied;
}

// The four characters of a pixel format, e.g. BGRA.
std::string fourCc(OSType format) {
  std::string out;
  for (int shift = 24; shift >= 0; shift -= 8) out += static_cast<char>((format >> shift) & 0xff);
  return out;
}

// Writes the frame `surface` as PNG to `path`: 8-bit BGRA, or the 10-bit
// extended range BGRA of Impeller (w40a: 16 bits per component, the value
// in the upper 10, 384 for 0.0 and 894 for 1.0).
bool writePng(IOSurfaceRef surface, const std::string& path) {
  const OSType format = IOSurfaceGetPixelFormat(surface);
  if (format != 'BGRA' && format != 'w40a') return false;
  const size_t width = IOSurfaceGetWidth(surface);
  const size_t height = IOSurfaceGetHeight(surface);
  std::vector<uint8_t> rgba(width * height * 4);
  IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
  const auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surface));
  const size_t rowBytes = IOSurfaceGetBytesPerRow(surface);
  for (size_t y = 0; y < height; ++y) {
    for (size_t x = 0; x < width; ++x) {
      uint8_t* out = &rgba[(y * width + x) * 4];
      if (format == 'BGRA') {
        const uint8_t* in = base + y * rowBytes + x * 4;
        out[0] = in[2];
        out[1] = in[1];
        out[2] = in[0];
        out[3] = in[3];
        continue;
      }
      const auto* in = reinterpret_cast<const uint16_t*>(base + y * rowBytes + x * 8);
      auto unit = [](uint16_t v) {
        const double value = ((v >> 6) - 384.0) / 510.0;
        return static_cast<uint8_t>(std::lround(std::clamp(value, 0.0, 1.0) * 255));
      };
      out[0] = unit(in[2]);
      out[1] = unit(in[1]);
      out[2] = unit(in[0]);
      out[3] = unit(in[3]);
    }
  }
  IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
  CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef context = CGBitmapContextCreate(
      rgba.data(), width, height, 8, width * 4, space,
      kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
  CGImageRef image = context != nullptr ? CGBitmapContextCreateImage(context) : nullptr;
  bool ok = false;
  if (image != nullptr) {
    NSURL* url = [NSURL fileURLWithPath:@(path.c_str())];
    CGImageDestinationRef file = CGImageDestinationCreateWithURL(
        (__bridge CFURLRef)url, CFSTR("public.png"), 1, nullptr);
    if (file != nullptr) {
      CGImageDestinationAddImage(file, image, nullptr);
      ok = CGImageDestinationFinalize(file);
      CFRelease(file);
    }
    CGImageRelease(image);
  }
  if (context != nullptr) CGContextRelease(context);
  CGColorSpaceRelease(space);
  return ok;
}

// A mouse event of `type` at `point` of `window`'s content.
NSEvent* mouseEvent(NSEventType type, NSWindow* window, NSPoint point) {
  return [NSEvent mouseEventWithType:type
                            location:point
                       modifierFlags:0
                           timestamp:NSProcessInfo.processInfo.systemUptime
                        windowNumber:window.windowNumber
                             context:nil
                         eventNumber:0
                          clickCount:1
                            pressure:type == NSEventTypeLeftMouseUp ? 0 : 1];
}

// The editor process the plugin started, 0 when there is none.
pid_t editorPid() {
  pid_t children[64];
  // The number of children, not of bytes.
  const int count = proc_listchildpids(getpid(), children, sizeof(children));
  for (int i = 0; i < count; ++i) {
    char path[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath(children[i], path, sizeof(path)) > 0 &&
        std::strstr(path, "/Contents/Helpers/") != nullptr) {
      return children[i];
    }
  }
  return 0;
}

// Shows the plugin's editor as a DAW does and checks that its frames
// arrive and that a click at (clickX, clickY) plays notes to the DAW.
void checkEditor(Instance& instance, double seconds, const std::string& snapshot,
                 bool click, double clickX, double clickY, int clicks, double clickPause,
                 bool cover, bool holdSurfaces, double holdSeconds, int resizeSteps,
                 bool killEditor, bool reframe, bool occlude) {
  IPtr<IPlugView> view = owned(instance.controller()->createView(ViewType::kEditor));
  if (!view || view->isPlatformTypeSupported(kPlatformTypeNSView) != kResultTrue) {
    report("editor", false, "\"error\":\"no NSView editor\"");
    return;
  }
  ViewRect size{};
  view->getSize(&size);
  [NSApplication sharedApplication];
  // No Dock icon and no focus: the window shows without taking the screen.
  [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
  [NSApp finishLaunching];
  const NSRect screen = NSScreen.mainScreen.visibleFrame;
  const NSRect frame = NSMakeRect(NSMaxX(screen) - size.getWidth() - 16,
                                  NSMinY(screen) + 16, size.getWidth(),
                                  size.getHeight());
  NSWindow* window = [[NSWindow alloc] initWithContentRect:frame
                                                 styleMask:NSWindowStyleMaskTitled
                                                   backing:NSBackingStoreBuffered
                                                     defer:NO];
  window.releasedWhenClosed = NO;
  window.title = @"aud_vst3_host";
  [window orderFrontRegardless];
  instance.start(kRealtime, kBlock);
  view->attached((__bridge void*)window.contentView, kPlatformTypeNSView);

  // Pumps the window's events and renders blocks in realtime for `wait`
  // seconds or until `done` holds.
  const double blockSeconds = kBlock / kSampleRate;
  double rendered = nowSeconds();
  std::vector<std::string> notes;
  std::vector<std::string> offs;
  // The surfaces the host keeps in use (--hold-surfaces), with the time it
  // took them.
  std::vector<std::pair<IOSurfaceRef, double>> held;
  size_t heldCount = 0;
  auto let = [](IOSurfaceRef surface) {
    IOSurfaceDecrementUseCount(surface);
    CFRelease(surface);
  };
  auto hold = [&] {
    if (!holdSurfaces) return;
    const double now = nowSeconds();
    if (holdSeconds > 0) {
      for (auto it = held.begin(); it != held.end();) {
        if (now - it->second >= holdSeconds) {
          let(it->first);
          it = held.erase(it);
        } else {
          ++it;
        }
      }
    }
    IOSurfaceRef shown = shownSurface(window);
    if (shown == nullptr) return;
    for (const auto& entry : held) {
      if (entry.first == shown) return;
    }
    CFRetain(shown);
    IOSurfaceIncrementUseCount(shown);
    held.emplace_back(shown, now);
    heldCount += 1;
  };
  auto pump = [&](double wait, const std::function<bool()>& done) {
    const double end = nowSeconds() + wait;
    while (nowSeconds() < end && !done()) {
      hold();
      NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                          untilDate:[NSDate dateWithTimeIntervalSinceNow:0.005]
                                             inMode:NSDefaultRunLoopMode
                                            dequeue:YES];
      if (event != nil) [NSApp sendEvent:event];
      while (rendered + blockSeconds <= nowSeconds()) {
        instance.process();
        for (const auto& note : instance.takeNoteOns(&offs)) notes.push_back(note);
        rendered += blockSeconds;
      }
    }
  };

  const double start = nowSeconds();
  pump(seconds, [&] {
    IOSurfaceRef surface = shownSurface(window);
    return surface != nullptr && drawn(surface);
  });
  IOSurfaceRef surface = shownSurface(window);
  const bool framed = surface != nullptr && drawn(surface);
  report("editor", framed,
         "\"ms\":" + std::to_string((nowSeconds() - start) * 1000) +
             ",\"width\":" + std::to_string(size.getWidth()) +
             ",\"height\":" + std::to_string(size.getHeight()));

  if (instance.loopsBack && !click) {
    // An editor that plays by itself, e.g. a run of recordings
    pump(seconds, [] { return false; });
    report("loopback", instance.loopedNotes > 0,
           "\"notes\":" + std::to_string(instance.loopedNotes));
  }

  if (framed && click) {
    // As a DAW's plugin window does once the DAW is active again: the
    // host's window lies over the editor's own window.
    if (cover) [window orderFrontRegardless];
    // The view is flipped and fills the content: y counts from the top.
    NSView* pluginView = window.contentView.subviews.firstObject;
    const NSPoint point = NSMakePoint(clickX, size.getHeight() - clickY);
    // The frame shown now: its surface and the seed of its content.
    auto shown = [&] {
      IOSurfaceRef now = shownSurface(window);
      return now == nullptr ? std::pair<uint32_t, uint32_t>{0, 0}
                            : std::pair<uint32_t, uint32_t>{IOSurfaceGetID(now),
                                                            IOSurfaceGetSeed(now)};
    };
    int played = 0;
    int redrawn = 0;
    int firstStill = -1;
    std::string chord;
    for (int i = 0; i < clicks; ++i) {
      notes.clear();
      const auto before = shown();
      [pluginView mouseDown:mouseEvent(NSEventTypeLeftMouseDown, window, point)];
      // A pressed button lights up: the editor draws a new frame.
      pump(0.4, [&] { return shown() != before; });
      const bool redraw = shown() != before;
      pump(0.1, [] { return false; });
      [pluginView mouseUp:mouseEvent(NSEventTypeLeftMouseUp, window, point)];
      pump(2, [&] { return !notes.empty(); });
      // The rest of the chord follows within a few blocks.
      pump(0.3, [] { return false; });
      if (!notes.empty()) played += 1;
      if (redraw) redrawn += 1;
      else if (firstStill < 0) firstStill = i;
      if (i == 0) {
        for (const auto& note : notes) chord += (chord.empty() ? "\"" : ",\"") + note + "\"";
      }
      pump(clickPause, [] { return false; });
    }
    report("editorMidi", played == clicks,
           "\"clicks\":" + std::to_string(clicks) + ",\"played\":" +
               std::to_string(played) + ",\"notes\":[" + chord + "]");
    report("editorRedraw", redrawn == clicks,
           "\"clicks\":" + std::to_string(clicks) + ",\"redrawn\":" +
               std::to_string(redrawn) + ",\"firstStill\":" + std::to_string(firstStill));
  }
  // A live resize as a DAW does it: the window changes size step by step,
  // and the view hears of every step. The editor lives on and draws.
  if (framed && resizeSteps > 0) {
    const pid_t before = editorPid();
    NSView* pluginView = window.contentView.subviews.firstObject;
    for (int i = 0; i < resizeSteps; ++i) {
      const int32 grow = (i % 20 < 10 ? i % 20 : 20 - i % 20) * 12;
      ViewRect rect(0, 0, size.getWidth() + grow, size.getHeight() + grow / 2);
      [window setContentSize:NSMakeSize(rect.getWidth(), rect.getHeight())];
      view->onSize(&rect);
      pump(0.008, [] { return false; });
    }
    ViewRect back = size;
    [window setContentSize:NSMakeSize(back.getWidth(), back.getHeight())];
    view->onSize(&back);
    pump(1, [] { return false; });
    const pid_t after = editorPid();
    IOSurfaceRef shownNow = shownSurface(window);
    const uint32_t seed = shownNow != nullptr ? IOSurfaceGetSeed(shownNow) : 0;
    const uint32_t id = shownNow != nullptr ? IOSurfaceGetID(shownNow) : 0;
    const NSPoint point = NSMakePoint(clickX, size.getHeight() - clickY);
    [pluginView mouseDown:mouseEvent(NSEventTypeLeftMouseDown, window, point)];
    pump(0.6, [&] {
      IOSurfaceRef now = shownSurface(window);
      return now != nullptr && (IOSurfaceGetID(now) != id || IOSurfaceGetSeed(now) != seed);
    });
    IOSurfaceRef now = shownSurface(window);
    const bool redraw =
        now != nullptr && (IOSurfaceGetID(now) != id || IOSurfaceGetSeed(now) != seed);
    [pluginView mouseUp:mouseEvent(NSEventTypeLeftMouseUp, window, point)];
    pump(0.3, [] { return false; });
    report("editorResize", before > 0 && before == after && redraw,
           "\"steps\":" + std::to_string(resizeSteps) + ",\"sameEditor\":" +
               (before > 0 && before == after ? "true" : "false") + ",\"redraw\":" +
               (redraw ? "true" : "false"));
  }

  // The view changes its size without onSize, as Cubase's full screen mode
  // does: the editor follows within a few checks of the plugin.
  if (framed && reframe) {
    NSView* pluginView = window.contentView.subviews.firstObject;
    const double scale = window.backingScaleFactor;
    const NSSize grown = NSMakeSize(size.getWidth() + 160, size.getHeight() + 80);
    [window setContentSize:grown];
    [pluginView setFrame:NSMakeRect(0, 0, grown.width, grown.height)];
    const size_t want = static_cast<size_t>(grown.width * scale);
    pump(2, [&] {
      IOSurfaceRef now = shownSurface(window);
      return now != nullptr && IOSurfaceGetWidth(now) == want;
    });
    IOSurfaceRef now = shownSurface(window);
    const size_t got = now != nullptr ? IOSurfaceGetWidth(now) : 0;
    report("editorReframe", got == want,
           "\"want\":" + std::to_string(want) + ",\"got\":" + std::to_string(got));
    [window setContentSize:NSMakeSize(size.getWidth(), size.getHeight())];
    [pluginView setFrame:NSMakeRect(0, 0, size.getWidth(), size.getHeight())];
    pump(1, [] { return false; });
  }

  // A window covers the plugin's window: the editor still draws.
  if (framed && occlude) {
    NSWindow* cover = [[NSWindow alloc] initWithContentRect:NSInsetRect(window.frame, -8, -8)
                                                  styleMask:NSWindowStyleMaskBorderless
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO];
    cover.releasedWhenClosed = NO;
    cover.backgroundColor = NSColor.grayColor;
    cover.opaque = YES;
    [cover orderFrontRegardless];
    pump(1, [] { return false; });
    NSView* pluginView = window.contentView.subviews.firstObject;
    const NSPoint point = NSMakePoint(clickX, size.getHeight() - clickY);
    IOSurfaceRef before = shownSurface(window);
    const uint32_t id = before != nullptr ? IOSurfaceGetID(before) : 0;
    const uint32_t seed = before != nullptr ? IOSurfaceGetSeed(before) : 0;
    notes.clear();
    [pluginView mouseDown:mouseEvent(NSEventTypeLeftMouseDown, window, point)];
    pump(0.6, [&] {
      IOSurfaceRef now = shownSurface(window);
      return now != nullptr && (IOSurfaceGetID(now) != id || IOSurfaceGetSeed(now) != seed);
    });
    IOSurfaceRef now = shownSurface(window);
    const bool redraw =
        now != nullptr && (IOSurfaceGetID(now) != id || IOSurfaceGetSeed(now) != seed);
    [pluginView mouseUp:mouseEvent(NSEventTypeLeftMouseUp, window, point)];
    pump(0.3, [] { return false; });
    const size_t played = notes.size();
    [cover close];
    pump(0.3, [] { return false; });
    report("editorOccluded", redraw,
           std::string("\"redraw\":") + (redraw ? "true" : "false") + ",\"notes\":" +
               std::to_string(played));
  }

  // The editor ends while a note is held: the plugin ends the note itself,
  // in the graph and towards the DAW.
  if (framed && killEditor) {
    NSView* pluginView = window.contentView.subviews.firstObject;
    const NSPoint point = NSMakePoint(clickX, size.getHeight() - clickY);
    notes.clear();
    offs.clear();
    [pluginView mouseDown:mouseEvent(NSEventTypeLeftMouseDown, window, point)];
    pump(2, [&] { return !notes.empty(); });
    pump(0.3, [] { return false; });
    const std::vector<std::string> held = notes;
    const pid_t pid = editorPid();
    if (pid > 0) kill(pid, SIGKILL);
    pump(1.5, [&] { return offs.size() >= held.size() && !held.empty(); });
    bool all = !held.empty();
    for (const auto& note : held) {
      if (std::find(offs.begin(), offs.end(), note) == offs.end()) all = false;
    }
    [pluginView mouseUp:mouseEvent(NSEventTypeLeftMouseUp, window, point)];
    report("editorNotesReleased", all,
           "\"held\":" + std::to_string(held.size()) + ",\"ended\":" +
               std::to_string(offs.size()));
  }

  // Lets the last frame arrive before it is written.
  pump(0.5, [] { return false; });
  surface = shownSurface(window);
  if (!snapshot.empty() && surface != nullptr) {
    report("snapshot", writePng(surface, snapshot),
           "\"path\":\"" + snapshot + "\",\"format\":\"" +
               fourCc(IOSurfaceGetPixelFormat(surface)) + "\"");
  }
  if (holdSurfaces) {
    report("heldSurfaces", true, "\"count\":" + std::to_string(heldCount));
  }
  for (const auto& entry : held) let(entry.first);
  view->removed();
  view = nullptr;
  instance.stop();
  [window close];
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: aud_vst3_host <bundle.vst3> [--wav <dir>] "
                         "[--presets n] [--realtime-seconds s] [--editor s "
                         "[--snapshot <png>] [--click x,y] [--clicks n] "
                         "[--click-pause s] [--cover] [--hold-surfaces "
                         "[--hold-seconds s]] [--resize-steps n] [--kill-editor] "
                         "[--reframe] [--occlude]]\n");
    return 2;
  }
  const std::string bundle = argv[1];
  std::string wavDir;
  int32 maxPresets = 1 << 30;
  double realtimeSeconds = 5;
  double editorSeconds = 0;
  std::string snapshot;
  bool click = false;
  double clickX = 0, clickY = 0;
  int clicks = 1;
  double clickPause = 0;
  bool cover = false;
  bool holdSurfaces = false;
  double holdSeconds = 0;
  int resizeSteps = 0;
  bool killEditor = false;
  bool reframe = false;
  bool occlude = false, loopback = false;
  std::string fixtures;
  std::string newFixtures;
  std::string graphLog;
  std::string staysLog;
  void (*staysRun)(const StayHost&) = nullptr;
  for (int i = 2; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--wav" && i + 1 < argc) wavDir = argv[++i];
    else if (arg == "--presets" && i + 1 < argc) maxPresets = std::atoi(argv[++i]);
    else if (arg == "--realtime-seconds" && i + 1 < argc) realtimeSeconds = std::atof(argv[++i]);
    else if (arg == "--editor" && i + 1 < argc) editorSeconds = std::atof(argv[++i]);
    else if (arg == "--snapshot" && i + 1 < argc) snapshot = argv[++i];
    else if (arg == "--clicks" && i + 1 < argc) clicks = std::max(1, std::atoi(argv[++i]));
    else if (arg == "--click-pause" && i + 1 < argc) clickPause = std::atof(argv[++i]);
    else if (arg == "--cover") cover = true;
    else if (arg == "--hold-surfaces") holdSurfaces = true;
    else if (arg == "--hold-seconds" && i + 1 < argc) holdSeconds = std::atof(argv[++i]);
    else if (arg == "--resize-steps" && i + 1 < argc) resizeSteps = std::atoi(argv[++i]);
    else if (arg == "--kill-editor") killEditor = true;
    else if (arg == "--reframe") reframe = true;
    else if (arg == "--occlude") occlude = true;
    else if (arg == "--loopback") loopback = true;
    else if (arg == "--fixtures" && i + 1 < argc) fixtures = argv[++i];
    else if (arg == "--graph" && i + 1 < argc) graphLog = argv[++i];
    else if (arg == "--ports" && i + 1 < argc) {
      ViewWindow window;
      return aud_vst3_test::runPortChecks(bundle, argv[++i], checkPlatform(window));
    }
    else if (arg == "--inputs" || arg == "--older-editor" || arg == "--project" ||
             arg == "--write-project") {
      ViewWindow window;
      const int failed =
          aud_vst3_test::runInputs({argv + 1, argv + argc}, checkPlatform(window));
      return failed < 0 ? 100 : failed;
    }
    else if ((arg == "--stays" || arg == "--stays-hang") && i + 1 < argc) {
      staysRun = arg == "--stays" ? checkStays : hangWithEditor;
      staysLog = argv[++i];
    }
    else if (arg == "--write-fixtures" && i + 1 < argc) newFixtures = argv[++i];
    else if (arg == "--click" && i + 1 < argc) {
      click = std::sscanf(argv[++i], "%lf,%lf", &clickX, &clickY) == 2;
    }
  }

  std::string error;
  auto module = VST3::Hosting::Module::create(bundle, error);
  if (!module) {
    report("load", false, "\"error\":\"" + error + "\"");
    return 1;
  }
  auto factory = module->getFactory();
  VST3::UID cid;
  bool found = false;
  std::string className;
  for (const auto& info : factory.classInfos()) {
    if (info.category() == kVstAudioEffectClass) {
      cid = info.ID();
      className = info.name();
      found = true;
      break;
    }
  }
  if (!found) {
    report("load", false, "\"error\":\"no audio effect class\"");
    return 1;
  }
  IPtr<HostApplication> hostApplication = owned(new HostApplication());
  FUnknown* host = static_cast<IHostApplication*>(hostApplication.get());
  if (staysRun != nullptr) {
    runStays(factory, cid, host, staysLog, staysRun);
    return failures == 0 ? 0 : 1;
  }
  const double loadStart = nowSeconds();
  Instance a(factory, cid, host);
  report("load", a.valid(),
         "\"class\":\"" + className + "\",\"ms\":" +
             std::to_string((nowSeconds() - loadStart) * 1000));
  if (!a.valid()) return 1;
  if (!newFixtures.empty()) {
    report("writeFixtures", writeFixture(factory, cid, host, newFixtures), "");
    return failures == 0 ? 0 : 1;
  }
  if (!fixtures.empty()) checkOldState(factory, cid, host, fixtures);
  if (!graphLog.empty()) {
    checkGraph(factory, cid, host, graphLog);
    return failures == 0 ? 0 : 1;
  }

  // The program list and the parameter "Preset".
  ParameterInfo preset{};
  const bool hasPreset = presetParam(a.controller(), &preset);
  int32 presets = hasPreset ? preset.stepCount + 1 : 0;
  int32 programs = -1;
  if (a.units() != nullptr && a.units()->getProgramListCount() > 0) {
    ProgramListInfo list{};
    if (a.units()->getProgramListInfo(0, list) == kResultOk) programs = list.programCount;
  }
  report("presets", hasPreset && programs == presets,
         "\"presets\":" + std::to_string(presets) + ",\"programs\":" +
             std::to_string(programs));

  // IMidiMapping: CC 74, channel pressure and pitch bend of channel 1.
  if (a.midi() != nullptr) {
    ParamID cc = 0, pressure = 0, bend = 0, none = 0;
    const bool mapped =
        a.midi()->getMidiControllerAssignment(0, 0, 74, cc) == kResultTrue &&
        a.midi()->getMidiControllerAssignment(0, 0, kAfterTouch, pressure) == kResultTrue &&
        a.midi()->getMidiControllerAssignment(0, 0, kPitchBend, bend) == kResultTrue &&
        a.midi()->getMidiControllerAssignment(0, 16, 74, none) != kResultTrue &&
        a.midi()->getMidiControllerAssignment(1, 0, 74, none) != kResultTrue;
    report("midiMapping", mapped, "");
  } else {
    report("midiMapping", false, "\"error\":\"no IMidiMapping\"");
  }

  if (editorSeconds > 0) {
    a.loopsBack = loopback;
    checkEditor(a, editorSeconds, snapshot, click, clickX, clickY, clicks, clickPause,
                cover, holdSurfaces, holdSeconds, resizeSteps, killEditor, reframe, occlude);
    a.loopsBack = false;
  }

  // Every preset sounds, offline.
  if (!a.start(kOffline, kBlock)) {
    report("setup", false, "");
    return 1;
  }
  const int32 blocks = static_cast<int32>(kSampleRate / kBlock);
  for (int32 p = 0; p < std::min(presets, maxPresets); ++p) {
    std::vector<float> left, right;
    const double start = nowSeconds();
    a.setParam(preset.id, presets > 1 ? static_cast<double>(p) / (presets - 1) : 0);
    String128 name{};
    if (a.controller() != nullptr) {
      a.controller()->getParamStringByValue(
          preset.id, presets > 1 ? static_cast<double>(p) / (presets - 1) : 0, name);
    }
    // A quarter second of silence while the preset loads, the notes for two
    // seconds, then a second of their release.
    for (int32 b = 0; b < blocks / 4; ++b) a.process(&left, &right);
    const size_t noteStart = left.size();
    const int16 pitches[4] = {48, 60, 72, 76};
    for (int16 channel = 0; channel < 4; ++channel) {
      a.note(true, channel, pitches[channel], 0);
    }
    for (int32 b = 0; b < blocks * 2; ++b) a.process(&left, &right);
    const size_t noteEnd = left.size();
    for (int16 channel = 0; channel < 4; ++channel) {
      a.note(false, channel, pitches[channel], 0);
    }
    for (int32 b = 0; b < blocks; ++b) a.process(&left, &right);
    const double peak = peakOf(left, right, noteStart, noteEnd);
    const double tail = peakOf(left, right, left.size() - kBlock, left.size());
    const bool ok = finite(left) && finite(right) && peak > kAudiblePeak;
    report("preset", ok,
           "\"index\":" + std::to_string(p) + ",\"name\":\"" + text(name) +
               "\",\"peak\":" + std::to_string(peak) + ",\"tailPeak\":" +
               std::to_string(tail) + ",\"ms\":" +
               std::to_string((nowSeconds() - start) * 1000));
    if (!wavDir.empty()) {
      writeWav(wavDir + "/" + std::to_string(p) + ".wav", left, right);
    }
  }
  a.stop();

  // The state reads back the same from a second instance.
  if (presets > 1) a.setParam(preset.id, 1.0);
  a.start(kOffline, kBlock);
  a.process();
  a.stop();
  MemoryStream saved;
  const bool got = a.component()->getState(&saved) == kResultOk;
  Instance b(factory, cid, host);
  saved.seek(0, IBStream::kIBSeekSet, nullptr);
  const bool set = b.valid() && b.component()->setState(&saved) == kResultOk;
  MemoryStream again;
  const bool gotAgain = set && b.component()->getState(&again) == kResultOk;
  const bool same =
      gotAgain && saved.getSize() == again.getSize() &&
      std::memcmp(saved.getData(), again.getData(),
                  static_cast<size_t>(saved.getSize())) == 0;
  report("state", got && set && same,
         "\"bytes\":" + std::to_string(saved.getSize()));

  // Realtime at 128 frames: the longest block within the block's time.
  if (realtimeSeconds > 0 && b.valid() && b.start(kRealtime, kRealtimeBlock)) {
    const double budget = kRealtimeBlock / kSampleRate;
    double longest = 0;
    double sum = 0;
    const int32 count = static_cast<int32>(realtimeSeconds * kSampleRate / kRealtimeBlock);
    for (int32 i = 0; i < count; ++i) {
      if (i % 375 == 0) {
        for (int16 channel = 0; channel < 4; ++channel) b.note(true, channel, 60 + channel, 0);
      }
      if (i % 375 == 300) {
        for (int16 channel = 0; channel < 4; ++channel) b.note(false, channel, 60 + channel, 0);
      }
      const double elapsed = b.process();
      longest = std::max(longest, elapsed);
      sum += elapsed;
    }
    report("realtime", longest < budget,
           "\"blocks\":" + std::to_string(count) + ",\"meanMs\":" +
               std::to_string(sum / count * 1000) + ",\"maxMs\":" +
               std::to_string(longest * 1000) + ",\"budgetMs\":" +
               std::to_string(budget * 1000));
    b.stop();
  }
  return failures == 0 ? 0 : 1;
}

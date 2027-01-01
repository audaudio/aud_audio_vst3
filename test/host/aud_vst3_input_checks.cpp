// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

#include "aud_vst3_input_checks.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <thread>
#include <vector>

#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/processdata.h"

#include "aud_vst3_test_instance.hpp"

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace aud_vst3_test {

namespace {

constexpr double kSampleRate = 48000;
constexpr double kPi = 3.14159265358979323846;
constexpr int32 kInputs = 16;
// The blocks of the checks without an editor, and how many of them one measurement
// takes: a fifth of a second, so that the tones of toneOf() do not disturb each other.
constexpr int32 kFrames = 480;
constexpr int32 kMeasured = 20;
// The blocks before a measurement: what a switch or a document fades has ended.
constexpr int32 kSettling = 20;
constexpr float kLeft = 1.0f / 32;
constexpr float kRight = 1.0f / 64;
// The blocks of a sound card, and how long a note is on its way from an output back to
// the input of the same number.
constexpr int32 kPlayedFrames = 512;
constexpr int64_t kLoopFrames = 1200;

HostApplication host;
Handler handler;

// The frequency of the tone the checks send into the input `bus`, from 0.
double toneOf(int32 bus) { return 200.0 + 100.0 * bus; }

std::string number(double value) {
  char text[32];
  std::snprintf(text, sizeof(text), "%.6f", value);
  return text;
}

// #############################################################################
// The plugin of a bundle; its module ends the process with 100 when there is none.
struct Bundle {
  explicit Bundle(const std::string& path) {
    std::string error;
    module = VST3::Hosting::Module::create(path, error);
    if (!module) {
      std::printf("FAIL the bundle does not load: %s\n", error.c_str());
      std::exit(100);
    }
    infos = module->getFactory().classInfos();
    if (audioClass(infos) == nullptr) {
      std::printf("FAIL the bundle has no plugin\n");
      std::exit(100);
    }
  }

  std::unique_ptr<Instance> create() const {
    return std::make_unique<Instance>(*audioClass(infos), module->getFactory(), &host,
                                      &handler);
  }

  VST3::Hosting::Module::Ptr module;
  std::vector<VST3::Hosting::ClassInfo> infos;
};

// #############################################################################
// The levels of the tones in what came out, one per input.
struct Levels {
  std::vector<double> left = std::vector<double>(kInputs);
  std::vector<double> right = std::vector<double>(kInputs);
};

// Returns the level of the sine of `hertz` in `samples`.
double levelOf(const std::vector<float>& samples, double hertz) {
  double re = 0;
  double im = 0;
  for (size_t i = 0; i < samples.size(); ++i) {
    const double phase = 2 * kPi * hertz * static_cast<double>(i) / kSampleRate;
    re += samples[i] * std::cos(phase);
    im += samples[i] * std::sin(phase);
  }
  return 2 * std::hypot(re, im) / static_cast<double>(samples.size());
}

// What a DAW hands over with a block: the buses are those of this call, which a check
// may change, the buffers are not.
struct Call {
  ProcessData data;
  std::vector<AudioBusBuffers> inputs;
  std::vector<AudioBusBuffers> outputs;
};

// Renders blocks of an instance one behind the other, offline, and brings a tone of its
// own frequency to each of its inputs.
class Bench {
 public:
  explicit Bench(Instance& instance) : instance_(instance) {
    instance_.component->activateBus(kAudio, kOutput, 0, true);
    ProcessSetup setup{kOffline, kSample32, kFrames, kSampleRate};
    instance_.processor->setupProcessing(setup);
    instance_.component->setActive(true);
    instance_.processor->setProcessing(true);
    data_.prepare(*instance_.component, kFrames, kSample32);
    data_.numSamples = kFrames;
    data_.processMode = kOffline;
  }

  ~Bench() {
    instance_.processor->setProcessing(false);
    instance_.component->setActive(false);
  }

  // Changes what the DAW hands over, e.g. leaves out a bus.
  std::function<void(Call& call)> changes;

  // Whether every block was taken.
  bool isTaken() const { return isTaken_; }

  // Renders `blocks` and returns what came out at the left and at the right.
  std::vector<std::vector<float>> render(int32 blocks) {
    std::vector<std::vector<float>> out(2);
    for (int32 i = 0; i < blocks; ++i) {
      fill();
      Call call;
      call.inputs.assign(data_.inputs, data_.inputs + data_.numInputs);
      call.outputs.assign(data_.outputs, data_.outputs + data_.numOutputs);
      call.data = data_;
      call.data.inputs = call.inputs.data();
      call.data.outputs = call.outputs.data();
      if (changes) changes(call);
      isTaken_ = instance_.processor->process(call.data) == kResultOk && isTaken_;
      for (size_t c = 0; c < 2; ++c) {
        const float* channel = call.outputs[0].channelBuffers32[c];
        out[c].insert(out[c].end(), channel, channel + kFrames);
      }
      position_ += kFrames;
    }
    return out;
  }

  // Lets what fades end and returns the level of each tone.
  Levels measure() {
    render(kSettling);
    const auto out = render(kMeasured);
    Levels levels;
    for (int32 b = 0; b < kInputs; ++b) {
      levels.left[b] = levelOf(out[0], toneOf(b));
      levels.right[b] = levelOf(out[1], toneOf(b));
    }
    return levels;
  }

 private:
  void fill() {
    for (int32 b = 0; b < data_.numInputs; ++b) {
      for (int32 f = 0; f < kFrames; ++f) {
        const double phase =
            2 * kPi * toneOf(b) * static_cast<double>(position_ + f) / kSampleRate;
        const float sample = static_cast<float>(std::sin(phase));
        data_.inputs[b].channelBuffers32[0][f] = kLeft * sample;
        data_.inputs[b].channelBuffers32[1][f] = kRight * sample;
      }
    }
  }

  Instance& instance_;
  HostProcessData data_;
  int64_t position_ = 0;
  bool isTaken_ = true;
};

// Expects each tone at the level `gain` gives its input, from 0; 0 for silence.
void expectLevels(const std::string& what, const Levels& levels,
                  const std::function<double(int32 bus)>& gain) {
  std::string wrong;
  for (int32 b = 0; b < kInputs; ++b) {
    const double left = gain(b) * kLeft;
    const double right = gain(b) * kRight;
    if (std::fabs(levels.left[b] - left) < 1e-6 &&
        std::fabs(levels.right[b] - right) < 1e-6) {
      continue;
    }
    if (wrong.empty()) {
      wrong = "input " + std::to_string(b + 1) + ": " + number(levels.left[b]) + ", " +
              number(levels.right[b]) + " instead of " + number(left) + ", " +
              number(right);
    }
  }
  expect(what, wrong.empty(), wrong);
}

// The level test/host/inputs/document.json gives the input `bus`, from 0.
double gainOf(int32 bus) { return (bus + 1) / 16.0; }

void switchAll(Instance& instance, bool on) {
  const int32 count = instance.component->getBusCount(kAudio, kInput);
  for (int32 b = 0; b < count; ++b) {
    instance.component->activateBus(kAudio, kInput, b, on);
  }
}

// #############################################################################
// Whether the audio inputs of `instance` are `count` auxiliary stereo buses that are
// off, under their names.
bool hasInputs(const Instance& instance, int32 count) {
  const std::vector<std::string> names = instance.names(kAudio, kInput);
  if (static_cast<int32>(names.size()) != count) return false;
  for (int32 b = 0; b < count; ++b) {
    BusInfo info{};
    instance.component->getBusInfo(kAudio, kInput, b, info);
    const std::string digits = std::to_string(b + 1);
    const std::string name =
        count == 1 ? "Input" : "Input " + (digits.size() < 2 ? "0" + digits : digits);
    if (names[b] != name || info.busType != kAux || info.channelCount != 2 ||
        (info.flags & BusInfo::kDefaultActive) != 0) {
      return false;
    }
  }
  return true;
}

// inputs: the buses, and the arrangements a DAW may set.
void checkInputs(Instance& instance) {
  expect("inputs: Input 01 to Input 16, auxiliary, stereo and off",
         hasInputs(instance, kInputs), list(instance.names(kAudio, kInput)));
  SpeakerArrangement stereo = SpeakerArr::kStereo;
  const auto sets = [&](std::vector<SpeakerArrangement> inputs) {
    return instance.processor->setBusArrangements(
               inputs.data(), static_cast<int32>(inputs.size()), &stereo, 1) == kResultTrue;
  };
  using Arrangements = std::vector<SpeakerArrangement>;
  Arrangements withMono(kInputs, SpeakerArr::kStereo);
  withMono[4] = SpeakerArr::kMono;
  expect("inputs: all, some or none of them stereo, and nothing else",
         sets(Arrangements(kInputs, SpeakerArr::kStereo)) &&
             sets(Arrangements(3, SpeakerArr::kStereo)) && sets({}) && !sets(withMono) &&
             !sets(Arrangements(kInputs + 1, SpeakerArr::kStereo)));
  expect("inputs: a bus that is not there is not switched",
         instance.component->activateBus(kAudio, kInput, -1, true) != kResultTrue &&
             instance.component->activateBus(kAudio, kInput, kInputs, true) != kResultTrue);
}

// inputTones and inputSwitch.
void checkTones(Instance& instance) {
  const auto silence = [](int32) { return 0.0; };
  Bench bench(instance);
  expectLevels("inputSwitch: what the DAW brings is silence while they are off",
               bench.measure(), silence);
  switchAll(instance, true);
  expectLevels("inputTones: each input comes out of its bus and of no other",
               bench.measure(), gainOf);
  bench.changes = [](Call& call) {
    call.outputs[0].channelBuffers32 = call.inputs[0].channelBuffers32;
  };
  expectLevels("inputTones: also with the same buffers for an input and the output",
               bench.measure(), gainOf);
  bench.changes = nullptr;

  switchAll(instance, false);
  for (const int32 b : {1, 4}) instance.component->activateBus(kAudio, kInput, b, true);
  expectLevels("inputSwitch: inputs 2 and 5 are heard while only they are on",
               bench.measure(), [](int32 b) { return b == 1 || b == 4 ? gainOf(b) : 0; });
  switchAll(instance, true);
  bench.changes = [](Call& call) { call.data.numInputs = 3; };
  expectLevels("inputSwitch: a DAW may bring fewer buses", bench.measure(),
               [](int32 b) { return b < 3 ? gainOf(b) : 0; });
  bench.changes = [](Call& call) {
    call.data.numInputs = 0;
    call.data.inputs = nullptr;
  };
  expectLevels("inputSwitch: a DAW may bring none", bench.measure(), silence);
  float* none[2] = {nullptr, nullptr};
  bench.changes = [&none](Call& call) {
    call.inputs[6].channelBuffers32 = none;
    call.inputs[7].channelBuffers32 = nullptr;
    call.inputs[8].numChannels = 0;
  };
  expectLevels("inputSwitch: a bus without buffers is silence", bench.measure(),
               [](int32 b) { return b < 6 || b > 8 ? gainOf(b) : 0; });
  bench.changes = nullptr;
  expectLevels("inputSwitch: and is heard again with them", bench.measure(), gainOf);
  expect("inputSwitch: no block is refused", bench.isTaken());
}

// #############################################################################
// Blocks at the pace of a sound card on a thread of their own, with a synthesizer
// behind each output whose audio goes into the input of the same number: a note that
// leaves at the output k is a tone at the input k, kLoopFrames later, and one at
// "MIDI Out" is one at the input 1. A tone begins with its highest sample, so that its
// first frame can be told.
class LoopPlayer {
 public:
  explicit LoopPlayer(Instance& instance) : instance_(instance) {}

  ~LoopPlayer() { stop(); }

  void start() {
    IComponent& component = *instance_.component;
    component.activateBus(kAudio, kOutput, 0, true);
    for (BusDirection dir : {kInput, kOutput}) {
      for (int32 i = 0; i < component.getBusCount(kEvent, dir); ++i) {
        component.activateBus(kEvent, dir, i, true);
      }
    }
    ProcessSetup setup{kRealtime, kSample32, kPlayedFrames, kSampleRate};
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

 private:
  struct Tone {
    int32 input;
    int16 pitch;
    int64_t from;
    int64_t to;
  };

  void run() {
    HostProcessData data;
    data.prepare(*instance_.component, kPlayedFrames, kSample32);
    data.numSamples = kPlayedFrames;
    EventList out(4096);
    ProcessContext context{};
    context.sampleRate = kSampleRate;
    context.tempo = 120;
    context.state = ProcessContext::kTempoValid | ProcessContext::kPlaying;
    data.outputEvents = &out;
    data.processContext = &context;
    auto next = std::chrono::steady_clock::now();
    const auto period =
        std::chrono::microseconds(static_cast<int64_t>(1e6 * kPlayedFrames / kSampleRate));
    for (int64_t start = 0; !stopping_; start += kPlayedFrames) {
      out.clear();
      play(start, data);
      instance_.processor->process(data);
      for (int32 i = 0; i < out.getEventCount(); ++i) {
        Event e{};
        if (out.getEvent(i, e) == kResultOk) loop(e, start + e.sampleOffset + kLoopFrames);
      }
      context.projectTimeSamples += kPlayedFrames;
      next += period;
      std::this_thread::sleep_until(next);
    }
  }

  // Fills the inputs of the block at `start`.
  void play(int64_t start, HostProcessData& data) {
    for (int32 b = 0; b < data.numInputs; ++b) {
      float** channels = data.inputs[b].channelBuffers32;
      std::fill_n(channels[0], kPlayedFrames, 0.0f);
      for (const Tone& tone : tones_) {
        if (tone.input != b) continue;
        const double hertz = 440 * std::pow(2, (tone.pitch - 69) / 12.0);
        const int64_t end = std::min(tone.to, start + kPlayedFrames);
        for (int64_t f = std::max(tone.from, start); f < end; ++f) {
          channels[0][f - start] += static_cast<float>(
              0.25 * std::cos(2 * kPi * hertz * static_cast<double>(f - tone.from) /
                              kSampleRate));
        }
      }
      std::copy_n(channels[0], kPlayedFrames, channels[1]);
    }
    tones_.erase(std::remove_if(tones_.begin(), tones_.end(),
                                [start](const Tone& tone) { return tone.to < start; }),
                 tones_.end());
  }

  // Takes what left the plugin and comes back at `frame`.
  void loop(const Event& e, int64_t frame) {
    const int32 input = std::max<int32>(0, e.busIndex - 1);
    if (e.type == Event::kNoteOnEvent) {
      tones_.push_back({input, e.noteOn.pitch, frame, INT64_MAX});
    } else if (e.type == Event::kNoteOffEvent) {
      for (Tone& tone : tones_) {
        if (tone.input == input && tone.pitch == e.noteOff.pitch) {
          tone.to = std::min(tone.to, frame);
        }
      }
    }
  }

  Instance& instance_;
  std::thread thread_;
  std::atomic<bool> stopping_{false};
  std::vector<Tone> tones_;  // the thread's
};

// #############################################################################
// An instance that plays with its view open, so that its editor runs.
struct Opened {
  Opened(const Bundle& bundle, const std::string& log, const CheckPlatform& hostPlatform)
      : platform(hostPlatform), editor(log, platform), instance(bundle.create()),
        player(*instance) {}

  ~Opened() {
    if (view) platform.detach(view);
    view = nullptr;
    player.stop();
  }

  // Returns the line of the editor for its welcome; empty when it does not start.
  std::string open() {
    player.start();
    view = owned(instance->controller->createView(ViewType::kEditor));
    if (!view || !platform.attach(view)) {
      view = nullptr;
      return {};
    }
    return editor.waitFor("welcome", 60000);
  }

  const CheckPlatform& platform;
  EditorLog editor;
  std::unique_ptr<Instance> instance;
  LoopPlayer player;
  IPtr<IPlugView> view;
};

// The line the editor prints for the inputs `on`, from 1.
std::string inputsLine(const std::vector<int>& on) {
  std::string text;
  for (const int input : on) text += (text.empty() ? "" : ",") + std::to_string(input);
  return "{\"editor\":\"inputs\",\"on\":[" + text + "]}";
}

// The last line of the editor for its inputs once it is `line`, which comes within a
// second; else the last one there is.
std::string inputsHeard(Opened& opened, const std::string& line) {
  std::string last;
  for (int waited = 0; waited < 1000 && last != line; waited += 20) {
    opened.platform.pump(20);
    const std::vector<std::string> lines = opened.editor.all("inputs");
    if (!lines.empty()) last = lines.back();
  }
  return last;
}

// inputEditor and inputTakes.
void checkEditor(Opened& opened) {
  // One is on before the editor starts.
  opened.instance->component->activateBus(kAudio, kInput, 2, true);
  const std::string welcome = opened.open();
  expect("inputEditor: the welcome names sixteen inputs, and the third as on",
         numberIn(welcome, "version") >= 7 && numberIn(welcome, "audioInputs") == kInputs &&
             welcome.find("\"audioInputsOn\":[3]") != std::string::npos,
         welcome);
  if (welcome.empty()) return;
  const std::string first = inputsHeard(opened, inputsLine({3}));
  expect("inputEditor: a message behind the welcome says the same",
         first == inputsLine({3}) && opened.editor.all("inputs").size() == 1, first);

  std::vector<int> all;
  for (int input = 1; input <= kInputs; ++input) all.push_back(input);
  switchAll(*opened.instance, true);
  const std::string last = inputsHeard(opened, inputsLine(all));
  const size_t messages = opened.editor.all("inputs").size() - 1;
  expect("inputEditor: sixteen switches in a row are one or two messages",
         last == inputsLine(all) && (messages == 1 || messages == 2),
         std::to_string(messages) + ", " + last);

  const std::string takes = opened.editor.waitFor("takes", 30000);
  expect("inputTakes: two recorders took all inputs", numberIn(takes, "finished") == 2,
         takes);

  opened.instance->component->activateBus(kAudio, kInput, kInputs - 1, false);
  all.pop_back();
  const std::string fewer = inputsHeard(opened, inputsLine(all));
  expect("inputEditor: one that is switched off is heard of", fewer == inputsLine(all),
         fewer);
}

// #############################################################################
std::vector<char> readAll(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

bool restore(Instance& instance, std::vector<char> state) {
  MemoryStream stream(state.data(), static_cast<TSize>(state.size()));
  return instance.component->setState(&stream) == kResultOk;
}

std::string stateOf(Instance& instance) {
  MemoryStream stream;
  if (instance.component->getState(&stream) != kResultOk) return {};
  return {stream.getData(), static_cast<size_t>(stream.getSize())};
}

// The input channels of a document with `count` inputs, as a state has them.
std::string channelsOf(int32 count) {
  std::string text;
  for (int32 b = 0; b < count; ++b) text += b == 0 ? "2" : ",2";
  return "\"inputChannels\":[" + text + "]";
}

}  // namespace

// #############################################################################
int runInputChecks(const std::string& bundle, const std::string& log,
                   const CheckPlatform& platform) {
  const Bundle plugin(bundle);
  {
    const auto instance = plugin.create();
    checkInputs(*instance);
    checkTones(*instance);
  }
  Opened opened(plugin, log, platform);
  checkEditor(opened);
  return checkFailures;
}

// #############################################################################
int runOlderEditorCheck(const std::string& bundle, const std::string& log,
                        const CheckPlatform& platform) {
  const Bundle plugin(bundle);
  Opened opened(plugin, log, platform);
  expect("inputEditor: an editor of version 6 starts", !opened.open().empty());
  switchAll(*opened.instance, true);
  // It counts what it hears for a second and a half.
  const std::string heard = opened.editor.waitFor("heard", 10000);
  expect("inputEditor: it hears nothing of the inputs and goes on",
         numberIn(heard, "transports") > 0 && opened.editor.all("inputs").empty(), heard);
  return checkFailures;
}

// #############################################################################
int runProjectChecks(const std::string& bundle, const std::string& state) {
  const Bundle plugin(bundle);
  const std::vector<char> project = readAll(state);
  const std::string text(project.begin(), project.end());
  expect("project: it was saved with one input",
         text.find(channelsOf(1)) != std::string::npos, std::to_string(text.size()));
  const auto instance = plugin.create();
  const int32 count = instance->component->getBusCount(kAudio, kInput);
  const std::string with = " with " + std::to_string(count) +
                           (count == 1 ? " input" : " inputs");
  expect("project: the plugin" + with, hasInputs(*instance, count),
         list(instance->names(kAudio, kInput)));
  switchAll(*instance, true);
  {
    // The graph of the plugin lets input 1 through; that of the project has half of it
    // beside it, and a voice.
    Bench bench(*instance);
    expectLevels("project: the graph of the plugin" + with, bench.measure(),
                 [](int32 b) { return b == 0 ? 1.0 : 0.0; });
    const bool isSet = restore(*instance, project);
    expectLevels("project: the one of the project" + with, bench.measure(),
                 [](int32 b) { return b == 0 ? 1.5 : 0.0; });
    expect("project: every block is taken" + with, isSet && bench.isTaken());
  }
  expect("project: it is saved" + with,
         stateOf(*instance).find(channelsOf(count)) != std::string::npos);

  // Two instances sound the same, although one gets the project again while it plays.
  const auto again = plugin.create();
  const auto once = plugin.create();
  for (Instance* other : {again.get(), once.get()}) {
    restore(*other, project);
    switchAll(*other, true);
  }
  Bench restored(*again);
  Bench undisturbed(*once);
  const auto before = restored.render(kSettling);
  const bool isSame = before == undisturbed.render(kSettling);
  restore(*again, project);
  const auto behind = restored.render(kMeasured);
  const double voice = levelOf(behind[0], 440);
  expect("project: restored again while it plays, it changes nothing" + with,
         isSame && behind == undisturbed.render(kMeasured) && voice > 0.05,
         "voice " + number(voice));
  return checkFailures;
}

// #############################################################################
int writeProject(const std::string& bundle, const std::string& log,
                 const std::string& state, const CheckPlatform& platform) {
  const Bundle plugin(bundle);
  Opened opened(plugin, log, platform);
  opened.open();
  expect("project: the editor changes the graph",
         !opened.editor.waitFor("edited", 10000).empty());
  const std::string text = stateOf(*opened.instance);
  std::ofstream file(state, std::ios::binary);
  file.write(text.data(), static_cast<std::streamsize>(text.size()));
  expect("project: it is written", !text.empty() && file.good(), state);
  return checkFailures;
}

// #############################################################################
int runInputs(const std::vector<std::string>& args, const CheckPlatform& platform) {
  if (args.size() < 3) return -1;
  const std::string& run = args[1];
  if (run == "--inputs") return runInputChecks(args[0], args[2], platform);
  if (run == "--older-editor") return runOlderEditorCheck(args[0], args[2], platform);
  if (run == "--project") return runProjectChecks(args[0], args[2]);
  if (run == "--write-project" && args.size() == 4) {
    return writeProject(args[0], args[2], args[3], platform);
  }
  return -1;
}

}  // namespace aud_vst3_test

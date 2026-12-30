// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// A look at the MIDI buses of a VST3 plugin without a DAW, on macOS and
// Windows. It loads a bundle, lists the event buses of every instrument in it,
// switches all on, processes blocks, plays a note into every input and counts
// what leaves at every output. scripts/trial.js builds and runs it.
//
//   aud_vst3_bus_check <bundle.vst3> [options]
//     --class <name>        this class only
//     --seconds <s>         how long blocks are processed, 2 by default
//     --set <title>=<value> sets a parameter, normalized, before the blocks
//     --rename <title>=<value>
//                           sets a parameter that gives the outputs other names:
//                           the plugin tells it once, and a new instance has the
//                           names from the state
//     --state <file>        loads a state first
//     --expect-inputs <n>   the MIDI inputs there have to be
//     --expect-outputs <n>  the MIDI outputs there have to be
//     --expect-events       every output has to send something
//     --quiet               does not print the names
//
// One JSON line per check goes to stdout; the exit code is 1 when one fails.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#if _WIN32
#include <windows.h>
#else
#include <CoreFoundation/CoreFoundation.h>
#endif

#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

constexpr double kSampleRate = 48000;
constexpr int32 kBlock = 512;

int failures = 0;

void report(const std::string& check, bool ok, const std::string& detail) {
  std::printf("{\"check\":\"%s\",\"ok\":%s%s%s}\n", check.c_str(),
              ok ? "true" : "false", detail.empty() ? "" : ",", detail.c_str());
  std::fflush(stdout);
  if (!ok) failures += 1;
}

std::string text(const TChar* value) {
  std::string out;
  for (int i = 0; i < 128 && value[i] != 0; ++i) {
    out += value[i] >= 32 && value[i] < 127 && value[i] != '"' && value[i] != '\\'
               ? static_cast<char>(value[i])
               : '?';
  }
  return out;
}

// Lets what the plugin does later on the UI thread run.
void runUiThread(double seconds) {
#if _WIN32
  const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(seconds * 1000);
  while (GetTickCount64() < end) {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    Sleep(5);
  }
#else
  const CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + seconds;
  while (CFAbsoluteTimeGetCurrent() < end) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
  }
#endif
}

// What a DAW hears of the names.
class Handler : public IComponentHandler {
 public:
  tresult PLUGIN_API beginEdit(ParamID) override { return kResultOk; }
  tresult PLUGIN_API performEdit(ParamID, ParamValue) override { return kResultOk; }
  tresult PLUGIN_API endEdit(ParamID) override { return kResultOk; }
  tresult PLUGIN_API restartComponent(int32 flags) override {
    if ((flags & kIoTitlesChanged) != 0) titles += 1;
    return kResultOk;
  }
  tresult PLUGIN_API queryInterface(const TUID iid, void** object) override {
    QUERY_INTERFACE(iid, object, FUnknown::iid, IComponentHandler)
    QUERY_INTERFACE(iid, object, IComponentHandler::iid, IComponentHandler)
    *object = nullptr;
    return kNoInterface;
  }
  uint32 PLUGIN_API addRef() override { return 1; }
  uint32 PLUGIN_API release() override { return 1; }

  int titles = 0;
};

struct Options {
  std::string bundle;
  std::string className;
  double seconds = 2;
  std::vector<std::pair<std::string, double>> set;
  std::string renameTitle;
  double renameValue = 0;
  std::string state;
  int32 inputs = -1;
  int32 outputs = -1;
  bool expectsEvents = false;
  bool isQuiet = false;
};

// An instance of a class, from its creation to its end.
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
    if (controller_) controller_->setComponentHandler(&handler);
  }

  ~Instance() {
    if (!component_) return;
    if (controller_) controller_->setComponentHandler(nullptr);
    component_->terminate();
  }

  bool isValid() const { return component_ && processor_ && controller_; }
  IComponent* component() const { return component_; }
  IAudioProcessor* processor() const { return processor_; }
  IEditController* controller() const { return controller_; }

  std::vector<std::string> names(BusDirection direction) const {
    std::vector<std::string> result;
    const int32 count = component_->getBusCount(kEvent, direction);
    for (int32 i = 0; i < count; ++i) {
      BusInfo info{};
      const bool ok = component_->getBusInfo(kEvent, direction, i, info) == kResultOk;
      result.push_back(ok ? text(info.name) : std::string("?"));
    }
    return result;
  }

  // The id of the parameter `title`; kNoParamId without one.
  ParamID param(const std::string& title) const {
    for (int32 i = 0; i < controller_->getParameterCount(); ++i) {
      ParameterInfo info{};
      if (controller_->getParameterInfo(i, info) == kResultOk &&
          text(info.title) == title) {
        return info.id;
      }
    }
    return kNoParamId;
  }

  Handler handler;

 private:
  IPtr<IComponent> component_;
  FUnknownPtr<IAudioProcessor> processor_;
  FUnknownPtr<IEditController> controller_;
};

std::string list(const std::vector<std::string>& names) {
  std::string out = "[";
  for (const std::string& name : names) {
    out += (out.size() > 1 ? ",\"" : "\"") + name + "\"";
  }
  return out + "]";
}

// Processes blocks with a note for every input and counts the events per output.
std::vector<int> play(Instance& instance, const Options& options, int32 inputs,
                      int32 outputs) {
  std::vector<int> counts(static_cast<size_t>(outputs), 0);
  ProcessSetup setup{kRealtime, kSample32, kBlock, kSampleRate};
  instance.processor()->setupProcessing(setup);
  const int32 audioInputs = instance.component()->getBusCount(kAudio, kInput);
  instance.component()->activateBus(kAudio, kOutput, 0, true);
  for (int32 i = 0; i < audioInputs; ++i) {
    instance.component()->activateBus(kAudio, kInput, i, true);
  }
  for (int32 i = 0; i < inputs; ++i) {
    instance.component()->activateBus(kEvent, kInput, i, true);
  }
  for (int32 i = 0; i < outputs; ++i) {
    instance.component()->activateBus(kEvent, kOutput, i, true);
  }
  instance.component()->setActive(true);
  instance.processor()->setProcessing(true);
  std::vector<float> left(kBlock), right(kBlock), silence(kBlock);
  float* channels[2] = {left.data(), right.data()};
  float* silent[2] = {silence.data(), silence.data()};
  AudioBusBuffers output{};
  output.numChannels = 2;
  output.channelBuffers32 = channels;
  AudioBusBuffers input{};
  input.numChannels = 2;
  input.channelBuffers32 = silent;
  std::vector<AudioBusBuffers> in(static_cast<size_t>(audioInputs), input);
  EventList arriving(256);
  EventList leaving(1024);
  ParameterChanges changes(64);
  ParameterChanges told(256);
  for (const auto& [title, value] : options.set) {
    const ParamID id = instance.param(title);
    int32 index = 0;
    if (id == kNoParamId) {
      report("set", false, "\"title\":\"" + title + "\"");
      continue;
    }
    if (IParamValueQueue* queue = changes.addParameterData(id, index)) {
      queue->addPoint(0, value, index);
    }
    instance.controller()->setParamNormalized(id, value);
  }
  const int32 blocks = static_cast<int32>(options.seconds * kSampleRate / kBlock);
  for (int32 b = 0; b < blocks; ++b) {
    if (b == 4 || b == 8) {
      for (int32 i = 0; i < inputs; ++i) {
        Event e{};
        e.busIndex = i;
        e.sampleOffset = i;
        e.type = b == 4 ? Event::kNoteOnEvent : Event::kNoteOffEvent;
        if (b == 4) {
          e.noteOn.pitch = static_cast<int16>(60 + i);
          e.noteOn.velocity = 0.5f;
          e.noteOn.noteId = -1;
        } else {
          e.noteOff.pitch = static_cast<int16>(60 + i);
          e.noteOff.noteId = -1;
        }
        arriving.addEvent(e);
      }
    }
    ProcessContext context{};
    context.state = ProcessContext::kTempoValid;
    context.tempo = 120;
    context.sampleRate = kSampleRate;
    ProcessData data{};
    data.processMode = kRealtime;
    data.symbolicSampleSize = kSample32;
    data.numSamples = kBlock;
    data.numInputs = audioInputs;
    data.inputs = in.empty() ? nullptr : in.data();
    data.numOutputs = 1;
    data.outputs = &output;
    data.inputParameterChanges = &changes;
    data.outputParameterChanges = &told;
    data.inputEvents = &arriving;
    data.outputEvents = &leaving;
    data.processContext = &context;
    instance.processor()->process(data);
    for (int32 i = 0; i < leaving.getEventCount(); ++i) {
      Event e{};
      if (leaving.getEvent(i, e) != kResultOk || e.busIndex < 0 ||
          e.busIndex >= outputs) {
        continue;
      }
      counts[static_cast<size_t>(e.busIndex)] += 1;
    }
    leaving.clear();
    arriving.clear();
    changes.clearQueue();
    told.clearQueue();
    if (b % 8 == 0) runUiThread(0.001);
  }
  instance.processor()->setProcessing(false);
  instance.component()->setActive(false);
  return counts;
}

bool loadState(IComponent* component, const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) return false;
  std::vector<char> bytes;
  char chunk[4096];
  size_t got = 0;
  while ((got = std::fread(chunk, 1, sizeof(chunk), file)) > 0) {
    bytes.insert(bytes.end(), chunk, chunk + got);
  }
  std::fclose(file);
  MemoryStream stream(bytes.data(), static_cast<TSize>(bytes.size()));
  return component->setState(&stream) == kResultOk;
}

void checkClass(VST3::Hosting::PluginFactory& factory, const VST3::UID& cid,
                const std::string& name, FUnknown* host, const Options& options) {
  Instance instance(factory, cid, host);
  report("load", instance.isValid(), "\"class\":\"" + name + "\"");
  if (!instance.isValid()) return;
  if (!options.state.empty()) {
    report("state", loadState(instance.component(), options.state), "");
    runUiThread(0.1);
  }
  const std::vector<std::string> inputs = instance.names(kInput);
  const std::vector<std::string> outputs = instance.names(kOutput);
  const auto count = [](const std::vector<std::string>& names, bool isQuiet) {
    return "\"count\":" + std::to_string(names.size()) +
           (isQuiet ? std::string() : ",\"names\":" + list(names));
  };
  const auto fits = [](size_t found, int32 expected) {
    return expected < 0 || found == static_cast<size_t>(expected);
  };
  report("inputs", fits(inputs.size(), options.inputs), count(inputs, options.isQuiet));
  report("outputs", fits(outputs.size(), options.outputs),
         count(outputs, options.isQuiet));

  if (!options.renameTitle.empty()) {
    const ParamID id = instance.param(options.renameTitle);
    instance.controller()->setParamNormalized(id, options.renameValue);
    runUiThread(0.3);
    const std::vector<std::string> renamed = instance.names(kOutput);
    MemoryStream state;
    const bool isSaved = instance.component()->getState(&state) == kResultOk;
    state.seek(0, IBStream::kIBSeekSet, nullptr);
    Instance other(factory, cid, host);
    const bool isLoaded =
        other.isValid() && other.component()->setState(&state) == kResultOk;
    const bool hasNames = other.names(kOutput) == renamed;
    runUiThread(0.3);
    report("renamed",
           id != kNoParamId && renamed != outputs && instance.handler.titles == 1,
           "\"told\":" + std::to_string(instance.handler.titles) + ",\"second\":\"" +
               (renamed.size() > 1 ? renamed[1] : std::string()) + "\"");
    report("renamedByState",
           isSaved && isLoaded && hasNames && other.handler.titles == 1,
           "\"told\":" + std::to_string(other.handler.titles));
  }

  const std::vector<int> counts =
      play(instance, options, static_cast<int32>(inputs.size()),
           static_cast<int32>(outputs.size()));
  const int silent =
      static_cast<int>(std::count(counts.begin(), counts.end(), 0));
  int all = 0;
  for (const int events : counts) all += events;
  report("events", !options.expectsEvents || (silent == 0 && !counts.empty()),
         "\"events\":" + std::to_string(all) + ",\"silentOutputs\":" +
             std::to_string(silent));
}

std::pair<std::string, double> assignment(const std::string& text) {
  const size_t at = text.find('=');
  if (at == std::string::npos) return {text, 1};
  return {text.substr(0, at), std::atof(text.c_str() + at + 1)};
}

}  // namespace

int main(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const bool hasValue = i + 1 < argc;
    if (arg == "--class" && hasValue) options.className = argv[++i];
    else if (arg == "--seconds" && hasValue) options.seconds = std::atof(argv[++i]);
    else if (arg == "--set" && hasValue) options.set.push_back(assignment(argv[++i]));
    else if (arg == "--rename" && hasValue) {
      std::tie(options.renameTitle, options.renameValue) = assignment(argv[++i]);
    }
    else if (arg == "--state" && hasValue) options.state = argv[++i];
    else if (arg == "--expect-inputs" && hasValue) options.inputs = std::atoi(argv[++i]);
    else if (arg == "--expect-outputs" && hasValue) options.outputs = std::atoi(argv[++i]);
    else if (arg == "--expect-events") options.expectsEvents = true;
    else if (arg == "--quiet") options.isQuiet = true;
    else options.bundle = arg;
  }
  if (options.bundle.empty()) {
    std::fprintf(stderr, "usage: aud_vst3_bus_check <bundle.vst3> [options]\n");
    return 2;
  }
  std::string error;
  auto module = VST3::Hosting::Module::create(options.bundle, error);
  if (!module) {
    report("module", false, "\"error\":\"" + text(u"see stderr") + "\"");
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  IPtr<HostApplication> application = owned(new HostApplication());
  FUnknown* host = static_cast<IHostApplication*>(application.get());
  auto factory = module->getFactory();
  int classes = 0;
  for (const auto& info : factory.classInfos()) {
    if (info.category() != kVstAudioEffectClass) continue;
    if (!options.className.empty() && info.name() != options.className) continue;
    classes += 1;
    checkClass(factory, info.ID(), info.name(), host, options);
  }
  if (classes == 0) report("classes", false, "");
  return failures == 0 ? 0 : 1;
}

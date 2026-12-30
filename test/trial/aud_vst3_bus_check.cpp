// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The bus check: a host without a DAW for the event buses of a VST3. It loads
// a class of a bundle, lists its buses with their names, switches all on,
// processes blocks, sends a note to every event input and counts what leaves
// per output. It calls nothing of a platform but the loading of the module,
// which the SDK does, so it runs on macOS and Windows; scripts/trial.js
// builds it.
//
//   aud_vst3_bus_check <bundle> [--class <name>] [--param <id>=<value>]...
//       [--blocks <n>] [--expect-outputs <n>] [--expect-busy <n>]
//       [--expect-titles <n>] [--rename <id>] [--state]
//       [--state-file <file>] [--expect-name <output>=<name>]...
//
// --param sets a parameter on both sides before the blocks, --rename sets
// one to 1 after them and lists the names again, --state saves the state
// into a second instance and lists its names, --state-file loads a saved
// state into the instance before anything else. Each --expect fails the run
// when the number differs: the event outputs, the outputs that something
// left at, the announcements of new titles, the name of an event output
// at the end. The exit code is the number of failures.

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "pluginterfaces/base/ustring.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/hosting/processdata.h"

#include "../host/aud_vst3_test_instance.hpp"

using namespace Steinberg;
using namespace Steinberg::Vst;
using aud_vst3_test::Handler;
using aud_vst3_test::Instance;

namespace {

constexpr int32 kFrames = 512;
constexpr double kSampleRate = 48000;

int failures = 0;

void expect(const char* what, long long expected, long long actual) {
  if (expected < 0) return;
  const bool ok = expected == actual;
  std::printf("%s %s: expected %lld, got %lld\n", ok ? "ok  " : "FAIL", what,
              expected, actual);
  if (!ok) ++failures;
}

HostApplication host;
Handler handler;

void list(const char* what, const std::vector<std::string>& names) {
  std::printf("%s: %zu", what, names.size());
  for (size_t i = 0; i < names.size(); ++i) {
    if (i < 3 || i + 2 >= names.size()) std::printf(", \"%s\"", names[i].c_str());
    else if (i == 3) std::printf(", ...");
  }
  std::printf("\n");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::printf("usage: aud_vst3_bus_check <bundle> [options]\n");
    return 100;
  }
  std::string className;
  std::map<ParamID, ParamValue> params;
  int blocks = 200;
  long long expectOutputs = -1;
  long long expectBusy = -1;
  long long expectTitles = -1;
  long long rename = -1;
  bool state = false;
  std::string stateFile;
  std::vector<std::pair<int, std::string>> expectNames;
  for (int i = 2; i < argc; ++i) {
    const std::string arg = argv[i];
    const char* next = i + 1 < argc ? argv[i + 1] : "";
    if (arg == "--class") className = argv[++i];
    else if (arg == "--blocks") blocks = std::atoi(argv[++i]);
    else if (arg == "--expect-outputs") expectOutputs = std::atoll(argv[++i]);
    else if (arg == "--expect-busy") expectBusy = std::atoll(argv[++i]);
    else if (arg == "--expect-titles") expectTitles = std::atoll(argv[++i]);
    else if (arg == "--rename") rename = std::atoll(argv[++i]);
    else if (arg == "--state") state = true;
    else if (arg == "--state-file") stateFile = argv[++i];
    else if (arg == "--expect-name") {
      const std::string pair = argv[++i];
      const size_t eq = pair.find('=');
      expectNames.emplace_back(std::atoi(pair.substr(0, eq).c_str()), pair.substr(eq + 1));
    }
    else if (arg == "--param") {
      const std::string pair = argv[++i];
      const size_t eq = pair.find('=');
      params[ParamID(std::atol(pair.substr(0, eq).c_str()))] =
          std::atof(pair.substr(eq + 1).c_str());
    } else {
      std::printf("unknown option %s %s\n", arg.c_str(), next);
      return 100;
    }
  }

  std::string error;
  auto module = VST3::Hosting::Module::create(argv[1], error);
  if (!module) {
    std::printf("FAIL the bundle does not load: %s\n", error.c_str());
    return 100;
  }
  const VST3::Hosting::PluginFactory& factory = module->getFactory();
  const std::vector<VST3::Hosting::ClassInfo> infos = factory.classInfos();
  const VST3::Hosting::ClassInfo* chosen = aud_vst3_test::audioClass(infos, className);
  if (chosen == nullptr) {
    std::printf("FAIL no class %s\n", className.c_str());
    return 100;
  }
  std::printf("class \"%s\"\n", chosen->name().c_str());

  Instance instance(*chosen, factory, &host, &handler);
  IComponent& component = *instance.component;
  IAudioProcessor& processor = *instance.processor;
  if (!stateFile.empty()) {
    std::ifstream file(stateFile, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(file)),
                            std::istreambuf_iterator<char>());
    MemoryStream stream;
    stream.write(const_cast<char*>(bytes.data()), static_cast<int32>(bytes.size()), nullptr);
    stream.seek(0, IBStream::kIBSeekSet, nullptr);
    const int before = handler.titles;
    expect("the state loads", kResultOk, component.setState(&stream));
    std::printf("announcements of titles inside setState: %d\n", handler.titles - before);
  }
  const std::vector<std::string> outputs = instance.names(kEvent, kOutput);
  const std::vector<std::string> inputs = instance.names(kEvent, kInput);
  list("event outputs", outputs);
  list("event inputs", inputs);
  list("audio inputs", instance.names(kAudio, kInput));
  expect("event outputs", expectOutputs, static_cast<long long>(outputs.size()));

  // Every bus on.
  for (MediaType type : {kAudio, kEvent}) {
    for (BusDirection dir : {kInput, kOutput}) {
      for (int32 i = 0; i < component.getBusCount(type, dir); ++i) {
        component.activateBus(type, dir, i, true);
      }
    }
  }
  ProcessSetup setup{kRealtime, kSample32, kFrames, kSampleRate};
  processor.setupProcessing(setup);
  component.setActive(true);
  processor.setProcessing(true);

  HostProcessData data;
  data.prepare(component, kFrames, kSample32);
  data.numSamples = kFrames;
  EventList in(1024);
  EventList out(16384);
  ParameterChanges changes(static_cast<int32>(params.size()) + 1);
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

  for (const auto& [id, value] : params) {
    if (instance.controller) instance.controller->setParamNormalized(id, value);
    int32 index = 0;
    if (IParamValueQueue* queue = changes.addParameterData(id, index)) {
      queue->addPoint(0, value, index);
    }
  }

  std::vector<long long> perOutput(outputs.size(), 0);
  long long total = 0;
  for (int b = 0; b < blocks; ++b) {
    in.clear();
    out.clear();
    outChanges.clearQueue();
    // A note to every input in the first block, its end in the second.
    if (b < 2) {
      for (int32 bus = 0; bus < static_cast<int32>(inputs.size()); ++bus) {
        Event e{};
        e.busIndex = bus;
        e.sampleOffset = 0;
        if (b == 0) {
          e.type = Event::kNoteOnEvent;
          e.noteOn = {0, 60, 0, 0.8f, 0, -1};
        } else {
          e.type = Event::kNoteOffEvent;
          e.noteOff = {0, 60, 0, -1, 0};
        }
        in.addEvent(e);
      }
    }
    processor.process(data);
    if (b == 0) changes.clearQueue();
    for (int32 i = 0; i < out.getEventCount(); ++i) {
      Event e{};
      out.getEvent(i, e);
      if (e.busIndex >= 0 && e.busIndex < static_cast<int32>(perOutput.size())) {
        ++perOutput[e.busIndex];
      }
      ++total;
    }
    context.projectTimeSamples += kFrames;
  }
  long long busy = 0;
  for (long long count : perOutput) busy += count > 0 ? 1 : 0;
  std::printf("events out: %lld at %lld outputs (first %lld, last %lld)\n", total,
              busy, perOutput.empty() ? 0 : perOutput.front(),
              perOutput.empty() ? 0 : perOutput.back());
  expect("outputs with events", expectBusy, busy);

  processor.setProcessing(false);
  component.setActive(false);

  if (rename >= 0 && instance.controller) {
    const int before = handler.titles;
    instance.controller->setParamNormalized(ParamID(rename), 1);
    list("event outputs after renaming", instance.names(kEvent, kOutput));
    std::printf("announcements of titles: %d\n", handler.titles - before);
  }
  expect("announcements of titles", expectTitles, handler.titles);

  if (state) {
    MemoryStream stream;
    component.getState(&stream);
    stream.seek(0, IBStream::kIBSeekSet, nullptr);
    Instance other(*chosen, factory, &host, &handler);
    other.component->setState(&stream);
    const std::vector<std::string> restored = other.names(kEvent, kOutput);
    list("event outputs of a second instance after the state", restored);
    expect("names kept by the state", 1,
           restored == instance.names(kEvent, kOutput) ? 1 : 0);
  }

  const std::vector<std::string> last = instance.names(kEvent, kOutput);
  for (const auto& [output, name] : expectNames) {
    const bool ok = output >= 0 && output < static_cast<int>(last.size()) &&
                    last[static_cast<size_t>(output)] == name;
    std::printf("%s name of output %d: expected \"%s\", got \"%s\"\n", ok ? "ok  " : "FAIL",
                output, name.c_str(),
                output >= 0 && output < static_cast<int>(last.size())
                    ? last[static_cast<size_t>(output)].c_str()
                    : "");
    if (!ok) ++failures;
  }

  data.unprepare();
  std::printf("%s\n", failures == 0 ? "passed" : "FAILED");
  return failures;
}

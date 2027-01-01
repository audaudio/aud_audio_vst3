// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

#include "aud_vst3_plugin.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <thread>
#include <utility>

#include "base/source/fstreamer.h"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "public.sdk/source/vst/utility/stringconvert.h"

#include "aud_clock.h"

#include "aud_vst3_bundle.hpp"
#include "aud_vst3_midi.hpp"
#include "aud_vst3_protocol.hpp"
#include "aud_vst3_ui_thread.hpp"

namespace aud_vst3 {

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

// The name of a bus as the SDK keeps it.
std::u16string utf16(const std::string& text) {
  return Steinberg::Vst::StringConvert::convert(text);
}

// The name of the audio input `index`, from 0, of `count`: with two digits, as a DAW
// may sort its buses by their names, or "Input" for the only one.
std::string inputName(uint32_t index, uint32_t count) {
  if (count == 1) return "Input";
  const std::string number = std::to_string(index + 1);
  return std::string("Input ") + (number.size() < 2 ? "0" : "") + number;
}

// The header of the plugin state: magic, version, length, then the state
// as JSON text. Version 1 was the spike's graph document, which the shell
// refuses.
constexpr uint32_t kStateMagic = 0x33445541;  // "AUD3"
constexpr uint32_t kStateVersion = 2;
// The version for a state with a graph document, or a longer one than the
// readers of version 2 take. Those refuse it, so everything else keeps
// version 2 and opens in an older version of the plugin.
constexpr uint32_t kLongStateVersion = 3;
// A state larger than this is refused as corrupt, by the version.
constexpr uint32_t kMaxStateLength = 1u << 20;
constexpr uint32_t kMaxLongStateLength = 64u << 20;

constexpr double kDefaultSampleRate = 48000;
constexpr uint32_t kDefaultMaxFrames = 4096;

// How often the log hears of refused MIDI at most.
constexpr int64_t kMidiLogPeriodNs = 1'000'000'000;

// How long an offline block waits at most for a preset to load.
constexpr uint32_t kOfflineLoadMs = 30'000;

// What the control thread hands the UI thread after a preset applied: the
// new values of the parameters the DAW sees.
struct PresetValues {
  Plugin* plugin;
  std::shared_ptr<bool> alive;
  uint32_t restores;  // the states restored before
  uint32_t preset;
  double presetNormalized;
  std::vector<std::pair<uint32_t, double>> values;
};

// A task with what it needs, on its way to the UI thread.
struct UiTask {
  std::shared_ptr<bool> alive;
  std::function<void()> run;
};

// Runs `task` on the UI thread unless `alive`, which that thread owns, is
// false by then. False when the thread takes none.
bool postToUi(std::shared_ptr<bool> alive, std::function<void()> task) {
  auto* carried = new UiTask{std::move(alive), std::move(task)};
  const bool posted = runOnUiThread(
      [](void* context) {
        std::unique_ptr<UiTask> task(static_cast<UiTask*>(context));
        if (*task->alive) task->run();
      },
      carried);
  if (!posted) delete carried;
  return posted;
}

std::atomic<uint32_t> nextInstance{1};

std::string titleOf(uint32_t channel, uint32_t controller) {
  const std::string suffix = " (channel " + std::to_string(channel + 1) + ")";
  if (controller == kMidiPitchBend) return "Pitch Bend" + suffix;
  if (controller == kMidiChannelPressure) return "Channel Pressure" + suffix;
  return "CC " + std::to_string(controller) + suffix;
}

}  // namespace

// #############################################################################
uint32_t presetParamId() {
  static const uint32_t id = aud_host_param_id("shell", "preset");
  return id;
}

// #############################################################################
// Plugin

// .............................................................................
Plugin::Plugin() : instance_(nextInstance.fetch_add(1)), clock_(true) {
  // A host may leave out of the process context what nobody asks for.
  processContextRequirements.needTempo()
      .needProjectTimeMusic()
      .needBarPositionMusic()
      .needCycleMusic()
      .needTimeSignature()
      .needTransportState();
}

// .............................................................................
Plugin::~Plugin() = default;

// .............................................................................
FUnknown* Plugin::createInstance(void*) {
  return static_cast<IAudioProcessor*>(new Plugin());
}

tresult PLUGIN_API Plugin::initialize(FUnknown* context) {
  const tresult result = SingleComponentEffect::initialize(context);
  if (result != kResultOk) return result;
  std::string error;
  const std::string directory = settingsDirectory();
  if (!readSettings(directory, &settings_, &error)) {
    logError("The plugin's settings do not read: " + error);
    return kResultFalse;
  }
  const std::string shared =
      sharedFolder(settings_.appGroup, settings_.vendor, settings_.name);
  std::string content;
  if (!settings_.content.empty()) {
    content = contentDirectory(settings_.content, resolvedBundlePath(), shared);
    if (content.empty()) {
      logError("The content of " + settings_.name + " is missing");
      return kResultFalse;
    }
  }
  clock_ = TransportClock(settings_.freeRunningTransport);
  setVoiceBudget(settings_.voiceBudget);
  addAudioInputs();
  addAudioOutput(STR16("Stereo Out"), SpeakerArr::kStereo);
  addEventInput(STR16("MIDI In"), kMidiChannels);
  // The second input: what arrives there goes to the editor, not the graph.
  if (!settings_.remoteInput.empty()) {
    const std::u16string name = utf16(settings_.remoteInput);
    addEventInput(reinterpret_cast<const TChar*>(name.c_str()), kMidiChannels,
                  kAux, BusInfo::kDefaultActive);
  }
  // What the editor plays goes to the DAW, which records it on a MIDI track.
  addEventOutput(STR16("MIDI Out"), kMidiChannels);
  // The further outputs exist from the start, whatever the state: a DAW counts
  // them once. The editor names them; until then they are "Port 01".
  ports_ = std::make_unique<Ports>(settings_.midiPorts);
  editorMidi_.prepare(settings_.midiPorts);
  for (uint32_t port = 1; port <= settings_.midiPorts; ++port) {
    const std::u16string name = utf16(ports_->name(port));
    addEventOutput(reinterpret_cast<const TChar*>(name.c_str()), kMidiChannels,
                   kAux, BusInfo::kDefaultActive);
  }
  engine_ = std::make_unique<Engine>();
  engine_->setSharedFolder(shared);
  if (!engine_->open(settings_.document, content, kDefaultSampleRate,
                     kDefaultMaxFrames, &error, settings_.inputs)) {
    logError("The document of " + settings_.name + " does not load: " + error);
    engine_.reset();
    return kResultFalse;
  }
  // The values of an applied preset reach the DAW on its UI thread.
  retainUiThread();
  uiThread_ = true;
  // The callback runs on the engine's control thread, also while the engine
  // is destroyed, when engine_ is null already.
  Engine* engine = engine_.get();
  engine_->setPresets(&settings_.presets, [this, engine](uint32_t index) {
    presetApplied(*engine, index);
  });
  engine_->setMemoryGuard(nullptr, int64_t{settings_.memoryReserveMB} << 20);
  observeEdits();
  preset_.store(static_cast<int32_t>(settings_.defaultPreset));
  addParameters();
  addMidiParameters();
  rtEngine_.store(engine_.get(), std::memory_order_release);
  logInfo(settings_.name + " is ready, content in " + content);
  return kResultOk;
}

// They exist from the start, whatever the state: a DAW counts them once. Off until
// the DAW switches them on.
void Plugin::addAudioInputs() {
  for (uint32_t b = 0; b < settings_.inputs; ++b) {
    const std::u16string name = utf16(inputName(b, settings_.inputs));
    addAudioInput(reinterpret_cast<const TChar*>(name.c_str()), SpeakerArr::kStereo,
                  kAux, 0);
  }
  inputs_.resize(2 * settings_.inputs);
  inputChannels_.assign(inputs_.size(), nullptr);
}

void Plugin::addParameters() {
  // The presets: the program list of the root unit and its stepped
  // parameter, which a DAW automates like any other.
  const auto listId = static_cast<ProgramListID>(presetParamId());
  addUnit(new Unit(STR16("Root"), kRootUnitId, kNoParentUnitId, listId));
  auto* list = new ProgramList(STR16("Presets"), listId, kRootUnitId);
  for (const ShellPreset& preset : settings_.presets) {
    String128 name;
    writeUtf16(preset.name, name, 128);
    list->addProgram(name);
  }
  addProgramList(list);
  Parameter* presets = list->getParameter();
  presets->getInfo().flags =
      ParameterInfo::kIsProgramChange | ParameterInfo::kIsList |
      ParameterInfo::kCanAutomate;
  const int32 steps = presets->getInfo().stepCount;
  presets->getInfo().defaultNormalizedValue =
      steps > 0 ? static_cast<double>(settings_.defaultPreset) / steps : 0;
  presets->setNormalized(presets->getInfo().defaultNormalizedValue);
  parameters.addParameter(presets);

  for (const ShellParam& shellParam : settings_.params) {
    const EngineParam* param = engine_->param(shellParam.id);
    if (param == nullptr) {
      logError("The document has no parameter " + shellParam.node + "/" +
               shellParam.param);
      continue;
    }
    auto* parameter = new AudParameter(*param, shellParam.name);
    parameter->getInfo().flags |= ParameterInfo::kCanAutomate;
    parameters.addParameter(parameter);
    mappings_.push_back(parameter->mapping());
  }
  std::sort(mappings_.begin(), mappings_.end(),
            [](const ParamMapping& a, const ParamMapping& b) {
              return a.id < b.id;
            });

  controlValues_ =
      std::make_unique<std::atomic<float>[]>(settings_.controls.size());
  for (size_t i = 0; i < settings_.controls.size(); ++i) {
    const ShellControl& control = settings_.controls[i];
    String128 title;
    writeUtf16(control.name, title, 128);
    parameters.addParameter(title, nullptr, 0, control.defaultValue,
                            ParameterInfo::kCanAutomate, control.paramId);
    controlIds_.push_back(control.paramId);
    // Untouched: a control sends nothing until it moves, so that what the
    // preset sets - e.g. the start values of its scripts - holds.
    controlValues_[i].store(std::nanf(""));
  }
}

void Plugin::addMidiParameters() {
  // A second set for the second input, behind the first.
  const uint32_t buses = settings_.remoteInput.empty() ? 1 : kMidiParamBuses;
  midiParams_.assign(buses * kMidiParamsPerBus, false);
  for (uint32_t bus = 0; bus < buses; ++bus) {
    for (uint32_t channel = 0; channel < kMidiChannels; ++channel) {
      for (uint32_t controller = 0; controller < kMidiControllers; ++controller) {
        const uint32_t id = midiParamId(channel, controller, bus);
        // A graph parameter whose stable id falls here keeps it.
        if (parameters.getParameter(id) != nullptr) continue;
        String128 title;
        writeUtf16((bus > 0 ? settings_.remoteInput + " " : std::string()) +
                       titleOf(channel, controller),
                   title, 128);
        parameters.addParameter(title, nullptr, 0,
                                controller == kMidiPitchBend ? 0.5 : 0,
                                ParameterInfo::kIsHidden, id);
        midiParams_[bus * kMidiParamsPerBus + channel * kMidiControllers + controller] =
            true;
      }
    }
  }
}

// Whether the DAW may set a controller of the event input `bus` as a parameter.
bool Plugin::hasMidiParam(uint32_t bus, uint32_t channel,
                          uint32_t controller) const {
  const uint32_t index = midiParamId(channel, controller, bus) - kMidiParamBase;
  return index < midiParams_.size() && midiParams_[index];
}

tresult PLUGIN_API Plugin::terminate() {
  // Sequentially consistent, as in process(): each side stores, then loads
  // what the other stores, which acquire and release alone may reorder.
  rtEngine_.store(nullptr, std::memory_order_seq_cst);
  while (processing_.load(std::memory_order_seq_cst) != 0) {
    std::this_thread::yield();
  }
  *alive_ = false;
  for (auto& entry : openEdits_) {
    for (const uint32_t id : entry.second) endEdit(id);
  }
  openEdits_.clear();
  editorState_.reset();
  disconnectEditor(editorOwner_);
  observers_.clear();
  engine_.reset();
  // No control thread posts any longer.
  if (uiThread_) releaseUiThread();
  uiThread_ = false;
  return SingleComponentEffect::terminate();
}

// Which inputs are on counts from the next block on, and the editor hears of it from
// its session.
tresult PLUGIN_API Plugin::activateBus(MediaType type, BusDirection dir, int32 index,
                                       TBool state) {
  // The SDK reads the list of the buses at a negative index.
  if (index < 0) return kInvalidArgument;
  const tresult result = SingleComponentEffect::activateBus(type, dir, index, state);
  if (result == kResultTrue && type == kAudio && dir == kInput) {
    const uint32_t bit = 1u << index;
    if (state != 0) {
      inputsOn_.fetch_or(bit, std::memory_order_relaxed);
    } else {
      inputsOn_.fetch_and(~bit, std::memory_order_relaxed);
    }
  }
  return result;
}

tresult PLUGIN_API Plugin::setActive(TBool state) {
  if (engine_ == nullptr || !engine_->setActive(state != 0)) return kResultFalse;
  isActive_ = state != 0;
  keepEditorLater();
  return kResultOk;
}

// A project whose graph an editor made plays with it again before anybody opens
// the window. Not with initialize(), which a DAW calls for a scan as well; every
// other instance starts its editor with the first view.
void Plugin::keepEditorLater() {
  if (!settings_.keepsEditor || settings_.editor.empty()) return;
  postToUi(alive_, [this] {
    if (isActive_ && hasEditedState_) keepEditor(this);
  });
}

// [control thread] A preset applied: the parameters the DAW sees take its
// values on the UI thread, and the DAW hears that they changed.
void Plugin::presetApplied(Engine& engine, uint32_t index) {
  auto* values = new PresetValues{this, alive_, restores_.load(), index, 0, {}};
  const size_t count = settings_.presets.size();
  values->presetNormalized =
      count > 1 ? static_cast<double>(index) / static_cast<double>(count - 1)
                : 0;
  for (const ParamMapping& m : mappings_) {
    values->values.emplace_back(m.id, m.toNormalized(engine.value(m.id)));
  }
  const bool posted = runOnUiThread([](void* context) {
    std::unique_ptr<PresetValues> values(static_cast<PresetValues*>(context));
    if (!*values->alive) return;
    Plugin* plugin = values->plugin;
    // A state that was restored meanwhile is newer.
    if (plugin->restores_.load() != values->restores) return;
    plugin->isPresetChosen_ = false;
    plugin->EditControllerEx1::setParamNormalized(presetParamId(),
                                                   values->presetNormalized);
    for (const auto& [id, value] : values->values) {
      plugin->EditControllerEx1::setParamNormalized(id, value);
      for (PluginObserver* observer : plugin->observers_) {
        observer->paramChanged(id, value);
      }
    }
    plugin->notifyPreset(values->preset);
    if (IComponentHandler* handler = plugin->getComponentHandler()) {
      handler->restartComponent(kParamValuesChanged);
    }
  }, values);
  if (!posted) delete values;
}

// The engine tells of edits on its control thread; the DAW hears of them on its
// UI thread, once for all that came until then.
void Plugin::observeEdits() {
  const auto onUiThread = [this](void (Plugin::*task)()) {
    return [this, task, alive = alive_,
            pending = std::make_shared<std::atomic<bool>>(false)] {
      if (pending->exchange(true)) return;
      const bool posted = postToUi(alive, [this, task, pending] {
        pending->store(false);
        (this->*task)();
      });
      if (!posted) pending->store(false);
    };
  };
  EditObserver observer;
  observer.edited = onUiThread(&Plugin::graphEdited);
  // The DAW has nothing to save for them.
  observer.temporarilyEdited = onUiThread(&Plugin::refreshLatency);
  observer.hostParamSet = [this, alive = alive_](uint32_t id, float plain) {
    postToUi(alive, [this, id, plain, restores = restores_.load()] {
      const ParamMapping* m = mapping(id);
      if (m == nullptr || restores != restores_.load()) return;
      // Within a gesture of an editor the DAW gets the value as a part of it.
      const bool isOpen =
          std::any_of(openEdits_.begin(), openEdits_.end(),
                      [id](const auto& entry) { return entry.second.count(id) > 0; });
      if (!isOpen) beginEdit(id);
      edit(id, m->toNormalized(plain), nullptr);
      if (!isOpen) endEdit(id);
    });
  };
  // The DAW sends the value of performEdit back to the processor.
  observer.isEchoed = true;
  engine_->setEditObserver(settings_.params, std::move(observer));
}

void Plugin::graphEdited() {
  refreshLatency();
  if (FUnknownPtr<IComponentHandler2> handler(getComponentHandler()); handler) {
    handler->setDirty(true);
  }
}

void Plugin::refreshLatency() {
  if (engine_ == nullptr) return;
  const uint32_t latency = static_cast<uint32_t>(engine_->latency());
  tail_.store(engine_->tail());
  if (latency_.exchange(latency) == latency) return;
  if (IComponentHandler* handler = getComponentHandler()) {
    handler->restartComponent(kLatencyChanged);
  }
}

int32_t Plugin::presetOf(double normalized) const {
  const size_t count = settings_.presets.size();
  if (count == 0) return -1;
  const double clamped = std::min(1.0, std::max(0.0, normalized));
  return static_cast<int32_t>(
      std::lround(clamped * static_cast<double>(count - 1)));
}

tresult PLUGIN_API Plugin::setState(IBStream* state) {
  if (state == nullptr || engine_ == nullptr) return kInvalidArgument;
  IBStreamer streamer(state, kLittleEndian);
  uint32 magic = 0;
  uint32 version = 0;
  uint32 length = 0;
  if (!streamer.readInt32u(magic) || magic != kStateMagic ||
      !streamer.readInt32u(version) ||
      (version != kStateVersion && version != kLongStateVersion) ||
      !streamer.readInt32u(length) ||
      length > (version == kStateVersion ? kMaxStateLength
                                         : kMaxLongStateLength)) {
    return kResultFalse;
  }
  std::string text(length, '\0');
  if (length > 0 &&
      streamer.readRaw(&text[0], length) != static_cast<TSize>(length)) {
    return kResultFalse;
  }
  ShellState restored;
  std::string error;
  if (!decodeState(text, &restored, &error)) {
    logError("The state does not read: " + error);
    return kResultFalse;
  }
  // The graph first: the one an editor made, or that of the bundle with the
  // preset; one the bundle no longer has keeps the one that plays. Without
  // the graph of the state, e.g. for a missing file, the rest of it still
  // counts, and the engine keeps the graph for the project.
  const int32_t index = settings_.presetIndex(restored.preset);
  if (!engine_->restoreGraph(
          restored.document, &error,
          index < 0 ? nullptr : &settings_.presets[static_cast<size_t>(index)])) {
    logError("The graph of the state does not load, the project keeps it: " +
             error);
  }
  hasEditedState_ = !restored.document.empty();
  isPresetChosen_ = false;
  if (index >= 0) {
    preset_.store(index);
    const size_t count = settings_.presets.size();
    EditControllerEx1::setParamNormalized(
        presetParamId(),
        count > 1 ? static_cast<double>(index) / static_cast<double>(count - 1)
                  : 0);
    notifyPreset(static_cast<uint32_t>(index));
  }
  // Its values after the preset: they are newer. A parameter the DAW does not
  // see any more would sound once and be missing in the next state.
  auto& params = restored.params;
  params.erase(std::remove_if(params.begin(), params.end(),
                              [this](const auto& param) {
                                return mapping(param.first) == nullptr;
                              }),
               params.end());
  engine_->setParams(params);
  // What was posted to this thread before is older.
  restores_.fetch_add(1);
  for (const auto& [id, plain] : restored.params) {
    const ParamMapping* m = mapping(id);
    if (m == nullptr) continue;
    EditControllerEx1::setParamNormalized(id, m->toNormalized(plain));
    for (PluginObserver* observer : observers_) {
      observer->paramChanged(id, m->toNormalized(plain));
    }
  }
  for (const auto& [id, value] : restored.controls) {
    for (uint32_t i = 0; i < settings_.controls.size(); ++i) {
      if (settings_.controls[i].id != id) continue;
      const float clamped =
          static_cast<float>(std::min(1.0, std::max(0.0, value)));
      controlValues_[i].store(clamped);
      controlChanges_.push({i, clamped});
      EditControllerEx1::setParamNormalized(settings_.controls[i].paramId,
                                            clamped);
    }
  }
  // The next editor of the instance starts from them (its welcome), and one that
  // stays gets a new one below.
  editorSettings_ = restored.editor;
  // The names of the outputs, without an editor; the DAW hears of them behind
  // this call, as it may read the buses again right after it.
  if (ports_->restore(restored.ports)) {
    applyPortNames();
    if (!postToUi(alive_, [this] { announcePortNames(); })) announcePortNames();
  }
  refreshLatency();
  for (PluginObserver* observer : observers_) observer->stateRestored();
  keepEditorLater();
  return kResultOk;
}

bool Plugin::setEditorSettings(std::string settings) {
  if (settings.size() > kMaxEditorSettings) return false;
  if (settings == editorSettings_) return true;
  editorSettings_ = std::move(settings);
  // The DAW offers to save the project with them.
  if (FUnknownPtr<IComponentHandler2> handler(getComponentHandler()); handler) {
    handler->setDirty(true);
  }
  return true;
}

tresult PLUGIN_API Plugin::getState(IBStream* state) {
  if (state == nullptr || engine_ == nullptr) return kInvalidArgument;
  ShellState saved;
  // The preset as the DAW set it last: a change it made right before it
  // saves reaches preset_ only with the next block (ticket 38). It applies
  // now, so that the values and the graph are those of the preset.
  if (isPresetChosen_) {
    isPresetChosen_ = false;
    const int32_t chosen = presetOf(getParamNormalized(presetParamId()));
    if (chosen >= 0 && preset_.exchange(chosen) != chosen) {
      engine_->requestPreset(static_cast<uint32_t>(chosen));
    }
  }
  const int32_t index = preset_.load();
  if (index >= 0 && static_cast<size_t>(index) < settings_.presets.size()) {
    saved.preset = settings_.presets[static_cast<size_t>(index)].id;
  }
  for (const ParamMapping& m : mappings_) {
    saved.params.emplace_back(m.id, engine_->value(m.id));
  }
  for (size_t i = 0; i < settings_.controls.size(); ++i) {
    const float value = controlValues_[i].load();
    if (std::isfinite(value)) saved.controls.emplace_back(settings_.controls[i].id, value);
  }
  saved.editor = editorSettings_;
  saved.document = engine_->editedGraph();
  saved.ports = ports_->saved();
  const std::string text = encodeState(saved);
  if (text.size() > kMaxLongStateLength) {
    logError("The state is longer than a project may keep: " +
             std::to_string(text.size()) + " bytes");
    return kResultFalse;
  }
  const bool isLong = !saved.document.empty() || text.size() > kMaxStateLength;
  IBStreamer streamer(state, kLittleEndian);
  const uint32 length = static_cast<uint32>(text.size());
  if (!streamer.writeInt32u(kStateMagic) ||
      !streamer.writeInt32u(isLong ? kLongStateVersion : kStateVersion) ||
      !streamer.writeInt32u(length) ||
      streamer.writeRaw(text.data(), length) != static_cast<TSize>(length)) {
    return kResultFalse;
  }
  return kResultOk;
}

tresult PLUGIN_API Plugin::setBusArrangements(SpeakerArrangement* inputs,
                                              int32 numIns,
                                              SpeakerArrangement* outputs,
                                              int32 numOuts) {
  // The last inputs may be left out, or all of them.
  const bool inputsFit =
      numIns >= 0 && static_cast<uint32_t>(numIns) <= settings_.inputs &&
      std::all_of(inputs, inputs + numIns, [](SpeakerArrangement arrangement) {
        return arrangement == SpeakerArr::kStereo;
      });
  if (inputsFit && numOuts == 1 && outputs[0] == SpeakerArr::kStereo) {
    return SingleComponentEffect::setBusArrangements(inputs, numIns, outputs,
                                                     numOuts);
  }
  return kResultFalse;
}

tresult PLUGIN_API Plugin::canProcessSampleSize(int32 symbolicSampleSize) {
  return symbolicSampleSize == kSample32 ? kResultTrue : kResultFalse;
}

tresult PLUGIN_API Plugin::setupProcessing(ProcessSetup& setup) {
  if (engine_ == nullptr || setup.symbolicSampleSize != kSample32) {
    return kResultFalse;
  }
  if (!engine_->prepare(setup.sampleRate,
                        static_cast<uint32_t>(setup.maxSamplesPerBlock))) {
    return kResultFalse;
  }
  sampleRate_ = setup.sampleRate;
  clock_.reset(setup.sampleRate);
  for (std::vector<float>& channel : inputs_) {
    channel.assign(static_cast<size_t>(setup.maxSamplesPerBlock), 0.0f);
  }
  for (size_t c = 0; c < unheard_.size(); ++c) {
    unheard_[c].assign(static_cast<size_t>(setup.maxSamplesPerBlock), 0.0f);
    unheardChannels_[c] = unheard_[c].data();
  }
  refreshLatency();
  return SingleComponentEffect::setupProcessing(setup);
}

tresult PLUGIN_API Plugin::setProcessing(TBool) { return kResultOk; }

// .............................................................................
const ParamMapping* Plugin::mapping(uint32_t id) const {
  const auto it = std::lower_bound(
      mappings_.begin(), mappings_.end(), id,
      [](const ParamMapping& m, uint32_t value) { return m.id < value; });
  return it != mappings_.end() && it->id == id ? &*it : nullptr;
}

int32_t Plugin::controlIndex(uint32_t id) const {
  for (size_t i = 0; i < controlIds_.size(); ++i) {
    if (controlIds_[i] == id) return static_cast<int32_t>(i);
  }
  return -1;
}

tresult PLUGIN_API Plugin::process(ProcessData& data) {
  processing_.fetch_add(1, std::memory_order_seq_cst);
  Engine* engine = rtEngine_.load(std::memory_order_seq_cst);
  if (engine != nullptr) {
    const uint32_t frames =
        data.numSamples > 0 ? static_cast<uint32_t>(data.numSamples) : 0;
    // A call that renders nothing - a host flushing its parameters - keeps
    // the events it took from the queues for the next block that renders.
    // The controls a restored state set.
    ControlChange change{};
    while (controlChanges_.pop(change)) {
      const ShellControl& control = settings_.controls[change.index];
      addEvent(controlChangeEvent(control.channel, control.cc,
                                  sevenBits(change.value), 0));
    }
    // What an editor plays waits for a block that has room for it in the
    // event output.
    if (frames > 0) takeEditorMidi(data, *engine, frames);
    takeParams(data, *engine, frames);
    takeEvents(data, *engine, frames);
    engine->publishRemote();
    uint32_t channels = 0;
    float** outputs = takeOutputs(data, frames, &channels);
    if (frames > 0 && outputs != nullptr) {
      takeTransport(data, *engine, frames);
      // Offline the block waits for its changes and for the instrument of
      // its preset; the realtime path never waits.
      if (data.processMode == kOffline) {
        engine->waitForParams();
        engine->waitForPreset(kOfflineLoadMs);
      }
      EngineBlock block;
      block.inputs = takeInputs(data, frames);
      block.numInputs = settings_.inputs;
      block.outputs = outputs;
      block.channels = channels;
      block.frames = frames;
      block.offline = data.processMode == kOffline;
      block.events = events_.data();
      block.numEvents = numEvents_;
      block.transport = &snapshot_;
      engine->render(block);
      numEvents_ = 0;
      if (outputs != unheardChannels_.data()) data.outputs[0].silenceFlags = 0;
    }
  }
  processing_.fetch_sub(1, std::memory_order_release);
  return engine != nullptr ? kResultOk : kResultFalse;
}

// The messages of the editor that are due: to the graph, unless they are for
// the DAW only, and to the DAW through the event output they name.
void Plugin::takeEditorMidi(ProcessData& data, Engine& engine,
                            uint32_t frames) AUD_VST3_NONBLOCKING {
  IEventList* out = data.outputEvents;
  bool hasTaken = false;
  editorMidi_.take(
      engine.samplePosition(), frames,
      [&](const EditorMidiMessage& m, uint32_t offset) {
        // A list that is full gets the rest with the next block: a note must not
        // lose its end. A DAW that took nothing of this block yet refuses the
        // message itself, and the graph does not wait for it.
        const bool isTaken = out != nullptr && sendToDaw(*out, m, offset);
        if (out != nullptr && !isTaken && hasTaken) return false;
        hasTaken = hasTaken || isTaken;
        if (!m.hostOnly) addEvent(midiEvent(m.status, m.data1, m.data2, offset));
        return true;
      });
}

// False when the list of the DAW did not take the message.
bool Plugin::sendToDaw(IEventList& out, const EditorMidiMessage& m,
                       uint32_t offset) AUD_VST3_NONBLOCKING {
  const int16 channel = static_cast<int16>(m.status & 0x0F);
  Event e{};
  // "MIDI Out", or the further output of the message.
  e.busIndex = static_cast<int32>(m.port);
  e.sampleOffset = static_cast<int32>(offset);
  switch (m.status & 0xF0) {
    case 0x90:
      if (m.data2 > 0) {
        e.type = Event::kNoteOnEvent;
        e.noteOn.channel = channel;
        e.noteOn.pitch = m.data1;
        e.noteOn.velocity = m.data2 / 127.0f;
        e.noteOn.noteId = -1;
        break;
      }
      [[fallthrough]];
    case 0x80:
      e.type = Event::kNoteOffEvent;
      e.noteOff.channel = channel;
      e.noteOff.pitch = m.data1;
      e.noteOff.velocity = (m.status & 0xF0) == 0x80 ? m.data2 / 127.0f : 0;
      e.noteOff.noteId = -1;
      break;
    case 0xA0:
      e.type = Event::kPolyPressureEvent;
      e.polyPressure.channel = channel;
      e.polyPressure.pitch = m.data1;
      e.polyPressure.pressure = m.data2 / 127.0f;
      e.polyPressure.noteId = -1;
      break;
    case 0xB0:
    case 0xD0:
    case 0xE0:
      e.type = Event::kLegacyMIDICCOutEvent;
      e.midiCCOut.channel = static_cast<int8>(channel);
      e.midiCCOut.controlNumber =
          (m.status & 0xF0) == 0xB0   ? m.data1
          : (m.status & 0xF0) == 0xD0 ? static_cast<uint8>(kAfterTouch)
                                      : static_cast<uint8>(kPitchBend);
      e.midiCCOut.value =
          static_cast<int8>((m.status & 0xF0) == 0xB0 ? m.data2 : m.data1);
      e.midiCCOut.value2 =
          static_cast<int8>((m.status & 0xF0) == 0xE0 ? m.data2 : 0);
      break;
    default:
      // No event of VST3 carries it.
      return true;
  }
  return out.addEvent(e) == kResultOk;
}

void Plugin::addEvent(const AudEvent& event) AUD_VST3_NONBLOCKING {
  if (numEvents_ < kMaxEvents) {
    events_[numEvents_++] = event;
  } else {
    ++droppedEvents_;
  }
}

void Plugin::takeParams(ProcessData& data, Engine& engine,
                        uint32_t frames) AUD_VST3_NONBLOCKING {
  IParameterChanges* changes = data.inputParameterChanges;
  if (changes == nullptr) return;
  const uint32_t last = frames > 0 ? frames - 1 : 0;
  const int32 count = changes->getParameterCount();
  for (int32 i = 0; i < count; ++i) {
    IParamValueQueue* queue = changes->getParameterData(i);
    if (queue == nullptr) continue;
    const uint32_t id = queue->getParameterId();
    const int32 points = queue->getPointCount();
    if (points <= 0) continue;
    uint32_t channel = 0;
    uint32_t controller = 0;
    uint32_t bus = 0;
    if (midiParamOf(id, &channel, &controller, &bus) &&
        hasMidiParam(bus, channel, controller)) {
      // Every point: a control change is an event, not a value.
      for (int32 p = 0; p < points; ++p) {
        int32 offset = 0;
        ParamValue value = 0;
        if (queue->getPoint(p, offset, value) != kResultTrue) continue;
        const uint32_t at = std::min(static_cast<uint32_t>(std::max(0, offset)), last);
        if (bus == 0) {
          addEvent(midiParamEvent(channel, controller, value, at));
        } else {
          RemoteEvent event;
          event.size = midiParamBytes(channel, controller, value, event.bytes);
          event.at = engine.samplePosition() + at;
          engine.pushRemote(event);
        }
      }
      continue;
    }
    const int32_t control = controlIndex(id);
    if (control >= 0) {
      const ShellControl& c = settings_.controls[static_cast<size_t>(control)];
      for (int32 p = 0; p < points; ++p) {
        int32 offset = 0;
        ParamValue value = 0;
        if (queue->getPoint(p, offset, value) != kResultTrue) continue;
        addEvent(controlChangeEvent(
            c.channel, c.cc, sevenBits(value),
            std::min(static_cast<uint32_t>(std::max(0, offset)), last)));
        controlValues_[static_cast<size_t>(control)].store(
            static_cast<float>(value), std::memory_order_relaxed);
      }
      continue;
    }
    // A preset or a graph parameter: its last value in the block.
    int32 offset = 0;
    ParamValue value = 0;
    if (queue->getPoint(points - 1, offset, value) != kResultTrue) continue;
    if (id == presetParamId()) {
      const int32_t index = presetOf(value);
      if (index >= 0 && index != preset_.load(std::memory_order_relaxed)) {
        preset_.store(index, std::memory_order_relaxed);
        engine.requestPreset(static_cast<uint32_t>(index));
      }
      continue;
    }
    if (const ParamMapping* m = mapping(id)) engine.pushParam(m->id, m->toPlain(value));
  }
}

void Plugin::takeEvents(ProcessData& data, Engine& engine,
                        uint32_t frames) AUD_VST3_NONBLOCKING {
  IEventList* events = data.inputEvents;
  if (events == nullptr) return;
  const uint32_t last = frames > 0 ? frames - 1 : 0;
  const bool hasRemote = !settings_.remoteInput.empty();
  const int32 count = events->getEventCount();
  for (int32 i = 0; i < count; ++i) {
    Event e{};
    if (events->getEvent(i, e) != kResultOk) continue;
    const uint32_t offset =
        std::min(static_cast<uint32_t>(std::max(0, e.sampleOffset)), last);
    // The second input: to the editor, with the position of the graph.
    if (hasRemote && e.busIndex == 1) {
      takeRemote(e, engine.samplePosition() + offset, engine);
      continue;
    }
    switch (e.type) {
      case Event::kNoteOnEvent: {
        const uint32_t channel = static_cast<uint32_t>(e.noteOn.channel) & 0xF;
        const uint32_t pitch = static_cast<uint32_t>(e.noteOn.pitch);
        // A note on without velocity is a note off, as in MIDI.
        addEvent(e.noteOn.velocity > 0
                     ? noteOnEvent(channel, pitch, e.noteOn.velocity, offset)
                     : noteOffEvent(channel, pitch, 0, offset));
        break;
      }
      case Event::kNoteOffEvent:
        addEvent(noteOffEvent(static_cast<uint32_t>(e.noteOff.channel) & 0xF,
                              static_cast<uint32_t>(e.noteOff.pitch),
                              e.noteOff.velocity, offset));
        break;
      case Event::kPolyPressureEvent:
        addEvent(polyPressureEvent(
            static_cast<uint32_t>(e.polyPressure.channel) & 0xF,
            static_cast<uint32_t>(e.polyPressure.pitch),
            e.polyPressure.pressure, offset));
        break;
      default:
        break;
    }
  }
}

// A note or the pressure of a key that arrived at the second input.
void Plugin::takeRemote(const Event& e, int64_t at,
                        Engine& engine) AUD_VST3_NONBLOCKING {
  RemoteEvent event;
  event.size = 3;
  event.at = at;
  switch (e.type) {
    case Event::kNoteOnEvent:
      event.bytes[0] = static_cast<uint8_t>((e.noteOn.velocity > 0 ? 0x90 : 0x80) |
                                            (e.noteOn.channel & 0x0F));
      event.bytes[1] = static_cast<uint8_t>(e.noteOn.pitch & 0x7F);
      event.bytes[2] = static_cast<uint8_t>(
          e.noteOn.velocity > 0 ? std::max<uint32_t>(1, sevenBits(e.noteOn.velocity)) : 0);
      break;
    case Event::kNoteOffEvent:
      event.bytes[0] = static_cast<uint8_t>(0x80 | (e.noteOff.channel & 0x0F));
      event.bytes[1] = static_cast<uint8_t>(e.noteOff.pitch & 0x7F);
      event.bytes[2] = static_cast<uint8_t>(sevenBits(e.noteOff.velocity));
      break;
    case Event::kPolyPressureEvent:
      event.bytes[0] = static_cast<uint8_t>(0xA0 | (e.polyPressure.channel & 0x0F));
      event.bytes[1] = static_cast<uint8_t>(e.polyPressure.pitch & 0x7F);
      event.bytes[2] = static_cast<uint8_t>(sevenBits(e.polyPressure.pressure));
      break;
    default:
      return;
  }
  engine.pushRemote(event);
}

// Where the block renders to. An output that is off may have no buffers: the
// graph plays on where nobody hears it.
float** Plugin::takeOutputs(ProcessData& data, uint32_t frames,
                            uint32_t* channels) AUD_VST3_NONBLOCKING {
  if (data.numOutputs >= 1 && data.outputs != nullptr &&
      data.outputs[0].numChannels > 0) {
    const AudioBusBuffers& bus = data.outputs[0];
    float** buffers = bus.channelBuffers32;
    if (buffers != nullptr &&
        std::none_of(buffers, buffers + bus.numChannels,
                     [](const float* channel) { return channel == nullptr; })) {
      *channels = static_cast<uint32_t>(bus.numChannels);
      return buffers;
    }
  }
  if (frames > unheard_[0].size()) return nullptr;
  if (data.numOutputs >= 1 && data.outputs != nullptr &&
      data.outputs[0].channelBuffers32 != nullptr) {
    const AudioBusBuffers& bus = data.outputs[0];
    for (int32 c = 0; c < bus.numChannels; ++c) {
      float* channel = bus.channelBuffers32[c];
      if (channel != nullptr) std::fill_n(channel, frames, 0.0f);
    }
  }
  *channels = static_cast<uint32_t>(unheard_.size());
  return unheardChannels_.data();
}

// The inputs that are on and that the DAW brings two channels for, copied; the others
// are null, and all of it is when none is on. A DAW may bring fewer buses than there
// are. Its silence flags are not read: a wrong one would be a hole in a recording.
const float* const* Plugin::takeInputs(ProcessData& data,
                                       uint32_t frames) AUD_VST3_NONBLOCKING {
  const uint32_t on = inputsOn_.load(std::memory_order_relaxed);
  if (on == 0 || data.numInputs < 1 || data.inputs == nullptr ||
      frames > inputs_[0].size()) {
    return nullptr;
  }
  const uint32_t brought = static_cast<uint32_t>(data.numInputs);
  for (uint32_t b = 0; b < settings_.inputs; ++b) {
    const AudioBusBuffers* bus = b < brought ? &data.inputs[b] : nullptr;
    const bool isHeard = (on >> b & 1) != 0 && bus != nullptr &&
                         bus->numChannels == 2 && bus->channelBuffers32 != nullptr &&
                         bus->channelBuffers32[0] != nullptr &&
                         bus->channelBuffers32[1] != nullptr;
    for (uint32_t c = 0; c < 2; ++c) {
      std::vector<float>& copy = inputs_[2 * b + c];
      if (isHeard) std::copy_n(bus->channelBuffers32[c], frames, copy.data());
      inputChannels_[2 * b + c] = isHeard ? copy.data() : nullptr;
    }
  }
  return inputChannels_.data();
}

void Plugin::takeTransport(ProcessData& data, Engine& engine,
                           uint32_t frames) AUD_VST3_NONBLOCKING {
  HostTransport host;
  if (const ProcessContext* context = data.processContext) {
    const uint32 state = context->state;
    host.tempoValid = (state & ProcessContext::kTempoValid) != 0;
    host.tempo = context->tempo;
    host.playing = (state & ProcessContext::kPlaying) != 0;
    host.positionValid = (state & ProcessContext::kProjectTimeMusicValid) != 0;
    host.position = context->projectTimeMusic;
    host.barValid = (state & ProcessContext::kBarPositionValid) != 0;
    host.barStart = context->barPositionMusic;
    host.signatureValid = (state & ProcessContext::kTimeSigValid) != 0;
    host.numerator = static_cast<uint32_t>(std::max(1, context->timeSigNumerator));
    host.denominator =
        static_cast<uint32_t>(std::max(1, context->timeSigDenominator));
    host.looping = (state & ProcessContext::kCycleActive) != 0 &&
                   (state & ProcessContext::kCycleValid) != 0;
    host.loopStart = context->cycleStartMusic;
    host.loopEnd = context->cycleEndMusic;
  }
  clock_.advance(host, frames, &segment_);
  engine.publishTransport(segment_, host.playing);
  snapshot_ = AudTransportSnapshot{};
  snapshot_.struct_size = sizeof(AudTransportSnapshot);
  snapshot_.capabilities = AUD_TRANSPORT_CAP_TEMPO | AUD_TRANSPORT_CAP_SEEK |
                           AUD_TRANSPORT_CAP_START_STOP |
                           AUD_TRANSPORT_CAP_TIME_SIGNATURE |
                           AUD_TRANSPORT_CAP_LOOP;
  snapshot_.num_segments = 1;
  snapshot_.segments = &segment_;
}

uint32 PLUGIN_API Plugin::getLatencySamples() { return latency_; }

uint32 PLUGIN_API Plugin::getTailSamples() {
  // An editor plays at the outputs and hears the second input while the track
  // is silent, and one that stays plays at any time; the DAW must not stop
  // processing.
  if (settings_.playsSilently()) return kInfiniteTail;
  const uint32_t tail = tail_.load();
  return tail > 0 ? tail : kNoTail;
}

IPlugView* PLUGIN_API Plugin::createView(FIDString name) {
  // Without an editor app the DAW shows its generic view.
  if (name == nullptr || std::strcmp(name, ViewType::kEditor) != 0 ||
      settings_.editor.empty() || engine_ == nullptr) {
    return nullptr;
  }
  return createEditorView(this);
}

tresult PLUGIN_API Plugin::setParamNormalized(ParamID tag, ParamValue value) {
  const tresult result = EditControllerEx1::setParamNormalized(tag, value);
  if (tag == presetParamId()) {
    const int32_t index = presetOf(value);
    isPresetChosen_ = index != preset_.load();
    if (index >= 0) notifyPreset(static_cast<uint32_t>(index));
    return result;
  }
  if (mapping(tag) != nullptr || controlIndex(tag) >= 0) {
    for (PluginObserver* observer : observers_) observer->paramChanged(tag, value);
  }
  return result;
}

// .............................................................................
void Plugin::notifyPreset(uint32_t index) {
  for (PluginObserver* observer : observers_) observer->presetChanged(index);
}

// .............................................................................
void Plugin::addObserver(PluginObserver* observer) {
  observers_.push_back(observer);
}

// .............................................................................
void Plugin::removeObserver(PluginObserver* observer) {
  observers_.erase(std::remove(observers_.begin(), observers_.end(), observer),
                   observers_.end());
}

// .............................................................................
void Plugin::editBegin(uint32_t id, const void* owner) {
  if (openEdits_[owner].insert(id).second) beginEdit(id);
}

// .............................................................................
void Plugin::edit(uint32_t id, double normalized, PluginObserver* origin) {
  EditControllerEx1::setParamNormalized(id, normalized);
  performEdit(id, normalized);
  for (PluginObserver* observer : observers_) {
    if (observer != origin) observer->paramChanged(id, normalized);
  }
}

// .............................................................................
void Plugin::editEnd(uint32_t id, const void* owner) {
  const auto it = openEdits_.find(owner);
  if (it == openEdits_.end() || it->second.erase(id) == 0) return;
  if (it->second.empty()) openEdits_.erase(it);
  endEdit(id);
}

// .............................................................................
void Plugin::endEdits(const void* owner) {
  const auto it = openEdits_.find(owner);
  if (it == openEdits_.end()) return;
  const std::set<uint32_t> ids = it->second;
  openEdits_.erase(it);
  for (const uint32_t id : ids) endEdit(id);
}

// .............................................................................
void Plugin::selectPreset(uint32_t index, PluginObserver* origin) {
  const size_t count = settings_.presets.size();
  if (engine_ == nullptr || index >= count) return;
  const double normalized =
      count > 1 ? static_cast<double>(index) / static_cast<double>(count - 1) : 0;
  isPresetChosen_ = false;
  preset_.store(static_cast<int32_t>(index));
  engine_->requestPreset(index);
  // The DAW records the choice like a program change of its own.
  EditControllerEx1::setParamNormalized(presetParamId(), normalized);
  beginEdit(presetParamId());
  performEdit(presetParamId(), normalized);
  endEdit(presetParamId());
  for (PluginObserver* observer : observers_) {
    if (observer != origin) observer->presetChanged(index);
  }
}

// .............................................................................
void Plugin::connectEditor(const void* owner, int64_t version, EditorSender send,
                           EditorSender sendAtOnce) {
  if (engine_ == nullptr) return;
  if (owner != editorOwner_) disconnectEditor(editorOwner_);
  editorOwner_ = owner;
  if (version < kGraphProtocolVersion) return;
  if (session_ == nullptr) {
    sessionAlive_ = std::make_shared<bool>(true);
    session_ = std::make_unique<GraphSession>(
        *engine_,
        [alive = sessionAlive_, send = std::move(send),
         sendAtOnce = std::move(sendAtOnce)](aud::Json json) {
          const aud::Json* type = json.find("type");
          if (type != nullptr && type->string == "remoteMidi") {
            sendAtOnce(std::move(json), false);
            return;
          }
          const bool droppable = type != nullptr && type->string == "transport";
          postToUi(alive, [send, droppable, json = std::move(json)] {
            send(json, droppable);
          });
        });
    // What its MIDI lost, for an editor that knows the message.
    if (version >= kPortsProtocolVersion) session_->watchMidi(&editorMidi_);
    if (version >= kInputsProtocolVersion && settings_.inputs > 0) {
      session_->watchInputs(&inputsOn_);
    }
  }
  session_->setHearsTransport(true);
}

// .............................................................................
void Plugin::hideEditor() {
  if (session_ != nullptr) session_->setHearsTransport(false);
}

// .............................................................................
void Plugin::disconnectEditor(const void* owner) {
  if (owner != editorOwner_) return;
  editorOwner_ = nullptr;
  if (sessionAlive_ != nullptr) *sessionAlive_ = false;
  session_.reset();
  editorMidi_.release();
}

// .............................................................................
bool Plugin::editorMessage(const void* owner, const aud::Json& message) {
  const aud::Json* type = message.find("type");
  if (type == nullptr || !type->isString()) return false;
  const std::string& kind = type->string;
  if (kind == "settings") {
    // The settings of the instance, kept with the project (ticket 38).
    const aud::Json* settings = message.find("settings");
    if (settings != nullptr && settings->isString() &&
        !setEditorSettings(settings->string)) {
      logError("The editor's settings are too long");
    }
    return true;
  }
  if (kind != "graph" && kind != "midi" && kind != "portNames" &&
      kind != "portRetrigger") {
    return false;
  }
  // Nobody would end the notes of another one.
  if (owner != editorOwner_ || engine_ == nullptr) return true;
  if (kind == "graph") {
    if (session_ != nullptr) session_->receive(message);
  } else if (kind == "midi") {
    editorMidi(message);
  } else if (kind == "portRetrigger") {
    editorPortRetrigger(message);
  } else {
    editorPortNames(message);
  }
  return true;
}

// MIDI 1.0 bytes the editor played: their channel voice messages play with the
// next block, or at the sample position `at` of the graph, and leave through the
// event output, so that a MIDI track records them; with `hostOnly` they only
// leave, with a `port` from 1 on they only leave at that further output, where a
// `source` plays by its rules (EditorMidi).
void Plugin::editorMidi(const aud::Json& message) {
  const std::optional<std::vector<uint8_t>> bytes = midiBytesOf(message);
  if (!bytes) return;
  uint32_t port = 0;
  if (const aud::Json* named = message.find("port"); named != nullptr && !named->isNull()) {
    // What names no output of the instance is refused, not played elsewhere.
    constexpr uint32_t kNoPort = std::numeric_limits<uint32_t>::max();
    port = static_cast<uint32_t>(
        integerIn(message, "port", 1, kMaxMidiPorts).value_or(kNoPort));
  }
  std::optional<uint32_t> source;
  if (const aud::Json* named = message.find("source");
      named != nullptr && !named->isNull()) {
    // What is no source of an output is refused there.
    source = static_cast<uint32_t>(
        integerIn(message, "source", 0, EditorMidi::kSources - 1)
            .value_or(EditorMidi::kSources));
  }
  const bool isTaken = editorMidi_.play(
      *bytes,
      integerIn(message, "at", std::numeric_limits<int64_t>::min(),
                std::numeric_limits<int64_t>::max()),
      isTrue(message, "hostOnly"), engine_->samplePosition(), sampleRate_, port,
      source);
  const int64_t now = aud_clock_now_ns();
  if (!isTaken && now - midiLoggedNs_ >= kMidiLogPeriodNs) {
    midiLoggedNs_ = now;
    logError("The editor's MIDI overflowed");
  }
#if _WIN32
  // A test that sets AUD_VST3_LOG gets every message the editor played.
  if (!logFile().empty()) {
    std::string text = "Instance " + std::to_string(instance_) + " MIDI";
    char hex[4];
    for (const uint8_t byte : *bytes) {
      std::snprintf(hex, sizeof(hex), " %02x", byte);
      text += hex;
    }
    logInfo(text);
  }
#endif
}

void Plugin::editorPortNames(const aud::Json& message) {
  const std::optional<std::vector<std::string>> names = namesOf(message);
  if (!names) {
    logError("The editor's port names are no list of texts");
    return;
  }
  bool changed = false;
  std::string error;
  if (!ports_->set(*names, &changed, &error)) {
    logError("The editor's port names are refused: " + error);
    return;
  }
  if (!changed) return;
  applyPortNames();
  announcePortNames();
}

// The channels on which a note on of a tone that sounds strikes it again at a
// further output, for what its sources play.
void Plugin::editorPortRetrigger(const aud::Json& message) {
  const std::optional<int64_t> port = integerIn(message, "port", 1, kMaxMidiPorts);
  const std::optional<int64_t> channels = integerIn(message, "channels", 0, 0xFFFF);
  if (!port || !channels ||
      !editorMidi_.setRetrigger(static_cast<uint32_t>(*port),
                                static_cast<uint16_t>(*channels))) {
    logError("The editor set how an output strikes again, which was refused");
  }
}

void Plugin::describe(aud::Json* welcome) const {
  welcome->set("midiPorts", aud::Json::ofNumber(settings_.midiPorts));
  welcome->set("mergesSources", aud::Json::ofBool(true));
  welcome->set("hasRemoteInput", aud::Json::ofBool(!settings_.remoteInput.empty()));
  welcome->set("editorStays", aud::Json::ofBool(settings_.keepsEditor));
  welcome->set("audioInputs", aud::Json::ofNumber(settings_.inputs));
  welcome->set("audioInputsOn",
               audioInputsOn(inputsOn_.load(std::memory_order_relaxed)));
}

void Plugin::applyPortNames() {
  BusList* outputs = getBusList(kEvent, kOutput);
  if (outputs == nullptr) return;
  for (uint32_t port = 1; port <= ports_->count() && port < outputs->size(); ++port) {
    (*outputs)[port]->setName(utf16(ports_->name(port)));
  }
}

void Plugin::announcePortNames() {
  IComponentHandler* handler = getComponentHandler();
  if (handler == nullptr) return;
  handler->restartComponent(kIoTitlesChanged);
  // The DAW offers to save the project with them.
  if (FUnknownPtr<IComponentHandler2> handler2(handler); handler2) {
    handler2->setDirty(true);
  }
}

tresult PLUGIN_API Plugin::getMidiControllerAssignment(int32 busIndex,
                                                       int16 channel,
                                                       CtrlNumber controller,
                                                       ParamID& id) {
  // The first input, and the second one where it is.
  if (busIndex < 0 || static_cast<uint32_t>(busIndex) >= kMidiParamBuses ||
      channel < 0 || channel >= static_cast<int16>(kMidiChannels) ||
      controller < 0 || controller >= static_cast<CtrlNumber>(kMidiControllers)) {
    return kResultFalse;
  }
  const uint32_t bus = static_cast<uint32_t>(busIndex);
  if (!hasMidiParam(bus, static_cast<uint32_t>(channel),
                    static_cast<uint32_t>(controller))) {
    return kResultFalse;
  }
  id = midiParamId(static_cast<uint32_t>(channel),
                   static_cast<uint32_t>(controller), bus);
  return kResultTrue;
}

}  // namespace aud_vst3

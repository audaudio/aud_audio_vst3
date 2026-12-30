// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// What the test hosts of this repo need of a plugin: one of its classes, an
// instance of it with component and controller, the names of its buses and a
// handler that counts its announcements. Written against the hosting classes
// of the SDK only, so it builds on every platform.

#ifndef AUD_VST3_TEST_INSTANCE_HPP
#define AUD_VST3_TEST_INSTANCE_HPP

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "public.sdk/source/vst/hosting/module.h"

namespace aud_vst3_test {

// .............................................................................
// Returns `text` with a question mark for each character beyond ASCII.
inline std::string utf8(const Steinberg::Vst::String128 text) {
  std::string out;
  for (int i = 0; i < 128 && text[i] != 0; ++i) {
    out.push_back(text[i] < 128 ? static_cast<char>(text[i]) : '?');
  }
  return out;
}

// .............................................................................
// Returns the audio effect class of `infos` named `name`, the first one when
// `name` is empty, null when there is none.
inline const VST3::Hosting::ClassInfo* audioClass(
    const std::vector<VST3::Hosting::ClassInfo>& infos, const std::string& name = {}) {
  for (const auto& info : infos) {
    if (info.category() != kVstAudioEffectClass) continue;
    if (name.empty() || info.name() == name) return &info;
  }
  return nullptr;
}

// #############################################################################
// Counts the announcements of a plugin by their flags; they may come on any
// thread.
class Handler : public Steinberg::Vst::IComponentHandler {
 public:
  Steinberg::tresult PLUGIN_API beginEdit(Steinberg::Vst::ParamID) SMTG_OVERRIDE {
    return Steinberg::kResultOk;
  }
  Steinberg::tresult PLUGIN_API performEdit(Steinberg::Vst::ParamID,
                                            Steinberg::Vst::ParamValue) SMTG_OVERRIDE {
    return Steinberg::kResultOk;
  }
  Steinberg::tresult PLUGIN_API endEdit(Steinberg::Vst::ParamID) SMTG_OVERRIDE {
    return Steinberg::kResultOk;
  }
  Steinberg::tresult PLUGIN_API restartComponent(Steinberg::int32 flags) SMTG_OVERRIDE {
    if (flags & Steinberg::Vst::kIoTitlesChanged) ++titles;
    return Steinberg::kResultOk;
  }
  Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid,
                                               void** obj) SMTG_OVERRIDE {
    QUERY_INTERFACE(iid, obj, Steinberg::FUnknown::iid, IComponentHandler)
    QUERY_INTERFACE(iid, obj, IComponentHandler::iid, IComponentHandler)
    *obj = nullptr;
    return Steinberg::kNoInterface;
  }
  Steinberg::uint32 PLUGIN_API addRef() SMTG_OVERRIDE { return 1; }
  Steinberg::uint32 PLUGIN_API release() SMTG_OVERRIDE { return 1; }

  // The announcements of new bus titles so far.
  std::atomic<int> titles{0};
};

// #############################################################################
// One instance of a class: component and controller, which is the same
// object for a single component.
struct Instance {
  // Creates the class `info` of `factory` and initializes it with `host`; its
  // announcements go to `handler`. Ends the process with 100 when the class
  // does not initialize.
  Instance(const VST3::Hosting::ClassInfo& info, const VST3::Hosting::PluginFactory& factory,
           Steinberg::FUnknown* host, Steinberg::Vst::IComponentHandler* handler) {
    component = factory.createInstance<Steinberg::Vst::IComponent>(info.ID());
    if (!component || component->initialize(host) != Steinberg::kResultOk) {
      std::printf("FAIL the class does not initialize\n");
      std::exit(100);
    }
    controller = Steinberg::FUnknownPtr<Steinberg::Vst::IEditController>(component);
    if (controller) controller->setComponentHandler(handler);
    processor = Steinberg::FUnknownPtr<Steinberg::Vst::IAudioProcessor>(component);
  }

  ~Instance() {
    if (controller) controller->setComponentHandler(nullptr);
    component->terminate();
  }

  // ...........................................................................
  // Returns the names of the buses of `type` in `dir`.
  std::vector<std::string> names(Steinberg::Vst::MediaType type,
                                 Steinberg::Vst::BusDirection dir) const {
    std::vector<std::string> out;
    for (Steinberg::int32 i = 0; i < component->getBusCount(type, dir); ++i) {
      Steinberg::Vst::BusInfo info{};
      component->getBusInfo(type, dir, i, info);
      out.push_back(utf8(info.name));
    }
    return out;
  }

  Steinberg::IPtr<Steinberg::Vst::IComponent> component;
  Steinberg::IPtr<Steinberg::Vst::IEditController> controller;
  Steinberg::IPtr<Steinberg::Vst::IAudioProcessor> processor;
};

}  // namespace aud_vst3_test

#endif  // AUD_VST3_TEST_INSTANCE_HPP

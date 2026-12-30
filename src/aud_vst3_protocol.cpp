// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

#include "aud_vst3_protocol.hpp"

#include <utility>

#include "aud_vst3_plugin.hpp"
#include "aud_vst3_socket.hpp"

namespace aud_vst3 {

using aud::Json;

namespace {

// The most MIDI bytes one message of the editor may carry.
constexpr size_t kMaxMidiBytes = 4096;

// The parameters the DAW sees: one AudShellParam with the current value each.
Json paramsOf(Plugin& plugin) {
  Json params = Json::ofArray();
  Engine* engine = plugin.engine();
  if (engine == nullptr) return params;
  for (const ShellParam& shellParam : plugin.settings().params) {
    const EngineParam* p = engine->param(shellParam.id);
    const ParamMapping* m = plugin.mapping(shellParam.id);
    if (p == nullptr || m == nullptr) continue;
    Json param = Json::ofObject();
    param.set("id", number(p->id));
    param.set("nodeId", Json::ofString(p->nodeId));
    param.set("paramId", Json::ofString(p->paramId));
    param.set("node", number(p->node));
    param.set("index", number(p->index));
    param.set("name", Json::ofString(shellParam.name));
    param.set("unit", Json::ofString(p->unit));
    param.set("min", number(p->min));
    param.set("max", number(p->max));
    param.set("default", number(p->defaultValue));
    param.set("value", number(m->toPlain(plugin.normalized(p->id))));
    param.set("logarithmic", Json::ofBool(m->logarithmic));
    param.set("steps", number(m->steps));
    params.push(std::move(param));
  }
  return params;
}

Json presetsOf(const Plugin& plugin) {
  Json presets = Json::ofArray();
  for (const ShellPreset& preset : plugin.settings().presets) {
    Json entry = Json::ofObject();
    entry.set("id", Json::ofString(preset.id));
    entry.set("name", Json::ofString(preset.name));
    presets.push(std::move(entry));
  }
  return presets;
}

}  // namespace

// #############################################################################
Json message(const char* type) {
  Json json = Json::ofObject();
  json.set("type", Json::ofString(type));
  return json;
}

// #############################################################################
Json number(double value) { return Json::ofNumber(value); }

// #############################################################################
std::optional<int64_t> integerIn(const Json& json, const char* key, int64_t min,
                                 int64_t max) {
  const Json* value = json.find(key);
  if (value == nullptr || !value->isInteger()) return std::nullopt;
  const int64_t integer = value->integer();
  if (integer < min || integer > max) return std::nullopt;
  return integer;
}

// #############################################################################
bool isTrue(const Json& json, const char* key) {
  const Json* value = json.find(key);
  return value != nullptr && value->isBool() && value->boolean;
}

// #############################################################################
std::optional<std::vector<uint8_t>> midiBytesOf(const Json& json) {
  const Json* bytes = json.find("bytes");
  if (bytes == nullptr || !bytes->isArray() || bytes->array.size() > kMaxMidiBytes) {
    return std::nullopt;
  }
  std::vector<uint8_t> midi;
  midi.reserve(bytes->array.size());
  for (const Json& byte : bytes->array) {
    if (!byte.isInteger() || byte.integer() < 0 || byte.integer() > 255) {
      return std::nullopt;
    }
    midi.push_back(static_cast<uint8_t>(byte.integer()));
  }
  return midi;
}

// #############################################################################
std::optional<Json> paramMessage(const Plugin& plugin, uint32_t id,
                                 double normalized) {
  const ParamMapping* m = plugin.mapping(id);
  if (m == nullptr) return std::nullopt;
  Json json = message("param");
  json.set("id", number(id));
  json.set("value", number(m->toPlain(normalized)));
  return json;
}

// #############################################################################
Json presetMessage(uint32_t index) {
  Json json = message("preset");
  json.set("index", number(index));
  return json;
}

// #############################################################################
std::optional<std::vector<std::string>> namesOf(const Json& json) {
  const Json* names = json.find("names");
  if (names == nullptr || !names->isArray()) return std::nullopt;
  std::vector<std::string> result;
  for (const Json& name : names->array) {
    if (!name.isString()) return std::nullopt;
    result.push_back(name.string);
  }
  return result;
}

// #############################################################################
Json welcomeOf(Plugin& plugin, const Json* place) {
  const Settings& settings = plugin.settings();
  Json welcome = message("welcome");
  welcome.set("name", Json::ofString(settings.name));
  welcome.set("version", number(kProtocolVersion));
  welcome.set("params", paramsOf(plugin));
  welcome.set("presets", presetsOf(plugin));
  welcome.set("preset", number(plugin.preset()));
  welcome.set("settings", Json::ofString(plugin.editorSettings()));
  welcome.set("midiPorts", number(settings.midiPorts));
  welcome.set("hasRemoteInput", Json::ofBool(!settings.remoteInput.empty()));
  welcome.set("editorStays", Json::ofBool(settings.keepsEditor));
  const std::pair<const char*, double> geometry[] = {
      {"width", settings.editorWidth}, {"height", settings.editorHeight}, {"scale", 1}};
  for (const auto& [key, fallback] : geometry) {
    const Json* value = place != nullptr ? place->find(key) : nullptr;
    welcome.set(key, number(value != nullptr ? value->number : fallback));
  }
  return welcome;
}

// #############################################################################
std::function<void(Json message, bool droppable)> sendAtOnceTo(
    const std::shared_ptr<SocketServer>& server, uint32_t instance) {
  return [weak = std::weak_ptr<SocketServer>(server), instance](Json json,
                                                                bool droppable) {
    // Its owner may let go of it meanwhile, on the UI thread: the server ends
    // here then.
    const std::shared_ptr<SocketServer> held = weak.lock();
    if (held == nullptr) return;
    json.set("instance", number(instance));
    held->send(json, droppable);
  };
}

}  // namespace aud_vst3

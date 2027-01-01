// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The messages between the shell and its editor, as JSON (AudShellMessage of
// aud_audio_plugin): what the editors of macOS and Windows share.

#ifndef AUD_VST3_PROTOCOL_HPP
#define AUD_VST3_PROTOCOL_HPP

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "aud_json.hpp"

namespace aud_vst3 {

class Plugin;
class SocketServer;

// #############################################################################
// The version of the shell protocol (audShellProtocolVersion).
constexpr int kProtocolVersion = 7;

// #############################################################################
// A message with its type.
aud::Json message(const char* type);

// #############################################################################
aud::Json number(double value);

// #############################################################################
// The member `key` of `json` if it is an integer from `min` to `max`. The
// editor is another process: none of its numbers is cast unchecked.
std::optional<int64_t> integerIn(const aud::Json& json, const char* key,
                                 int64_t min, int64_t max);

// #############################################################################
// The member `key` of `json` if it is true.
bool isTrue(const aud::Json& json, const char* key);

// #############################################################################
// The MIDI bytes of a message `midi`; none when they are no list of bytes, or
// too many for one message.
std::optional<std::vector<uint8_t>> midiBytesOf(const aud::Json& json);

// #############################################################################
// What an editor hears of the DAW: a parameter with its plain value, none for one
// the DAW does not see, and the preset that plays.
std::optional<aud::Json> paramMessage(const Plugin& plugin, uint32_t id,
                                      double normalized);
aud::Json presetMessage(uint32_t index);

// #############################################################################
// The names of a message `portNames`; none when they are no list of texts.
std::optional<std::vector<std::string>> namesOf(const aud::Json& json);

// #############################################################################
// [UI thread] The welcome of an instance: the version, the parameters the DAW
// sees with their values, the presets, the settings of the editor, the MIDI ports,
// the audio inputs, and the size and scale of its view, `place` (a message `place`),
// or without one the size of the settings.
aud::Json welcomeOf(Plugin& plugin, const aud::Json* place);

// #############################################################################
// What sends messages of `instance` to the editor of `server` from any thread,
// for Plugin::connectEditor(). It does nothing any more once the owner of the
// server has let go of it.
std::function<void(aud::Json message, bool droppable)> sendAtOnceTo(
    const std::shared_ptr<SocketServer>& server, uint32_t instance);

}  // namespace aud_vst3

#endif  // AUD_VST3_PROTOCOL_HPP

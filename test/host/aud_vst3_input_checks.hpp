// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The checks of the audio inputs of a plugin, written once against the interfaces of
// the SDK; a host of each platform runs them, as those of aud_vst3_port_checks.hpp.
//
// On the plugin of test/host/inputs, whose graph gives each of its sixteen inputs a
// level of its own (runInputChecks):
//
// - inputs: sixteen auxiliary stereo buses "Input 01" to "Input 16", all off, and the
//   arrangements a DAW may set
// - inputTones: a tone of its own frequency at each input comes out of the bus with
//   the same number and of no other, the left and the right channel each
// - inputSwitch: only the inputs that are on are heard. The others are silence, whether
//   the DAW brings no buffers, fewer buses or audio there, and it gets no error
// - inputEditor: the editor test/host/input_editor.dart hears with its welcome which
//   inputs are on, and again after the DAW switched them, once or twice for sixteen
//   switches in a row
// - inputTakes: every note the editor plays at the output k comes back as a tone at the
//   input k, where its two recorders take it, and one at "MIDI Out" at the input 1. The
//   files are read by test/host/read_takes.dart, which scripts/host.js starts behind the
//   host
//
// runOlderEditorCheck: an editor of version 6 of the protocol hears none of it.
//
// On the plugin of test/host/graph with another number of inputs (runProjectChecks):
//
// - project: a state the plugin saved while it had one input plays with the number it
//   has now, with the audio of input 1 where it was; restored again while it plays, it
//   changes nothing
//
// writeProject() writes such a state.

#ifndef AUD_VST3_INPUT_CHECKS_HPP
#define AUD_VST3_INPUT_CHECKS_HPP

#include <string>
#include <vector>

#include "aud_vst3_check_tools.hpp"

namespace aud_vst3_test {

// #############################################################################
// Runs the checks of the inputs on the plugin `bundle`, whose editor prints into
// `log`; the number of failures.
int runInputChecks(const std::string& bundle, const std::string& log,
                   const CheckPlatform& platform);

// #############################################################################
// Runs the check with an editor that says hello with version 6; the number of
// failures.
int runOlderEditorCheck(const std::string& bundle, const std::string& log,
                        const CheckPlatform& platform);

// #############################################################################
// Runs the checks of the project in the file `state`; the number of failures.
int runProjectChecks(const std::string& bundle, const std::string& state);

// #############################################################################
// Writes the state of the plugin `bundle` into the file `state` after its editor
// test/host/project_editor.dart, which prints into `log`, has changed the graph; the
// number of failures.
int writeProject(const std::string& bundle, const std::string& log,
                 const std::string& state, const CheckPlatform& platform);

// #############################################################################
// Runs what the arguments of a host ask for, and returns the number of failures; -1
// when they name none of these runs:
//
//   <bundle.vst3> --inputs <log>                   runInputChecks
//   <bundle.vst3> --older-editor <log>             runOlderEditorCheck
//   <bundle.vst3> --project <state>                runProjectChecks
//   <bundle.vst3> --write-project <log> <state>    writeProject
int runInputs(const std::vector<std::string>& args, const CheckPlatform& platform);

}  // namespace aud_vst3_test

#endif  // AUD_VST3_INPUT_CHECKS_HPP

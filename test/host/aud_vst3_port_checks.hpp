// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The checks of the MIDI outputs and the second input of a plugin, written
// once against the interfaces of the SDK; a host of each platform runs them
// and gives them what only it has: the messages of its UI thread and a window
// for the view. The plugin is the one of test/host/ports, its editor
// test/host/port_editor.dart, which prints what it did into the log the
// checks read.
//
// - ports: 65 event outputs and two event inputs under their names
// - portNames: the editor names the outputs, the host hears of it once
// - portNotes: notes, controllers, pressure and bend leave at their output and
//   frame and nowhere else, and the audio stays silent
// - remote: what arrives at the second input reaches the editor with its
//   frame, a note at "MIDI In" does not; the way there and back is measured
// - portMerge: a tone two sources play at one output is one note there, from
//   the first note on to the last note off, each at its frame
// - portRoom: 100 timed controllers at each output and none refused; what is
//   beyond the room is counted, and the editor hears the count
// - portHeld: an editor that goes ends the notes it holds at its outputs
// - portState: a state keeps the names for an instance without an editor

#ifndef AUD_VST3_PORT_CHECKS_HPP
#define AUD_VST3_PORT_CHECKS_HPP

#include <functional>
#include <string>

#include "pluginterfaces/gui/iplugview.h"

namespace aud_vst3_test {

// #############################################################################
// What the host of a platform does for the checks.
struct PortPlatform {
  // Runs the messages of the UI thread for `ms` milliseconds.
  std::function<void(int ms)> pump;
  // Shows `view` in a window nobody sees; false when it refuses.
  std::function<bool(Steinberg::IPlugView* view)> attach;
  // Takes `view` out of its window again.
  std::function<void(Steinberg::IPlugView* view)> detach;
  // How long an editor lives on without a view, in milliseconds.
  int warmMs = 0;
};

// #############################################################################
// Runs the checks on the plugin `bundle`, whose editor prints into `log`; the
// number of failures.
int runPortChecks(const std::string& bundle, const std::string& log,
                  const PortPlatform& platform);

}  // namespace aud_vst3_test

#endif  // AUD_VST3_PORT_CHECKS_HPP

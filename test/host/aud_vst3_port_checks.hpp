// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The checks of the MIDI outputs and the second MIDI input of the shell, against
// the interfaces of the VST3 SDK alone: the host of macOS (aud_vst3_host.mm) and
// that of Windows (aud_vst3_host_win.cpp) run the same ones, with the plugin of
// test/host/ports and its editor (port_editor.dart).

#ifndef AUD_VST3_PORT_CHECKS_HPP
#define AUD_VST3_PORT_CHECKS_HPP

#include <cstdint>
#include <functional>
#include <string>

#include "pluginterfaces/gui/iplugview.h"
#include "public.sdk/source/vst/hosting/module.h"

// #############################################################################
// What a platform does for the checks.
struct PortHost {
  // ...........................................................................
  // The class of the plugin, and what it is created with.
  VST3::Hosting::PluginFactory* factory = nullptr;
  VST3::UID cid;
  Steinberg::FUnknown* host = nullptr;

  // ...........................................................................
  // The file AUD_VST3_LOG names, into which the editor prints.
  std::string log;

  // ...........................................................................
  // Attaches a view to a window; false when it does not take one. detach() takes
  // the view and the window away.
  std::function<bool(Steinberg::IPlugView* view)> attach;
  std::function<void()> detach;

  // ...........................................................................
  // Runs the UI thread for some seconds.
  std::function<void(double seconds)> pump;

  // ...........................................................................
  // Gives the calling thread the scheduling of an audio thread whose blocks take
  // `period` seconds.
  std::function<void(double period)> becomeRealtime;

  // ...........................................................................
  // Whether the process `pid` runs.
  std::function<bool(int64_t pid)> isRunning;

  // ...........................................................................
  // Whether an editor has to leave the window of a view before it goes, as on
  // Windows, where it is a child of it.
  bool sharesWindows = false;

  // ...........................................................................
  // Prints the outcome of a check; `detail` is JSON without its braces.
  std::function<void(const std::string& check, bool ok, const std::string& detail)>
      report;
};

// #############################################################################
// Runs all checks.
void checkPorts(const PortHost& host);

// #############################################################################
// Runs the checks of an editor that stays without a view, with the same plugin
// whose "editorLifetime" is "instance".
void checkStays(const PortHost& host);

// #############################################################################
// Starts an editor without a view and never returns: the caller ends the host by
// force and looks for what is left.
void hangWithEditor(const PortHost& host);

#endif  // AUD_VST3_PORT_CHECKS_HPP

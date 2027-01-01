// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The test host of Windows: it runs the checks of aud_vst3_port_checks.cpp, those of
// aud_vst3_input_checks.cpp or those of aud_vst3_stay_checks.cpp on a plugin. Its main
// thread is the UI thread of the plugin, whose messages it pumps; the view goes into a
// window nobody sees. scripts/host.js --ports, --inputs and --stays build it;
// --stays-hang starts an editor without a view and waits to be ended.
//
//   aud_vst3_host_win <bundle.vst3> --ports|--stays|--stays-hang <log>
//   aud_vst3_host_win <bundle.vst3> and the runs of aud_vst3_input_checks.hpp

#include <windows.h>
// Not part of a lean windows.h.
#include <timeapi.h>

#include <chrono>
#include <cstdio>
#include <string>

#include "pluginterfaces/gui/iplugview.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"

#include "aud_vst3_input_checks.hpp"
#include "aud_vst3_port_checks.hpp"
#include "aud_vst3_stay_checks.hpp"
#include "aud_vst3_test_instance.hpp"

namespace {

HWND window = nullptr;

// Runs the messages of this thread for `ms` milliseconds.
void pump(int ms) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  for (;;) {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        end - std::chrono::steady_clock::now());
    if (left.count() <= 0) return;
    MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(left.count()),
                              QS_ALLINPUT);
  }
}

HWND makeWindow() {
  WNDCLASSW windowClass{};
  windowClass.lpfnWndProc = DefWindowProcW;
  windowClass.hInstance = GetModuleHandleW(nullptr);
  windowClass.lpszClassName = L"AudVst3TestHost";
  RegisterClassW(&windowClass);
  // A window of a DAW, which nobody sees here.
  return CreateWindowExW(0, windowClass.lpszClassName, L"Aud VST3 test host",
                         WS_OVERLAPPEDWINDOW, 0, 0, 1024, 640, nullptr, nullptr,
                         windowClass.hInstance, nullptr);
}

bool attach(Steinberg::IPlugView* view) {
  return view->isPlatformTypeSupported(Steinberg::kPlatformTypeHWND) ==
             Steinberg::kResultTrue &&
         view->attached(window, Steinberg::kPlatformTypeHWND) == Steinberg::kResultTrue;
}

bool isRunning(int64_t pid) {
  if (pid <= 0) return false;
  const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
  if (process == nullptr) return false;
  const bool runs = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
  CloseHandle(process);
  return runs;
}

// Runs `run`, one of the runs of aud_vst3_stay_checks.hpp, on the plugin
// `bundle`; the number of failures.
int runStays(const std::string& bundle, const std::string& log,
             void (*run)(const StayHost&)) {
  std::string error;
  auto module = VST3::Hosting::Module::create(bundle, error);
  if (!module) {
    std::printf("FAIL the bundle does not load: %s\n", error.c_str());
    return 100;
  }
  auto factory = module->getFactory();
  const auto infos = factory.classInfos();
  const VST3::Hosting::ClassInfo* chosen = aud_vst3_test::audioClass(infos);
  if (chosen == nullptr) {
    std::printf("FAIL the bundle has no plugin\n");
    return 100;
  }
  Steinberg::Vst::HostApplication application;
  Steinberg::IPlugView* shown = nullptr;
  int failures = 0;
  StayHost checks;
  checks.factory = &factory;
  checks.cid = chosen->ID();
  checks.host = static_cast<Steinberg::Vst::IHostApplication*>(&application);
  checks.log = log;
  checks.attach = [&](Steinberg::IPlugView* view) {
    shown = view;
    return attach(view);
  };
  checks.detach = [&] {
    if (shown != nullptr) shown->removed();
    shown = nullptr;
  };
  checks.pump = [](double seconds) { pump(static_cast<int>(seconds * 1000)); };
  checks.becomeRealtime = [](double) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  };
  checks.isRunning = isRunning;
  checks.sharesWindows = true;
  checks.report = [&](const std::string& check, bool ok, const std::string& detail) {
    std::printf("{\"check\":\"%s\",\"ok\":%s%s%s}\n", check.c_str(),
                ok ? "true" : "false", detail.empty() ? "" : ",", detail.c_str());
    std::fflush(stdout);
    if (!ok) ++failures;
  };
  // A thread that sleeps for a block needs a finer clock than the 15.6 ms of the
  // default.
  timeBeginPeriod(1);
  run(checks);
  timeEndPeriod(1);
  return failures;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string mode = argc >= 4 ? argv[2] : "";
  window = makeWindow();
  if (window == nullptr) {
    std::printf("FAIL no window: %lu\n", GetLastError());
    return 100;
  }
  aud_vst3_test::CheckPlatform platform;
  platform.pump = pump;
  platform.attach = attach;
  platform.detach = [](Steinberg::IPlugView* view) { view->removed(); };
  int failures = aud_vst3_test::runInputs({argv + 1, argv + argc}, platform);
  if (mode == "--ports") {
    failures = aud_vst3_test::runPortChecks(argv[1], argv[3], platform);
  } else if (mode == "--stays" || mode == "--stays-hang") {
    failures = runStays(argv[1], argv[3], mode == "--stays" ? checkStays : hangWithEditor);
  }
  DestroyWindow(window);
  if (failures < 0) {
    std::printf("usage: aud_vst3_host_win <bundle.vst3> --ports|--stays|--stays-hang|"
                "--inputs|--older-editor <log>, --project <state> or --write-project <log> "
                "<state>\n");
    return 100;
  }
  std::printf(failures == 0 ? "passed\n" : "%d failed\n", failures);
  return failures;
}

// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The test host of the shell on Windows: a small one, for the checks both
// platforms share (aud_vst3_port_checks.hpp). It loads the DLL of a bundle with
// the module code of the VST3 SDK, makes a window nobody sees for the view of the
// editor and pumps its messages while a thread renders. The checks of the
// editor's frames are those of the host of macOS (aud_vst3_host.mm).
//
//   aud_vst3_host <bundle.vst3> --ports|--stays|--stays-hang <log>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// Not part of the lean windows.h.
#include <timeapi.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"

#include "aud_vst3_port_checks.hpp"

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

int failures = 0;

void report(const std::string& check, bool ok, const std::string& detail) {
  std::printf("{\"check\":\"%s\",\"ok\":%s%s%s}\n", check.c_str(),
              ok ? "true" : "false", detail.empty() ? "" : ",", detail.c_str());
  std::fflush(stdout);
  if (!ok) failures += 1;
}

// Runs the messages of this thread for `seconds`; those that wait at least.
void pump(double seconds) {
  LARGE_INTEGER frequency{};
  LARGE_INTEGER start{};
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&start);
  for (;;) {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double left = seconds - static_cast<double>(now.QuadPart - start.QuadPart) /
                                      static_cast<double>(frequency.QuadPart);
    if (left <= 0) return;
    // Until a message comes or the time is over.
    const DWORD wait = static_cast<DWORD>(left * 1000) + 1;
    MsgWaitForMultipleObjects(0, nullptr, FALSE, wait < 20 ? wait : 20, QS_ALLINPUT);
  }
}

// The window of the view, which never shows.
HWND makeWindow(int width, int height) {
  static ATOM windowClass = 0;
  if (windowClass == 0) {
    WNDCLASSEXW info{};
    info.cbSize = sizeof(info);
    info.lpfnWndProc = DefWindowProcW;
    info.hInstance = GetModuleHandleW(nullptr);
    info.lpszClassName = L"AudVst3Host";
    windowClass = RegisterClassExW(&info);
  }
  return CreateWindowExW(0, L"AudVst3Host", L"aud_vst3_host", WS_OVERLAPPEDWINDOW, 0,
                         0, width, height, nullptr, nullptr, GetModuleHandleW(nullptr),
                         nullptr);
}

}  // namespace

int main(int argc, char** argv) {
  void (*run)(const PortHost&) = nullptr;
  if (argc == 4 && std::strcmp(argv[2], "--ports") == 0) run = checkPorts;
  if (argc == 4 && std::strcmp(argv[2], "--stays") == 0) run = checkStays;
  if (argc == 4 && std::strcmp(argv[2], "--stays-hang") == 0) run = hangWithEditor;
  if (run == nullptr) {
    std::fprintf(stderr,
                 "usage: aud_vst3_host <bundle.vst3> --ports|--stays|--stays-hang <log>\n");
    return 2;
  }
  std::string error;
  auto module = VST3::Hosting::Module::create(argv[1], error);
  if (!module) {
    std::fprintf(stderr, "%s\n", error.c_str());
    report("load", false, "");
    return 1;
  }
  auto factory = module->getFactory();
  IPtr<HostApplication> application = owned(new HostApplication());
  HWND window = nullptr;
  IPlugView* shown = nullptr;
  PortHost checks;
  checks.factory = &factory;
  checks.host = static_cast<IHostApplication*>(application.get());
  checks.log = argv[3];
  bool isFound = false;
  for (const auto& info : factory.classInfos()) {
    if (info.category() != kVstAudioEffectClass) continue;
    checks.cid = info.ID();
    isFound = true;
    break;
  }
  if (!isFound) {
    report("load", false, "");
    return 1;
  }
  checks.attach = [&](IPlugView* view) {
    ViewRect size{};
    view->getSize(&size);
    window = makeWindow(size.getWidth(), size.getHeight());
    shown = view;
    return window != nullptr && view->attached(window, kPlatformTypeHWND) == kResultTrue;
  };
  checks.detach = [&] {
    if (shown != nullptr) shown->removed();
    shown = nullptr;
    if (window != nullptr) DestroyWindow(window);
    window = nullptr;
  };
  checks.pump = pump;
  checks.becomeRealtime = [](double) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  };
  checks.isRunning = [](int64_t pid) {
    const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) return false;
    const bool isRunning = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return isRunning;
  };
  checks.sharesWindows = true;
  checks.report = report;
  // A thread that sleeps for a block needs a finer clock than the 15.6 ms of the
  // default.
  timeBeginPeriod(1);
  run(checks);
  timeEndPeriod(1);
  return failures == 0 ? 0 : 1;
}

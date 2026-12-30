// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The test host of Windows: it runs the checks of aud_vst3_port_checks.cpp on
// a plugin. Its main thread is the UI thread of the plugin, whose messages it
// pumps; the view goes into a window nobody sees. scripts/host.js --ports
// builds it.
//
//   aud_vst3_host_win <bundle.vst3> --ports <log>

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <string>

#include "pluginterfaces/gui/iplugview.h"

#include "aud_vst3_port_checks.hpp"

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

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4 || std::string(argv[2]) != "--ports") {
    std::printf("usage: aud_vst3_host_win <bundle.vst3> --ports <log>\n");
    return 100;
  }
  window = makeWindow();
  if (window == nullptr) {
    std::printf("FAIL no window: %lu\n", GetLastError());
    return 100;
  }
  aud_vst3_test::PortPlatform platform;
  platform.pump = pump;
  platform.attach = [](Steinberg::IPlugView* view) {
    return view->isPlatformTypeSupported(Steinberg::kPlatformTypeHWND) ==
               Steinberg::kResultTrue &&
           view->attached(window, Steinberg::kPlatformTypeHWND) == Steinberg::kResultTrue;
  };
  platform.detach = [](Steinberg::IPlugView* view) { view->removed(); };
  const int failures = aud_vst3_test::runPortChecks(argv[1], argv[3], platform);
  DestroyWindow(window);
  std::printf(failures == 0 ? "passed\n" : "%d failed\n", failures);
  return failures;
}

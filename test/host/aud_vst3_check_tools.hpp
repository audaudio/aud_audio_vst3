// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// What the checks share that are written once for the hosts of all platforms
// (aud_vst3_port_checks.hpp, aud_vst3_input_checks.hpp): what a host gives them, the
// count of what failed and the lines the test editor printed.

#ifndef AUD_VST3_CHECK_TOOLS_HPP
#define AUD_VST3_CHECK_TOOLS_HPP

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "pluginterfaces/gui/iplugview.h"

namespace aud_vst3_test {

// #############################################################################
// What the host of a platform does for the checks.
struct CheckPlatform {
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
// The checks that failed so far.
inline int checkFailures = 0;

// .............................................................................
// Prints the result of the check `what`, with `detail` behind it, and counts it when
// it failed.
inline void expect(const std::string& what, bool ok, const std::string& detail = {}) {
  std::printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", what.c_str(),
              detail.empty() ? "" : ": ", detail.c_str());
  std::fflush(stdout);
  if (!ok) ++checkFailures;
}

// .............................................................................
// Returns `names` as a text, without those between the third and the last.
inline std::string list(const std::vector<std::string>& names) {
  std::string out;
  for (size_t i = 0; i < names.size(); ++i) {
    if (i < 3 || i + 1 == names.size()) out += (out.empty() ? "" : ", ") + names[i];
    else if (i == 3) out += ", ...";
  }
  return out;
}

// .............................................................................
// Returns the number after "key": in a line of the editor; -1 without.
inline long long numberIn(const std::string& line, const std::string& key) {
  const size_t at = line.find("\"" + key + "\":");
  if (at == std::string::npos) return -1;
  const std::string rest = line.substr(at + key.size() + 3);
  if (rest.rfind("true", 0) == 0) return 1;
  if (rest.rfind("false", 0) == 0) return 0;
  return std::atoll(rest.c_str());
}

// #############################################################################
// The lines the test editor printed into the log of the plugin.
class EditorLog {
 public:
  // ...........................................................................
  // Reads the file `path`, also while it grows; `platform` outlives the log.
  EditorLog(std::string path, const CheckPlatform& platform)
      : path_(std::move(path)), platform_(platform) {}

  // ...........................................................................
  // Returns the last line of `step`, waiting `ms` at most while the UI thread runs;
  // empty when it does not come.
  std::string waitFor(const std::string& step, int ms, size_t nth = 1) {
    for (int waited = 0; waited <= ms; waited += 20) {
      const std::vector<std::string> failed = all("failed");
      if (!failed.empty() && !failedSeen_) {
        failedSeen_ = true;
        expect("the editor runs", false, failed.front());
      }
      const std::vector<std::string> lines = all(step);
      if (lines.size() >= nth) return lines.back();
      platform_.pump(20);
    }
    return {};
  }

  // ...........................................................................
  // Returns every line of `step`, without the end Windows gives a line.
  std::vector<std::string> all(const std::string& step) {
    const std::string key = "{\"editor\":\"" + step + "\"";
    std::ifstream file(path_, std::ios::binary);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(file, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.rfind(key, 0) == 0) lines.push_back(line);
    }
    return lines;
  }

 private:
  std::string path_;
  const CheckPlatform& platform_;
  bool failedSeen_ = false;
};

}  // namespace aud_vst3_test

#endif  // AUD_VST3_CHECK_TOOLS_HPP

// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The editor of the plugin on Windows (ticket 38, plugin-009): the
// executable plugin.json names as `editor` - a location such as
// `containing-folder:App.exe`, the app that ships the plugin -,
// started with `--plugin-editor` for an instance.
//
// Windows lets a window of one process be the child of a window of another,
// so the editor draws into the plugin's view itself: the view is a child
// window of the DAW's, and the editor makes its Flutter view a child of it.
// Input, focus, cursor and scaling are those of Windows; nothing is copied
// or forwarded. The editor learns the view's window from `--parent` and
// fills it whenever a place arrives.
//
// An instance has one editor process, which belongs to it and not to a view
// (InstanceEditor). It ends with the view; with "editorLifetime": "instance" in
// plugin.json it stays from the first view on, or from the moment an instance
// with a graph an editor made became active, until the instance goes. One that
// starts without a view gets `--parent 0`. A view that opens later comes with a
// place, which names its window, and `show`. One that closes sends `hide`, and its
// window goes when the editor has left it and said `hidden`: the window of the
// editor would die with the one of the DAW.
//
// The channel is the shell protocol over a Unix domain socket in %TEMP%
// (SocketServer::start), whose path, a random token and the instance the
// editor gets on its command line; Windows hands a process no socket pair.
// As on macOS the editor says hello with the token and gets the instance's
// welcome; it sends the MIDI of its play surface, the preset it chose and
// its parameter edits with their gestures, and the plugin sends the changes
// of parameters and presets.
//
// The editor runs in a job object that ends it with the DAW. It quits when
// the socket ends; one that does not is ended with the job. An editor that
// exits while its view is open, or while the instance keeps it, is started again,
// at most every 2 s and five times in a row that fail: without a hello, or without a
// view within ten seconds after it. Nothing waits for the editor but a view that goes,
// 300 ms at most: the socket's outbox is bounded, and
// a timer looks after the process.

#include "aud_vst3_plugin.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "aud_clock.h"
#include "aud_json.hpp"
#include "pluginterfaces/gui/iplugviewcontentscalesupport.h"
#include "public.sdk/source/common/pluginview.h"

#include "aud_vst3_bundle.hpp"
#include "aud_vst3_protocol.hpp"
#include "aud_vst3_socket.hpp"
#include "aud_vst3_ui_thread.hpp"

namespace aud_vst3 {

using namespace Steinberg;

namespace {

// How long a started editor may take to say hello before it is ended and
// started again.
constexpr int64_t kHelloTimeoutNs = 10'000'000'000;

// How long a closing view waits for its editor to quit, before the job ends it, or
// to leave the window.
constexpr DWORD kQuitGraceMs = 300;

// The starts in a row after which no editor is started: those without a hello,
// and those that ended within kStableNs of it while no view was open.
constexpr int kMaxFailedStarts = 5;

// The shortest time from one start of an editor to the next.
constexpr int64_t kRestartIntervalNs = 2'000'000'000;

// How long an editor without a view has to run after its hello, so that it counts as
// one that starts.
constexpr int64_t kStableNs = 10'000'000'000;

// How often an instance looks after its editor.
constexpr UINT kTickMs = 100;

// The first version of the protocol whose editor leaves a window when the plugin
// says `hide`; an older one ends with the view.
constexpr int64_t kStayingVersion = 6;

// The background of the view until the editor draws.
constexpr COLORREF kBackground = RGB(28, 31, 36);

int64_t nowNs() { return aud_clock_now_ns(); }

std::wstring wide(const std::string& text) {
  if (text.empty()) return {};
  const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(),
                                         static_cast<int>(text.size()), nullptr, 0);
  std::wstring result(static_cast<size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                      &result[0], length);
  return result;
}

std::string utf8(const std::wstring& text) {
  if (text.empty()) return {};
  const int length =
      WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                          nullptr, 0, nullptr, nullptr);
  std::string result(static_cast<size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                      &result[0], length, nullptr, nullptr);
  return result;
}

std::string randomToken() {
  std::random_device random;
  char token[33];
  std::snprintf(token, sizeof(token), "%08x%08x%08x%08x", random(), random(),
                random(), random());
  return token;
}

// The folder of the editor's socket: %TEMP%, without its trailing separator.
std::string socketDirectory() {
  wchar_t path[MAX_PATH + 1];
  const DWORD length = GetTempPathW(MAX_PATH + 1, path);
  std::wstring directory(path, length);
  while (directory.size() > 3 && directory.back() == L'\\') directory.pop_back();
  return utf8(directory);
}

// `arg` quoted for a command line as CommandLineToArgvW reads it.
std::wstring quoted(const std::wstring& arg) {
  std::wstring result = L"\"";
  size_t backslashes = 0;
  for (const wchar_t c : arg) {
    if (c == L'\\') {
      ++backslashes;
      continue;
    }
    result.append(c == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
    backslashes = 0;
    result += c;
  }
  result.append(backslashes * 2, L'\\');
  return result + L"\"";
}

// The module that holds this code: the plugin's DLL.
HINSTANCE module() {
  HMODULE handle = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                         GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(&module), &handle);
  return handle;
}

// The scale of the screens when no host tells it: the system's DPI.
double systemScale() { return GetDpiForSystem() / 96.0; }

class EditorView;
class InstanceEditor;

// The window class of the views, registered while one exists (UI thread).
ATOM viewClass = 0;
int viewClassUsers = 0;

LRESULT CALLBACK viewProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

// #############################################################################
// A message of the editor on its way to the UI thread.
struct Received {
  InstanceEditor* editor;
  std::shared_ptr<bool> alive;
  aud::Json json;
  uint64_t connection;
  bool lost;
};

// #############################################################################
// An event of Windows, which the thread of the socket sets and the UI thread waits
// for.
class Event {
 public:
  Event() : handle_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
  ~Event() {
    if (handle_ != nullptr) CloseHandle(handle_);
  }
  Event(const Event&) = delete;
  Event& operator=(const Event&) = delete;

  void set() { SetEvent(handle_); }
  void reset() { ResetEvent(handle_); }
  HANDLE handle() const { return handle_; }

 private:
  HANDLE handle_;
};

// #############################################################################
// The editor process of an instance and its socket; see above. Everything but the
// socket's thread runs on the DAW's UI thread.
class InstanceEditor : public EditorState, public PluginObserver {
 public:
  // ...........................................................................
  // Creates the editor of `plugin`, which outlives it, without a process.
  explicit InstanceEditor(Plugin* plugin) : plugin_(plugin) {
    plugin_->addObserver(this);
    startUiTimer(
        kTickMs, [](void* self) { static_cast<InstanceEditor*>(self)->tick(); }, this);
  }

  // ...........................................................................
  // Ends the process.
  ~InstanceEditor() override {
    stopUiTimer(this);
    plugin_->removeObserver(this);
    stop();
  }

  // ...........................................................................
  // The one of `plugin`, which it gets with the first call.
  static std::shared_ptr<InstanceEditor> of(Plugin* plugin) {
    auto& state = plugin->editorState();
    auto editor = std::dynamic_pointer_cast<InstanceEditor>(state);
    if (editor == nullptr) {
      editor = std::make_shared<InstanceEditor>(plugin);
      state = editor;
    }
    return editor;
  }

  // ...........................................................................
  // Shows `view`, whose window is there, in the editor, which starts when none
  // runs.
  void attach(EditorView* view);

  // ...........................................................................
  // `view` goes: when this returns, no window of the editor is in its window.
  void detach(EditorView* view);

  // ...........................................................................
  // Keeps the editor while the instance lives, and starts it when none runs.
  void keep() {
    if (keeps_) return;
    keeps_ = true;
    failedStarts_ = 0;
    if (process_ == nullptr) startEditor();
  }

  // ...........................................................................
  // Tells the editor where the view is.
  void sendPlace();

  // ###########################################################################
  // PluginObserver

  void paramChanged(uint32_t id, double normalized) override {
    if (!ready_) return;
    if (auto json = paramMessage(*plugin_, id, normalized)) send(std::move(*json));
  }

  void presetChanged(uint32_t index) override {
    if (ready_) send(presetMessage(index));
  }

  // The settings the editor has are those of another state, and it would write them
  // over the restored ones. One that ends with its view has them from its welcome.
  void stateRestored() override {
    if (ready_ && keeps_ && canStay_) sendWelcome();
  }

 private:
  // Whether an editor has to run: for a view, or for the instance, unless its
  // editor is one that cannot stay.
  bool isNeeded() const { return view_ != nullptr || (keeps_ && canStay_); }

  void send(aud::Json json, bool droppable = false) {
    if (server_ == nullptr) return;
    json.set("instance", number(plugin_->instance()));
    server_->send(json, droppable);
  }

  void tick();
  void startEditor();
  bool spawn(const std::string& executable);
  void handle(const aud::Json& json, uint64_t connection);
  void open();
  void sendWelcome();
  void showView(EditorView* view);
  void show();
  bool hide();
  void connectionLost(uint64_t connection);
  void exited();
  void stop(DWORD graceMs = kQuitGraceMs);
  void endProcess();
  void closeProcess();

  Plugin* plugin_;
  // The view the editor shows, null for none, and all that are open, the last one
  // opened at the end.
  EditorView* view_ = nullptr;
  std::vector<EditorView*> views_;
  // The window the process was started for.
  HWND parent_ = nullptr;
  // Whether the instance keeps its editor without a view, and whether the editor
  // is one that can.
  bool keeps_ = false;
  bool canStay_ = true;
  // Shared with what sends at once (sendAtOnceTo).
  std::shared_ptr<SocketServer> server_;
  // The editor left the window (`hidden`).
  std::shared_ptr<Event> hidden_ = std::make_shared<Event>();
  std::shared_ptr<bool> alive_;
  std::string token_;
  uint64_t connection_ = 0;
  bool ready_ = false;
  // The version of the protocol the editor said hello with.
  int64_t version_ = 0;
  HANDLE process_ = nullptr;
  HANDLE job_ = nullptr;
  int64_t startedNs_ = 0;
  int64_t restartNs_ = 0;
  // When the editor said hello, 0 before; the starts in a row that failed.
  int64_t helloNs_ = 0;
  int failedStarts_ = 0;
};

// #############################################################################
// The plugin's view on Windows: the window the editor draws into.
class EditorView : public CPluginView, public IPlugViewContentScaleSupport {
 public:
  // ...........................................................................
  // Creates the view of `plugin`, which it holds.
  explicit EditorView(Plugin* plugin) : CPluginView(nullptr), plugin_(plugin) {
    setRect(sizeAt(scale_));
    // The view holds the plugin, as the SDK's EditorView holds its
    // controller: a DAW may release the plugin before the view.
    plugin_->addRef();
  }

  // ...........................................................................
  // Tears the view down and lets the plugin go.
  ~EditorView() override {
    teardown();
    plugin_->release();
  }

  // ###########################################################################
  // IPlugView

  tresult PLUGIN_API isPlatformTypeSupported(FIDString type) SMTG_OVERRIDE {
    return std::strcmp(type, kPlatformTypeHWND) == 0 ? kResultTrue : kResultFalse;
  }

  tresult PLUGIN_API attached(void* parent, FIDString type) SMTG_OVERRIDE {
    if (isPlatformTypeSupported(type) != kResultTrue || parent == nullptr) {
      return kResultFalse;
    }
    if (viewClassUsers++ == 0) {
      WNDCLASSEXW info{};
      info.cbSize = sizeof(info);
      info.lpfnWndProc = viewProc;
      info.hInstance = module();
      info.hCursor = LoadCursorW(nullptr, IDC_ARROW);
      wchar_t name[64];
      wsprintfW(name, L"AudVst3Editor%p", static_cast<void*>(info.hInstance));
      info.lpszClassName = name;
      viewClass = RegisterClassExW(&info);
    }
    window_ = CreateWindowExW(0, MAKEINTATOM(viewClass), L"",
                              WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0,
                              rect.getWidth(), rect.getHeight(),
                              static_cast<HWND>(parent), nullptr, module(), nullptr);
    if (window_ == nullptr) {
      releaseClass();
      return kResultFalse;
    }
    SetWindowLongPtrW(window_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    // Not after terminate(), which a view may outlive.
    if (plugin_->engine() != nullptr) {
      const auto editor = InstanceEditor::of(plugin_);
      editor_ = editor;
      editor->attach(this);
    }
    return CPluginView::attached(parent, type);
  }

  tresult PLUGIN_API removed() SMTG_OVERRIDE {
    teardown();
    return CPluginView::removed();
  }

  tresult PLUGIN_API onSize(ViewRect* newSize) SMTG_OVERRIDE {
    if (newSize != nullptr && window_ != nullptr) {
      SetWindowPos(window_, nullptr, 0, 0, newSize->getWidth(), newSize->getHeight(),
                   SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);
    }
    const tresult result = CPluginView::onSize(newSize);
    sendPlace();
    return result;
  }

  tresult PLUGIN_API canResize() SMTG_OVERRIDE { return kResultTrue; }

  tresult PLUGIN_API checkSizeConstraint(ViewRect* r) SMTG_OVERRIDE {
    if (r == nullptr) return kInvalidArgument;
    const Settings& settings = plugin_->settings();
    const auto minWidth = static_cast<int32>(settings.editorMinWidth * scale_);
    const auto minHeight = static_cast<int32>(settings.editorMinHeight * scale_);
    if (r->getWidth() < minWidth) r->right = r->left + minWidth;
    if (r->getHeight() < minHeight) r->bottom = r->top + minHeight;
    return kResultTrue;
  }

  // ###########################################################################
  // IPlugViewContentScaleSupport

  tresult PLUGIN_API setContentScaleFactor(ScaleFactor factor) SMTG_OVERRIDE {
    if (factor <= 0 || factor == scale_) return kResultTrue;
    const double ratio = factor / scale_;
    scale_ = factor;
    // The view keeps its size in points: in pixels it grows with the scale.
    ViewRect size(0, 0, static_cast<int32>(rect.getWidth() * ratio),
                  static_cast<int32>(rect.getHeight() * ratio));
    if (plugFrame != nullptr && window_ != nullptr) {
      plugFrame->resizeView(this, &size);
    } else {
      setRect(size);
    }
    sendPlace();
    return kResultTrue;
  }

  // ###########################################################################
  // The window

  // ...........................................................................
  // The window of the view, null before attached() and after removed().
  HWND window() const { return window_; }

  // ...........................................................................
  // The geometry of the view for the editor, in pixels, with its window;
  // remembers the visibility it reports.
  aud::Json place() {
    aud::Json json = message("place");
    RECT client{};
    if (window_ != nullptr) GetClientRect(window_, &client);
    sentVisible_ = isVisible();
    json.set("x", number(0));
    json.set("y", number(0));
    json.set("width", number(client.right - client.left));
    json.set("height", number(client.bottom - client.top));
    json.set("scale", number(scale_));
    json.set("window", number(static_cast<double>(reinterpret_cast<uintptr_t>(window_))));
    json.set("visible", aud::Json::ofBool(sentVisible_));
    return json;
  }

  // ...........................................................................
  // Whether the view shows otherwise than the last place says.
  bool hasOtherVisibility() const { return isVisible() != sentVisible_; }

  // ...........................................................................
  // Paints the background until the editor's child covers it.
  void paint() {
    PAINTSTRUCT paint;
    HDC dc = BeginPaint(window_, &paint);
    HBRUSH brush = CreateSolidBrush(kBackground);
    FillRect(dc, &paint.rcPaint, brush);
    DeleteObject(brush);
    EndPaint(window_, &paint);
  }

  // ###########################################################################
  // FUnknown

  OBJ_METHODS(EditorView, CPluginView)
  DEFINE_INTERFACES
  DEF_INTERFACE(IPlugViewContentScaleSupport)
  END_DEFINE_INTERFACES(CPluginView)
  REFCOUNT_METHODS(CPluginView)

 private:
  // The size of the view in pixels at `scale`, from plugin.json.
  ViewRect sizeAt(double scale) const {
    const Settings& settings = plugin_->settings();
    return ViewRect(0, 0, static_cast<int32>(settings.editorWidth * scale),
                    static_cast<int32>(settings.editorHeight * scale));
  }

  bool isVisible() const { return window_ != nullptr && IsWindowVisible(window_) != 0; }

  void sendPlace() {
    if (const auto editor = editor_.lock()) editor->sendPlace();
  }

  void releaseClass() {
    if (--viewClassUsers > 0) return;
    // Windows keeps the class of a DLL past its unload.
    UnregisterClassW(MAKEINTATOM(viewClass), module());
    viewClass = 0;
  }

  // Takes the view out of its editor, then closes the window.
  void teardown() {
    // A view closed mid-gesture leaves no gesture open in the DAW.
    plugin_->endEdits(this);
    if (const auto editor = editor_.lock()) editor->detach(this);
    editor_.reset();
    if (window_ != nullptr) {
      SetWindowLongPtrW(window_, GWLP_USERDATA, 0);
      DestroyWindow(window_);
      window_ = nullptr;
      releaseClass();
    }
  }

  Plugin* plugin_;
  // The editor of the instance, which ends with it, maybe before the view.
  std::weak_ptr<InstanceEditor> editor_;
  HWND window_ = nullptr;
  double scale_ = systemScale();
  bool sentVisible_ = false;
};

// #############################################################################
// InstanceEditor

void InstanceEditor::attach(EditorView* view) {
  views_.push_back(view);
  showView(view);
}

// Shows `view`, whose window is there, in the editor in the place of another one.
void InstanceEditor::showView(EditorView* view) {
  // A process that belongs to another view does not come to this one; one that
  // stays leaves the window of the other first, which may be closed next.
  if (process_ != nullptr && view_ != nullptr) {
    const bool isAsked = keeps_ && canStay_ && ready_;
    if (!isAsked || !hide()) stop(isAsked ? 0 : kQuitGraceMs);
  }
  view_ = view;
  failedStarts_ = 0;
  // From the first view on the editor stays, if it is one that does.
  keeps_ = keeps_ || plugin_->settings().keepsEditor;
  if (process_ == nullptr) {
    startEditor();
  } else if (ready_) {
    show();
  }
  // Else the hello opens it.
}

void InstanceEditor::detach(EditorView* view) {
  views_.erase(std::remove(views_.begin(), views_.end(), view), views_.end());
  // Another view took its place.
  if (view != view_) return;
  const bool isAsked = keeps_ && canStay_ && ready_;
  const bool stays = isAsked && hide();
  view_ = nullptr;
  // Also one that is still starting for this window. The timer starts another one
  // when the instance keeps its editor. One that did not answer had its time.
  if (!stays) stop(isAsked ? 0 : kQuitGraceMs);
  if (!views_.empty()) showView(views_.back());
}

void InstanceEditor::sendPlace() {
  if (ready_ && view_ != nullptr) send(view_->place());
}

// Looks after the editor: an exit, a hello that does not come, a restart that is
// due, a change of the visibility.
void InstanceEditor::tick() {
  if (process_ != nullptr && WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
    exited();
  }
  if (process_ != nullptr && !ready_ && nowNs() - startedNs_ > kHelloTimeoutNs) {
    logError("The editor said no hello");
    endProcess();
    exited();
  }
  if (process_ == nullptr && isNeeded() && failedStarts_ < kMaxFailedStarts &&
      nowNs() >= restartNs_) {
    startEditor();
  }
  if (view_ != nullptr && view_->hasOtherVisibility()) sendPlace();
}

// Starts the socket and the editor process.
void InstanceEditor::startEditor() {
  const std::string executable =
      locate(plugin_->settings().editor, resolvedBundlePath());
  restartNs_ = nowNs() + kRestartIntervalNs;
  helloNs_ = 0;
  if (!isFile(executable)) {
    logError("The editor " + plugin_->settings().editor + " is missing");
    failedStarts_ = kMaxFailedStarts;
    return;
  }
  alive_ = std::make_shared<bool>(true);
  InstanceEditor* self = this;
  std::shared_ptr<bool> alive = alive_;
  // The socket's thread hands everything to the UI thread.
  const auto post = [self, alive](aud::Json json, uint64_t connection, bool lost) {
    auto* received = new Received{self, alive, std::move(json), connection, lost};
    const bool posted = runOnUiThread(
        [](void* context) {
          std::unique_ptr<Received> received(static_cast<Received*>(context));
          if (!*received->alive) return;
          if (received->lost) {
            received->editor->connectionLost(received->connection);
          } else {
            received->editor->handle(received->json, received->connection);
          }
        },
        received);
    if (!posted) delete received;
  };
  server_ = std::make_shared<SocketServer>(
      [post, hidden = hidden_](const aud::Json& json, uint64_t connection) {
        // The UI thread waits for it and takes no message meanwhile.
        const aud::Json* type = json.find("type");
        if (type != nullptr && type->isString() && type->string == "hidden") {
          hidden->set();
          return;
        }
        post(json, connection, false);
      },
      [post](bool connected, uint64_t connection) {
        if (!connected) post(aud::Json(), connection, true);
      });
  if (!server_->start(socketDirectory())) {
    logError("The editor's socket does not start");
    server_.reset();
    failedStarts_ = kMaxFailedStarts;
    return;
  }
  token_ = randomToken();
  if (!spawn(executable)) {
    ++failedStarts_;
    server_.reset();
  }
}

bool InstanceEditor::spawn(const std::string& executable) {
  parent_ = view_ != nullptr ? view_->window() : nullptr;
  std::wstring commandLine = quoted(wide(executable));
  for (const std::string& arg :
       {std::string("--plugin-editor"), std::string("--socket"), server_->path(),
        std::string("--token"), token_, std::string("--instance"),
        std::to_string(plugin_->instance()), std::string("--parent"),
        std::to_string(reinterpret_cast<uintptr_t>(parent_))}) {
    commandLine += L" " + quoted(wide(arg));
  }
  job_ = CreateJobObjectW(nullptr, nullptr);
  if (job_ != nullptr) {
    // The editor ends with the DAW, also when the DAW crashes.
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits,
                            sizeof(limits));
  }
  // The editor inherits no handle of the DAW, but the log file a test
  // names with AUD_VST3_LOG as its output, as on macOS.
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  HANDLE log = INVALID_HANDLE_VALUE;
  std::vector<char> attributes;
  if (!logFile().empty()) {
    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    log = CreateFileW(wide(logFile()).c_str(), FILE_APPEND_DATA,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL, nullptr);
  }
  if (log != INVALID_HANDLE_VALUE) {
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    attributes.resize(size);
    startup.lpAttributeList =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size);
    UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                              PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &log, sizeof(log),
                              nullptr, nullptr);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdOutput = log;
    startup.StartupInfo.hStdError = log;
  }
  PROCESS_INFORMATION info{};
  const std::wstring application = wide(executable);
  const BOOL started = CreateProcessW(
      application.c_str(), &commandLine[0], nullptr, nullptr,
      log != INVALID_HANDLE_VALUE,
      CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr,
      nullptr, &startup.StartupInfo, &info);
  if (startup.lpAttributeList != nullptr) {
    DeleteProcThreadAttributeList(startup.lpAttributeList);
  }
  if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
  if (!started) {
    logError("The editor does not start: " + std::to_string(GetLastError()));
    if (job_ != nullptr) CloseHandle(job_);
    job_ = nullptr;
    return false;
  }
  if (job_ != nullptr) AssignProcessToJobObject(job_, info.hProcess);
  ResumeThread(info.hThread);
  CloseHandle(info.hThread);
  process_ = info.hProcess;
  startedNs_ = nowNs();
  logInfo("The editor " + std::to_string(info.dwProcessId) + " starts for instance " +
          std::to_string(plugin_->instance()) + (parent_ == nullptr ? " without a view" : ""));
  return true;
}

// A message of the editor.
void InstanceEditor::handle(const aud::Json& json, uint64_t connection) {
  const aud::Json* type = json.find("type");
  if (type == nullptr || !type->isString() || server_ == nullptr) return;
  const std::string& kind = type->string;
  if (kind == "hello") {
    const aud::Json* token = json.find("token");
    if (token == nullptr || token_.empty() || token->string != token_) {
      logError("The editor said hello with a wrong token");
      server_->disconnect(connection);
      return;
    }
    server_->authenticate(connection);
    connection_ = connection;
    ready_ = true;
    helloNs_ = nowNs();
    version_ = integerIn(json, "version", 0, std::numeric_limits<int32_t>::max())
                   .value_or(0);
    logInfo("The editor said hello");
    canStay_ = version_ >= kStayingVersion;
    if (!isNeeded()) {
      logError("The editor is too old to stay without a view");
      stop();
      return;
    }
    if (!canStay_ && view_ != nullptr && parent_ != view_->window()) {
      // It knows the window of its command line only.
      stop();
      startEditor();
      return;
    }
    open();
    return;
  }
  if (!ready_ || connection != connection_) return;
  const std::optional<int64_t> instance =
      integerIn(json, "instance", 0, std::numeric_limits<uint32_t>::max());
  if (!instance || static_cast<uint32_t>(*instance) != plugin_->instance()) return;
  if (plugin_->editorMessage(this, json)) return;
  if (kind == "selectPreset") {
    const std::optional<int64_t> index = integerIn(
        json, "index", 0, static_cast<int64_t>(plugin_->settings().presets.size()) - 1);
    if (index) plugin_->selectPreset(static_cast<uint32_t>(*index), this);
    return;
  }
  if (kind == "command" || kind == "gesture") {
    // Edits belong to a view: those of a closed one were ended with it.
    if (view_ == nullptr) return;
    const aud::Json* command = kind == "command" ? json.find("command") : &json;
    if (command == nullptr) return;
    const std::optional<int64_t> node =
        integerIn(*command, "node", std::numeric_limits<int32_t>::min(),
                  std::numeric_limits<int32_t>::max());
    const std::optional<int64_t> index =
        integerIn(*command, "paramIndex", 0, std::numeric_limits<uint32_t>::max());
    if (!node || !index || plugin_->engine() == nullptr) return;
    const EngineParam* param = nullptr;
    for (const EngineParam& p : plugin_->engine()->params()) {
      if (p.node == *node && p.index == static_cast<uint32_t>(*index)) param = &p;
    }
    // Only the parameters the DAW sees.
    if (param == nullptr || plugin_->mapping(param->id) == nullptr) return;
    if (kind == "gesture") {
      const aud::Json* phase = json.find("phase");
      if (phase != nullptr && phase->string == "begin") plugin_->editBegin(param->id, view_);
      if (phase != nullptr && phase->string == "end") plugin_->editEnd(param->id, view_);
      return;
    }
    const aud::Json* name = command->find("command");
    const aud::Json* value = command->find("value");
    if (name == nullptr || name->string != "setParam" || value == nullptr ||
        !value->isNumber()) {
      return;
    }
    const ParamMapping* m = plugin_->mapping(param->id);
    // Clamped before it becomes a float, which cannot hold every number.
    const double plain = std::min<double>(m->max, std::max<double>(m->min, value->number));
    plugin_->edit(param->id, m->toNormalized(static_cast<float>(plain)), this);
  }
  // The cursor is the editor's own window's on Windows.
}

// Sends the welcome, which makes the editor show the instance, then the place of
// its view, if there is one.
void InstanceEditor::open() {
  sendWelcome();
  // disconnectEditor() ends the calls before this goes.
  plugin_->connectEditor(
      this, version_,
      [this](aud::Json json, bool droppable) { send(std::move(json), droppable); },
      sendAtOnceTo(server_, plugin_->instance()));
}

void InstanceEditor::sendWelcome() {
  std::optional<aud::Json> place;
  if (view_ != nullptr) place = view_->place();
  send(welcomeOf(*plugin_, place ? &*place : nullptr));
  if (view_ != nullptr) show();
}

// A view came to the running editor.
void InstanceEditor::show() {
  sendPlace();
  send(message("show"));
}

// The view goes and the editor stays: it has to leave the window first. False when
// it does not within kQuitGraceMs.
bool InstanceEditor::hide() {
  hidden_->reset();
  send(message("hide"));
  const int64_t end = nowNs() + int64_t{kQuitGraceMs} * 1'000'000;
  const HANDLE handles[] = {hidden_->handle(), process_};
  for (;;) {
    const int64_t left = end - nowNs();
    if (left <= 0) break;
    const DWORD result = MsgWaitForMultipleObjects(
        2, handles, FALSE, static_cast<DWORD>(left / 1'000'000 + 1), QS_SENDMESSAGE);
    if (result == WAIT_OBJECT_0) return true;
    if (result != WAIT_OBJECT_0 + 2) break;
    // Taking its window out of ours, the editor's process waits for this thread to
    // answer what Windows sends: PeekMessage does, and leaves the other messages
    // where they are.
    MSG waiting;
    PeekMessageW(&waiting, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
  }
  logError("The editor did not leave the window");
  return false;
}

// The editor's connection ended: it quit or crashed, or was cut off because it read
// nothing. Its gestures and notes end; the process ends, and the timer starts a new
// one while somebody needs it.
void InstanceEditor::connectionLost(uint64_t connection) {
  if (connection == 0 || connection != connection_) return;
  ready_ = false;
  connection_ = 0;
  if (view_ != nullptr) plugin_->endEdits(view_);
  plugin_->disconnectEditor(this);
  endProcess();
}

// The editor process exited.
void InstanceEditor::exited() {
  DWORD status = 0;
  if (process_ != nullptr) GetExitCodeProcess(process_, &status);
  logInfo("The editor exited with status " + std::to_string(status));
  // While nobody has the window open, one that ends right after its hello, e.g. for
  // what the project holds, would start again for ever.
  const bool isStable =
      helloNs_ != 0 && (view_ != nullptr || nowNs() - helloNs_ >= kStableNs);
  failedStarts_ = isStable ? 0 : failedStarts_ + 1;
  if (failedStarts_ >= kMaxFailedStarts) {
    logError("The editor gave up after five starts that failed");
  }
  // What it sent last is for nobody any more.
  if (alive_ != nullptr) *alive_ = false;
  ready_ = false;
  connection_ = 0;
  if (view_ != nullptr) plugin_->endEdits(view_);
  plugin_->disconnectEditor(this);
  closeProcess();
  server_.reset();
  restartNs_ = std::max(restartNs_, nowNs());
}

// Ends the editor: the end of the socket makes it quit, the job ends one that does
// not.
void InstanceEditor::stop(DWORD graceMs) {
  if (alive_ != nullptr) *alive_ = false;
  ready_ = false;
  connection_ = 0;
  server_.reset();
  if (process_ != nullptr) WaitForSingleObject(process_, graceMs);
  plugin_->disconnectEditor(this);
  closeProcess();
}

// Ends the process now, with its job.
void InstanceEditor::endProcess() {
  if (process_ != nullptr) TerminateProcess(process_, 1);
}

void InstanceEditor::closeProcess() {
  if (process_ != nullptr) CloseHandle(process_);
  process_ = nullptr;
  // Closing the job ends an editor still running.
  if (job_ != nullptr) CloseHandle(job_);
  job_ = nullptr;
}

LRESULT CALLBACK viewProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
  auto* view = reinterpret_cast<EditorView*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (view != nullptr) {
    if (message == WM_PAINT) {
      view->paint();
      return 0;
    }
  }
  if (message == WM_ERASEBKGND) return 1;
  return DefWindowProcW(hwnd, message, wParam, lParam);
}

}  // namespace

// #############################################################################
IPlugView* createEditorView(Plugin* plugin) {
  // Without an editor in plugin.json the DAW shows its generic view.
  if (plugin->settings().editor.empty()) return nullptr;
  return new EditorView(plugin);
}

// #############################################################################
void keepEditor(Plugin* plugin) { InstanceEditor::of(plugin)->keep(); }

}  // namespace aud_vst3

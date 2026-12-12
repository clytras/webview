/*
 * MIT License
 *
 * Copyright (c) 2017 Serge Zaitsev
 * Copyright (c) 2022 Steffen André Langnes
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#ifndef WEBVIEW_BACKENDS_WIN32_EDGE_HH
#define WEBVIEW_BACKENDS_WIN32_EDGE_HH

#if defined(__cplusplus) && !defined(WEBVIEW_HEADER)

#include "../../macros.h"

#if defined(WEBVIEW_PLATFORM_WINDOWS) && defined(WEBVIEW_EDGE)

//
// ====================================================================
//
// This implementation uses Win32 API to create a native window. It
// uses Edge/Chromium webview2 backend as a browser engine.
//
// ====================================================================
//

#include "../../errors.hh"
#include "../../types.hh"
#include "../engine_base.hh"
#include "../native_library.hh"
#include "../platform/windows/com_init_wrapper.hh"
#include "../platform/windows/dpi.hh"
#include "../platform/windows/iid.hh"
#include "../platform/windows/reg_key.hh"
#include "../platform/windows/theme.hh"
#include "../platform/windows/version.hh"
#include "../platform/windows/webview2/loader.hh"
#include "../user_script.hh"
#include "../utility/string.hh"

#include <atomic>
#include <cstdlib>
#include <functional>
#include <list>
#include <memory>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>

#include <objbase.h>
#include <shlobj.h>
#include <shlwapi.h>

#ifdef _MSC_VER
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "version.lib")
#endif

namespace webview {
namespace detail {

using msg_cb_t = std::function<void(const std::string)>;

class webview2_com_handler
    : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler,
      public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler,
      public ICoreWebView2WebMessageReceivedEventHandler,
      public ICoreWebView2PermissionRequestedEventHandler {
  using webview2_com_handler_cb_t =
      std::function<void(ICoreWebView2Controller *, ICoreWebView2 *webview)>;

public:
  webview2_com_handler(HWND hwnd, msg_cb_t msgCb, webview2_com_handler_cb_t cb)
      : m_window(hwnd), m_msgCb(msgCb), m_cb(cb) {}

  virtual ~webview2_com_handler() {
    if (m_environment) {
      m_environment->Release();
    }
  }
  webview2_com_handler(const webview2_com_handler &other) = delete;
  webview2_com_handler &operator=(const webview2_com_handler &other) = delete;
  webview2_com_handler(webview2_com_handler &&other) = delete;
  webview2_com_handler &operator=(webview2_com_handler &&other) = delete;

  ULONG STDMETHODCALLTYPE AddRef() { return ++m_ref_count; }
  ULONG STDMETHODCALLTYPE Release() {
    if (m_ref_count > 1) {
      return --m_ref_count;
    }
    delete this;
    return 0;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID *ppv) {
    using namespace mswebview2::cast_info;

    if (!ppv) {
      return E_POINTER;
    }

    // All of the COM interfaces we implement should be added here regardless
    // of whether they are required.
    // This is just to be on the safe side in case the WebView2 Runtime ever
    // requests a pointer to an interface we implement.
    // The WebView2 Runtime must at the very least be able to get a pointer to
    // ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler when we use
    // our custom WebView2 loader implementation, and observations have shown
    // that it is the only interface requested in this case. None have been
    // observed to be requested when using the official WebView2 loader.

    if (cast_if_equal_iid(this, riid, controller_completed, ppv) ||
        cast_if_equal_iid(this, riid, environment_completed, ppv) ||
        cast_if_equal_iid(this, riid, message_received, ppv) ||
        cast_if_equal_iid(this, riid, permission_requested, ppv)) {
      return S_OK;
    }

    return E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE Invoke(HRESULT res, ICoreWebView2Environment *env) {
    if (SUCCEEDED(res)) {
      res = env->CreateCoreWebView2Controller(m_window, this);
      if (SUCCEEDED(res)) {
        env->AddRef();
        if (m_environment) {
          m_environment->Release();
        }
        m_environment = env;
        return S_OK;
      }
    }
    try_create_environment();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Invoke(HRESULT res,
                                   ICoreWebView2Controller *controller) {
    if (FAILED(res)) {
      // See try_create_environment() regarding
      // HRESULT_FROM_WIN32(ERROR_INVALID_STATE).
      // The result is E_ABORT if the parent window has been destroyed already.
      switch (res) {
      case HRESULT_FROM_WIN32(ERROR_INVALID_STATE):
      case E_ABORT:
        return S_OK;
      }
      try_create_environment();
      return S_OK;
    }

    ICoreWebView2 *webview;
    ::EventRegistrationToken token;
    controller->get_CoreWebView2(&webview);
    webview->add_WebMessageReceived(this, &token);
    webview->add_PermissionRequested(this, &token);

    m_cb(controller, webview);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
  Invoke(ICoreWebView2 * /*sender*/,
         ICoreWebView2WebMessageReceivedEventArgs *args) {
    LPWSTR message{};
    auto res = args->TryGetWebMessageAsString(&message);
    if (SUCCEEDED(res)) {
      m_msgCb(narrow_string(message));
    }

    CoTaskMemFree(message);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
  Invoke(ICoreWebView2 * /*sender*/,
         ICoreWebView2PermissionRequestedEventArgs *args) {
    COREWEBVIEW2_PERMISSION_KIND kind;
    args->get_PermissionKind(&kind);
    if (kind == COREWEBVIEW2_PERMISSION_KIND_CLIPBOARD_READ) {
      args->put_State(COREWEBVIEW2_PERMISSION_STATE_ALLOW);
    }
    return S_OK;
  }

  // The environment the browser view was created in: a second window's has to be in the same one.
  ICoreWebView2Environment *environment() const noexcept {
    return m_environment;
  }

  // Set the function that will perform the initiating logic for creating
  // the WebView2 environment.
  void set_attempt_handler(std::function<HRESULT()> attempt_handler) noexcept {
    m_attempt_handler = attempt_handler;
  }

  // Retry creating a WebView2 environment.
  // The initiating logic for creating the environment is defined by the
  // caller of set_attempt_handler().
  void try_create_environment() noexcept {
    // WebView creation fails with HRESULT_FROM_WIN32(ERROR_INVALID_STATE) if
    // a running instance using the same user data folder exists, and the
    // Environment objects have different EnvironmentOptions.
    // Source: https://docs.microsoft.com/en-us/microsoft-edge/webview2/reference/win32/icorewebview2environment?view=webview2-1.0.1150.38
    if (m_attempts < m_max_attempts) {
      ++m_attempts;
      auto res = m_attempt_handler();
      if (SUCCEEDED(res)) {
        return;
      }
      // Not entirely sure if this error code only applies to
      // CreateCoreWebView2Controller so we check here as well.
      if (res == HRESULT_FROM_WIN32(ERROR_INVALID_STATE)) {
        return;
      }
      // Wait for m_sleep_ms before trying again.
      Sleep(m_sleep_ms);
      try_create_environment();
      return;
    }
    // Give up.
    m_cb(nullptr, nullptr);
  }

private:
  HWND m_window;
  msg_cb_t m_msgCb;
  webview2_com_handler_cb_t m_cb;
  std::atomic<ULONG> m_ref_count{1};
  ICoreWebView2Environment *m_environment{};
  std::function<HRESULT()> m_attempt_handler;
  unsigned int m_max_attempts = 60;
  unsigned int m_sleep_ms = 200;
  unsigned int m_attempts = 0;
};

class webview2_user_script_added_handler
    : public ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler {
public:
  using callback_fn = std::function<void(HRESULT errorCode, LPCWSTR id)>;

  webview2_user_script_added_handler(callback_fn cb) : m_cb{cb} {}

  virtual ~webview2_user_script_added_handler() = default;
  webview2_user_script_added_handler(
      const webview2_user_script_added_handler &other) = delete;
  webview2_user_script_added_handler &
  operator=(const webview2_user_script_added_handler &other) = delete;
  webview2_user_script_added_handler(
      webview2_user_script_added_handler &&other) = delete;
  webview2_user_script_added_handler &
  operator=(webview2_user_script_added_handler &&other) = delete;

  ULONG STDMETHODCALLTYPE AddRef() { return ++m_ref_count; }
  ULONG STDMETHODCALLTYPE Release() {
    if (m_ref_count > 1) {
      return --m_ref_count;
    }
    delete this;
    return 0;
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID *ppv) {
    using namespace mswebview2::cast_info;

    if (!ppv) {
      return E_POINTER;
    }

    if (cast_if_equal_iid(this, riid,
                          add_script_to_execute_on_document_created_completed,
                          ppv)) {
      return S_OK;
    }

    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE Invoke(HRESULT res, LPCWSTR id) {
    m_cb(res, id);
    return S_OK;
  }

private:
  callback_fn m_cb;
  std::atomic<ULONG> m_ref_count{1};
};

class user_script::impl {
public:
  impl(const std::wstring &id, const std::wstring &code)
      : m_id{id}, m_code{code} {}

  impl(const impl &) = delete;
  impl &operator=(const impl &) = delete;
  impl(impl &&) = delete;
  impl &operator=(impl &&) = delete;

  const std::wstring &get_id() const { return m_id; }
  const std::wstring &get_code() const { return m_code; }

private:
  std::wstring m_id;
  std::wstring m_code;
};

// An event or completion handler of one interface that calls a function. Created with one
// reference, the creator's.
template <typename Handler, typename... Args>
class webview2_callback : public Handler {
public:
  using callback_fn = std::function<HRESULT(Args...)>;

  webview2_callback(REFIID iid, callback_fn cb) : m_iid(iid), m_cb{cb} {}

  virtual ~webview2_callback() = default;
  webview2_callback(const webview2_callback &other) = delete;
  webview2_callback &operator=(const webview2_callback &other) = delete;
  webview2_callback(webview2_callback &&other) = delete;
  webview2_callback &operator=(webview2_callback &&other) = delete;

  ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref_count; }
  ULONG STDMETHODCALLTYPE Release() override {
    if (m_ref_count > 1) {
      return --m_ref_count;
    }
    delete this;
    return 0;
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID *ppv) override {
    if (!ppv) {
      return E_POINTER;
    }
    if (IsEqualIID(riid, m_iid)) {
      *ppv = static_cast<Handler *>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE Invoke(Args... args) override {
    return m_cb(args...);
  }

private:
  IID m_iid;
  callback_fn m_cb;
  std::atomic<ULONG> m_ref_count{1};
};

inline void set_window_cloaked(HWND window, bool cloaked) {
  static native_library dwmapi{L"dwmapi.dll"};
  if (auto fn = dwmapi.get(dwmapi_symbols::DwmSetWindowAttribute)) {
    BOOL value{cloaked ? TRUE : FALSE};
    fn(window, dwmapi_symbols::DWMWA_CLOAK, &value, sizeof(value));
  }
}

inline void set_default_background(ICoreWebView2Controller *controller,
                                   unsigned int rgb) {
  ICoreWebView2Controller2 *controller2 = nullptr;
  if (SUCCEEDED(controller->QueryInterface(
          mswebview2::IID_ICoreWebView2Controller2,
          reinterpret_cast<void **>(&controller2))) &&
      controller2) {
    COREWEBVIEW2_COLOR color{0xff, static_cast<BYTE>((rgb >> 16) & 0xff),
                             static_cast<BYTE>((rgb >> 8) & 0xff),
                             static_cast<BYTE>(rgb & 0xff)};
    controller2->put_DefaultBackgroundColor(color);
    controller2->Release();
  }
}

// A window the page opened (new_window_hook): a top-level window with a controller of its own in
// the main one's environment. It lives from create() until its native window is destroyed.
class win32_edge_second_window
    : public std::enable_shared_from_this<win32_edge_second_window> {
public:
  win32_edge_second_window(const new_window_t &options, bool debug,
                           std::function<void()> on_gone)
      : m_options(options), m_debug(debug), m_on_gone(on_gone) {}

  virtual ~win32_edge_second_window() = default;
  win32_edge_second_window(const win32_edge_second_window &other) = delete;
  win32_edge_second_window &
  operator=(const win32_edge_second_window &other) = delete;
  win32_edge_second_window(win32_edge_second_window &&other) = delete;
  win32_edge_second_window &
  operator=(win32_edge_second_window &&other) = delete;

  // Creates and shows the window at once; its browser view comes later (embed).
  bool create(HWND opener) {
    HINSTANCE instance = GetModuleHandle(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEX);
    wc.hInstance = instance;
    wc.lpszClassName = L"webview_second";
    // Shared: loaded once, however many windows are opened
    wc.hIcon = (HICON)LoadImage(
        instance, IDI_APPLICATION, IMAGE_ICON, GetSystemMetrics(SM_CXICON),
        GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR | LR_SHARED);
    wc.lpfnWndProc = &window_proc;
    RegisterClassExW(&wc);

    if (m_options.has_background) {
      m_background = CreateSolidBrush(RGB((m_options.background >> 16) & 0xff,
                                          (m_options.background >> 8) & 0xff,
                                          m_options.background & 0xff));
    }
    const bool framed = m_options.has_frame && m_options.frame_width > 0 &&
                        m_options.frame_height > 0;
    const bool activate = m_options.activate;
    // Created maximized when it's shown without the focus: SW_SHOWMAXIMIZED takes it
    const DWORD style = WS_OVERLAPPEDWINDOW |
                        (m_options.maximized && !activate ? WS_MAXIMIZE : 0U);
    CreateWindowExW(0, L"webview_second", widen_string(m_options.title).c_str(),
                    style, framed ? m_options.frame_x : CW_USEDEFAULT,
                    framed ? m_options.frame_y : CW_USEDEFAULT,
                    framed ? m_options.frame_width : CW_USEDEFAULT,
                    framed ? m_options.frame_height : CW_USEDEFAULT, nullptr,
                    nullptr, instance, this);
    if (!m_window) {
      release_background();
      return false;
    }
    m_self = shared_from_this();
    if (m_options.on_created) {
      m_options.on_created(m_window);
    }
    // Cloaked while it's shown and paints its background, as the early window is
    set_window_cloaked(m_window, true);
    if (activate) {
      ShowWindow(m_window,
                 m_options.maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL);
    } else {
      ShowWindow(m_window, SW_SHOWNA);
      SetWindowPos(m_window, opener, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    UpdateWindow(m_window);
    set_window_cloaked(m_window, false);
    return true;
  }

  // Creates the browser view and gives it to the page that asked. The asking script waits until
  // the deferral completes.
  void embed(ICoreWebView2Environment *environment,
             ICoreWebView2NewWindowRequestedEventArgs *args) {
    ICoreWebView2Deferral *deferral = nullptr;
    if (FAILED(args->GetDeferral(&deferral)) || !deferral) {
      args->put_Handled(TRUE);
      destroy();
      return;
    }
    args->AddRef();
    auto self = shared_from_this();
    auto answer = [args, deferral](ICoreWebView2 *webview) {
      if (webview) {
        args->put_NewWindow(webview);
      }
      args->put_Handled(TRUE);
      deferral->Complete();
      deferral->Release();
      args->Release();
    };
    using handler_t = webview2_callback<
        ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, HRESULT,
        ICoreWebView2Controller *>;
    auto *handler = new handler_t(
        mswebview2::
            IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler,
        [self, answer](HRESULT res, ICoreWebView2Controller *controller) {
          if (SUCCEEDED(res) && controller && !self->m_window) {
            // The window went meanwhile
            controller->Close();
          }
          const bool ready = SUCCEEDED(res) && controller && self->m_window &&
                             self->set_up(controller);
          answer(ready ? self->m_webview : nullptr);
          if (!ready) {
            self->destroy();
          }
          return S_OK;
        });
    auto res = environment->CreateCoreWebView2Controller(m_window, handler);
    handler->Release();
    if (FAILED(res)) {
      answer(nullptr);
      destroy();
    }
  }

  // Closes the window now, its document not asked.
  void destroy() {
    if (m_window) {
      DestroyWindow(m_window);
    }
  }

private:
  static constexpr UINT_PTR close_timer_id = 1;
  static constexpr UINT close_wait_ms = 1000;
  static constexpr UINT close_message = WM_APP;

  static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp,
                                      LPARAM lp) {
    win32_edge_second_window *w{};
    if (msg == WM_NCCREATE) {
      auto *lpcs{reinterpret_cast<LPCREATESTRUCT>(lp)};
      w = static_cast<win32_edge_second_window *>(lpcs->lpCreateParams);
      w->m_window = hwnd;
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(w));
      enable_non_client_dpi_scaling_if_needed(hwnd);
      apply_window_theme(hwnd);
    } else {
      w = reinterpret_cast<win32_edge_second_window *>(
          GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return w ? w->on_message(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
  }

  LRESULT on_message(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
      if (m_background) {
        RECT r{};
        GetClientRect(m_window, &r);
        FillRect(reinterpret_cast<HDC>(wp), &r, m_background);
        return 1;
      }
      break;
    case WM_SIZE:
      resize_webview();
      return 0;
    case WM_MOVE:
      on_moved();
      return 0;
    case 0x02E0 /*WM_DPICHANGED*/: {
      // The bounds Windows suggests, as the main window takes them
      const auto *r = reinterpret_cast<const RECT *>(lp);
      SetWindowPos(m_window, nullptr, r->left, r->top, r->right - r->left,
                   r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
      on_moved();
      return 0;
    }
    case WM_SETTINGCHANGE: {
      const auto *area = reinterpret_cast<const wchar_t *>(lp);
      if (area && lstrcmpW(area, L"ImmersiveColorSet") == 0) {
        apply_window_theme(m_window);
      }
      return 0;
    }
    case WM_ACTIVATE:
      if (LOWORD(wp) != WA_INACTIVE) {
        focus();
      }
      return 0;
    case WM_CLOSE:
      ask_to_close();
      return 0;
    case WM_TIMER:
      if (wp == close_timer_id) {
        destroy();
        return 0;
      }
      break;
    case close_message:
      destroy();
      return 0;
    case WM_DESTROY:
      on_destroy();
      return 0;
    default:
      break;
    }
    return DefWindowProcW(m_window, msg, wp, lp);
  }

  // The document closes itself, so its unload events run (a controller closed at once ends it
  // without them); one that doesn't answer is closed by the timer.
  void ask_to_close() {
    const bool is_asked = m_closed_by_user;
    m_closed_by_user = true;
    if (!is_asked && m_options.on_close_requested) {
      m_options.on_close_requested();
    }
    if (!m_webview) {
      destroy();
      return;
    }
    if (!is_asked) {
      SetTimer(m_window, close_timer_id, close_wait_ms, nullptr);
      m_webview->ExecuteScript(L"window.close()", nullptr);
    }
  }

  bool set_up(ICoreWebView2Controller *controller) {
    ICoreWebView2 *webview = nullptr;
    ICoreWebView2Settings *settings = nullptr;
    if (FAILED(controller->get_CoreWebView2(&webview)) || !webview) {
      return false;
    }
    controller->AddRef();
    m_controller = controller;
    m_webview = webview;
    if (FAILED(webview->get_Settings(&settings)) || !settings) {
      return false;
    }
    settings->put_AreDevToolsEnabled(m_debug ? TRUE : FALSE);
    settings->put_IsStatusBarEnabled(FALSE);
    // Nothing listens to this document's messages
    settings->put_IsWebMessageEnabled(FALSE);
    settings->Release();
    if (m_options.has_background) {
      set_default_background(controller, m_options.background);
    }

    ::EventRegistrationToken token;
    std::weak_ptr<win32_edge_second_window> weak = shared_from_this();
    auto *close_requested =
        new webview2_callback<ICoreWebView2WindowCloseRequestedEventHandler,
                              ICoreWebView2 *, IUnknown *>(
            mswebview2::IID_ICoreWebView2WindowCloseRequestedEventHandler,
            [weak](ICoreWebView2 *, IUnknown *) {
              // Posted: the controller isn't closed inside its own event
              auto self = weak.lock();
              if (self && self->m_window) {
                PostMessageW(self->m_window, close_message, 0, 0);
              }
              return S_OK;
            });
    webview->add_WindowCloseRequested(close_requested, &token);
    close_requested->Release();
    auto *title_changed =
        new webview2_callback<ICoreWebView2DocumentTitleChangedEventHandler,
                              ICoreWebView2 *, IUnknown *>(
            mswebview2::IID_ICoreWebView2DocumentTitleChangedEventHandler,
            [weak](ICoreWebView2 *sender, IUnknown *) {
              auto self = weak.lock();
              LPWSTR title = nullptr;
              if (self && self->m_window &&
                  SUCCEEDED(sender->get_DocumentTitle(&title)) && title) {
                if (*title) {
                  SetWindowTextW(self->m_window, title);
                }
                CoTaskMemFree(title);
              }
              return S_OK;
            });
    webview->add_DocumentTitleChanged(title_changed, &token);
    title_changed->Release();
    auto *permission_requested =
        new webview2_callback<ICoreWebView2PermissionRequestedEventHandler,
                              ICoreWebView2 *,
                              ICoreWebView2PermissionRequestedEventArgs *>(
            mswebview2::IID_ICoreWebView2PermissionRequestedEventHandler,
            [](ICoreWebView2 *,
               ICoreWebView2PermissionRequestedEventArgs *args) {
              COREWEBVIEW2_PERMISSION_KIND kind;
              args->get_PermissionKind(&kind);
              if (kind == COREWEBVIEW2_PERMISSION_KIND_CLIPBOARD_READ) {
                args->put_State(COREWEBVIEW2_PERMISSION_STATE_ALLOW);
              }
              return S_OK;
            });
    webview->add_PermissionRequested(permission_requested, &token);
    permission_requested->Release();

    resize_webview();
    controller->put_IsVisible(TRUE);
    if (GetActiveWindow() == m_window) {
      focus();
    }
    return true;
  }

  void resize_webview() {
    RECT bounds{};
    if (m_controller && !IsIconic(m_window) &&
        GetClientRect(m_window, &bounds)) {
      m_controller->put_Bounds(bounds);
    }
  }

  void on_moved() {
    if (m_controller) {
      m_controller->NotifyParentWindowPositionChanged();
    }
  }

  void focus() {
    if (m_controller) {
      m_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    }
  }

  void release_background() {
    if (m_background) {
      DeleteObject(m_background);
      m_background = nullptr;
    }
  }

  void on_destroy() {
    auto self = std::move(m_self);
    KillTimer(m_window, close_timer_id);
    if (m_options.on_closed) {
      m_options.on_closed(m_closed_by_user);
    }
    if (m_controller) {
      m_controller->Close();
      m_controller->Release();
      m_controller = nullptr;
    }
    if (m_webview) {
      m_webview->Release();
      m_webview = nullptr;
    }
    SetWindowLongPtrW(m_window, GWLP_USERDATA, 0);
    m_window = nullptr;
    release_background();
    m_on_gone();
  }

  new_window_t m_options;
  bool m_debug{};
  std::function<void()> m_on_gone;
  // Held while the native window exists
  std::shared_ptr<win32_edge_second_window> m_self;
  HWND m_window{};
  HBRUSH m_background{};
  ICoreWebView2Controller *m_controller{};
  ICoreWebView2 *m_webview{};
  bool m_closed_by_user{};
};

class win32_edge_engine : public engine_base {
public:
  win32_edge_engine(bool debug, void *window) : engine_base{!window} {
    window_init(window);
    try {
      window_settings(debug);
    } catch (...) {
      // A window shown before WebView2 was ready (early_window) mustn't outlive a failed start:
      // destroyed without the wndproc, so its WM_DESTROY posts no quit message
      if (m_is_window_shown && m_window && owns_window()) {
        SetWindowLongPtrW(m_window, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(&DefWindowProcW));
        DestroyWindow(m_window);
        m_window = nullptr;
      }
      throw;
    }
    dispatch_size_default();
  }

  virtual ~win32_edge_engine() {
    close_second_windows();
    if (m_com_handler) {
      m_com_handler->Release();
      m_com_handler = nullptr;
    }
    if (m_webview) {
      m_webview->Release();
      m_webview = nullptr;
    }
    if (m_controller) {
      m_controller->Release();
      m_controller = nullptr;
    }
    // Replace wndproc to avoid callbacks and other bad things during
    // destruction.
    auto wndproc = reinterpret_cast<LONG_PTR>(
        +[](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
          return DefWindowProcW(hwnd, msg, wp, lp);
        });
    if (m_widget) {
      SetWindowLongPtrW(m_widget, GWLP_WNDPROC, wndproc);
    }
    if (m_window && owns_window()) {
      SetWindowLongPtrW(m_window, GWLP_WNDPROC, wndproc);
    }
    if (m_widget) {
      DestroyWindow(m_widget);
      m_widget = nullptr;
    }
    if (m_window) {
      if (owns_window()) {
        DestroyWindow(m_window);
        on_window_destroyed(true);
      }
      m_window = nullptr;
    }
    if (owns_window()) {
      // Not strictly needed for windows to close immediately but aligns
      // behavior across backends.
      deplete_run_loop_event_queue();
    }
    // We need the message window in order to deplete the event queue.
    if (m_message_window) {
      SetWindowLongPtrW(m_message_window, GWLP_WNDPROC, wndproc);
      DestroyWindow(m_message_window);
      m_message_window = nullptr;
    }
  }

  win32_edge_engine(const win32_edge_engine &other) = delete;
  win32_edge_engine &operator=(const win32_edge_engine &other) = delete;
  win32_edge_engine(win32_edge_engine &&other) = delete;
  win32_edge_engine &operator=(win32_edge_engine &&other) = delete;

protected:
  noresult run_impl() override {
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    return {};
  }
  result<void *> window_impl() override {
    if (m_window) {
      return m_window;
    }
    return error_info{WEBVIEW_ERROR_INVALID_STATE};
  }
  result<void *> widget_impl() override {
    if (m_widget) {
      return m_widget;
    }
    return error_info{WEBVIEW_ERROR_INVALID_STATE};
  }
  result<void *> browser_controller_impl() override {
    if (m_controller) {
      return m_controller;
    }
    return error_info{WEBVIEW_ERROR_INVALID_STATE};
  }
  noresult terminate_impl() override {
    PostQuitMessage(0);
    return {};
  }
  noresult dispatch_impl(dispatch_fn_t f) override {
    PostMessageW(m_message_window, WM_APP, 0, (LPARAM) new dispatch_fn_t(f));
    return {};
  }

  noresult set_title_impl(const std::string &title) override {
    SetWindowTextW(m_window, widen_string(title).c_str());
    return {};
  }

  noresult set_size_impl(int width, int height, webview_hint_t hints) override {
    auto style = GetWindowLong(m_window, GWL_STYLE);
    if (hints == WEBVIEW_HINT_FIXED) {
      style &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
    } else {
      style |= (WS_THICKFRAME | WS_MAXIMIZEBOX);
    }
    SetWindowLong(m_window, GWL_STYLE, style);

    if (hints == WEBVIEW_HINT_MAX) {
      m_maxsz.x = width;
      m_maxsz.y = height;
    } else if (hints == WEBVIEW_HINT_MIN) {
      m_minsz.x = width;
      m_minsz.y = height;
    } else {
      auto dpi = get_window_dpi(m_window);
      m_dpi = dpi;
      auto scaled_size =
          scale_size(width, height, get_default_window_dpi(), dpi);
      auto frame_size =
          make_window_frame_size(m_window, scaled_size.cx, scaled_size.cy, dpi);
      SetWindowPos(m_window, nullptr, 0, 0, frame_size.cx, frame_size.cy,
                   SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE |
                       SWP_FRAMECHANGED);
    }
    return window_show();
  }

  noresult navigate_impl(const std::string &url) override {
    auto wurl = widen_string(url);
    m_webview->Navigate(wurl.c_str());
    return {};
  }

  noresult eval_impl(const std::string &js) override {
    // TODO: Skip if no content has begun loading yet. Can't check with
    //       ICoreWebView2::get_Source because it returns "about:blank".
    // The destructor runs the dispatch queue after the browser is released: a script queued
    // then (a binding's late reply) has nowhere to go
    if (!m_webview) {
      return {};
    }
    auto wjs = widen_string(js);
    m_webview->ExecuteScript(wjs.c_str(), nullptr);
    return {};
  }

  noresult set_html_impl(const std::string &html) override {
    m_webview->NavigateToString(widen_string(html).c_str());
    return {};
  }

  user_script add_user_script_impl(const std::string &js) override {
    auto wjs = widen_string(js);
    std::wstring script_id;
    bool done{};
    webview2_user_script_added_handler handler{[&](HRESULT res, LPCWSTR id) {
      if (SUCCEEDED(res)) {
        script_id = id;
      }
      done = true;
    }};
    auto res =
        m_webview->AddScriptToExecuteOnDocumentCreated(wjs.c_str(), &handler);
    if (SUCCEEDED(res)) {
      // We want to guard against executing the default `set_size` prematurely
      set_default_size_guard(true);
      // Sadly we need to pump the event loop in order to get the script ID.
      run_event_loop_while([&] { return !done; });
      // The user's `set_size` may have been executed from the depleted event queue,
      // and if so, guard against putting the default `set_size` back onto the queue.
      if (!m_is_window_shown) {
        set_default_size_guard(false);
        dispatch_size_default();
      }
    }
    // TODO: There's a non-zero chance that we didn't get the script ID.
    //       We need to convey the error somehow.
    return user_script{
        js, user_script::impl_ptr{new user_script::impl{script_id, wjs},
                                  [](user_script::impl *p) { delete p; }}};
  }

  void
  remove_all_user_scripts_impl(const std::list<user_script> &scripts) override {
    for (const auto &script : scripts) {
      const auto &id = script.get_impl().get_id();
      m_webview->RemoveScriptToExecuteOnDocumentCreated(id.c_str());
    }
  }

  bool are_user_scripts_equal_impl(const user_script &first,
                                   const user_script &second) override {
    const auto &first_id = first.get_impl().get_id();
    const auto &second_id = second.get_impl().get_id();
    return first_id == second_id;
  }

private:
  void window_init(void *window) {
    if (!is_webview2_available()) {
      throw exception{WEBVIEW_ERROR_MISSING_DEPENDENCY,
                      "WebView2 is unavailable"};
    }

    HINSTANCE hInstance = GetModuleHandle(nullptr);
    // The window shown before WebView2 is ready (early_window): its background paints the window
    // and the widget until WebView2 draws
    const auto &early = early_window();
    HBRUSH early_background =
        owns_window() && early.show && early.has_background
            ? CreateSolidBrush(RGB((early.background >> 16) & 0xff,
                                   (early.background >> 8) & 0xff,
                                   early.background & 0xff))
            : nullptr;

    if (owns_window()) {
      m_com_init = {COINIT_APARTMENTTHREADED};
      enable_dpi_awareness();

      HICON icon = (HICON)LoadImage(
          hInstance, IDI_APPLICATION, IMAGE_ICON, GetSystemMetrics(SM_CXICON),
          GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);

      // Create a top-level window.
      WNDCLASSEXW wc;
      ZeroMemory(&wc, sizeof(WNDCLASSEX));
      wc.cbSize = sizeof(WNDCLASSEX);
      wc.hInstance = hInstance;
      wc.lpszClassName = L"webview";
      wc.hIcon = icon;
      wc.hbrBackground = early_background;
      wc.lpfnWndProc = (WNDPROC)(+[](HWND hwnd, UINT msg, WPARAM wp,
                                     LPARAM lp) -> LRESULT {
        win32_edge_engine *w{};

        if (msg == WM_NCCREATE) {
          auto *lpcs{reinterpret_cast<LPCREATESTRUCT>(lp)};
          w = static_cast<win32_edge_engine *>(lpcs->lpCreateParams);
          w->m_window = hwnd;
          SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(w));
          enable_non_client_dpi_scaling_if_needed(hwnd);
          apply_window_theme(hwnd);
        } else {
          w = reinterpret_cast<win32_edge_engine *>(
              GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }

        if (!w) {
          return DefWindowProcW(hwnd, msg, wp, lp);
        }

        switch (msg) {
        case WM_SIZE:
          w->resize_widget();
          break;
        case WM_CLOSE:
          DestroyWindow(hwnd);
          break;
        case WM_DESTROY:
          w->close_second_windows();
          w->m_window = nullptr;
          SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
          w->on_window_destroyed();
          break;
        case WM_GETMINMAXINFO: {
          auto lpmmi = (LPMINMAXINFO)lp;
          // m_minsz and m_maxsz are in DPI-independent units (see set_size),
          // so they must be scaled to the current DPI before handing them to
          // Windows, which interprets them as physical pixels.
          auto dpi = get_window_dpi(hwnd);
          auto scale = [dpi](int value) {
            return scale_value_for_dpi(value, get_default_window_dpi(), dpi);
          };
          if (w->m_maxsz.x > 0 && w->m_maxsz.y > 0) {
            lpmmi->ptMaxSize = {scale(w->m_maxsz.x), scale(w->m_maxsz.y)};
            lpmmi->ptMaxTrackSize = lpmmi->ptMaxSize;
          }
          if (w->m_minsz.x > 0 && w->m_minsz.y > 0) {
            lpmmi->ptMinTrackSize = {scale(w->m_minsz.x), scale(w->m_minsz.y)};
          }
        } break;
        case WM_MOVE: {
          // The WebView renders on the monitor its top-level window is on, and
          // only learns that the window moved when told so. Without this, the
          // WebView keeps the rasterization scale of the previous monitor after
          // the window is dragged to one with a different DPI.
          w->on_window_moved();
          break;
        }
        case 0x02E0 /*WM_DPICHANGED*/: {
          auto dpi = static_cast<int>(HIWORD(wp));
          w->on_dpi_changed(dpi, reinterpret_cast<const RECT *>(lp));
          break;
        }
        case WM_SETTINGCHANGE: {
          auto *area = reinterpret_cast<const wchar_t *>(lp);
          if (area) {
            w->on_system_setting_change(area);
          }
          break;
        }
        case WM_ACTIVATE:
          if (LOWORD(wp) != WA_INACTIVE) {
            w->focus_webview();
          }
          break;
        default:
          return DefWindowProcW(hwnd, msg, wp, lp);
        }
        return 0;
      });
      RegisterClassExW(&wc);

      // The app's frame (early_window): created where and as large as it was left, so the window
      // never shows elsewhere first. Created on the target monitor, the window has that monitor's
      // DPI from the start (per-monitor awareness), the DPI the app converted the rectangle for
      const bool framed =
          early.has_frame && early.frame_width > 0 && early.frame_height > 0;
      CreateWindowW(L"webview", L"", WS_OVERLAPPEDWINDOW,
                    framed ? early.frame_x : CW_USEDEFAULT,
                    framed ? early.frame_y : CW_USEDEFAULT,
                    framed ? early.frame_width : 0,
                    framed ? early.frame_height : 0, nullptr, nullptr,
                    hInstance, this);
      if (!m_window) {
        throw exception{WEBVIEW_ERROR_INVALID_STATE, "Window is null"};
      }
      on_window_created();

      m_dpi = get_window_dpi(m_window);
      if (early.show) {
        // Shown now, as the app will look, while WebView2 starts (embed). Cloaked while it's shown
        // and paints its background: Windows' open animation would otherwise fade in the window's
        // unpainted (white) surface
        set_window_cloaked(m_window, true);
        if (!early.title.empty()) {
          SetWindowTextW(m_window, widen_string(early.title).c_str());
        }
        if (framed) {
          // Its size is the frame's: no default size follows
          ShowWindow(m_window,
                     early.maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL);
          UpdateWindow(m_window);
          SetFocus(m_window);
          m_is_window_shown = true;
          set_default_size_guard(true);
        } else if (early.width > 0 && early.height > 0) {
          set_size(early.width, early.height, WEBVIEW_HINT_NONE);
        } else {
          window_show();
        }
        set_window_cloaked(m_window, false);
      }
    } else {
      m_window = IsWindow(static_cast<HWND>(window))
                     ? static_cast<HWND>(window)
                     : *(static_cast<HWND *>(window));
      m_dpi = get_window_dpi(m_window);
    }
    // Create a window that WebView2 will be embedded into.
    WNDCLASSEXW widget_wc{};
    widget_wc.cbSize = sizeof(WNDCLASSEX);
    widget_wc.hInstance = hInstance;
    widget_wc.lpszClassName = L"webview_widget";
    widget_wc.hbrBackground = early_background;
    widget_wc.lpfnWndProc = (WNDPROC)(+[](HWND hwnd, UINT msg, WPARAM wp,
                                          LPARAM lp) -> LRESULT {
      win32_edge_engine *w{};

      if (msg == WM_NCCREATE) {
        auto *lpcs{reinterpret_cast<LPCREATESTRUCT>(lp)};
        w = static_cast<win32_edge_engine *>(lpcs->lpCreateParams);
        w->m_widget = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(w));
      } else {
        w = reinterpret_cast<win32_edge_engine *>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
      }

      if (!w) {
        return DefWindowProcW(hwnd, msg, wp, lp);
      }

      switch (msg) {
      case WM_SIZE:
        w->resize_webview();
        break;
      case WM_DESTROY:
        w->m_widget = nullptr;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;
      default:
        return DefWindowProcW(hwnd, msg, wp, lp);
      }
      return 0;
    });
    RegisterClassExW(&widget_wc);
    CreateWindowExW(WS_EX_CONTROLPARENT, L"webview_widget", nullptr, WS_CHILD,
                    0, 0, 0, 0, m_window, nullptr, hInstance, this);
    if (!m_widget) {
      throw exception{WEBVIEW_ERROR_INVALID_STATE, "Widget window is null"};
    }
    // An early window (early_window) already has its size, and no WM_SIZE comes to give it to the
    // widget
    resize_widget();

    // Create a message-only window for internal messaging.
    WNDCLASSEXW message_wc{};
    message_wc.cbSize = sizeof(WNDCLASSEX);
    message_wc.hInstance = hInstance;
    message_wc.lpszClassName = L"webview_message";
    message_wc.lpfnWndProc = (WNDPROC)(+[](HWND hwnd, UINT msg, WPARAM wp,
                                           LPARAM lp) -> LRESULT {
      win32_edge_engine *w{};

      if (msg == WM_NCCREATE) {
        auto *lpcs{reinterpret_cast<LPCREATESTRUCT>(lp)};
        w = static_cast<win32_edge_engine *>(lpcs->lpCreateParams);
        w->m_message_window = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(w));
      } else {
        w = reinterpret_cast<win32_edge_engine *>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
      }

      if (!w) {
        return DefWindowProcW(hwnd, msg, wp, lp);
      }

      switch (msg) {
      case WM_APP:
        if (auto f = (dispatch_fn_t *)(lp)) {
          (*f)();
          delete f;
        }
        break;
      case WM_DESTROY:
        w->m_message_window = nullptr;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;
      default:
        return DefWindowProcW(hwnd, msg, wp, lp);
      }
      return 0;
    });
    RegisterClassExW(&message_wc);
    CreateWindowExW(0, L"webview_message", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE,
                    nullptr, hInstance, this);
    if (!m_message_window) {
      throw exception{WEBVIEW_ERROR_INVALID_STATE, "Message window is null"};
    }
  }

  void window_settings(bool debug) {
    auto cb =
        std::bind(&win32_edge_engine::on_message, this, std::placeholders::_1);
    embed(m_widget, debug, cb).ensure_ok();
  }

  noresult window_show() {
    if (owns_window() && !m_is_window_shown) {
      ShowWindow(m_window, SW_SHOW);
      UpdateWindow(m_window);
      SetFocus(m_window);
      m_is_window_shown = true;
    }
    return {};
  }
  noresult embed(HWND wnd, bool debug, msg_cb_t cb) {
    std::atomic_flag flag = ATOMIC_FLAG_INIT;
    flag.test_and_set();

    wchar_t currentExePath[MAX_PATH];
    GetModuleFileNameW(nullptr, currentExePath, MAX_PATH);
    wchar_t *currentExeName = PathFindFileNameW(currentExePath);

    wchar_t dataPath[MAX_PATH];
    if (!SUCCEEDED(
            SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, dataPath))) {
      return error_info{WEBVIEW_ERROR_UNSPECIFIED, "SHGetFolderPathW failed"};
    }
    wchar_t userDataFolder[MAX_PATH];
    PathCombineW(userDataFolder, dataPath, currentExeName);

    m_com_handler = new webview2_com_handler(
        wnd, cb,
        [&](ICoreWebView2Controller *controller, ICoreWebView2 *webview) {
          if (!controller || !webview) {
            flag.clear();
            return;
          }
          controller->AddRef();
          webview->AddRef();
          m_controller = controller;
          m_webview = webview;
          flag.clear();
        });

    m_com_handler->set_attempt_handler([&] {
      return m_webview2_loader.create_environment_with_options(
          nullptr, userDataFolder, nullptr, m_com_handler);
    });
    m_com_handler->try_create_environment();

    // Pump the message loop until WebView2 has finished initialization.
    bool got_quit_msg = false;
    MSG msg;
    while (flag.test_and_set() && GetMessageW(&msg, nullptr, 0, 0) >= 0) {
      if (msg.message == WM_QUIT) {
        got_quit_msg = true;
        break;
      }
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (got_quit_msg) {
      return error_info{WEBVIEW_ERROR_CANCELED};
    }
    if (!m_controller || !m_webview) {
      return error_info{WEBVIEW_ERROR_INVALID_STATE};
    }
    ICoreWebView2Settings *settings = nullptr;
    auto res = m_webview->get_Settings(&settings);
    if (res != S_OK) {
      return error_info{WEBVIEW_ERROR_UNSPECIFIED, "get_Settings failed"};
    }
    res = settings->put_AreDevToolsEnabled(debug ? TRUE : FALSE);
    if (res != S_OK) {
      return error_info{WEBVIEW_ERROR_UNSPECIFIED,
                        "put_AreDevToolsEnabled failed"};
    }
    res = settings->put_IsStatusBarEnabled(FALSE);
    if (res != S_OK) {
      return error_info{WEBVIEW_ERROR_UNSPECIFIED,
                        "put_IsStatusBarEnabled failed"};
    }
    add_init_script("function(message) {\n\
  return window.chrome.webview.postMessage(message);\n\
}");
    // The early window's background is WebView2's too until the page paints: no white between
    const auto &early = early_window();
    if (owns_window() && early.show && early.has_background) {
      set_default_background(m_controller, early.background);
    }
    if (new_window_hook()) {
      listen_for_new_windows(debug);
    }
    resize_webview();
    m_controller->put_IsVisible(TRUE);
    ShowWindow(m_widget, SW_SHOW);
    UpdateWindow(m_widget);
    if (owns_window()) {
      focus_webview();
    }
    return {};
  }

  void listen_for_new_windows(bool debug) {
    auto *handler =
        new webview2_callback<ICoreWebView2NewWindowRequestedEventHandler,
                              ICoreWebView2 *,
                              ICoreWebView2NewWindowRequestedEventArgs *>(
            mswebview2::IID_ICoreWebView2NewWindowRequestedEventHandler,
            [this, debug](ICoreWebView2 *,
                          ICoreWebView2NewWindowRequestedEventArgs *args) {
              on_new_window_requested(args, debug);
              return S_OK;
            });
    ::EventRegistrationToken token;
    m_webview->add_NewWindowRequested(handler, &token);
    handler->Release();
  }

  void on_new_window_requested(ICoreWebView2NewWindowRequestedEventArgs *args,
                               bool debug) {
    const auto &hook = new_window_hook();
    LPWSTR uri = nullptr;
    if (!hook) {
      return;
    }
    // The webview's own window has gone, and a second one goes with it
    if (!m_window) {
      args->put_Handled(TRUE);
      return;
    }
    if (FAILED(args->get_Uri(&uri)) || !uri) {
      return;
    }
    new_window_t options;
    const auto action = hook(narrow_string(uri), options);
    CoTaskMemFree(uri);
    if (action == new_window_action::platform_default) {
      return;
    }
    auto *environment = m_com_handler ? m_com_handler->environment() : nullptr;
    if (action == new_window_action::refuse || !environment) {
      args->put_Handled(TRUE);
      return;
    }
    auto id = ++m_last_second_window;
    auto second =
        std::make_shared<win32_edge_second_window>(options, debug, [this, id] {
          m_second_windows.remove_if(
              [id](const second_window_t &s) { return s.first == id; });
        });
    m_second_windows.emplace_back(id, second);
    if (!second->create(m_window)) {
      m_second_windows.pop_back();
      args->put_Handled(TRUE);
      return;
    }
    second->embed(environment, args);
  }

  // They go with the webview's own window.
  void close_second_windows() {
    const auto windows = m_second_windows;
    for (const auto &second : windows) {
      second.second->destroy();
    }
  }

  void resize_widget() {
    if (m_widget) {
      RECT r{};
      if (GetClientRect(GetParent(m_widget), &r)) {
        MoveWindow(m_widget, r.left, r.top, r.right - r.left, r.bottom - r.top,
                   TRUE);
      }
    }
  }

  void resize_webview() {
    if (m_widget && m_controller) {
      RECT bounds{};
      if (GetClientRect(m_widget, &bounds)) {
        m_controller->put_Bounds(bounds);
      }
    }
  }

  void focus_webview() {
    if (m_controller) {
      m_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    }
  }

  bool is_webview2_available() const noexcept {
    LPWSTR version_info = nullptr;
    auto res = m_webview2_loader.get_available_browser_version_string(
        nullptr, &version_info);
    // The result will be equal to HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
    // if the WebView2 runtime is not installed.
    auto ok = SUCCEEDED(res) && version_info;
    if (version_info) {
      CoTaskMemFree(version_info);
    }
    return ok;
  }

  void on_dpi_changed(int dpi, const RECT *suggested_rect) {
    // Resize and reposition the window to the bounds suggested by Windows.
    // These are what make the window land where the pointer is, and applying
    // a size of our own instead keeps the window straddling the monitor edge,
    // which makes it flip back and forth between the two DPIs while dragged.
    // See
    // https://learn.microsoft.com/windows/win32/hidpi/wm-dpichanged#remarks
    if (suggested_rect) {
      SetWindowPos(m_window, nullptr, suggested_rect->left, suggested_rect->top,
                   suggested_rect->right - suggested_rect->left,
                   suggested_rect->bottom - suggested_rect->top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
    }
    m_dpi = dpi;
    // The window is now on a monitor with another scale. The WebView updates
    // its rasterization scale once it learns that its top-level window moved;
    // resizing the window alone does not tell it (see RasterizationScale:
    // https://learn.microsoft.com/microsoft-edge/webview2/reference/win32/icorewebview2controller3#get_rasterizationscale).
    on_window_moved();
  }

  void on_window_moved() {
    if (m_controller) {
      m_controller->NotifyParentWindowPositionChanged();
    }
  }

  void on_system_setting_change(const wchar_t *area) {
    // Detect light/dark mode change in system.
    if (lstrcmpW(area, L"ImmersiveColorSet") == 0) {
      apply_window_theme(m_window);
    }
  }

  void run_event_loop_while(std::function<bool()> fn) override {
    MSG msg;
    while (fn() && GetMessageW(&msg, nullptr, 0, 0) > 0) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }

  // The app is expected to call CoInitializeEx before
  // CreateCoreWebView2EnvironmentWithOptions.
  // Source: https://docs.microsoft.com/en-us/microsoft-edge/webview2/reference/win32/webview2-idl#createcorewebview2environmentwithoptions
  com_init_wrapper m_com_init;
  HWND m_window = nullptr;
  HWND m_widget = nullptr;
  HWND m_message_window = nullptr;
  POINT m_minsz = POINT{0, 0};
  POINT m_maxsz = POINT{0, 0};
  DWORD m_main_thread = GetCurrentThreadId();
  ICoreWebView2 *m_webview = nullptr;
  ICoreWebView2Controller *m_controller = nullptr;
  webview2_com_handler *m_com_handler = nullptr;
  mswebview2::loader m_webview2_loader;
  int m_dpi{};
  bool m_is_window_shown{};
  using second_window_t =
      std::pair<unsigned int, std::shared_ptr<win32_edge_second_window>>;
  std::list<second_window_t> m_second_windows;
  unsigned int m_last_second_window{};
};

} // namespace detail

using browser_engine = detail::win32_edge_engine;

} // namespace webview

#endif // defined(WEBVIEW_PLATFORM_WINDOWS) && defined(WEBVIEW_EDGE)
#endif // defined(__cplusplus) && !defined(WEBVIEW_HEADER)
#endif // WEBVIEW_BACKENDS_WIN32_EDGE_HH

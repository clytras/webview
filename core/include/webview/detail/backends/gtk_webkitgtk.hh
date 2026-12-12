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

#ifndef WEBVIEW_BACKENDS_GTK_WEBKITGTK_HH
#define WEBVIEW_BACKENDS_GTK_WEBKITGTK_HH

#if defined(__cplusplus) && !defined(WEBVIEW_HEADER)

#include "../../macros.h"

#if defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_GTK)

//
// ====================================================================
//
// This implementation uses webkit2gtk backend. It requires GTK and
// WebKitGTK libraries. Proper compiler flags can be retrieved via:
//
//   pkg-config --cflags --libs gtk4 webkitgtk-6.0
//   pkg-config --cflags --libs gtk+-3.0 webkit2gtk-4.1
//   pkg-config --cflags --libs gtk+-3.0 webkit2gtk-4.0
//
// ====================================================================
//

#include "../../errors.hh"
#include "../../types.hh"
#include "../engine_base.hh"
#include "../platform/linux/gtk/compat.hh"
#include "../platform/linux/webkitgtk/compat.hh"
#include "../platform/linux/webkitgtk/dmabuf.hh"
#include "../user_script.hh"

#include <functional>
#include <list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <gtk/gtk.h>

#if GTK_MAJOR_VERSION >= 4

#include <jsc/jsc.h>
#include <webkit/webkit.h>

#elif GTK_MAJOR_VERSION >= 3

#include <JavaScriptCore/JavaScript.h>
#include <webkit2/webkit2.h>

#endif

#include <fcntl.h>
#include <sys/stat.h>

namespace webview {
namespace detail {

class user_script::impl {
public:
  impl(WebKitUserScript *script) : m_script{script} {
    webkit_user_script_ref(script);
  }

  ~impl() { webkit_user_script_unref(m_script); }

  impl(const impl &) = delete;
  impl &operator=(const impl &) = delete;
  impl(impl &&) = delete;
  impl &operator=(impl &&) = delete;

  WebKitUserScript *get_native() const { return m_script; }

private:
  WebKitUserScript *m_script{};
};

#if GTK_MAJOR_VERSION < 4
inline gboolean maximize_at_first_map(GtkWidget *window, GdkEvent *, gpointer) {
  g_signal_handlers_disconnect_by_func(
      window, reinterpret_cast<gpointer>(maximize_at_first_map), nullptr);
  gtk_window_maximize(GTK_WINDOW(window));
  return FALSE;
}
#endif

// A window the page opened (new_window_hook): a top-level window with a web view related to the
// opener's, which is what keeps the link between the two documents. It lives from create() until
// the native window is destroyed.
class gtk_second_window
    : public std::enable_shared_from_this<gtk_second_window> {
public:
  gtk_second_window(const new_window_t &options, std::function<void()> on_gone)
      : m_options(options), m_on_gone(on_gone) {}

  virtual ~gtk_second_window() = default;
  gtk_second_window(const gtk_second_window &other) = delete;
  gtk_second_window &operator=(const gtk_second_window &other) = delete;
  gtk_second_window(gtk_second_window &&other) = delete;
  gtk_second_window &operator=(gtk_second_window &&other) = delete;

  // Creates the window, not shown until the web view asks for it (ready-to-show). The result is
  // its web view, for WebKit to load the page into.
  GtkWidget *create(WebKitWebView *opener, GtkWindow *opener_window) {
    m_self = shared_from_this();
    m_opener = opener_window;
    m_window = gtk_compat::window_new();
    auto *window = GTK_WINDOW(m_window);
    gtk_window_set_title(window, m_options.title.c_str());
    if (m_options.has_frame && m_options.frame_width > 0 &&
        m_options.frame_height > 0) {
      gtk_window_set_default_size(window, m_options.frame_width,
                                  m_options.frame_height);
#if GTK_MAJOR_VERSION < 4
      if (m_options.has_position) {
        gtk_window_move(window, m_options.frame_x, m_options.frame_y);
      }
#endif
    }
    if (m_options.maximized) {
      // Asked again at the first map, as the main window's is
      gtk_window_maximize(window);
#if GTK_MAJOR_VERSION < 4
      g_signal_connect(m_window, "map-event", G_CALLBACK(maximize_at_first_map),
                       nullptr);
#endif
    }
#if GTK_MAJOR_VERSION < 4
    gtk_window_set_focus_on_map(window, m_options.activate);
#endif

    // It has the opener's settings and its content manager: its message handler is there, and its
    // scripts are kept out by the engine (block_user_scripts_at)
    m_webview = webkitgtk_compat::web_view_new_with_related_view(opener);
    g_object_ref_sink(m_webview);
    if (m_options.has_background) {
      const auto part = [this](unsigned int shift) {
        return static_cast<float>((m_options.background >> shift) & 0xff) / 255;
      };
      const GdkRGBA color{part(16), part(8), part(0), 1};
      webkit_web_view_set_background_color(WEBKIT_WEB_VIEW(m_webview), &color);
    }
    gtk_compat::window_set_child(window, m_webview);
    gtk_compat::widget_set_visible(m_webview, true);

    g_signal_connect(m_webview, "ready-to-show",
                     G_CALLBACK(+[](WebKitWebView *, gpointer arg) {
                       static_cast<gtk_second_window *>(arg)->show();
                     }),
                     this);
    g_signal_connect(m_webview, "close",
                     G_CALLBACK(+[](WebKitWebView *, gpointer arg) {
                       // Later: the web view isn't destroyed inside its own signal
                       static_cast<gtk_second_window *>(arg)->destroy_after(0);
                     }),
                     this);
    g_signal_connect(
        m_webview, "notify::title",
        G_CALLBACK(+[](WebKitWebView *, GParamSpec *, gpointer arg) {
          static_cast<gtk_second_window *>(arg)->on_title_changed();
        }),
        this);
#if GTK_MAJOR_VERSION >= 4
    g_signal_connect(m_window, "close-request",
                     G_CALLBACK(+[](GtkWindow *, gpointer arg) -> gboolean {
                       static_cast<gtk_second_window *>(arg)->ask_to_close();
                       return TRUE;
                     }),
                     this);
#else
    g_signal_connect(
        m_window, "delete-event",
        G_CALLBACK(+[](GtkWidget *, GdkEvent *, gpointer arg) -> gboolean {
          static_cast<gtk_second_window *>(arg)->ask_to_close();
          return TRUE;
        }),
        this);
#endif

    if (m_options.on_created) {
      m_options.on_created(m_window);
    }
    return m_webview;
  }

  // Closes the window now, its document not asked.
  void destroy() {
    if (!m_window) {
      return;
    }
    auto self = std::move(m_self);
    if (m_options.on_closed) {
      m_options.on_closed(m_closed_by_user);
    }
    g_signal_handlers_disconnect_by_data(m_window, this);
    g_signal_handlers_disconnect_by_data(m_webview, this);
    auto *window = m_window;
    m_window = nullptr;
#if GTK_MAJOR_VERSION >= 4
    gtk_window_destroy(GTK_WINDOW(window));
#else
    gtk_widget_destroy(window);
#endif
    g_object_unref(m_webview);
    m_webview = nullptr;
    m_on_gone();
  }

private:
  static constexpr guint close_wait_ms = 1000;
  static constexpr guint focus_wait_ms = 1000;

  void show() {
    gtk_widget_grab_focus(m_webview);
    if (!m_options.activate) {
      keep_opener_in_front();
    }
    gtk_compat::widget_set_visible(m_window, true);
  }

  // The opener's window, if it has the focus now, stays in front with it. A Wayland compositor has
  // no word for a window shown without the focus and gives it to a new one, so it's asked for back
  // when the new one gets it. An X11 window manager leaves the focus, and still puts the new one on
  // top.
  void keep_opener_in_front() {
    auto *opener = m_opener;
    if (!opener || !gtk_window_is_active(opener)) {
      return;
    }
#if GTK_MAJOR_VERSION < 4
    if (!gtk_compat::is_wayland(m_window)) {
      g_signal_connect_object(
          m_window, "map-event",
          G_CALLBACK(+[](GtkWidget *window, GdkEvent *, gpointer arg) {
            g_signal_handlers_disconnect_by_data(window, arg);
            gtk_compat::window_activate(GTK_WINDOW(arg));
            return gboolean{FALSE};
          }),
          opener, static_cast<GConnectFlags>(0));
      return;
    }
#endif
    const auto id = g_signal_connect_object(
        m_window, "notify::is-active",
        G_CALLBACK(+[](GtkWindow *window, GParamSpec *, gpointer arg) {
          if (gtk_window_is_active(window)) {
            g_signal_handlers_disconnect_by_data(window, arg);
            gtk_compat::window_activate(GTK_WINDOW(arg));
          }
        }),
        opener, static_cast<GConnectFlags>(0));
    // Not for a focus the user gives it later
    using weak_t = std::pair<std::weak_ptr<gtk_second_window>, gulong>;
    g_timeout_add_full(
        G_PRIORITY_DEFAULT, focus_wait_ms,
        +[](gpointer arg) -> gboolean {
          const auto *watch = static_cast<weak_t *>(arg);
          auto self = watch->first.lock();
          if (self && self->m_window &&
              g_signal_handler_is_connected(self->m_window, watch->second)) {
            g_signal_handler_disconnect(self->m_window, watch->second);
          }
          return G_SOURCE_REMOVE;
        },
        new weak_t(shared_from_this(), id),
        +[](gpointer arg) { delete static_cast<weak_t *>(arg); });
  }

  // The document is asked first, so its unload events run; one that doesn't answer is closed after
  // the wait.
  void ask_to_close() {
    const bool is_asked = m_closed_by_user;
    m_closed_by_user = true;
    if (!is_asked) {
      if (m_options.on_close_requested) {
        m_options.on_close_requested();
      }
      destroy_after(close_wait_ms);
      webkit_web_view_try_close(WEBKIT_WEB_VIEW(m_webview));
    }
  }

  void destroy_after(guint wait_ms) {
    using weak_t = std::weak_ptr<gtk_second_window>;
    g_timeout_add_full(
        G_PRIORITY_DEFAULT, wait_ms,
        +[](gpointer arg) -> gboolean {
          if (auto self = static_cast<weak_t *>(arg)->lock()) {
            self->destroy();
          }
          return G_SOURCE_REMOVE;
        },
        new weak_t(shared_from_this()),
        +[](gpointer arg) { delete static_cast<weak_t *>(arg); });
  }

  void on_title_changed() {
    const auto *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(m_webview));
    if (title && *title) {
      gtk_window_set_title(GTK_WINDOW(m_window), title);
    }
  }

  new_window_t m_options;
  std::function<void()> m_on_gone;
  // Held while the native window exists
  std::shared_ptr<gtk_second_window> m_self;
  // The opener's window closes this one before it goes
  GtkWindow *m_opener{};
  GtkWidget *m_window{};
  GtkWidget *m_webview{};
  bool m_closed_by_user{};
};

class gtk_webkit_engine : public engine_base {
public:
  gtk_webkit_engine(bool debug, void *window) : engine_base{!window} {
    window_init(window);
    window_settings(debug);
    // The app's frame (early_window): size, place and maximized set before the window is shown,
    // shown now, and no default size follows
    const auto &early = early_window();
    if (owns_window() && early.has_frame && early.frame_width > 0 &&
        early.frame_height > 0) {
      gtk_window_set_default_size(GTK_WINDOW(m_window), early.frame_width,
                                  early.frame_height);
#if GTK_MAJOR_VERSION < 4
      if (early.has_position) {
        gtk_window_move(GTK_WINDOW(m_window), early.frame_x, early.frame_y);
      }
#endif
      if (early.maximized) {
        // Wayland takes it before the window is shown. An X11 window manager (Mutter) drops a
        // maximize asked before it manages the window, so it's asked again at the first map
        gtk_window_maximize(GTK_WINDOW(m_window));
#if GTK_MAJOR_VERSION < 4
        g_signal_connect(G_OBJECT(m_window), "map-event",
                         G_CALLBACK(maximize_at_first_map), nullptr);
#endif
      }
      set_default_size_guard(true);
      window_show();
    } else {
      dispatch_size_default();
    }
  }

  gtk_webkit_engine(const gtk_webkit_engine &) = delete;
  gtk_webkit_engine &operator=(const gtk_webkit_engine &) = delete;
  gtk_webkit_engine(gtk_webkit_engine &&) = delete;
  gtk_webkit_engine &operator=(gtk_webkit_engine &&) = delete;

  virtual ~gtk_webkit_engine() {
    close_second_windows();
    if (m_window) {
      if (owns_window()) {
        // Disconnect handlers to avoid callbacks invoked during destruction.
        g_signal_handlers_disconnect_by_data(GTK_WINDOW(m_window), this);
        gtk_window_close(GTK_WINDOW(m_window));
        on_window_destroyed(true);
      } else {
        gtk_compat::window_remove_child(GTK_WINDOW(m_window),
                                        GTK_WIDGET(m_webview));
      }
    }
    if (m_webview) {
      g_object_unref(m_webview);
    }
    if (owns_window()) {
      // Needed for the window to close immediately.
      deplete_run_loop_event_queue();
    }
  }

protected:
  result<void *> window_impl() override {
    if (m_window) {
      return m_window;
    }
    return error_info{WEBVIEW_ERROR_INVALID_STATE};
  }

  result<void *> widget_impl() override {
    if (m_webview) {
      return m_webview;
    }
    return error_info{WEBVIEW_ERROR_INVALID_STATE};
  }

  result<void *> browser_controller_impl() override {
    if (m_webview) {
      return m_webview;
    }
    return error_info{WEBVIEW_ERROR_INVALID_STATE};
  }

  noresult run_impl() override {
    m_stop_run_loop = false;
    while (!m_stop_run_loop) {
      g_main_context_iteration(nullptr, TRUE);
    }
    return {};
  }

  noresult terminate_impl() override {
    return dispatch_impl([&] { m_stop_run_loop = true; });
  }

  noresult dispatch_impl(std::function<void()> f) override {
    g_idle_add_full(G_PRIORITY_HIGH_IDLE, (GSourceFunc)([](void *fn) -> int {
                      (*static_cast<dispatch_fn_t *>(fn))();
                      return G_SOURCE_REMOVE;
                    }),
                    new std::function<void()>(f),
                    [](void *fn) { delete static_cast<dispatch_fn_t *>(fn); });
    return {};
  }

  noresult set_title_impl(const std::string &title) override {
    gtk_window_set_title(GTK_WINDOW(m_window), title.c_str());
    return {};
  }

  noresult set_size_impl(int width, int height, webview_hint_t hints) override {
    gtk_window_set_resizable(GTK_WINDOW(m_window), hints != WEBVIEW_HINT_FIXED);
    if (hints == WEBVIEW_HINT_NONE || hints == WEBVIEW_HINT_FIXED) {
      gtk_compat::window_set_size(GTK_WINDOW(m_window), width, height);
    } else if (hints == WEBVIEW_HINT_MIN) {
      gtk_widget_set_size_request(m_window, width, height);
    } else if (hints == WEBVIEW_HINT_MAX) {
      gtk_compat::window_set_max_size(GTK_WINDOW(m_window), width, height);
    } else {
      return error_info{WEBVIEW_ERROR_INVALID_ARGUMENT, "Invalid hint"};
    }
    return window_show();
  }

  noresult navigate_impl(const std::string &url) override {
    webkit_web_view_load_uri(WEBKIT_WEB_VIEW(m_webview), url.c_str());
    return {};
  }

  noresult set_html_impl(const std::string &html) override {
    webkit_web_view_load_html(WEBKIT_WEB_VIEW(m_webview), html.c_str(),
                              nullptr);
    return {};
  }

  noresult eval_impl(const std::string &js) override {
    // URI is null before content has begun loading.
    if (!webkit_web_view_get_uri(WEBKIT_WEB_VIEW(m_webview))) {
      return {};
    }
#if (WEBKIT_MAJOR_VERSION == 2 && WEBKIT_MINOR_VERSION >= 40) ||               \
    WEBKIT_MAJOR_VERSION > 2
    webkit_web_view_evaluate_javascript(WEBKIT_WEB_VIEW(m_webview), js.c_str(),
                                        static_cast<gssize>(js.size()), nullptr,
                                        nullptr, nullptr, nullptr, nullptr);
#else
    webkit_web_view_run_javascript(WEBKIT_WEB_VIEW(m_webview), js.c_str(),
                                   nullptr, nullptr, nullptr);
#endif
    return {};
  }

  user_script add_user_script_impl(const std::string &js) override {
    std::vector<const char *> blocked;
    for (const auto &pattern : m_no_script_patterns) {
      blocked.push_back(pattern.c_str());
    }
    blocked.push_back(nullptr);
    auto *wk_script = webkit_user_script_new(
        js.c_str(), WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, blocked.data());
    webkit_user_content_manager_add_script(m_user_content_manager, wk_script);
    user_script script{
        js, user_script::impl_ptr{new user_script::impl{wk_script},
                                  [](user_script::impl *p) { delete p; }}};
    webkit_user_script_unref(wk_script);
    return script;
  }

  void remove_all_user_scripts_impl(
      const std::list<user_script> & /*scripts*/) override {
    webkit_user_content_manager_remove_all_scripts(m_user_content_manager);
  }

  bool are_user_scripts_equal_impl(const user_script &first,
                                   const user_script &second) override {
    auto *wk_first = first.get_impl().get_native();
    auto *wk_second = second.get_impl().get_native();
    return wk_first == wk_second;
  }

private:
#if GTK_MAJOR_VERSION >= 4
  static char *get_string_from_js_result(JSCValue *r) {
    return jsc_value_to_string(r);
  }
#else
  static char *get_string_from_js_result(WebKitJavascriptResult *r) {
    char *s;
#if (WEBKIT_MAJOR_VERSION == 2 && WEBKIT_MINOR_VERSION >= 22) ||               \
    WEBKIT_MAJOR_VERSION > 2
    JSCValue *value = webkit_javascript_result_get_js_value(r);
    s = jsc_value_to_string(value);
#else
    JSGlobalContextRef ctx = webkit_javascript_result_get_global_context(r);
    JSValueRef value = webkit_javascript_result_get_value(r);
    JSStringRef js = JSValueToStringCopy(ctx, value, nullptr);
    size_t n = JSStringGetMaximumUTF8CStringSize(js);
    s = g_new(char, n);
    JSStringGetUTF8CString(js, s, n);
    JSStringRelease(js);
#endif
    return s;
  }
#endif

  void window_init(void *window) {
    m_window = static_cast<GtkWidget *>(window);
    if (owns_window()) {
      if (!gtk_compat::init_check()) {
        throw exception{WEBVIEW_ERROR_UNSPECIFIED, "GTK init failed"};
      }
      m_window = gtk_compat::window_new();
      on_window_created();
      auto on_window_destroy = +[](GtkWidget *, gpointer arg) {
        auto *w = static_cast<gtk_webkit_engine *>(arg);
        w->close_second_windows();
        w->m_window = nullptr;
        w->on_window_destroyed();
      };
      g_signal_connect(G_OBJECT(m_window), "destroy",
                       G_CALLBACK(on_window_destroy), this);
    }
    webkit_dmabuf::apply_webkit_dmabuf_workaround();
    // Initialize webview widget
    m_webview = webkit_web_view_new();
    g_object_ref_sink(m_webview);
    if (auto &hook = configure_hook()) {
      hook(m_webview);
    }
    WebKitUserContentManager *manager = m_user_content_manager =
        webkit_web_view_get_user_content_manager(WEBKIT_WEB_VIEW(m_webview));
    webkitgtk_compat::connect_script_message_received(
        manager, "__webview__",
        [this](WebKitUserContentManager *, const std::string &r) {
          on_message(r);
        });
    webkitgtk_compat::user_content_manager_register_script_message_handler(
        manager, "__webview__");
    add_init_script("function(message) {\n\
  return window.webkit.messageHandlers.__webview__.postMessage(message);\n\
}");
  }

  void window_settings(bool debug) {
    WebKitSettings *settings =
        webkit_web_view_get_settings(WEBKIT_WEB_VIEW(m_webview));
    webkit_settings_set_javascript_can_access_clipboard(settings, true);
    if (debug) {
      webkit_settings_set_enable_write_console_messages_to_stdout(settings,
                                                                  true);
      webkit_settings_set_enable_developer_extras(settings, true);
    }
    if (new_window_hook()) {
      // The page may open its window without a click
      webkit_settings_set_javascript_can_open_windows_automatically(settings,
                                                                    true);
      g_signal_connect(
          m_webview, "create",
          G_CALLBACK(+[](WebKitWebView *, WebKitNavigationAction *action,
                         gpointer arg) -> GtkWidget * {
            return static_cast<gtk_webkit_engine *>(arg)
                ->on_new_window_requested(action);
          }),
          this);
    }
  }

  GtkWidget *on_new_window_requested(WebKitNavigationAction *action) {
    const auto &hook = new_window_hook();
    auto *request = webkit_navigation_action_get_request(action);
    const auto *uri = request ? webkit_uri_request_get_uri(request) : nullptr;
    if (!hook || !m_window) {
      return nullptr;
    }
    new_window_t options;
    // The platform's own answer is no window, the same as a refusal
    if (hook(uri ? uri : "", options) != new_window_action::open) {
      return nullptr;
    }
    block_user_scripts_at(uri ? uri : "");
    auto id = ++m_last_second_window;
    auto second = std::make_shared<gtk_second_window>(options, [this, id] {
      m_second_windows.remove_if(
          [id](const second_window_t &s) { return s.first == id; });
    });
    m_second_windows.emplace_back(id, second);
    auto *window = GTK_IS_WINDOW(m_window) ? GTK_WINDOW(m_window) : nullptr;
    return second->create(WEBKIT_WEB_VIEW(m_webview), window);
  }

  // The second window's document has the engine's content manager: its scripts skip that address,
  // from now on and at every load. WebKit's pattern has no port, query or fragment; an address
  // without a host (about:blank) has no pattern, and gets the scripts.
  void block_user_scripts_at(const std::string &url) {
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) {
      return;
    }
    const auto host = scheme_end + 3;
    const auto path = url.find('/', host);
    if (path == std::string::npos) {
      return;
    }
    auto authority = url.substr(host, path - host);
    const auto port = authority.rfind(':');
    if (port != std::string::npos &&
        authority.find(']', port) == std::string::npos) {
      authority.resize(port);
    }
    const auto pattern = url.substr(0, host) + authority +
                         url.substr(path, url.find_first_of("?#", path) - path);
    for (const auto &known : m_no_script_patterns) {
      if (known == pattern) {
        return;
      }
    }
    m_no_script_patterns.push_back(pattern);
    add_user_scripts_again();
  }

  // They go with the webview's own window.
  void close_second_windows() {
    const auto windows = m_second_windows;
    for (const auto &second : windows) {
      second.second->destroy();
    }
  }

  noresult window_show() {
    if (m_is_window_shown) {
      return {};
    }
    gtk_compat::window_set_child(GTK_WINDOW(m_window), GTK_WIDGET(m_webview));
    gtk_compat::widget_set_visible(GTK_WIDGET(m_webview), true);

    if (owns_window()) {
      gtk_widget_grab_focus(GTK_WIDGET(m_webview));
      gtk_compat::widget_set_visible(GTK_WIDGET(m_window), true);
    }
    m_is_window_shown = true;
    return {};
  }

  void run_event_loop_while(std::function<bool()> fn) override {
    while (fn()) {
      g_main_context_iteration(nullptr, TRUE);
    }
  }

  GtkWidget *m_window{};
  GtkWidget *m_webview{};
  WebKitUserContentManager *m_user_content_manager{};
  bool m_stop_run_loop{};
  bool m_is_window_shown{};
  using second_window_t =
      std::pair<unsigned int, std::shared_ptr<gtk_second_window>>;
  std::list<second_window_t> m_second_windows;
  std::list<std::string> m_no_script_patterns;
  unsigned int m_last_second_window{};
};

} // namespace detail

using browser_engine = detail::gtk_webkit_engine;

} // namespace webview

#endif // defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_GTK)
#endif // defined(__cplusplus) && !defined(WEBVIEW_HEADER)
#endif // WEBVIEW_BACKENDS_GTK_WEBKITGTK_HH

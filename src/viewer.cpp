#include "ipc.h"
#include "renderer.h"

#include <gio/gio.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <webkit2/webkit2.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#ifndef RESOURCE_PATH
#error "RESOURCE_PATH must be defined"
#endif

namespace mp {
namespace {

constexpr const char* kAppName = "mark-preview";
#ifndef MARK_PREVIEW_ICON
#define MARK_PREVIEW_ICON "mark-preview"
#endif
constexpr size_t kMaxMarkdownBytes = 64 * 1024 * 1024;
constexpr int kDebounceMs = 100;
constexpr size_t kMaxConcurrentClients = 16;
constexpr size_t kMaxPendingOpens = 32;
constexpr int kClientReadDeadlineMs = 150;

enum class ReadStatus { Ok, NotFound, Unreadable, InvalidUtf8 };

struct FileIdentity {
    dev_t dev = 0;
    ino_t ino = 0;
    time_t mtim_sec = 0;
    long mtim_nsec = 0;
    off_t size = 0;
    bool valid = false;

    bool operator==(const FileIdentity& o) const {
        return valid && o.valid && dev == o.dev && ino == o.ino &&
               mtim_sec == o.mtim_sec && mtim_nsec == o.mtim_nsec && size == o.size;
    }
};

struct GVariantGuard {
    GVariant* ptr = nullptr;
    explicit GVariantGuard(GVariant* v) : ptr(v ? g_variant_ref_sink(v) : nullptr) {}
    ~GVariantGuard() { if (ptr) g_variant_unref(ptr); }
    GVariantGuard(const GVariantGuard&) = delete;
    GVariantGuard& operator=(const GVariantGuard&) = delete;
};

ReadStatus ReadFileUtf8(const std::string& path, std::string& out, FileIdentity& id_out) {
    out.clear();
    id_out = {};
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        return (errno == ENOENT || errno == ENOTDIR) ? ReadStatus::NotFound : ReadStatus::Unreadable;
    }
    struct stat st{};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<size_t>(st.st_size) > kMaxMarkdownBytes) {
        close(fd);
        return ReadStatus::Unreadable;
    }
    id_out = { st.st_dev, st.st_ino, st.st_mtim.tv_sec, st.st_mtim.tv_nsec, st.st_size, true };
    const size_t expected = static_cast<size_t>(st.st_size);
    out.resize(expected);
    size_t total = 0;
    while (total < expected) {
        ssize_t n = read(fd, out.data() + total, expected - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            out.clear();
            return ReadStatus::Unreadable;
        }
        if (n == 0) break;
        total += static_cast<size_t>(n);
    }
    close(fd);
    out.resize(total);
    if (!out.empty() && !g_utf8_validate(out.data(), static_cast<gssize>(out.size()), nullptr)) {
        out.clear();
        return ReadStatus::InvalidUtf8;
    }
    return ReadStatus::Ok;
}

bool HasControlChars(const std::string& s) {
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7f) return true;
    }
    return false;
}

// Strip ASCII control characters and Unicode bidirectional formatting characters
// before placing untrusted strings (e.g. hovered URLs) in the status bar.
std::string SanitizeDisplayText(const std::string& in) {
    if (!g_utf8_validate(in.data(), static_cast<gssize>(in.size()), nullptr)) {
        gchar* safe = g_filename_display_name(in.c_str());
        std::string res = safe ? safe : "";
        g_free(safe);
        return SanitizeDisplayText(res);
    }
    std::string out;
    out.reserve(in.size());
    const gchar* p = in.c_str();
    while (*p) {
        gunichar cp = g_utf8_get_char(p);
        const gchar* next = g_utf8_next_char(p);
        bool blocked = (cp < 0x20 || cp == 0x7f || (cp >= 0x80 && cp <= 0x9f) ||
                        cp == 0x061C || cp == 0x200E || cp == 0x200F ||
                        (cp >= 0x202A && cp <= 0x202E) ||
                        (cp >= 0x2066 && cp <= 0x2069));
        if (!blocked) out.append(p, static_cast<size_t>(next - p));
        p = next;
    }
    return out;
}

std::string DisplayFilename(const std::string& native_path) {
    gchar* disp = g_filename_display_name(native_path.c_str());
    std::string out = disp ? SanitizeDisplayText(disp) : "";
    g_free(disp);
    return out;
}

bool PercentDecode(const std::string& in, std::string& out) {
    out.clear();
    out.reserve(in.size());
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            int hi = hex(in[i + 1]);
            int lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                char decoded = static_cast<char>((hi << 4) | lo);
                if (decoded == '\0') return false;
                out.push_back(decoded);
                i += 2;
                continue;
            }
        }
        if (in[i] == '\0') return false;
        out.push_back(in[i]);
    }
    return true;
}

bool IsMarkdownPath(const std::string& path) {
    size_t dot = path.rfind('.');
    if (dot == std::string::npos || dot + 1 >= path.size()) return false;
    std::string ext = path.substr(dot + 1);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext == "md" || ext == "markdown" || ext == "mdown" || ext == "mkd" || ext == "mkdn";
}

std::string BasenameOf(const std::string& path) {
    size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string DirnameOf(const std::string& path) {
    size_t slash = path.rfind('/');
    if (slash == std::string::npos) return ".";
    if (slash == 0) return "/";
    return path.substr(0, slash);
}

std::string CanonicalizeAbsolute(const std::string& path) {
    if (path.empty()) return {};
    std::string full = path;
    if (full[0] != '/') {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof(cwd))) {
            full = std::string(cwd) + "/" + full;
        }
    }
    gchar* canon = g_canonicalize_filename(full.c_str(), nullptr);
    std::string out = canon ? canon : full;
    g_free(canon);
    return out;
}

// Unified parser for mp-doc: links shared by hover preview and link activation.
bool ParseLocalDocLink(const std::string& url,
                       const std::string& current_path,
                       std::string& decoded_rel_out,
                       std::string& abs_target_out) {
    if (current_path.empty() || url.rfind("mp-doc:", 0) != 0) return false;
    if (HasControlChars(url)) return false;
    std::string raw = url.substr(7);
    size_t cut = raw.find_first_of("#?");
    if (cut != std::string::npos) raw.resize(cut);
    std::string decoded;
    if (!PercentDecode(raw, decoded) || decoded.empty() || decoded[0] == '/') return false;
    if (HasControlChars(decoded) || !IsMarkdownPath(decoded)) return false;
    decoded_rel_out = decoded;
    abs_target_out = CanonicalizeAbsolute(DirnameOf(current_path) + "/" + decoded);
    return true;
}

bool StringContainsCaseInsensitive(const char* haystack, const char* needle) {
    if (!haystack || !needle) return false;
    size_t nlen = std::strlen(needle);
    for (const char* p = haystack; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               std::tolower(static_cast<unsigned char>(p[i])) ==
               std::tolower(static_cast<unsigned char>(needle[i]))) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

bool HasExplicitGtkThemeEnv() {
    const char* env_theme = std::getenv("GTK_THEME");
    return env_theme && env_theme[0] != '\0';
}

// Serve packaged assets strictly from the read-only GResource bundle.
void ServeAsset(WebKitURISchemeRequest* request, gpointer data) {
    auto* bundle = static_cast<GResource*>(data);
    const char* path = webkit_uri_scheme_request_get_path(request);
    std::string key = std::string("/viewer") + (path ? path : "");
    GError* error = nullptr;
    GBytes* bytes = g_resource_lookup_data(bundle, key.c_str(), G_RESOURCE_LOOKUP_FLAGS_NONE, &error);
    if (!bytes) {
        webkit_uri_scheme_request_finish_error(request, error);
        g_error_free(error);
        return;
    }
    const char* mime = g_str_has_suffix(path, ".js") ? "application/javascript" :
                       g_str_has_suffix(path, ".css") ? "text/css" :
                       g_str_has_suffix(path, ".woff2") ? "font/woff2" :
                       "application/octet-stream";
    GInputStream* stream = g_memory_input_stream_new_from_bytes(bytes);
    webkit_uri_scheme_request_finish(request, stream, static_cast<gint64>(g_bytes_get_size(bytes)), mime);
    g_object_unref(stream);
    g_bytes_unref(bytes);
}

class ViewerApp;

class ViewerWindow {
public:
    ViewerWindow(ViewerApp* app, WebKitWebContext* ctx, Theme theme, bool is_spare);
    ~ViewerWindow();

    GtkWidget* widget() const { return window_; }
    bool is_spare() const { return is_spare_; }

    void Claim(const std::string& activation_token);
    void OpenFile(const std::string& path, bool present_after_inject = false);
    void ShowWelcome();
    void ApplyTheme(Theme theme);
    void Reload();
    void ReloadAt(long scroll_y);
    void ShowAndPresent();

private:
    void ConfigureWebView();
    void ApplyWindowChromeTheme();
    void LoadSpareShell();
    void LoadHtml(const std::string& html, bool enable_js_markup, long scroll_y);
    void InjectIntoShell(const BodyResult& body, long scroll_y, bool present_after_inject);
    void PresentOnce();
    void CancelPendingPresent();
    void WatchFile(const std::string& path, const FileIdentity& expected_id);
    void StopWatching();
    void UpdateTitle();
    void UpdateStatusFile();
    void UpdateStatusReloadTime();
    void FollowLink(const std::string& url);
    void OpenExternalUri(const std::string& url);
    void SetZoom(double factor);
    void ShowErrorDialog(const std::string& msg);
    void ShowOpenDialog();
    void ShowAboutDialog();

    static gboolean OnDecidePolicy(WebKitWebView*, WebKitPolicyDecision*, WebKitPolicyDecisionType, gpointer);
    static void OnLoadChanged(WebKitWebView*, WebKitLoadEvent, gpointer);
    static gboolean OnLoadFailed(WebKitWebView*, WebKitLoadEvent, gchar*, GError*, gpointer);
    static void OnWebProcessTerminated(WebKitWebView*, WebKitWebProcessTerminationReason, gpointer);
    static void OnMouseTargetChanged(WebKitWebView*, WebKitHitTestResult*, guint, gpointer);
    static gboolean OnContextMenu(WebKitWebView*, WebKitContextMenu*, GdkEvent*, WebKitHitTestResult*, gpointer);
    static void OnFileMonitorChanged(GFileMonitor*, GFile*, GFile*, GFileMonitorEvent, gpointer);
    static gboolean OnDebounceTimer(gpointer);
    static gboolean OnDragDrop(GtkWidget*, GdkDragContext*, gint, gint, guint, gpointer);
    static void OnDragDataReceived(GtkWidget*, GdkDragContext*, gint, gint, GtkSelectionData*, guint, guint, gpointer);
    static gboolean OnKeyPress(GtkWidget*, GdkEventKey*, gpointer);
    static gboolean OnMapEvent(GtkWidget*, GdkEvent*, gpointer);
    static void OnDestroy(GtkWidget*, gpointer);

    ViewerApp* app_ = nullptr;
    GtkWidget* window_ = nullptr;
    GtkWindowGroup* window_group_ = nullptr;
    GtkWidget* status_box_ = nullptr;
    GtkWidget* status_left_ = nullptr;
    GtkWidget* status_right_ = nullptr;
    GtkCssProvider* css_provider_ = nullptr;
    WebKitWebView* webview_ = nullptr;
    GFileMonitor* monitor_ = nullptr;
    guint debounce_id_ = 0;
    guint present_timeout_id_ = 0;

    Theme theme_ = Theme::Dark;
    bool is_spare_ = false;
    bool shell_ready_ = false;
    bool load_failed_ = false;
    uint64_t shell_gen_ = 0;
    uint64_t active_load_gen_ = 0;
    bool presented_ = false;
    bool has_startup_token_ = false;
    bool drop_pending_ = false;
    double zoom_ = 1.0;
    long pending_scroll_y_ = 0;
    bool current_uses_js_ = false;
    std::string current_path_;
    std::string watched_basename_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

class ViewerApp {
public:
    explicit ViewerApp(bool daemon_mode);
    ~ViewerApp();

    bool Init();
    int Run(const std::string& initial_file);

    bool daemon_mode() const { return daemon_mode_; }
    GDBusConnection* dbus() const { return dbus_; }
    void OnWindowDestroyed(ViewerWindow* win);
    void OnSpareReady();
    void OnSpareProcessDied(ViewerWindow* win);
    void OpenRequest(const std::string& path, const std::string& activation_token);

private:
    enum class SocketStartResult { Started, AlreadyRunning, Failed };

    struct ClientConn {
        ViewerApp* app = nullptr;
        int fd = -1;
        guint io_watch = 0;
        guint timeout_id = 0;
        uint32_t expected_len = 0;
        size_t hdr_read = 0;
        unsigned char hdr[4]{};
        std::string payload;
    };

    struct QueuedOpen {
        std::string path;
        std::string token;
    };

    Theme DetectThemeSync();
    void QueryPortalThemeAsync();
    void SetupThemeWatchers();
    void OnThemeChanged(Theme new_theme);
    SocketStartResult StartSocketServer();
    void StopSocketServer();
    void UpdateListenWatch();
    void CloseClient(ClientConn* c);
    void EnqueueOpen(std::string path, std::string token);
    void DrainOpenQueue();
    void EnsureSpare();
    void ScheduleSpare();

    static gboolean OnSocketReadable(GIOChannel*, GIOCondition, gpointer);
    static gboolean OnResumeListenTimer(gpointer);
    static gboolean OnClientReadable(GIOChannel*, GIOCondition, gpointer);
    static gboolean OnClientTimeout(gpointer);
    static gboolean OnDrainQueueIdle(gpointer);
    static gboolean OnReplenishTimer(gpointer);
    static void OnPortalSignal(GDBusConnection*, const gchar*, const gchar*, const gchar*,
                               const gchar*, GVariant*, gpointer);
    static void OnPortalAppeared(GDBusConnection*, const gchar*, const gchar*, gpointer);
    static void OnGtkSettingsChanged(GObject*, GParamSpec*, gpointer);
    static gboolean OnUnixSignal(gpointer);

    bool daemon_mode_ = false;
    Theme theme_ = Theme::Dark;
    WebKitWebContext* context_ = nullptr;
    GDBusConnection* dbus_ = nullptr;
    guint portal_sub_id_ = 0;
    guint portal_watch_id_ = 0;
    bool has_portal_theme_ = false;

    int lock_fd_ = -1;
    std::string lock_path_;
    int listen_fd_ = -1;
    guint listen_watch_id_ = 0;
    guint listen_resume_id_ = 0;
    bool listen_paused_emfile_ = false;
    std::string socket_path_;
    std::vector<ClientConn*> clients_;
    std::deque<QueuedOpen> open_queue_;
    guint drain_idle_id_ = 0;

    ViewerWindow* spare_ = nullptr;
    guint spare_timer_id_ = 0;
    unsigned spare_crash_streak_ = 0;
    std::vector<ViewerWindow*> active_windows_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

// ---------------- ViewerWindow ----------------

ViewerWindow::ViewerWindow(ViewerApp* app, WebKitWebContext* ctx, Theme theme, bool is_spare)
    : app_(app), theme_(theme), is_spare_(is_spare) {
    window_ = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_default_size(GTK_WINDOW(window_), 1000, 800);
    gtk_window_set_title(GTK_WINDOW(window_), kAppName);
    gtk_window_set_icon_name(GTK_WINDOW(window_), MARK_PREVIEW_ICON);
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    gtk_window_set_wmclass(GTK_WINDOW(window_), kAppName, kAppName);
    G_GNUC_END_IGNORE_DEPRECATIONS

    // Separate window group per preview window so a dialog on one window never blocks others.
    window_group_ = gtk_window_group_new();
    gtk_window_group_add_window(window_group_, GTK_WINDOW(window_));

    css_provider_ = gtk_css_provider_new();

    GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(window_), vbox);

    webview_ = WEBKIT_WEB_VIEW(webkit_web_view_new_with_context(ctx));
    ConfigureWebView();
    gtk_box_pack_start(GTK_BOX(vbox), GTK_WIDGET(webview_), TRUE, TRUE, 0);

    status_box_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_name(status_box_, "mp-status");
    status_left_ = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(status_left_), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(status_left_), PANGO_ELLIPSIZE_MIDDLE);
    status_right_ = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(status_right_), 1.0f);
    gtk_box_pack_start(GTK_BOX(status_box_), status_left_, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(status_box_), status_right_, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(vbox), status_box_, FALSE, FALSE, 0);

    // Handle drop explicitly so hovering a dragged file over WebKit never opens it before drop.
    GtkTargetEntry targets[] = { { const_cast<char*>("text/uri-list"), 0, 0 } };
    auto dest_flags = static_cast<GtkDestDefaults>(GTK_DEST_DEFAULT_MOTION | GTK_DEST_DEFAULT_HIGHLIGHT);
    gtk_drag_dest_set(window_, dest_flags, targets, 1, GDK_ACTION_COPY);
    gtk_drag_dest_set(GTK_WIDGET(webview_), dest_flags, targets, 1, GDK_ACTION_COPY);
    g_signal_connect(window_, "drag-drop", G_CALLBACK(OnDragDrop), this);
    g_signal_connect(webview_, "drag-drop", G_CALLBACK(OnDragDrop), this);
    g_signal_connect(window_, "drag-data-received", G_CALLBACK(OnDragDataReceived), this);
    g_signal_connect(webview_, "drag-data-received", G_CALLBACK(OnDragDataReceived), this);

    g_signal_connect(window_, "key-press-event", G_CALLBACK(OnKeyPress), this);
    g_signal_connect(window_, "map-event", G_CALLBACK(OnMapEvent), this);
    g_signal_connect(window_, "destroy", G_CALLBACK(OnDestroy), this);

    ApplyWindowChromeTheme();
    gtk_widget_show_all(vbox);

    if (is_spare_) {
        LoadSpareShell();
        gtk_widget_realize(window_);
    }
}

ViewerWindow::~ViewerWindow() {
    *alive_ = false;
    CancelPendingPresent();
    StopWatching();
    if (webview_) {
        g_signal_handlers_disconnect_by_data(webview_, this);
        webview_ = nullptr;
    }
    if (window_group_) {
        g_object_unref(window_group_);
        window_group_ = nullptr;
    }
    if (css_provider_) {
        g_object_unref(css_provider_);
        css_provider_ = nullptr;
    }
}

void ViewerWindow::ConfigureWebView() {
    WebKitSettings* s = webkit_web_view_get_settings(webview_);
    webkit_settings_set_allow_file_access_from_file_urls(s, FALSE);
    webkit_settings_set_allow_universal_access_from_file_urls(s, FALSE);
    webkit_settings_set_enable_html5_local_storage(s, FALSE);
    webkit_settings_set_enable_html5_database(s, FALSE);
    webkit_settings_set_enable_page_cache(s, FALSE);
    webkit_settings_set_enable_webgl(s, FALSE);
    webkit_settings_set_enable_media(s, FALSE);
    webkit_settings_set_enable_mediasource(s, FALSE);
    webkit_settings_set_enable_webaudio(s, FALSE);
    webkit_settings_set_enable_developer_extras(s, FALSE);
    webkit_settings_set_enable_javascript_markup(s, FALSE);

    g_signal_connect(webview_, "decide-policy", G_CALLBACK(OnDecidePolicy), this);
    g_signal_connect(webview_, "load-changed", G_CALLBACK(OnLoadChanged), this);
    g_signal_connect(webview_, "load-failed", G_CALLBACK(OnLoadFailed), this);
    g_signal_connect(webview_, "web-process-terminated", G_CALLBACK(OnWebProcessTerminated), this);
    g_signal_connect(webview_, "mouse-target-changed", G_CALLBACK(OnMouseTargetChanged), this);
    g_signal_connect(webview_, "context-menu", G_CALLBACK(OnContextMenu), this);
}

void ViewerWindow::LoadSpareShell() {
    shell_ready_ = false;
    load_failed_ = false;
    shell_gen_ = ++active_load_gen_;
    WebKitSettings* s = webkit_web_view_get_settings(webview_);
    webkit_settings_set_enable_javascript_markup(s, FALSE);
    std::string shell = Renderer::ShellHtml(theme_);
    webkit_web_view_load_html(webview_, shell.c_str(), "mp-view://assets/");
}

void ViewerWindow::ApplyWindowChromeTheme() {
    const char* bg = ThemeBackground(theme_);
    const char* bar_bg = theme_ == Theme::Dark ? "#161b22" : "#f6f8fa";
    const char* bar_fg = theme_ == Theme::Dark ? "#8b949e" : "#57606a";
    const char* border = theme_ == Theme::Dark ? "#30363d" : "#d0d7de";

    GdkRGBA rgba;
    gdk_rgba_parse(&rgba, bg);
    webkit_web_view_set_background_color(webview_, &rgba);

    std::string css = std::string("window { background-color: ") + bg + "; }\n"
        "#mp-status { background-color: " + bar_bg + "; color: " + bar_fg +
        "; border-top: 1px solid " + border + "; padding: 3px 10px; font-size: 11px; }\n";
    gtk_css_provider_load_from_data(css_provider_, css.c_str(), -1, nullptr);

    auto apply = [&](GtkWidget* w) {
        GtkStyleContext* sc = gtk_widget_get_style_context(w);
        gtk_style_context_add_provider(sc, GTK_STYLE_PROVIDER(css_provider_),
                                       GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    };
    apply(window_);
    apply(status_box_);
}

void ViewerWindow::Claim(const std::string& activation_token) {
    is_spare_ = false;
    if (!activation_token.empty()) {
        has_startup_token_ = true;
        gtk_window_set_startup_id(GTK_WINDOW(window_), activation_token.c_str());
    }
}

void ViewerWindow::CancelPendingPresent() {
    if (present_timeout_id_) {
        g_source_remove(present_timeout_id_);
        present_timeout_id_ = 0;
    }
}

void ViewerWindow::PresentOnce() {
    CancelPendingPresent();
    if (!presented_) {
        presented_ = true;
        ShowAndPresent();
    }
    if (webview_) gtk_widget_queue_draw(GTK_WIDGET(webview_));
}

void ViewerWindow::ShowAndPresent() {
    presented_ = true;
    gtk_widget_show(window_);
    // When a Wayland/X11 startup token was supplied, mapping activates directly
    // without triggering a redundant blocking gtk_window_present token roundtrip.
    if (!has_startup_token_) {
        gtk_window_present(GTK_WINDOW(window_));
    }
}

void ViewerWindow::LoadHtml(const std::string& html, bool enable_js_markup, long scroll_y) {
    shell_ready_ = false;
    load_failed_ = false;
    ++active_load_gen_;
    current_uses_js_ = enable_js_markup;
    pending_scroll_y_ = scroll_y;
    WebKitSettings* s = webkit_web_view_get_settings(webview_);
    webkit_settings_set_enable_javascript_markup(s, enable_js_markup ? TRUE : FALSE);
    webkit_web_view_load_html(webview_, html.c_str(), "mp-view://assets/");
}

void ViewerWindow::InjectIntoShell(const BodyResult& body, long scroll_y, bool present_after_inject) {
    const bool needs_js = body.features.needs_js();
    current_uses_js_ = needs_js;
    pending_scroll_y_ = 0;
    WebKitSettings* s = webkit_web_view_get_settings(webview_);
    webkit_settings_set_enable_javascript_markup(s, needs_js ? TRUE : FALSE);

    struct InjectCtx {
        ViewerWindow* win;
        std::shared_ptr<bool> alive;
        bool present;
        BodyResult fallback_body;
        Theme theme;
        long scroll_y;
        std::string path;
    };
    auto done_cb = +[](GObject* obj, GAsyncResult* res, gpointer data) {
        std::unique_ptr<InjectCtx> ctx(static_cast<InjectCtx*>(data));
        GError* err = nullptr;
        JSCValue* v = webkit_web_view_call_async_javascript_function_finish(
            WEBKIT_WEB_VIEW(obj), res, &err);
        bool ok = (err == nullptr && v && jsc_value_is_boolean(v) && jsc_value_to_boolean(v));
        if (v) g_object_unref(v);
        if (err) g_error_free(err);
        if (!*ctx->alive) return;
        if (!ok && ctx->win->current_path_ == ctx->path) {
            // Shell missing/damaged or WebProcess reset: fall back cleanly to full document load.
            RenderResult r = Renderer::AssembleDocument(ctx->fallback_body, ctx->theme, ctx->scroll_y);
            ctx->win->LoadHtml(r.html, r.features.needs_js(), ctx->scroll_y);
        }
        if (ctx->present) {
            ctx->win->PresentOnce();
        }
    };
    auto* done_data = new InjectCtx{ this, alive_, present_after_inject, body, theme_, scroll_y, current_path_ };

    if (present_after_inject) {
        CancelPendingPresent();
        present_timeout_id_ = g_timeout_add(40, +[](gpointer data) -> gboolean {
            auto* win = static_cast<ViewerWindow*>(data);
            win->present_timeout_id_ = 0;
            win->PresentOnce();
            return G_SOURCE_REMOVE;
        }, this);
    }

    if (!needs_js) {
        // Plain Markdown: inject into pre-loaded shell in an isolated script world
        // while keeping enable-javascript-markup disabled.
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&b, "{sv}", "body", g_variant_new_string(body.body_html.c_str()));
        g_variant_builder_add(&b, "{sv}", "scrollY", g_variant_new_double(static_cast<double>(scroll_y)));
        GVariantGuard args(g_variant_builder_end(&b));
        webkit_web_view_call_async_javascript_function(
            webview_,
            "const a = document.querySelector('article');"
            "if (!a) return false;"
            "a.innerHTML = body;"
            "if (scrollY > 0) window.scrollTo(0, scrollY);"
            "return true;",
            -1, args.ptr, "mp-host", nullptr, nullptr, done_cb, done_data);
        shell_ready_ = true;
    } else {
        // Rich Markdown: inject body immediately so text paints on the first frame,
        // then load app.js to run highlight.js / KaTeX / Mermaid asynchronously.
        shell_ready_ = false;
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&b, "{sv}", "body", g_variant_new_string(body.body_html.c_str()));
        g_variant_builder_add(&b, "{sv}", "scrollY", g_variant_new_double(static_cast<double>(scroll_y)));
        g_variant_builder_add(&b, "{sv}", "hljs", g_variant_new_string(ThemeHighlightCss(theme_)));
        g_variant_builder_add(&b, "{sv}", "features", g_variant_new_string(body.features.Attribute().c_str()));
        GVariantGuard args(g_variant_builder_end(&b));
        webkit_web_view_call_async_javascript_function(
            webview_,
            "const a = document.querySelector('article');"
            "if (!a) return false;"
            "a.innerHTML = body;"
            "document.body.dataset.scroll = String(scrollY);"
            "document.body.dataset.highlight = hljs;"
            "document.body.dataset.features = features;"
            "if (scrollY > 0) window.scrollTo(0, scrollY);"
            "const s = document.createElement('script');"
            "s.src = 'app.js';"
            "document.body.appendChild(s);"
            "return true;",
            -1, args.ptr, nullptr, nullptr, nullptr, done_cb, done_data);
    }
    if (!present_after_inject) {
        gtk_widget_queue_draw(GTK_WIDGET(webview_));
    }
}

void ViewerWindow::ShowWelcome() {
    current_path_.clear();
    StopWatching();
    LoadHtml(Renderer::WelcomeHtml(theme_), false, 0);
    UpdateTitle();
    UpdateStatusFile();
}

void ViewerWindow::OpenFile(const std::string& path, bool present_after_inject) {
    if (path.empty()) {
        ShowWelcome();
        if (present_after_inject) PresentOnce();
        return;
    }

    std::string abs = CanonicalizeAbsolute(path);
    std::string md;
    FileIdentity file_id{};
    ReadStatus st = ReadFileUtf8(abs, md, file_id);
    if (st != ReadStatus::Ok) {
        if (current_path_.empty()) ShowWelcome();
        if (present_after_inject) PresentOnce();
        std::string disp = DisplayFilename(abs);
        if (st == ReadStatus::NotFound) {
            ShowErrorDialog("File not found:\n" + disp);
        } else if (st == ReadStatus::InvalidUtf8) {
            ShowErrorDialog("Not a valid UTF-8 text file.");
        } else {
            ShowErrorDialog("Cannot read file (regular file, 64 MiB limit):\n" + disp);
        }
        return;
    }

    const bool can_inject = shell_ready_ && current_path_.empty();
    current_path_ = abs;
    BodyResult b = Renderer::RenderBody(md, abs);
    if (can_inject) {
        InjectIntoShell(b, 0, present_after_inject);
    } else {
        if (present_after_inject) PresentOnce();
        RenderResult r = Renderer::AssembleDocument(b, theme_, 0);
        LoadHtml(r.html, r.features.needs_js(), 0);
    }
    UpdateTitle();
    UpdateStatusFile();

    // Defer directory watch setup until after first paint is queued, then re-stat
    // to catch any atomic edit that landed between ReadFileUtf8 and monitor attach.
    struct WatchReq {
        ViewerWindow* win;
        std::shared_ptr<bool> alive;
        std::string path;
        FileIdentity id;
    };
    g_idle_add(+[](gpointer data) -> gboolean {
        std::unique_ptr<WatchReq> req(static_cast<WatchReq*>(data));
        if (*req->alive && req->win->current_path_ == req->path) {
            req->win->WatchFile(req->path, req->id);
        }
        return G_SOURCE_REMOVE;
    }, new WatchReq{ this, alive_, abs, file_id });
}

void ViewerWindow::ApplyTheme(Theme theme) {
    if (theme == theme_) return;
    theme_ = theme;
    // Invalidate pre-loaded CSS shell for both spare and active windows so the
    // new theme's stylesheet and data-theme attribute are loaded cleanly.
    shell_ready_ = false;
    ApplyWindowChromeTheme();
    if (is_spare_) {
        LoadSpareShell();
        return;
    }
    if (!current_path_.empty()) Reload();
    else ShowWelcome();
}

void ViewerWindow::Reload() {
    if (!webview_ || current_path_.empty()) return;
    struct Pending {
        ViewerWindow* win;
        std::shared_ptr<bool> alive;
        std::string path;
    };
    auto done = +[](GObject* obj, GAsyncResult* res, gpointer data) {
        std::unique_ptr<Pending> p(static_cast<Pending*>(data));
        JSCValue* val = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(obj), res, nullptr);
        long scroll = (val && jsc_value_is_number(val)) ? jsc_value_to_int32(val) : 0;
        if (val) g_object_unref(val);
        if (*p->alive && p->win->current_path_ == p->path) {
            p->win->ReloadAt(scroll);
        }
    };
    webkit_web_view_evaluate_javascript(
        webview_, "window.scrollY", -1, nullptr, nullptr, nullptr, done,
        new Pending{ this, alive_, current_path_ });
}

void ViewerWindow::ReloadAt(long scroll_y) {
    if (current_path_.empty()) return;
    std::string md;
    FileIdentity file_id{};
    ReadStatus st = ReadFileUtf8(current_path_, md, file_id);
    if (st != ReadStatus::Ok) {
        gtk_label_set_text(GTK_LABEL(status_left_),
                           st == ReadStatus::InvalidUtf8 ? "Invalid UTF-8" : "File missing");
        return;
    }
    BodyResult b = Renderer::RenderBody(md, current_path_);
    if (shell_ready_ && !current_uses_js_ && !b.features.needs_js()) {
        InjectIntoShell(b, scroll_y, false);
        UpdateStatusReloadTime();
        return;
    }
    RenderResult r = Renderer::AssembleDocument(b, theme_, scroll_y);
    LoadHtml(r.html, r.features.needs_js(), scroll_y);
    UpdateStatusReloadTime();
}

void ViewerWindow::StopWatching() {
    if (debounce_id_) {
        g_source_remove(debounce_id_);
        debounce_id_ = 0;
    }
    if (monitor_) {
        g_file_monitor_cancel(monitor_);
        g_object_unref(monitor_);
        monitor_ = nullptr;
    }
    watched_basename_.clear();
}

void ViewerWindow::WatchFile(const std::string& path, const FileIdentity& expected_id) {
    StopWatching();
    if (path.empty()) return;
    watched_basename_ = BasenameOf(path);
    std::string dir = DirnameOf(path);
    GFile* gdir = g_file_new_for_path(dir.c_str());
    GError* err = nullptr;
    monitor_ = g_file_monitor_directory(gdir, G_FILE_MONITOR_WATCH_MOVES, nullptr, &err);
    g_object_unref(gdir);
    if (err) {
        g_warning("mark-preview: cannot watch directory %s: %s", dir.c_str(), err->message);
        g_error_free(err);
    }
    if (monitor_) {
        g_signal_connect(monitor_, "changed", G_CALLBACK(OnFileMonitorChanged), this);
    }

    // Re-check file identity after attaching the monitor to avoid missing edits
    // that happened between ReadFileUtf8() and monitor creation.
    if (expected_id.valid) {
        struct stat st{};
        if (stat(path.c_str(), &st) == 0) {
            FileIdentity now_id{ st.st_dev, st.st_ino, st.st_mtim.tv_sec, st.st_mtim.tv_nsec, st.st_size, true };
            if (!(now_id == expected_id)) {
                Reload();
            }
        }
    }
}

void ViewerWindow::UpdateTitle() {
    if (current_path_.empty()) {
        gtk_window_set_title(GTK_WINDOW(window_), kAppName);
    } else {
        std::string title = DisplayFilename(BasenameOf(current_path_)) + " - " + kAppName;
        gtk_window_set_title(GTK_WINDOW(window_), title.c_str());
    }
}

void ViewerWindow::UpdateStatusFile() {
    std::string disp = current_path_.empty() ? "" : DisplayFilename(current_path_);
    gtk_label_set_text(GTK_LABEL(status_left_), disp.c_str());
    gtk_label_set_text(GTK_LABEL(status_right_), "");
}

void ViewerWindow::UpdateStatusReloadTime() {
    std::time_t now = std::time(nullptr);
    struct tm tm_buf{};
    localtime_r(&now, &tm_buf);
    char buf[32];
    std::strftime(buf, sizeof(buf), "Reloaded %H:%M:%S", &tm_buf);
    gtk_label_set_text(GTK_LABEL(status_right_), buf);
}

void ViewerWindow::OpenExternalUri(const std::string& url) {
    // Prefer org.freedesktop.portal.OpenURI so the launched browser runs in the
    // desktop session's cgroup and environment (never inheriting daemon GL/EGL overrides).
    if (GDBusConnection* bus = app_->dbus()) {
        static uint64_t s_req_seq = 0;
        const gchar* unique = g_dbus_connection_get_unique_name(bus);
        std::string sender_part;
        if (unique) {
            for (const char* p = unique; *p; ++p) {
                if (*p == ':') continue;
                sender_part.push_back(*p == '.' ? '_' : *p);
            }
        }
        std::string token = "mp_" + std::to_string(getpid()) + "_" + std::to_string(++s_req_seq);
        std::string req_path = "/org/freedesktop/portal/desktop/request/" + sender_part + "/" + token;

        struct PortalReqState {
            ViewerWindow* win = nullptr;
            std::shared_ptr<bool> alive;
            GDBusConnection* bus = nullptr;
            guint sub_id = 0;
            guint timeout_id = 0;
            bool finished = false;
            std::string url;
            bool allow_direct_fallback = false;
        };
        auto state = std::make_shared<PortalReqState>();
        state->win = this;
        state->alive = alive_;
        state->bus = G_DBUS_CONNECTION(g_object_ref(bus));
        state->url = url;
        state->allow_direct_fallback = !app_->daemon_mode();

        auto cleanup_state = [](const std::shared_ptr<PortalReqState>& st) {
            if (st->timeout_id) {
                g_source_remove(st->timeout_id);
                st->timeout_id = 0;
            }
            if (st->sub_id && st->bus) {
                g_dbus_connection_signal_unsubscribe(st->bus, st->sub_id);
                st->sub_id = 0;
            }
            if (st->bus) {
                g_object_unref(st->bus);
                st->bus = nullptr;
            }
        };

        auto* sub_holder = new std::shared_ptr<PortalReqState>(state);
        state->sub_id = g_dbus_connection_signal_subscribe(
            bus,
            "org.freedesktop.portal.Desktop",
            "org.freedesktop.portal.Request",
            "Response",
            req_path.c_str(),
            nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE,
            +[](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
                GVariant* params, gpointer data) {
                auto st = *static_cast<std::shared_ptr<PortalReqState>*>(data);
                if (st->finished) return;
                st->finished = true;
                guint32 code = 2;
                GVariant* results = nullptr;
                g_variant_get(params, "(u@a{sv})", &code, &results);
                if (results) g_variant_unref(results);
                // 0 = success, 1 = user cancelled, >=2 = failure.
                if (code >= 2 && *st->alive) {
                    gtk_label_set_text(GTK_LABEL(st->win->status_right_), "Failed to open link");
                }
                if (st->timeout_id) { g_source_remove(st->timeout_id); st->timeout_id = 0; }
                if (st->sub_id && st->bus) {
                    guint sid = st->sub_id;
                    st->sub_id = 0;
                    g_dbus_connection_signal_unsubscribe(st->bus, sid);
                }
                if (st->bus) { g_object_unref(st->bus); st->bus = nullptr; }
            },
            sub_holder,
            [](gpointer data) { delete static_cast<std::shared_ptr<PortalReqState>*>(data); });

        auto* timer_holder = new std::shared_ptr<PortalReqState>(state);
        state->timeout_id = g_timeout_add_seconds_full(
            G_PRIORITY_DEFAULT, 30,
            +[](gpointer data) -> gboolean {
                auto st = *static_cast<std::shared_ptr<PortalReqState>*>(data);
                st->timeout_id = 0;
                if (!st->finished) {
                    st->finished = true;
                    if (st->sub_id && st->bus) {
                        guint sid = st->sub_id;
                        st->sub_id = 0;
                        g_dbus_connection_signal_unsubscribe(st->bus, sid);
                    }
                    if (st->bus) { g_object_unref(st->bus); st->bus = nullptr; }
                }
                return G_SOURCE_REMOVE;
            },
            timer_holder,
            [](gpointer data) { delete static_cast<std::shared_ptr<PortalReqState>*>(data); });

        GVariantBuilder opts;
        g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&opts, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
        auto* call_holder = new std::shared_ptr<PortalReqState>(state);
        g_dbus_connection_call(
            bus,
            "org.freedesktop.portal.Desktop",
            "/org/freedesktop/portal/desktop",
            "org.freedesktop.portal.OpenURI",
            "OpenURI",
            g_variant_new("(ssa{sv})", "", url.c_str(), &opts),
            G_VARIANT_TYPE("(o)"),
            G_DBUS_CALL_FLAGS_NONE,
            5000,
            nullptr,
            +[](GObject* src, GAsyncResult* res, gpointer data) {
                std::unique_ptr<std::shared_ptr<PortalReqState>> holder(
                    static_cast<std::shared_ptr<PortalReqState>*>(data));
                auto st = *holder;
                GError* err = nullptr;
                GVariant* ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
                if (ret) {
                    g_variant_unref(ret);
                    return; // Wait for Request.Response signal.
                }
                std::string err_msg = (err && err->message) ? err->message : "portal error";
                if (err) g_error_free(err);
                if (!st->finished) {
                    st->finished = true;
                    if (st->timeout_id) { g_source_remove(st->timeout_id); st->timeout_id = 0; }
                    if (st->sub_id && st->bus) {
                        guint sid = st->sub_id;
                        st->sub_id = 0;
                        g_dbus_connection_signal_unsubscribe(st->bus, sid);
                    }
                    if (st->bus) { g_object_unref(st->bus); st->bus = nullptr; }
                }
                if (!*st->alive) return;
                // Only fall back to direct gtk_show_uri_on_window outside daemon mode so a
                // spawned browser never runs inside the daemon's cgroup or EGL-disabled env.
                if (st->allow_direct_fallback) {
                    GError* fb_err = nullptr;
                    if (gtk_show_uri_on_window(GTK_WINDOW(st->win->window_), st->url.c_str(),
                                               GDK_CURRENT_TIME, &fb_err)) {
                        return;
                    }
                    if (fb_err) g_error_free(fb_err);
                }
                std::string msg = "Failed to open link: " + SanitizeDisplayText(err_msg);
                gtk_label_set_text(GTK_LABEL(st->win->status_right_), msg.c_str());
            },
            call_holder);
        (void)cleanup_state;
        return;
    }

    if (!app_->daemon_mode()) {
        GError* err = nullptr;
        if (!gtk_show_uri_on_window(GTK_WINDOW(window_), url.c_str(), GDK_CURRENT_TIME, &err)) {
            std::string msg = "Failed to open link: " +
                SanitizeDisplayText(err && err->message ? err->message : "unknown error");
            if (err) g_error_free(err);
            gtk_label_set_text(GTK_LABEL(status_right_), msg.c_str());
        }
    } else {
        gtk_label_set_text(GTK_LABEL(status_right_), "Failed to open link: desktop portal unavailable");
    }
}

void ViewerWindow::FollowLink(const std::string& url) {
    if (HasControlChars(url)) return;
    if (url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0 || url.rfind("mailto:", 0) == 0) {
        OpenExternalUri(url);
        return;
    }
    std::string rel, abs_target;
    if (ParseLocalDocLink(url, current_path_, rel, abs_target)) {
        OpenFile(abs_target);
    }
}

void ViewerWindow::SetZoom(double factor) {
    zoom_ = std::clamp(factor, 0.3, 3.0);
    webkit_web_view_set_zoom_level(webview_, zoom_);
}

void ViewerWindow::ShowErrorDialog(const std::string& msg) {
    GtkWidget* dlg = gtk_message_dialog_new(
        GTK_WINDOW(window_),
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        GTK_MESSAGE_ERROR, GTK_BUTTONS_OK, "%s", msg.c_str());
    gtk_window_set_title(GTK_WINDOW(dlg), kAppName);
    gtk_window_group_add_window(window_group_, GTK_WINDOW(dlg));
    g_signal_connect(dlg, "response", G_CALLBACK(gtk_widget_destroy), nullptr);
    gtk_widget_show(dlg);
}

void ViewerWindow::ShowOpenDialog() {
    GtkWidget* dlg = gtk_file_chooser_dialog_new(
        "Open Markdown file", GTK_WINDOW(window_), GTK_FILE_CHOOSER_ACTION_OPEN,
        "_Cancel", GTK_RESPONSE_CANCEL, "_Open", GTK_RESPONSE_ACCEPT, nullptr);
    gtk_window_set_modal(GTK_WINDOW(dlg), TRUE);
    gtk_window_set_destroy_with_parent(GTK_WINDOW(dlg), TRUE);
    gtk_window_group_add_window(window_group_, GTK_WINDOW(dlg));

    GtkFileFilter* md_filter = gtk_file_filter_new();
    gtk_file_filter_set_name(md_filter, "Markdown (*.md, *.markdown, *.mdown, *.mkd)");
    for (const char* pat : { "*.md", "*.markdown", "*.mdown", "*.mkd", "*.mkdn" }) {
        gtk_file_filter_add_pattern(md_filter, pat);
    }
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dlg), md_filter);
    GtkFileFilter* all_filter = gtk_file_filter_new();
    gtk_file_filter_set_name(all_filter, "All files (*)");
    gtk_file_filter_add_pattern(all_filter, "*");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dlg), all_filter);

    struct OpenDlgCtx {
        ViewerWindow* win;
        std::shared_ptr<bool> alive;
    };
    auto* ctx = new OpenDlgCtx{ this, alive_ };
    g_signal_connect_data(
        dlg, "response",
        G_CALLBACK(+[](GtkDialog* d, gint response_id, gpointer data) {
            auto* c = static_cast<OpenDlgCtx*>(data);
            std::string chosen;
            if (response_id == GTK_RESPONSE_ACCEPT) {
                gchar* fname = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(d));
                if (fname) {
                    chosen = fname;
                    g_free(fname);
                }
            }
            gtk_widget_destroy(GTK_WIDGET(d));
            if (*c->alive && !chosen.empty()) {
                c->win->OpenFile(chosen);
            }
        }),
        ctx,
        [](gpointer data, GClosure*) { delete static_cast<OpenDlgCtx*>(data); },
        static_cast<GConnectFlags>(0));
    gtk_widget_show(dlg);
}

void ViewerWindow::ShowAboutDialog() {
    GtkWidget* dlg = gtk_message_dialog_new(
        GTK_WINDOW(window_),
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        GTK_MESSAGE_INFO, GTK_BUTTONS_OK,
        "mark-preview %s — fast hardened Markdown viewer\n"
        "Built with GTK3, WebKit2GTK, cmark-gfm, KaTeX, Mermaid, highlight.js.",
        MP_VERSION);
    gtk_window_set_title(GTK_WINDOW(dlg), "About mark-preview");
    gtk_window_group_add_window(window_group_, GTK_WINDOW(dlg));
    g_signal_connect(dlg, "response", G_CALLBACK(gtk_widget_destroy), nullptr);
    gtk_widget_show(dlg);
}

gboolean ViewerWindow::OnDecidePolicy(WebKitWebView*,
                                      WebKitPolicyDecision* decision,
                                      WebKitPolicyDecisionType type,
                                      gpointer data) {
    if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) return FALSE;
    auto* action = webkit_navigation_policy_decision_get_navigation_action(
        WEBKIT_NAVIGATION_POLICY_DECISION(decision));
    auto* req = webkit_navigation_action_get_request(action);
    const char* uri_c = webkit_uri_request_get_uri(req);
    std::string url = uri_c ? uri_c : "";
    WebKitNavigationType nav_type = webkit_navigation_action_get_navigation_type(action);

    if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION) {
        if (url.rfind("mp-view://assets/#", 0) == 0) return FALSE;
        // Allow programmatic load_html base URI, but never let a link click reload mp-view://assets/.
        if (nav_type != WEBKIT_NAVIGATION_TYPE_LINK_CLICKED &&
            (url == "about:blank" || url == "mp-view://assets/")) {
            return FALSE;
        }
    }

    bool clicked = webkit_navigation_action_is_user_gesture(action) &&
                   nav_type == WEBKIT_NAVIGATION_TYPE_LINK_CLICKED;
    webkit_policy_decision_ignore(decision);
    if (clicked) {
        auto* win = static_cast<ViewerWindow*>(data);
        struct LinkCtx {
            ViewerWindow* win;
            std::shared_ptr<bool> alive;
            std::string url;
        };
        g_idle_add(+[](gpointer p) -> gboolean {
            std::unique_ptr<LinkCtx> ctx(static_cast<LinkCtx*>(p));
            if (*ctx->alive) ctx->win->FollowLink(ctx->url);
            return G_SOURCE_REMOVE;
        }, new LinkCtx{ win, win->alive_, std::move(url) });
    }
    return TRUE;
}

gboolean ViewerWindow::OnLoadFailed(WebKitWebView*, WebKitLoadEvent, gchar*, GError*, gpointer data) {
    auto* win = static_cast<ViewerWindow*>(data);
    win->load_failed_ = true;
    win->shell_ready_ = false;
    return FALSE;
}

void ViewerWindow::OnLoadChanged(WebKitWebView* view, WebKitLoadEvent ev, gpointer data) {
    auto* win = static_cast<ViewerWindow*>(data);
    if (ev == WEBKIT_LOAD_STARTED) {
        win->shell_ready_ = false;
        win->load_failed_ = false;
        return;
    }
    if (ev == WEBKIT_LOAD_FINISHED) {
        if (win->is_spare_) {
            if (!win->load_failed_ && win->active_load_gen_ == win->shell_gen_) {
                win->shell_ready_ = true;
                win->app_->OnSpareReady();
                webkit_web_view_evaluate_javascript(
                    view, "document.body.offsetHeight;", -1, "mp-host", nullptr, nullptr, nullptr, nullptr);
                malloc_trim(0);
            }
            return;
        }
        if (win->zoom_ != 1.0) {
            webkit_web_view_set_zoom_level(view, win->zoom_);
        }
        // In the zero-JS fast path, app.js is omitted; restore scroll from host.
        if (!win->current_uses_js_ && win->pending_scroll_y_ > 0) {
            std::string js = "window.scrollTo(0, " + std::to_string(win->pending_scroll_y_) + ");";
            webkit_web_view_evaluate_javascript(view, js.c_str(), -1, nullptr, nullptr, nullptr, nullptr, nullptr);
            win->pending_scroll_y_ = 0;
        }
    }
}

void ViewerWindow::OnWebProcessTerminated(WebKitWebView*,
                                          WebKitWebProcessTerminationReason,
                                          gpointer data) {
    auto* win = static_cast<ViewerWindow*>(data);
    win->shell_ready_ = false;
    if (win->is_spare_) {
        win->app_->OnSpareProcessDied(win);
    } else {
        gtk_label_set_text(GTK_LABEL(win->status_right_), "Renderer crashed — press Ctrl+R to reload");
    }
}

void ViewerWindow::OnMouseTargetChanged(WebKitWebView*,
                                        WebKitHitTestResult* hit,
                                        guint,
                                        gpointer data) {
    auto* win = static_cast<ViewerWindow*>(data);
    if (win->is_spare_) return;
    if (webkit_hit_test_result_context_is_link(hit)) {
        const char* uri = webkit_hit_test_result_get_link_uri(hit);
        if (uri && uri[0]) {
            std::string raw(uri);
            std::string rel, abs_target;
            std::string display;
            if (ParseLocalDocLink(raw, win->current_path_, rel, abs_target)) {
                display = "file: " + DisplayFilename(rel);
            } else {
                display = SanitizeDisplayText(raw);
            }
            gtk_label_set_text(GTK_LABEL(win->status_left_), display.c_str());
            return;
        }
    }
    std::string disp = win->current_path_.empty() ? "" : DisplayFilename(win->current_path_);
    gtk_label_set_text(GTK_LABEL(win->status_left_), disp.c_str());
}

gboolean ViewerWindow::OnContextMenu(WebKitWebView*, WebKitContextMenu*, GdkEvent*,
                                     WebKitHitTestResult*, gpointer) {
    return TRUE;
}

void ViewerWindow::OnFileMonitorChanged(GFileMonitor*,
                                        GFile* file,
                                        GFile* other_file,
                                        GFileMonitorEvent ev,
                                        gpointer data) {
    auto* win = static_cast<ViewerWindow*>(data);
    if (win->watched_basename_.empty()) return;
    if (ev != G_FILE_MONITOR_EVENT_CHANGED &&
        ev != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT &&
        ev != G_FILE_MONITOR_EVENT_CREATED &&
        ev != G_FILE_MONITOR_EVENT_RENAMED &&
        ev != G_FILE_MONITOR_EVENT_MOVED_IN) {
        return;
    }
    auto matches = [&](GFile* f) -> bool {
        if (!f) return false;
        gchar* base = g_file_get_basename(f);
        bool ok = base && win->watched_basename_ == base;
        g_free(base);
        return ok;
    };
    if (!matches(file) && !matches(other_file)) return;
    if (win->debounce_id_) g_source_remove(win->debounce_id_);
    win->debounce_id_ = g_timeout_add(kDebounceMs, OnDebounceTimer, win);
}

gboolean ViewerWindow::OnDebounceTimer(gpointer data) {
    auto* win = static_cast<ViewerWindow*>(data);
    win->debounce_id_ = 0;
    win->Reload();
    return G_SOURCE_REMOVE;
}

gboolean ViewerWindow::OnDragDrop(GtkWidget* widget,
                                  GdkDragContext* ctx,
                                  gint, gint,
                                  guint time,
                                  gpointer data) {
    auto* win = static_cast<ViewerWindow*>(data);
    GdkAtom target = gtk_drag_dest_find_target(widget, ctx, nullptr);
    if (target == GDK_NONE) return FALSE;
    win->drop_pending_ = true;
    gtk_drag_get_data(widget, ctx, target, time);
    return TRUE;
}

void ViewerWindow::OnDragDataReceived(GtkWidget*,
                                      GdkDragContext* ctx,
                                      gint, gint,
                                      GtkSelectionData* sel,
                                      guint, guint time,
                                      gpointer data) {
    auto* win = static_cast<ViewerWindow*>(data);
    // Ignore hover-time drag-data requests (e.g. from WebKit's drag-motion handler).
    if (!win->drop_pending_) return;
    win->drop_pending_ = false;

    gchar** uris = gtk_selection_data_get_uris(sel);
    bool handled = false;
    if (uris) {
        for (int i = 0; uris[i]; ++i) {
            gchar* hostname = nullptr;
            gchar* fname = g_filename_from_uri(uris[i], &hostname, nullptr);
            bool local = !hostname || hostname[0] == '\0' || std::strcmp(hostname, "localhost") == 0;
            g_free(hostname);
            if (fname) {
                std::string path(fname);
                g_free(fname);
                if (local && !path.empty() && path[0] == '/') {
                    win->OpenFile(path);
                    handled = true;
                    break;
                }
            }
        }
        g_strfreev(uris);
    }
    gtk_drag_finish(ctx, handled, FALSE, time);
}

gboolean ViewerWindow::OnKeyPress(GtkWidget*, GdkEventKey* ev, gpointer data) {
    auto* win = static_cast<ViewerWindow*>(data);
    guint mods = ev->state & gtk_accelerator_get_default_mod_mask();
    if (mods == 0 && ev->keyval == GDK_KEY_F1) {
        win->ShowAboutDialog();
        return TRUE;
    }
    if (mods == GDK_CONTROL_MASK || mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) {
        switch (ev->keyval) {
            case GDK_KEY_o:
            case GDK_KEY_O:
                if (mods == GDK_CONTROL_MASK) { win->ShowOpenDialog(); return TRUE; }
                break;
            case GDK_KEY_r:
            case GDK_KEY_R:
                if (mods == GDK_CONTROL_MASK) { win->Reload(); return TRUE; }
                break;
            case GDK_KEY_w:
            case GDK_KEY_W:
                if (mods == GDK_CONTROL_MASK) { win->ShowWelcome(); return TRUE; }
                break;
            case GDK_KEY_q:
            case GDK_KEY_Q:
                if (mods == GDK_CONTROL_MASK) { gtk_widget_destroy(win->window_); return TRUE; }
                break;
            case GDK_KEY_equal:
            case GDK_KEY_plus:
            case GDK_KEY_KP_Add:
                win->SetZoom(win->zoom_ + 0.1);
                return TRUE;
            case GDK_KEY_minus:
            case GDK_KEY_KP_Subtract:
                win->SetZoom(win->zoom_ - 0.1);
                return TRUE;
            case GDK_KEY_0:
            case GDK_KEY_KP_0:
                if (mods == GDK_CONTROL_MASK) { win->SetZoom(1.0); return TRUE; }
                break;
            default:
                break;
        }
    }
    return FALSE;
}

gboolean ViewerWindow::OnMapEvent(GtkWidget*, GdkEvent*, gpointer data) {
    auto* win = static_cast<ViewerWindow*>(data);
    if (win->webview_) gtk_widget_queue_draw(GTK_WIDGET(win->webview_));
    return FALSE;
}

void ViewerWindow::OnDestroy(GtkWidget*, gpointer data) {
    auto* win = static_cast<ViewerWindow*>(data);
    ViewerApp* app = win->app_;
    app->OnWindowDestroyed(win);
    delete win;
    malloc_trim(0);
}

// ---------------- ViewerApp ----------------

ViewerApp::ViewerApp(bool daemon_mode) : daemon_mode_(daemon_mode) {}

ViewerApp::~ViewerApp() {
    *alive_ = false;
    if (spare_timer_id_) g_source_remove(spare_timer_id_);
    if (drain_idle_id_) g_source_remove(drain_idle_id_);
    StopSocketServer();
    if (portal_watch_id_) g_bus_unwatch_name(portal_watch_id_);
    if (portal_sub_id_ && dbus_) {
        g_dbus_connection_signal_unsubscribe(dbus_, portal_sub_id_);
    }
    if (dbus_) g_object_unref(dbus_);
    if (context_) g_object_unref(context_);
}

Theme ViewerApp::DetectThemeSync() {
    if (HasExplicitGtkThemeEnv()) {
        return StringContainsCaseInsensitive(std::getenv("GTK_THEME"), "dark") ? Theme::Dark : Theme::Light;
    }

    if (dbus_) {
        GError* err = nullptr;
        GVariant* ret = g_dbus_connection_call_sync(
            dbus_,
            "org.freedesktop.portal.Desktop",
            "/org/freedesktop/portal/desktop",
            "org.freedesktop.portal.Settings",
            "Read",
            g_variant_new("(ss)", "org.freedesktop.appearance", "color-scheme"),
            G_VARIANT_TYPE("(v)"),
            G_DBUS_CALL_FLAGS_NONE,
            100,
            nullptr,
            &err);
        if (ret) {
            GVariant* outer = nullptr;
            g_variant_get(ret, "(v)", &outer);
            if (outer) {
                GVariant* inner = g_variant_is_of_type(outer, G_VARIANT_TYPE_VARIANT)
                    ? g_variant_get_variant(outer) : g_variant_ref(outer);
                if (inner && g_variant_is_of_type(inner, G_VARIANT_TYPE_UINT32)) {
                    guint32 scheme = g_variant_get_uint32(inner);
                    if (scheme == 1 || scheme == 2) {
                        has_portal_theme_ = true;
                        g_variant_unref(inner);
                        g_variant_unref(outer);
                        g_variant_unref(ret);
                        return scheme == 1 ? Theme::Dark : Theme::Light;
                    }
                }
                if (inner) g_variant_unref(inner);
                g_variant_unref(outer);
            }
            g_variant_unref(ret);
        } else if (err) {
            g_error_free(err);
        }
    }

    if (GtkSettings* settings = gtk_settings_get_default()) {
        gboolean prefer_dark = FALSE;
        gchar* theme_name = nullptr;
        g_object_get(settings,
                     "gtk-application-prefer-dark-theme", &prefer_dark,
                     "gtk-theme-name", &theme_name,
                     nullptr);
        bool dark = prefer_dark || StringContainsCaseInsensitive(theme_name, "dark");
        g_free(theme_name);
        return dark ? Theme::Dark : Theme::Light;
    }
    return Theme::Light;
}

void ViewerApp::QueryPortalThemeAsync() {
    if (!dbus_ || HasExplicitGtkThemeEnv()) return;
    struct PortalThemeCtx {
        ViewerApp* app;
        std::shared_ptr<bool> alive;
    };
    g_dbus_connection_call(
        dbus_,
        "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.Settings",
        "Read",
        g_variant_new("(ss)", "org.freedesktop.appearance", "color-scheme"),
        G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NONE,
        2000,
        nullptr,
        +[](GObject* src, GAsyncResult* res, gpointer data) {
            std::unique_ptr<PortalThemeCtx> ctx(static_cast<PortalThemeCtx*>(data));
            GError* err = nullptr;
            GVariant* ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
            if (err) g_error_free(err);
            if (!ret) return;
            if (*ctx->alive && !HasExplicitGtkThemeEnv()) {
                GVariant* outer = nullptr;
                g_variant_get(ret, "(v)", &outer);
                if (outer) {
                    GVariant* inner = g_variant_is_of_type(outer, G_VARIANT_TYPE_VARIANT)
                        ? g_variant_get_variant(outer) : g_variant_ref(outer);
                    if (inner && g_variant_is_of_type(inner, G_VARIANT_TYPE_UINT32)) {
                        guint32 scheme = g_variant_get_uint32(inner);
                        if (scheme == 1 || scheme == 2) {
                            ctx->app->has_portal_theme_ = true;
                            ctx->app->OnThemeChanged(scheme == 1 ? Theme::Dark : Theme::Light);
                        } else if (scheme == 0) {
                            ctx->app->has_portal_theme_ = false;
                            ctx->app->OnThemeChanged(ctx->app->DetectThemeSync());
                        }
                    }
                    if (inner) g_variant_unref(inner);
                    g_variant_unref(outer);
                }
            }
            g_variant_unref(ret);
        },
        new PortalThemeCtx{ this, alive_ });
}

void ViewerApp::SetupThemeWatchers() {
    if (dbus_ && !HasExplicitGtkThemeEnv()) {
        portal_sub_id_ = g_dbus_connection_signal_subscribe(
            dbus_,
            "org.freedesktop.portal.Desktop",
            "org.freedesktop.portal.Settings",
            "SettingChanged",
            "/org/freedesktop/portal/desktop",
            "org.freedesktop.appearance",
            G_DBUS_SIGNAL_FLAGS_NONE,
            OnPortalSignal,
            this,
            nullptr);
        // Re-query portal when it appears on the bus (handles login race before portal starts).
        portal_watch_id_ = g_bus_watch_name_on_connection(
            dbus_, "org.freedesktop.portal.Desktop", G_BUS_NAME_WATCHER_FLAGS_NONE,
            OnPortalAppeared, nullptr, this, nullptr);
    }
    if (GtkSettings* settings = gtk_settings_get_default()) {
        g_signal_connect(settings, "notify::gtk-theme-name", G_CALLBACK(OnGtkSettingsChanged), this);
        g_signal_connect(settings, "notify::gtk-application-prefer-dark-theme",
                         G_CALLBACK(OnGtkSettingsChanged), this);
    }
}

void ViewerApp::OnPortalAppeared(GDBusConnection*, const gchar*, const gchar*, gpointer data) {
    auto* app = static_cast<ViewerApp*>(data);
    app->QueryPortalThemeAsync();
}

void ViewerApp::OnPortalSignal(GDBusConnection*, const gchar*, const gchar*, const gchar*,
                               const gchar*, GVariant* params, gpointer data) {
    if (HasExplicitGtkThemeEnv()) return;
    const gchar* ns = nullptr;
    const gchar* key = nullptr;
    GVariant* val = nullptr;
    g_variant_get(params, "(&s&sv)", &ns, &key, &val);
    if (key && std::strcmp(key, "color-scheme") == 0 && val &&
        g_variant_is_of_type(val, G_VARIANT_TYPE_UINT32)) {
        guint32 scheme = g_variant_get_uint32(val);
        auto* app = static_cast<ViewerApp*>(data);
        if (scheme == 1 || scheme == 2) {
            app->has_portal_theme_ = true;
            app->OnThemeChanged(scheme == 1 ? Theme::Dark : Theme::Light);
        } else if (scheme == 0) {
            app->has_portal_theme_ = false;
            app->OnThemeChanged(app->DetectThemeSync());
        }
    }
    if (val) g_variant_unref(val);
}

void ViewerApp::OnGtkSettingsChanged(GObject*, GParamSpec*, gpointer data) {
    auto* app = static_cast<ViewerApp*>(data);
    if (HasExplicitGtkThemeEnv() || app->has_portal_theme_) return;
    app->OnThemeChanged(app->DetectThemeSync());
}

void ViewerApp::OnThemeChanged(Theme new_theme) {
    if (new_theme == theme_) return;
    theme_ = new_theme;
    if (spare_) spare_->ApplyTheme(theme_);
    for (ViewerWindow* w : active_windows_) {
        w->ApplyTheme(theme_);
    }
}

bool ViewerApp::Init() {
    GError* err = nullptr;
    dbus_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (err) {
        g_error_free(err);
        err = nullptr;
    }

    theme_ = DetectThemeSync();
    SetupThemeWatchers();

    context_ = webkit_web_context_new_ephemeral();
    webkit_web_context_set_sandbox_enabled(context_, TRUE);
    webkit_web_context_set_cache_model(context_, WEBKIT_CACHE_MODEL_DOCUMENT_VIEWER);

    GResource* assets = g_resource_load(RESOURCE_PATH, &err);
    if (!assets) {
        std::fprintf(stderr, "Cannot load viewer resources: %s\n", err ? err->message : "unknown");
        if (err) g_error_free(err);
        return false;
    }
    webkit_web_context_register_uri_scheme(
        context_, "mp-view", ServeAsset, assets,
        [](gpointer data) { g_resource_unref(static_cast<GResource*>(data)); });
    webkit_security_manager_register_uri_scheme_as_cors_enabled(
        webkit_web_context_get_security_manager(context_), "mp-view");

    return true;
}

ViewerApp::SocketStartResult ViewerApp::StartSocketServer() {
    char dir[PATH_MAX];
    char sock[sizeof(sockaddr_un::sun_path)];
    char lock[PATH_MAX];
    if (mp_socket_paths(dir, sizeof(dir), sock, sizeof(sock), lock, sizeof(lock)) != 0) {
        return SocketStartResult::Failed;
    }
    if (mp_verify_socket_dir(dir, 1) != 0) {
        return SocketStartResult::Failed;
    }

    // Hold a per-display flock so concurrent daemon starts never unlink a live socket.
    int lfd = open(lock, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lfd < 0) return SocketStartResult::Failed;
    if (flock(lfd, LOCK_EX | LOCK_NB) != 0) {
        int e = errno;
        close(lfd);
        return (e == EWOULDBLOCK || e == EAGAIN)
            ? SocketStartResult::AlreadyRunning
            : SocketStartResult::Failed;
    }

    unlink(sock);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        close(lfd);
        return SocketStartResult::Failed;
    }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock, sizeof(addr.sun_path) - 1);

    mode_t old_mask = umask(0077);
    int rc = bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    umask(old_mask);
    if (rc != 0 || chmod(sock, 0600) != 0 || listen(fd, 16) != 0) {
        close(fd);
        unlink(sock);
        close(lfd);
        return SocketStartResult::Failed;
    }

    lock_fd_ = lfd;
    lock_path_ = lock;
    listen_fd_ = fd;
    socket_path_ = sock;
    UpdateListenWatch();
    return SocketStartResult::Started;
}

void ViewerApp::UpdateListenWatch() {
    if (listen_fd_ < 0) return;
    bool should_listen = !listen_paused_emfile_ &&
                         clients_.size() < kMaxConcurrentClients &&
                         open_queue_.size() < kMaxPendingOpens;
    if (should_listen && !listen_watch_id_) {
        GIOChannel* ch = g_io_channel_unix_new(listen_fd_);
        listen_watch_id_ = g_io_add_watch(ch, G_IO_IN, OnSocketReadable, this);
        g_io_channel_unref(ch);
    } else if (!should_listen && listen_watch_id_) {
        g_source_remove(listen_watch_id_);
        listen_watch_id_ = 0;
    }
}

gboolean ViewerApp::OnResumeListenTimer(gpointer data) {
    auto* app = static_cast<ViewerApp*>(data);
    app->listen_resume_id_ = 0;
    app->listen_paused_emfile_ = false;
    app->UpdateListenWatch();
    return G_SOURCE_REMOVE;
}

void ViewerApp::StopSocketServer() {
    if (listen_resume_id_) {
        g_source_remove(listen_resume_id_);
        listen_resume_id_ = 0;
    }
    while (!clients_.empty()) {
        CloseClient(clients_.back());
    }
    if (listen_watch_id_) {
        g_source_remove(listen_watch_id_);
        listen_watch_id_ = 0;
    }
    if (listen_fd_ >= 0) {
        close(listen_fd_);
        listen_fd_ = -1;
    }
    if (!socket_path_.empty()) {
        unlink(socket_path_.c_str());
        socket_path_.clear();
    }
    if (lock_fd_ >= 0) {
        close(lock_fd_);
        lock_fd_ = -1;
    }
}

void ViewerApp::CloseClient(ClientConn* c) {
    if (!c) return;
    if (c->io_watch) g_source_remove(c->io_watch);
    if (c->timeout_id) g_source_remove(c->timeout_id);
    if (c->fd >= 0) close(c->fd);
    clients_.erase(std::remove(clients_.begin(), clients_.end(), c), clients_.end());
    delete c;
    UpdateListenWatch();
}

gboolean ViewerApp::OnClientTimeout(gpointer data) {
    auto* c = static_cast<ClientConn*>(data);
    c->timeout_id = 0;
    c->app->CloseClient(c);
    return G_SOURCE_REMOVE;
}

gboolean ViewerApp::OnClientReadable(GIOChannel*, GIOCondition cond, gpointer data) {
    auto* c = static_cast<ClientConn*>(data);
    // Always drain readable bytes before acting on G_IO_HUP (peer may have written a full frame
    // and closed its socket while the GTK main loop was busy).
    if (!(cond & G_IO_IN)) {
        c->io_watch = 0;
        c->app->CloseClient(c);
        return G_SOURCE_REMOVE;
    }

    while (true) {
        if (c->hdr_read < 4) {
            ssize_t n = recv(c->fd, c->hdr + c->hdr_read, 4 - c->hdr_read, 0);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    if (cond & (G_IO_ERR | G_IO_HUP)) {
                        c->io_watch = 0;
                        c->app->CloseClient(c);
                        return G_SOURCE_REMOVE;
                    }
                    return G_SOURCE_CONTINUE;
                }
                c->io_watch = 0;
                c->app->CloseClient(c);
                return G_SOURCE_REMOVE;
            }
            if (n == 0) {
                c->io_watch = 0;
                c->app->CloseClient(c);
                return G_SOURCE_REMOVE;
            }
            c->hdr_read += static_cast<size_t>(n);
            if (c->hdr_read == 4) {
                std::memcpy(&c->expected_len, c->hdr, 4);
                if (c->expected_len == 0 || c->expected_len > MP_IPC_MAX_MSG) {
                    ssize_t ignored = send(c->fd, "NO", 2, MSG_NOSIGNAL);
                    (void)ignored;
                    c->io_watch = 0;
                    c->app->CloseClient(c);
                    return G_SOURCE_REMOVE;
                }
                c->payload.reserve(c->expected_len);
            }
        } else {
            size_t rem = c->expected_len - c->payload.size();
            char buf[2048];
            ssize_t n = recv(c->fd, buf, std::min(rem, sizeof(buf)), 0);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    if (cond & (G_IO_ERR | G_IO_HUP)) {
                        c->io_watch = 0;
                        c->app->CloseClient(c);
                        return G_SOURCE_REMOVE;
                    }
                    return G_SOURCE_CONTINUE;
                }
                c->io_watch = 0;
                c->app->CloseClient(c);
                return G_SOURCE_REMOVE;
            }
            if (n == 0) {
                c->io_watch = 0;
                c->app->CloseClient(c);
                return G_SOURCE_REMOVE;
            }
            c->payload.append(buf, static_cast<size_t>(n));
            if (c->payload.size() == c->expected_len) {
                // Parse "OPEN\0<token>\0<path>\0" and reply OK (enqueued) or NO (rejected).
                bool accepted = false;
                size_t z1 = c->payload.find('\0');
                size_t z2 = (z1 != std::string::npos) ? c->payload.find('\0', z1 + 1) : std::string::npos;
                size_t z3 = (z2 != std::string::npos) ? c->payload.find('\0', z2 + 1) : std::string::npos;
                if (z1 != std::string::npos && z2 != std::string::npos && z3 != std::string::npos) {
                    std::string cmd = c->payload.substr(0, z1);
                    std::string token = c->payload.substr(z1 + 1, z2 - z1 - 1);
                    std::string path = c->payload.substr(z2 + 1, z3 - z2 - 1);
                    if (cmd == "OPEN" && (path.empty() || path[0] == '/') &&
                        c->app->open_queue_.size() < kMaxPendingOpens) {
                        accepted = true;
                        ssize_t ignored = send(c->fd, "OK", 2, MSG_NOSIGNAL);
                        (void)ignored;
                        c->app->EnqueueOpen(std::move(path), std::move(token));
                    }
                }
                if (!accepted) {
                    ssize_t ignored = send(c->fd, "NO", 2, MSG_NOSIGNAL);
                    (void)ignored;
                }
                c->io_watch = 0;
                c->app->CloseClient(c);
                return G_SOURCE_REMOVE;
            }
        }
    }
}

gboolean ViewerApp::OnSocketReadable(GIOChannel*, GIOCondition, gpointer data) {
    auto* app = static_cast<ViewerApp*>(data);
    for (int accepted = 0; accepted < 8; ++accepted) {
        if (app->clients_.size() >= kMaxConcurrentClients ||
            app->open_queue_.size() >= kMaxPendingOpens) {
            app->UpdateListenWatch();
            return G_SOURCE_REMOVE;
        }
        int cfd = accept4(app->listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (errno == EMFILE || errno == ENFILE) {
                app->listen_paused_emfile_ = true;
                app->UpdateListenWatch();
                if (!app->listen_resume_id_) {
                    app->listen_resume_id_ = g_timeout_add(100, OnResumeListenTimer, app);
                }
                return G_SOURCE_REMOVE;
            }
            break;
        }
        struct ucred cred{};
        socklen_t clen = sizeof(cred);
        if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 ||
            cred.uid != geteuid()) {
            close(cfd);
            continue;
        }
        auto* c = new ClientConn();
        c->app = app;
        c->fd = cfd;
        app->clients_.push_back(c);
        GIOChannel* ch = g_io_channel_unix_new(cfd);
        c->io_watch = g_io_add_watch(
            ch, static_cast<GIOCondition>(G_IO_IN | G_IO_ERR | G_IO_HUP), OnClientReadable, c);
        g_io_channel_unref(ch);
        c->timeout_id = g_timeout_add(kClientReadDeadlineMs, OnClientTimeout, c);
    }
    app->UpdateListenWatch();
    return app->listen_watch_id_ ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

void ViewerApp::EnqueueOpen(std::string path, std::string token) {
    open_queue_.push_back({ std::move(path), std::move(token) });
    UpdateListenWatch();
    if (!drain_idle_id_) {
        // Use G_PRIORITY_DEFAULT so rapid sequential socket accepts do not starve draining.
        drain_idle_id_ = g_idle_add_full(G_PRIORITY_DEFAULT, OnDrainQueueIdle, this, nullptr);
    }
}

gboolean ViewerApp::OnDrainQueueIdle(gpointer data) {
    auto* app = static_cast<ViewerApp*>(data);
    if (app->open_queue_.empty()) {
        app->drain_idle_id_ = 0;
        app->UpdateListenWatch();
        return G_SOURCE_REMOVE;
    }
    QueuedOpen req = std::move(app->open_queue_.front());
    app->open_queue_.pop_front();
    app->UpdateListenWatch();
    app->OpenRequest(req.path, req.token);
    if (app->open_queue_.empty()) {
        app->drain_idle_id_ = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

void ViewerApp::EnsureSpare() {
    if (!daemon_mode_ || spare_) return;
    spare_ = new ViewerWindow(this, context_, theme_, /*is_spare=*/true);
}

void ViewerApp::OnSpareReady() {
    spare_crash_streak_ = 0;
}

void ViewerApp::ScheduleSpare() {
    if (!daemon_mode_ || spare_ || spare_timer_id_) return;
    static constexpr guint kBackoffMs[] = { 350, 1000, 3000, 10000 };
    size_t idx = std::min<size_t>(spare_crash_streak_, 3);
    spare_timer_id_ = g_timeout_add(kBackoffMs[idx], OnReplenishTimer, this);
}

gboolean ViewerApp::OnReplenishTimer(gpointer data) {
    auto* app = static_cast<ViewerApp*>(data);
    app->spare_timer_id_ = 0;
    app->EnsureSpare();
    return G_SOURCE_REMOVE;
}

void ViewerApp::OnSpareProcessDied(ViewerWindow* win) {
    if (win != spare_) return;
    // Detach immediately and destroy asynchronously from idle: destroying WebKitWebView
    // synchronously inside web-process-terminated crashes WebKit2GTK.
    spare_ = nullptr;
    if (spare_crash_streak_ < 10) ++spare_crash_streak_;
    struct DestroyCtx {
        GtkWidget* widget;
        std::shared_ptr<bool> app_alive;
    };
    GtkWidget* w = win->widget();
    g_object_ref(w);
    g_idle_add(+[](gpointer data) -> gboolean {
        std::unique_ptr<DestroyCtx> ctx(static_cast<DestroyCtx*>(data));
        if (*ctx->app_alive && gtk_widget_get_parent(ctx->widget) == nullptr) {
            gtk_widget_destroy(ctx->widget);
        }
        g_object_unref(ctx->widget);
        return G_SOURCE_REMOVE;
    }, new DestroyCtx{ w, alive_ });
    ScheduleSpare();
}

void ViewerApp::OpenRequest(const std::string& path, const std::string& activation_token) {
    ViewerWindow* win = nullptr;
    if (spare_) {
        win = spare_;
        spare_ = nullptr;
        win->Claim(activation_token);
    } else {
        win = new ViewerWindow(this, context_, theme_, /*is_spare=*/false);
        win->Claim(activation_token);
    }
    active_windows_.push_back(win);
    win->OpenFile(path, /*present_after_inject=*/true);
    ScheduleSpare();
}

void ViewerApp::OnWindowDestroyed(ViewerWindow* win) {
    if (win == spare_) {
        spare_ = nullptr;
        return;
    }
    active_windows_.erase(
        std::remove(active_windows_.begin(), active_windows_.end(), win),
        active_windows_.end());
    if (!daemon_mode_ && active_windows_.empty()) {
        gtk_main_quit();
    }
}

gboolean ViewerApp::OnUnixSignal(gpointer) {
    gtk_main_quit();
    return G_SOURCE_REMOVE;
}

int ViewerApp::Run(const std::string& initial_file) {
    g_unix_signal_add(SIGTERM, OnUnixSignal, nullptr);
    g_unix_signal_add(SIGINT, OnUnixSignal, nullptr);

    if (daemon_mode_) {
        SocketStartResult sr = StartSocketServer();
        if (sr == SocketStartResult::AlreadyRunning) return 0;
        if (sr == SocketStartResult::Failed) {
            std::fprintf(stderr, "mark-preview: failed to bind daemon socket\n");
            return 1;
        }
        EnsureSpare();
        gtk_main();
        if (spare_) {
            GtkWidget* w = spare_->widget();
            spare_ = nullptr;
            gtk_widget_destroy(w);
        }
        StopSocketServer();
        return 0;
    }

    const char* tok = std::getenv("XDG_ACTIVATION_TOKEN");
    if (!tok || !tok[0]) tok = std::getenv("DESKTOP_STARTUP_ID");
    OpenRequest(initial_file, tok ? tok : "");
    gtk_main();
    return 0;
}

} // namespace
} // namespace mp

int main(int argc, char** argv) {
    // Lean, fast, W^X-hardened defaults (all overridable via environment):
    // - Disable DMABUF, compositing, GL, and EGL vendor probing so Mesa/LLVM
    //   do not load into the UI process (~22 MiB PSS / ~4.6 MiB Private_Dirty saved)
    //   and first text paints directly via Cairo.
    // - Disable JSC JIT & WebAssembly (strict W^X, lower idle RAM, faster one-shot Mermaid).
    // - Keep WebKit's native bmalloc/libpas type-isolated heaps intact (do not set Malloc=1).
    setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", 0);
    setenv("WEBKIT_DISABLE_COMPOSITING_MODE", "1", 0);
    setenv("GDK_GL", "disable", 0);
    setenv("__EGL_VENDOR_LIBRARY_FILENAMES", "/dev/null", 0);
    setenv("JSC_useJIT", "0", 0);
    setenv("JSC_useWasm", "0", 0);

    bool daemon_mode = false;
    std::string initial_file;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--daemon") == 0) {
            daemon_mode = true;
        } else if (std::strcmp(argv[i], "--standalone") == 0) {
            continue;
        } else if (std::strcmp(argv[i], "-V") == 0 || std::strcmp(argv[i], "--version") == 0) {
            std::printf("mark-preview %s\n", MP_VERSION);
            return 0;
        } else if (argv[i][0] != '-' && initial_file.empty()) {
            initial_file = argv[i];
        }
    }

    g_set_prgname("mark-preview");
    g_set_application_name("mark-preview");
    gtk_init(&argc, &argv);
    gtk_window_set_default_icon_name(MARK_PREVIEW_ICON);

    mp::ViewerApp app(daemon_mode);
    if (!app.Init()) return 1;
    return app.Run(initial_file);
}

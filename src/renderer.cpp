#include "renderer.h"
#include "Assets.h"

#include <cmark-gfm.h>
#include <cmark-gfm-core-extensions.h>
#include <cmark-gfm-extension_api.h>
#include <glib.h>

#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace mp {
namespace {

constexpr size_t kImageRawBudgetBytes = 16 * 1024 * 1024;
// Maximum combined base64 data URI bytes emitted into a single document (~22 MiB).
constexpr size_t kImageEmittedBudgetBytes = 22 * 1024 * 1024;

std::once_flag g_extensions_once;

void EnsureExtensions() {
    std::call_once(g_extensions_once, [] {
        cmark_gfm_core_extensions_ensure_registered();
    });
}

void AttachExtension(cmark_parser* parser, const char* name) {
    cmark_syntax_extension* ext = cmark_find_syntax_extension(name);
    if (ext) cmark_parser_attach_syntax_extension(parser, ext);
}

std::string ParentDirectory(const std::string& file_path) {
    size_t slash = file_path.rfind('/');
    if (slash == std::string::npos) return {};
    if (slash == 0) return "/";
    return file_path.substr(0, slash);
}

std::string StripFragmentAndQuery(const std::string& url) {
    size_t end = url.find_first_of("#?");
    return end == std::string::npos ? url : url.substr(0, end);
}

// Percent-decode URL path segment; returns false if it decodes to an embedded NUL.
bool PercentDecode(const std::string& in, std::string& out) {
    out.clear();
    out.reserve(in.size());
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            int hi = hex_val(in[i + 1]);
            int lo = hex_val(in[i + 2]);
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

std::string LowerExt(const std::string& path) {
    size_t dot = path.rfind('.');
    if (dot == std::string::npos || dot + 1 >= path.size()) return {};
    std::string ext = path.substr(dot + 1);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

bool HasControlChars(const std::string& s) {
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7f) return true;
    }
    return false;
}

struct ImageContext {
    std::string directory;
    int dir_fd = -1;
    bool dir_opened = false;
    size_t raw_budget = kImageRawBudgetBytes;
    size_t emitted_budget = kImageEmittedBudgetBytes;
    std::unordered_map<std::string, std::string> cache;

    ~ImageContext() {
        if (dir_fd >= 0) close(dir_fd);
    }

    int EnsureDir() {
        if (!dir_opened) {
            dir_opened = true;
            if (!directory.empty()) {
                dir_fd = open(directory.c_str(), O_DIRECTORY | O_CLOEXEC | O_PATH);
            }
        }
        return dir_fd;
    }
};

// WebKit never receives a filesystem URL. Read only regular images beneath
// the document directory, charging every emitted occurrence against emitted_budget
// so repeated references to one image cannot amplify HTML memory.
std::string LocalImage(ImageContext& ctx, const std::string& path) {
    if (path.empty() || !ctx.emitted_budget) return {};

    auto it = ctx.cache.find(path);
    if (it != ctx.cache.end()) {
        if (it->second.empty() || it->second.size() > ctx.emitted_budget) return {};
        ctx.emitted_budget -= it->second.size();
        return it->second;
    }

    const std::string ext = LowerExt(path);
    const char* mime = ext == "png" ? "png" :
                       (ext == "jpg" || ext == "jpeg") ? "jpeg" :
                       ext == "gif" ? "gif" :
                       ext == "webp" ? "webp" : nullptr;
    if (!mime || !ctx.raw_budget) return {};

    int dir = ctx.EnsureDir();
    if (dir < 0) return {};

    struct open_how how{};
    how.flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS;
    int fd = static_cast<int>(syscall(SYS_openat2, dir, path.c_str(), &how, sizeof(how)));
    if (fd < 0) {
        ctx.cache.emplace(path, std::string{});
        return {};
    }

    struct stat st{};
    std::string bytes;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
        static_cast<size_t>(st.st_size) <= ctx.raw_budget) {
        const size_t expected = static_cast<size_t>(st.st_size);
        // Reject before reading if base64-encoded output alone would exceed emitted_budget.
        const size_t est_encoded = 24 + ((expected + 2) / 3) * 4;
        if (est_encoded <= ctx.emitted_budget) {
            bytes.resize(expected);
            size_t total = 0;
            while (total < expected) {
                ssize_t n = read(fd, bytes.data() + total, expected - total);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    total = 0;
                    break;
                }
                if (n == 0) break;
                total += static_cast<size_t>(n);
            }
            if (total != expected) bytes.clear();
        }
    }
    close(fd);

    if (bytes.empty()) {
        ctx.cache.emplace(path, std::string{});
        return {};
    }
    ctx.raw_budget -= bytes.size();
    gchar* base64 = g_base64_encode(reinterpret_cast<const guchar*>(bytes.data()), bytes.size());
    std::string data;
    data.reserve(24 + std::strlen(base64));
    data.append("data:image/").append(mime).append(";base64,").append(base64);
    g_free(base64);
    if (data.size() > ctx.emitted_budget) {
        ctx.cache.emplace(path, std::string{});
        return {};
    }
    ctx.emitted_budget -= data.size();
    ctx.cache.emplace(path, data);
    return data;
}

std::string FirstFenceWordLower(const char* info) {
    if (!info) return {};
    while (*info && std::isspace(static_cast<unsigned char>(*info))) ++info;
    std::string word;
    while (*info && !std::isspace(static_cast<unsigned char>(*info))) {
        word.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*info))));
        ++info;
    }
    return word;
}

bool IsBlockResetNode(cmark_node_type t) {
    return t == CMARK_NODE_PARAGRAPH || t == CMARK_NODE_HEADING ||
           t == CMARK_NODE_ITEM || t == CMARK_NODE_BLOCK_QUOTE ||
           t == CMARK_NODE_DOCUMENT;
}

// Detect real KaTeX delimiters in non-code text without false positives on
// currency like "$100" or "$10 to $20" or shell variables like "$HOME".
void ScanMathText(const char* literal,
                  bool has_prev_inline,
                  bool& saw_open_dollar,
                  bool& has_math) {
    if (!literal || has_math) return;
    const size_t len = std::strlen(literal);
    for (size_t i = 0; i < len; ++i) {
        char c = literal[i];
        if (c == '\\' && i + 1 < len) {
            char next = literal[i + 1];
            if (next == '(' || next == '[') {
                has_math = true;
                return;
            }
            ++i;
            continue;
        }
        if (c == '$') {
            if (i + 1 < len && literal[i + 1] == '$') {
                has_math = true;
                return;
            }
            bool can_close = (i > 0)
                ? !std::isspace(static_cast<unsigned char>(literal[i - 1]))
                : has_prev_inline;
            bool can_open = (i + 1 < len) &&
                !std::isspace(static_cast<unsigned char>(literal[i + 1]));
            if (saw_open_dollar && can_close) {
                has_math = true;
                return;
            }
            if (can_open) {
                saw_open_dollar = true;
            }
        }
    }
}

void RewriteUrlsAndAnalyze(cmark_node* root,
                           const std::string& directory,
                           RenderFeatures& features) {
    ImageContext img_ctx;
    img_ctx.directory = directory;

    bool saw_open_dollar = false;
    cmark_iter* iter = cmark_iter_new(root);
    cmark_event_type ev;
    while ((ev = cmark_iter_next(iter)) != CMARK_EVENT_DONE) {
        if (ev != CMARK_EVENT_ENTER) continue;
        cmark_node* node = cmark_iter_get_node(iter);
        cmark_node_type t = cmark_node_get_type(node);

        if (IsBlockResetNode(t)) {
            saw_open_dollar = false;
            continue;
        }

        if (t == CMARK_NODE_CODE_BLOCK) {
            std::string lang = FirstFenceWordLower(cmark_node_get_fence_info(node));
            if (lang == "mermaid") features.has_mermaid = true;
            else features.has_code = true;
            continue;
        }

        if (t == CMARK_NODE_TEXT && !features.has_math) {
            bool has_prev_inline = cmark_node_previous(node) != nullptr;
            ScanMathText(cmark_node_get_literal(node), has_prev_inline, saw_open_dollar, features.has_math);
            continue;
        }

        if (t != CMARK_NODE_LINK && t != CMARK_NODE_IMAGE) continue;
        const char* raw = cmark_node_get_url(node);
        const std::string url = raw ? raw : "";
        const bool relative = !url.empty() && url.front() != '/' && url.front() != '#' &&
                              url.find(':') == std::string::npos && !HasControlChars(url);
        std::string safe;
        if (t == CMARK_NODE_IMAGE) {
            if (relative) {
                std::string decoded;
                if (PercentDecode(StripFragmentAndQuery(url), decoded)) {
                    safe = LocalImage(img_ctx, decoded);
                }
            }
            if (safe.empty()) {
                // Keep alt text without a broken or remote image.
                cmark_node_set_type(node, CMARK_NODE_EMPH);
                continue;
            }
        } else if (relative) {
            safe = "mp-doc:" + url;
        } else if (!HasControlChars(url) &&
                   (url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0 ||
                    url.rfind("mailto:", 0) == 0 || url.rfind("#", 0) == 0)) {
            safe = url;
        } else {
            // Convert blocked links (e.g. javascript:, /abs/path, file:) into inert text
            // so clicking them cannot trigger a navigation to mp-view://assets/.
            cmark_node_set_type(node, CMARK_NODE_EMPH);
            continue;
        }
        cmark_node_set_url(node, safe.c_str());
    }
    cmark_iter_free(iter);
}

std::string MarkdownToHtml(const std::string& md,
                           const std::string& directory,
                           RenderFeatures& features) {
    EnsureExtensions();

    // Keep raw HTML and dangerous links disabled, including in GFM extensions.
    const int options = CMARK_OPT_DEFAULT
                      | CMARK_OPT_FOOTNOTES
                      | CMARK_OPT_TABLE_PREFER_STYLE_ATTRIBUTES;

    cmark_parser* parser = cmark_parser_new(options);
    AttachExtension(parser, "table");
    AttachExtension(parser, "strikethrough");
    AttachExtension(parser, "autolink");
    AttachExtension(parser, "tagfilter");
    AttachExtension(parser, "tasklist");

    cmark_parser_feed(parser, md.data(), md.size());
    cmark_node* doc = cmark_parser_finish(parser);

    RewriteUrlsAndAnalyze(doc, directory, features);

    cmark_llist* extensions = cmark_parser_get_syntax_extensions(parser);
    char* html_c = cmark_render_html(doc, options, extensions);
    std::string html = html_c ? html_c : "";
    free(html_c);

    cmark_node_free(doc);
    cmark_parser_free(parser);

    return html;
}

} // namespace

BodyResult Renderer::RenderBody(const std::string& markdown_utf8,
                                const std::string& file_path) {
    RenderFeatures features;
    std::string body = MarkdownToHtml(markdown_utf8, ParentDirectory(file_path), features);
    return { std::move(body), features };
}

std::string Renderer::ShellHtml(Theme theme) {
    const char* theme_name = ThemeName(theme);
    const char* gh_css = (theme == Theme::Dark) ? kGithubDarkCss : kGithubLightCss;
    const size_t gh_css_len = (theme == Theme::Dark) ? kGithubDarkCssLen : kGithubLightCssLen;
    const char* hljs_css = ThemeHighlightCss(theme);

    std::string out;
    out.reserve(gh_css_len + kBaseStyleCssLen + 1024);
    out.append("<!DOCTYPE html>\n<html lang=\"en\" data-theme=\"");
    out.append(theme_name);
    out.append("\">\n<head>\n<meta charset=\"UTF-8\">\n<meta http-equiv=\"Content-Security-Policy\" content=\""
               "default-src 'none'; script-src mp-view:; style-src mp-view: 'unsafe-inline'; "
               "font-src mp-view:; img-src data:; base-uri 'none'; form-action 'none'\">\n"
               "<title>mark-preview</title>\n<style>\n");
    out.append(gh_css, gh_css_len);
    out.append("\n");
    out.append(kBaseStyleCss, kBaseStyleCssLen);
    out.append("\n</style>\n</head>\n<body data-scroll=\"0\" data-highlight=\"");
    out.append(hljs_css);
    out.append("\" data-features=\"\">\n<article class=\"markdown-body\">"
               "<div style=\"visibility:hidden;height:0;overflow:hidden\"><h1>.</h1><p><code>.</code></p></div>"
               "</article>\n</body>\n</html>\n");
    return out;
}

RenderResult Renderer::AssembleDocument(const BodyResult& b,
                                        Theme theme,
                                        long scroll_y) {
    const char* theme_name = ThemeName(theme);
    const char* gh_css = (theme == Theme::Dark) ? kGithubDarkCss : kGithubLightCss;
    const size_t gh_css_len = (theme == Theme::Dark) ? kGithubDarkCssLen : kGithubLightCssLen;
    const char* hljs_css = ThemeHighlightCss(theme);
    const bool needs_js = b.features.needs_js();
    const std::string feat_attr = b.features.Attribute();

    std::string out;
    out.reserve(gh_css_len + kBaseStyleCssLen + b.body_html.size() + 1024);

    out.append("<!DOCTYPE html>\n<html lang=\"en\" data-theme=\"");
    out.append(theme_name);
    out.append("\">\n<head>\n<meta charset=\"UTF-8\">\n<meta http-equiv=\"Content-Security-Policy\" content=\"");
    if (needs_js) {
        out.append("default-src 'none'; script-src mp-view:; style-src mp-view: 'unsafe-inline'; "
                   "font-src mp-view:; img-src data:; base-uri 'none'; form-action 'none'");
    } else {
        out.append("default-src 'none'; script-src 'none'; style-src 'unsafe-inline'; "
                   "font-src 'none'; img-src data:; base-uri 'none'; form-action 'none'");
    }
    out.append("\">\n<title>mark-preview</title>\n<style>\n");
    out.append(gh_css, gh_css_len);
    out.append("\n");
    out.append(kBaseStyleCss, kBaseStyleCssLen);
    out.append("\n</style>\n</head>\n<body data-scroll=\"");
    out.append(std::to_string(scroll_y));
    out.append("\" data-highlight=\"");
    out.append(hljs_css);
    out.append("\" data-features=\"");
    out.append(feat_attr);
    out.append("\">\n<article class=\"markdown-body\">\n");
    out.append(b.body_html);
    out.append("\n</article>\n");
    if (needs_js) {
        out.append("<script src=\"app.js\"></script>\n");
    }
    out.append("</body>\n</html>\n");

    return { std::move(out), b.features };
}

RenderResult Renderer::Render(const std::string& markdown_utf8,
                              const std::string& file_path,
                              Theme theme,
                              long scroll_y) {
    BodyResult b = RenderBody(markdown_utf8, file_path);
    return AssembleDocument(b, theme, scroll_y);
}

std::string Renderer::WelcomeHtml(Theme theme) {
    const bool dark = theme == Theme::Dark;
    const char* bg = dark ? "#0d1117" : "#ffffff";
    const char* fg = dark ? "#8b949e" : "#6e7781";
    const char* scheme = dark ? "dark" : "light";
    std::string out;
    out.reserve(768);
    out.append("<!DOCTYPE html>\n<html lang=\"en\"><head><meta charset=\"UTF-8\">\n"
               "<meta http-equiv=\"Content-Security-Policy\" content=\"default-src 'none'; "
               "script-src 'none'; style-src 'unsafe-inline'; img-src 'none'; base-uri 'none'; form-action 'none'\">\n"
               "<title>mark-preview</title>\n<style>\n"
               "html, body { height: 100%; margin: 0; font-family: system-ui, -apple-system, sans-serif; color-scheme: ");
    out.append(scheme);
    out.append("; }\nbody { display: grid; place-items: center; color: ");
    out.append(fg);
    out.append("; background: ");
    out.append(bg);
    out.append("; }\n.box { text-align: center; opacity: 0.9; }\n"
               ".box h1 { font-weight: 600; font-size: 18px; margin: 0 0 8px; }\n"
               ".box p { font-size: 13px; margin: 4px 0; }\n"
               "kbd { font-family: ui-monospace, monospace; background: rgba(127,127,127,0.15); "
               "border-radius: 4px; padding: 1px 6px; }\n"
               "</style></head><body>\n<div class=\"box\">\n<h1>mark-preview</h1>\n"
               "<p>Drop a <code>.md</code> file here, or use <kbd>Ctrl</kbd>+<kbd>O</kbd>.</p>\n"
               "</div></body></html>\n");
    return out;
}

} // namespace mp

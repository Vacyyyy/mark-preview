#pragma once

#include <string>

namespace mp {

enum class Theme { Light, Dark };

inline const char* ThemeName(Theme t) {
    return t == Theme::Dark ? "dark" : "light";
}

inline const char* ThemeBackground(Theme t) {
    return t == Theme::Dark ? "#0d1117" : "#ffffff";
}

inline const char* ThemeHighlightCss(Theme t) {
    return t == Theme::Dark ? "github-dark.min.css" : "github.min.css";
}

struct RenderFeatures {
    bool has_code = false;
    bool has_math = false;
    bool has_mermaid = false;

    bool needs_js() const { return has_code || has_math || has_mermaid; }
    std::string Attribute() const {
        std::string out;
        if (has_code) out += "code ";
        if (has_math) out += "math ";
        if (has_mermaid) out += "mermaid ";
        if (!out.empty()) out.pop_back();
        return out;
    }
};

struct BodyResult {
    std::string body_html;
    RenderFeatures features;
};

struct RenderResult {
    std::string html;
    RenderFeatures features;
};

class Renderer {
public:
    // Convert Markdown (UTF-8) to sanitized inner HTML body + feature flags.
    static BodyResult RenderBody(const std::string& markdown_utf8,
                                 const std::string& file_path);

    // Assemble a complete HTML document from an already-rendered body (no re-parse).
    static RenderResult AssembleDocument(const BodyResult& body,
                                         Theme theme,
                                         long scroll_y = 0);

    // Generate the pre-warmed shell HTML (with GitHub CSS + base CSS already inlined).
    static std::string ShellHtml(Theme theme);

    // Convert Markdown (UTF-8) to a complete self-contained HTML document.
    static RenderResult Render(const std::string& markdown_utf8,
                               const std::string& file_path,
                               Theme theme,
                               long scroll_y = 0);

    static std::string WelcomeHtml(Theme theme);
};

} // namespace mp

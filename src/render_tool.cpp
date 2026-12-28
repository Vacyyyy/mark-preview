#include "renderer.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: mp-render <file.md> [light|dark]\n");
        return 2;
    }

    std::ifstream in(argv[1], std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "cannot open %s\n", argv[1]);
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string md = ss.str();

    mp::Theme theme = (argc >= 3 && std::strcmp(argv[2], "light") == 0)
        ? mp::Theme::Light
        : mp::Theme::Dark;

    mp::RenderResult r = mp::Renderer::Render(md, argv[1], theme, 0);
    std::fwrite(r.html.data(), 1, r.html.size(), stdout);
    std::fflush(stdout);
    return 0;
}

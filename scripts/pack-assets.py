#!/usr/bin/env python3
"""Generate src/Assets.h and viewer.gresource from assets/."""
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ASSETS = ROOT / "assets"


def emit(name: str, data: bytes) -> str:
    hex_bytes = ", ".join(f"0x{b:02x}" for b in data)
    return (
        f"static const unsigned char {name}_bytes[] = {{ {hex_bytes}, 0x00 }};\n"
        f"static const char* const {name} = reinterpret_cast<const char*>({name}_bytes);\n"
        f"static const size_t {name}Len = {len(data)};\n"
    )


def main() -> int:
    dark_css = ASSETS / "github-markdown-dark.css"
    light_css = ASSETS / "github-markdown-light.css"
    base_css = ASSETS / "base_style.css"
    for p in (dark_css, light_css, base_css):
        if not p.is_file():
            sys.stderr.write(f"missing required asset: {p}\n")
            return 1

    header = [
        "#pragma once\n#include <cstddef>\nnamespace mp {\n",
        emit("kGithubDarkCss", dark_css.read_bytes()),
        emit("kGithubLightCss", light_css.read_bytes()),
        emit("kBaseStyleCss", base_css.read_bytes()),
        "} // namespace mp\n",
    ]
    (ROOT / "src" / "Assets.h").write_text("".join(header))

    # Bundle runtime web assets (app.js, katex, highlight, mermaid) into viewer.gresource.
    skip = {"base_style.css", "github-markdown-dark.css", "github-markdown-light.css"}
    files = sorted(
        p.relative_to(ASSETS).as_posix()
        for p in ASSETS.rglob("*")
        if p.is_file() and p.relative_to(ASSETS).as_posix() not in skip
    )
    xml_lines = ['<gresources><gresource prefix="/viewer">']
    xml_lines.extend(f"<file>{rel}</file>" for rel in files)
    xml_lines.append("</gresource></gresources>\n")
    xml_path = ROOT / "assets.xml"
    xml_path.write_text("\n".join(xml_lines))

    subprocess.run(
        [
            "glib-compile-resources",
            str(xml_path),
            f"--sourcedir={ASSETS}",
            f"--target={ROOT / 'viewer.gresource'}",
        ],
        check=True,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

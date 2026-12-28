# mark-preview

A Linux Markdown viewer built with GTK 3, WebKit2GTK, and `cmark-gfm`.

This is an independent Linux-focused fork of [komagata/mark-preview](https://github.com/komagata/mark-preview)
and is not affiliated with or endorsed by upstream. It keeps upstream's MIT license,
desktop ID, and icon while replacing wxWidgets with a direct GTK 3 / WebKit2GTK
viewer, a pre-warmed user daemon, and stricter rendering isolation.

## Differences from upstream

- **Direct GTK 3 + WebKit2GTK** instead of wxWidgets.
- **Pre-warmed daemon + tiny launcher:** `mark-preview` (`src/launcher.c`) is a
  small libc-only client that forwards opens and Wayland activation tokens over a
  per-display Unix socket under `$XDG_RUNTIME_DIR/mark-preview/` to
  `mark-preview --daemon`, falling back to `--standalone` if no daemon is running.
- **In-memory rendering & sandbox:** HTML is loaded in memory inside an ephemeral,
  Bubblewrap-sandboxed `WebKitWebContext` with `JSC_useJIT=0`, `JSC_useWasm=0`,
  direct Cairo painting, and no file or network access. Plain Markdown documents
  require no page JavaScript; KaTeX, Mermaid, and highlight.js load lazily only
  when a document uses them.
- **Input & link isolation:** Raw HTML is disabled; local images are opened via
  `openat2(..., RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS)` within a combined
  16 MiB raw / 22 MiB encoded budget; Mermaid SVG output passes through an
  allowlist DOM sanitizer; external links open via `org.freedesktop.portal.OpenURI`.
- **Content-hashed icon name:** CMake installs the application icon under
  `mark-preview-<sha256-prefix>` so Plasma refreshes cached task icons across builds.

## Usage

```sh
mark-preview file.md             # open via daemon (falls back to standalone)
mark-preview --daemon            # run the background pre-warmed viewer daemon
mark-preview --standalone f.md   # open directly in a one-shot process
mark-preview --version
```

Keyboard shortcuts: `Ctrl+O` open, `Ctrl+R` reload, `Ctrl+W` close, `Ctrl+Q` quit,
`Ctrl++` / `Ctrl+-` / `Ctrl+0` zoom. Drag-and-drop and live reload on file saves
are supported.

## Build

### Nix

```sh
nix-build
```

Or consume `package.nix` with `pkgs.callPackage`. The build verifies icon
transparency, icon hash naming, and runs `tests/test.py`.

### CMake (non-Nix)

Requires `gtk3`, `webkit2gtk-4.1`, `cmark-gfm`, `glib` (`glib-compile-resources`),
`cmake`, `pkg-config`, and `python3`.

```sh
./scripts/fetch-assets.sh
python3 scripts/pack-assets.py
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
python3 tests/test.py build/mp-render build/mark-preview
```

## License

MIT. Original work copyright (c) 2026 komagata; fork modifications copyright (c) 2026 Vacyyyy.
See [LICENSE](LICENSE) for full terms and third-party attributions.

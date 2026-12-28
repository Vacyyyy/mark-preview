{
  lib,
  stdenv,
  fetchurl,
  cmake,
  pkg-config,
  wrapGAppsHook3,
  gtk3,
  webkitgtk_4_1,
  cmark-gfm,
  python3,
  glib,
  imagemagick,
}:
let
  npm =
    name: version: hash:
    fetchurl {
      url = "https://registry.npmjs.org/${name}/-/${baseNameOf name}-${version}.tgz";
      inherit hash;
    };
  mermaid = npm "mermaid" "10.9.8" "sha256-1B9aFZPcyloE1EYYCJty2/srO3UL1cPyCSdXkxLG1pI=";
  mermaidLicense = fetchurl {
    url = "https://raw.githubusercontent.com/mermaid-js/mermaid/v10.9.8/LICENSE";
    hash = "sha256-7J+2fcsl7MxBbtVuGquBkiLIBaKkv+TLGedVa/L/3oA=";
  };
  katex = npm "katex" "0.19.4" "sha256-f44Qzge36vVbvkHi4Q6Tb8y9FTuTYhXGy/i1jzrE6ec=";
  highlight =
    npm "@highlightjs/cdn-assets" "11.13.0"
      "sha256-jkxxFZn13E+0AAqzw9T+WubVBXQFx+j5nup4UPqMP4w=";
  css = npm "github-markdown-css" "5.9.0" "sha256-KRoogWcJQmqKNIyNtJfG8sYl7F5ZbTQGdw3P/5dSM7Q=";
in
stdenv.mkDerivation {
  pname = "mark-preview";
  version = "0.2.0";
  src = lib.fileset.toSource {
    root = ./.;
    fileset = lib.fileset.unions [
      ./CMakeLists.txt
      ./LICENSE
      ./assets/app.js
      ./assets/base_style.css
      ./packaging
      ./scripts/pack-assets.py
      ./src
      ./tests
    ];
  };
  nativeBuildInputs = [
    cmake
    pkg-config
    wrapGAppsHook3
    python3
    glib
  ];
  buildInputs = [
    gtk3
    webkitgtk_4_1
    cmark-gfm
    glib
  ];
  # Wrap only the GTK/WebKit viewer binary so the tiny libc launcher stays ~1 ms.
  dontWrapGApps = true;
  postPatch = ''
    mkdir -p assets/{katex,highlight,mermaid} licenses

    # Upstream flattens the blue tile onto #0d1117. Recover edge coverage
    # from the blue channel (23 to 235) and preserve the original white glyph.
    ${imagemagick}/bin/magick packaging/mark-preview.png -alpha set \
      -channel A -fx '(u.b * 255 - 23) / 212' +channel \
      -channel RGB -fx 'u.a < 1 ? channel(31/255,111/255,235/255) : u' +channel \
      -crop 224x224+16+16 +repage -resize 256x256 \
      -strip PNG32:packaging/mark-preview.png
    test "$(${imagemagick}/bin/magick packaging/mark-preview.png -format '%[fx:p{0,0}.a]' info:)" = 0

    tar -xf ${mermaid} --strip-components=2 -C assets/mermaid package/dist/mermaid.min.js
    tar -xf ${katex} --strip-components=2 -C assets/katex package/dist/{fonts,katex.min.css,katex.min.js,contrib/auto-render.min.js}
    tar -xf ${highlight} --strip-components=1 -C assets/highlight package/highlight.min.js package/styles/{github,github-dark}.min.css
    tar -xf ${css} --strip-components=1 -C assets package/github-markdown-{dark,light}.css
    cp ${mermaidLicense} licenses/mermaid
    tar -xOf ${katex} package/LICENSE > licenses/katex
    tar -xOf ${highlight} package/LICENSE > licenses/highlight
    tar -xOf ${css} package/license > licenses/github-markdown-css

    python3 scripts/pack-assets.py
  '';
  postInstall = ''
    icon=$(sed -n 's/^Icon=//p' "$out/share/applications/mark-preview.desktop")
    png="$out/share/icons/hicolor/256x256/apps/$icon.png"
    test -s "$png"
    test "$icon" = "mark-preview-$(sha256sum "$png" | cut -c1-12)"
  '';
  postFixup = ''
    wrapGApp "$out/libexec/mark-preview/mark-preview-viewer" \
      --set-default MALLOC_ARENA_MAX 1 \
      --set-default MALLOC_TRIM_THRESHOLD_ 65536
  '';
  doCheck = true;
  checkPhase = ''
    runHook preCheck
    python3 "$src/tests/test.py" "$PWD/mp-render" "$PWD/mark-preview"
    runHook postCheck
  '';
  meta = {
    description = "Fast, sandboxed Linux Markdown viewer using GTK 3, WebKit2GTK, and cmark-gfm";
    mainProgram = "mark-preview";
    homepage = "https://github.com/Vacyyyy/mark-preview";
    license = lib.licenses.mit;
    platforms = lib.platforms.linux;
  };
}

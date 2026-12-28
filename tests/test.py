"""Renderer, security, budget, and launcher checks for mark-preview."""
from pathlib import Path
import subprocess
import sys
import tempfile

mp_render = sys.argv[1]
launcher = sys.argv[2] if len(sys.argv) > 2 else None

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    folder = root / "notes"
    folder.mkdir()
    (root / "outside.png").write_bytes(b"outside")
    (folder / "image.png").write_bytes(b"image")
    (folder / "alias.png").symlink_to(root / "outside.png")

    # 1. Plain document: zero-JS fast path, inlined CSS, currency & shell vars do NOT trigger math.
    plain = folder / "plain.md"
    plain.write_text("""# A heading

Cost is $10 to $20 and `$HOME` is set.

`__THEME__` token

- [x] Done

<em>Raw markup</em>

![local](image.png)
![dup](image.png)
![other](../outside.png)
![alias](alias.png)
![remote](https://example.org/pixel.png)

[Local](notes.md) [External](https://example.org/) [Bad](javascript:alert(1)) [Abs](/etc/passwd)
""")
    html = subprocess.check_output([mp_render, str(plain)], text=True)
    assert "<h1>A heading</h1>" in html and 'type="checkbox"' in html
    assert "<code>__THEME__</code>" in html and "file://" not in html
    assert "<em>Raw markup</em>" not in html
    assert "data:image/png;base64,aW1hZ2U=" in html
    assert html.count("data:image/png;base64,aW1hZ2U=") == 2
    assert "b3V0c2lkZQ==" not in html and "pixel.png" not in html
    assert 'href="mp-doc:notes.md"' in html and 'href="https://example.org/"' in html
    # Blocked links become inert emphasis, never empty href="" that reloads mp-view://assets/.
    assert 'href=""' not in html
    assert "javascript:" not in html
    assert "/etc/passwd" not in html
    assert "file://" not in html and str(root) not in html
    assert "script-src 'none'" in html
    assert "app.js" not in html
    assert 'data-features=""' in html
    assert '<link rel="stylesheet"' not in html
    assert ".markdown-body" in html

    # 2. Repeated-image memory-amplification regression: 40 refs to a 1 MiB PNG must be capped
    #    under the 22 MiB emitted data-URI budget (~16 occurrences max, never 53+ MiB).
    big_png = folder / "big.png"
    big_png.write_bytes(b"\x89PNG\r\n\x1a\n" + b"A" * (1024 * 1024 - 8))
    spam = folder / "spam.md"
    spam.write_text("\n".join(f"![img{i}](big.png)" for i in range(40)) + "\n")
    spam_html = subprocess.check_output([mp_render, str(spam)], text=True)
    assert len(spam_html) < 24 * 1024 * 1024, f"Amplified HTML too large: {len(spam_html)}"
    emitted_imgs = spam_html.count("data:image/png;base64,")
    assert emitted_imgs == 16, f"Expected exact 16 emitted 1 MiB PNGs under 22 MiB budget, got {emitted_imgs}"

    # 3. Rich document: code blocks, real inline math, and mixed-case Mermaid trigger app.js.
    rich = folder / "rich.md"
    rich.write_text("""# Rich doc

Inline math $x^2 + y^2 = z^2$ here.

```python
print("hi")
```

```Mermaid
graph TD
    A --> B
```
""")
    rhtml = subprocess.check_output([mp_render, str(rich), "light"], text=True)
    assert 'data-theme="light"' in rhtml
    assert "script-src mp-view:" in rhtml
    assert '<script src="app.js"></script>' in rhtml
    assert 'data-features="code math mermaid"' in rhtml
    assert "language-Mermaid" in rhtml and "mermaid.min.js" not in rhtml

    # 4. Launcher fast CLI paths (zero GTK/WebKit dependency).
    if launcher:
        ver = subprocess.check_output([launcher, "--version"], text=True).strip()
        assert ver.startswith("mark-preview 0.2.")
        hlp = subprocess.check_output([launcher, "--help"], text=True)
        assert "--daemon" in hlp and "--standalone" in hlp

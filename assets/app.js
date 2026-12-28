(function () {
  const theme = document.documentElement.dataset.theme;
  const article = document.querySelector('article');
  const scrollY = Number(document.body.dataset.scroll || 0);
  const features = new Set((document.body.dataset.features || '').split(/\s+/).filter(Boolean));
  let userScrolled = false;
  for (const event of ['wheel', 'touchstart', 'keydown', 'pointerdown']) {
    window.addEventListener(event, () => { userScrolled = true; }, { once: true });
  }

  function script(path) {
    return new Promise((resolve, reject) => {
      const tag = document.createElement('script');
      tag.src = path;
      tag.onload = resolve;
      tag.onerror = reject;
      document.head.appendChild(tag);
    });
  }

  function style(path) {
    const tag = document.createElement('link');
    tag.rel = 'stylesheet';
    tag.href = path;
    document.head.appendChild(tag);
  }

  // Strict allowlist SVG sanitizer on top of Mermaid strict mode + CSP.
  // Parses via text/html so HTML entities (&nbsp;) and undeclared xlink: prefixes
  // in Mermaid's HTML-serialized SVG do not fail parsing, then rebuilds/sanitizes
  // the SVG tree:
  // - <switch> and <a> are unwrapped into inert <g> wrappers so journey diagram
  //   native <text> fallbacks and linked flowchart nodes stay visible.
  // - <foreignObject>, <script>, animation, and other non-allowlisted elements
  //   are removed completely along with their subtrees.
  const ALLOWED_SVG_TAGS = new Set([
    'svg', 'g', 'path', 'rect', 'circle', 'ellipse', 'line', 'polyline', 'polygon',
    'text', 'tspan', 'defs', 'marker', 'clippath', 'mask', 'pattern', 'lineargradient',
    'radialgradient', 'stop', 'title', 'desc', 'style', 'use', 'symbol'
  ]);
  const UNWRAP_SVG_TAGS = new Set(['switch', 'a']);
  const SVG_NS = 'http://www.w3.org/2000/svg';

  function sanitizeStyleText(css) {
    // Strip @import and any url(...) that is not a local #id reference, preserving url("#a") / url('#a') / url(#a).
    return css
      .replace(/@import\b[^;]*;?/gi, '')
      .replace(/url\(\s*(?:"(?!#)[^"]*"|'(?!#)[^']*'|(?![#'"])[^)]*)\s*\)/gi, 'none');
  }

  function sanitizeSvgNode(node) {
    if (node.nodeType === Node.TEXT_NODE) {
      return document.createTextNode(node.nodeValue || '');
    }
    if (node.nodeType !== Node.ELEMENT_NODE) return null;

    const tag = node.localName.toLowerCase();
    const isUnwrap = UNWRAP_SVG_TAGS.has(tag);
    if (!isUnwrap && !ALLOWED_SVG_TAGS.has(tag)) return null;

    const out = document.createElementNS(SVG_NS, isUnwrap ? 'g' : node.localName);
    for (const attr of Array.from(node.attributes)) {
      const name = attr.name.toLowerCase();
      const val = attr.value.trim();
      const lowerVal = val.toLowerCase();
      if (name.startsWith('on')) continue;
      if (isUnwrap && (name === 'href' || name === 'xlink:href' || name === 'target' ||
                       name === 'rel' || name === 'download' || name === 'ping')) {
        continue;
      }
      if (name === 'href' || name === 'xlink:href' || name === 'src') {
        if (!lowerVal.startsWith('#')) continue;
        out.setAttribute('href', val);
        continue;
      }
      if (name === 'style') {
        out.setAttribute('style', sanitizeStyleText(val));
        continue;
      }
      // Drop undeclared namespace prefixes other than xml:/xmlns:.
      if (name.includes(':') && !name.startsWith('xml:') && !name.startsWith('xmlns:')) continue;
      try { out.setAttribute(attr.name, attr.value); } catch (_) { /* ignore invalid attr */ }
    }

    if (tag === 'style') {
      out.textContent = sanitizeStyleText(node.textContent || '');
      return out;
    }

    for (const child of Array.from(node.childNodes)) {
      const clean = sanitizeSvgNode(child);
      if (clean) out.appendChild(clean);
    }
    return out;
  }

  function parseSafeSvg(svgText) {
    const doc = new DOMParser().parseFromString('<body>' + svgText + '</body>', 'text/html');
    const root = doc.body ? doc.body.querySelector('svg') : null;
    if (!root) return null;
    return sanitizeSvgNode(root);
  }

  function isMermaidBlock(code) {
    for (const cls of code.classList) {
      const lower = cls.toLowerCase();
      if (lower === 'language-mermaid' || lower === 'lang-mermaid') return true;
    }
    return false;
  }

  function hasExplicitLanguage(code) {
    for (const cls of code.classList) {
      const lower = cls.toLowerCase();
      if (lower.startsWith('language-') || lower.startsWith('lang-')) return true;
    }
    return false;
  }

  async function diagrams(blocks) {
    await script('mermaid/mermaid.min.js');
    mermaid.initialize({
      startOnLoad: false,
      theme: theme === 'dark' ? 'dark' : 'default',
      securityLevel: 'strict',
      htmlLabels: false,
      flowchart: { htmlLabels: false },
      class: { htmlLabels: false },
      suppressErrorRendering: true
    });
    for (const [index, code] of blocks.entries()) {
      try {
        const { svg } = await mermaid.render('diagram-' + index, code.textContent);
        const safeNode = parseSafeSvg(svg);
        if (!safeNode) continue;
        const div = document.createElement('div');
        div.className = 'mermaid';
        div.appendChild(safeNode);
        code.parentNode.replaceWith(div);
      } catch (_) { /* Leave invalid diagrams readable as code. */ }
    }
  }

  async function highlight(blocks) {
    // Under W^X interpreter mode (JSC_useJIT=0), skip expensive full-grammar
    // auto-detection on large unlabelled blocks and yield between blocks.
    const eligible = blocks.filter(b => hasExplicitLanguage(b) || (b.textContent && b.textContent.length <= 1500));
    if (!eligible.length) return;
    style('highlight/styles/' + document.body.dataset.highlight);
    await script('highlight/highlight.min.js');
    for (let i = 0; i < eligible.length; ++i) {
      try { hljs.highlightElement(eligible[i]); } catch (_) { /* ignore */ }
      if (i + 1 < eligible.length && i % 4 === 3) {
        await new Promise(r => setTimeout(r, 0));
      }
    }
  }

  async function math() {
    style('katex/katex.min.css');
    await script('katex/katex.min.js');
    await script('katex/contrib/auto-render.min.js');
    window.renderMathInElement(article, {
      delimiters: [
        { left: '$$', right: '$$', display: true },
        { left: '$', right: '$', display: false },
        { left: '\\(', right: '\\)', display: false },
        { left: '\\[', right: '\\]', display: true }
      ],
      trust: false,
      throwOnError: false
    });
  }

  function restore() {
    if (!userScrolled && scrollY > 0) window.scrollTo(0, scrollY);
  }
  restore();

  requestAnimationFrame(() => {
    const jobs = [];
    const blocks = Array.from(article.querySelectorAll('pre code'));
    const charts = blocks.filter(isMermaidBlock);
    const other = blocks.filter(code => !isMermaidBlock(code));
    if (features.has('math')) jobs.push(math());
    if (features.has('code') && other.length) jobs.push(highlight(other));
    if (features.has('mermaid') && charts.length) jobs.push(diagrams(charts));
    Promise.allSettled(jobs).then(restore);
  });
})();

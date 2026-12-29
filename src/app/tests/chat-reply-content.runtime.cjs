const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const ts = require('typescript');

const root = path.resolve(__dirname, '..');
const read = file => fs.readFileSync(path.join(root, file), 'utf8');
const markdown = read('src/components/MarkdownMessage.tsx');
const styles = read('src/styles/styles.css');
const criticalStyles = read('src/styles/critical.generated.css');
const shim = read('src-tauri/src/webview_shim.rs');
const cargo = read('src-tauri/Cargo.toml');

const quoted = name => {
  const list = markdown.match(new RegExp(`${name}: \\[([\\s\\S]*?)\\],\\n`))?.[1];
  assert.ok(list, `the ${name} list was found`);
  return list.replace(/\/\/.*$/gm, '').split(',').map(item => item.trim()).filter(Boolean)
    .map(item => (item === 'OWN_CONTROL_ATTR' ? 'data-own-control' : item.replace(/^'|'$/g, '')));
};

assert.match(markdown, /new MarkdownIt\(\{\s*html: false,/, 'replies are rendered without raw HTML');

const allowedTags = quoted('ALLOWED_TAGS');
assert.ok(allowedTags.includes('svg') && allowedTags.includes('a') && allowedTags.includes('button'));
for (const tag of [
  'use', 'foreignObject', 'form', 'map', 'area', 'iframe', 'object', 'embed', 'style', 'script', 'details', 'summary',
  'select', 'textarea', 'label', 'dialog', 'video', 'audio', 'source', 'link', 'meta', 'base', 'math', 'rect', 'image',
  'animate', 'set', 'sub', 'sup',
]) {
  assert.ok(!allowedTags.includes(tag), `replies cannot contain <${tag}>`);
}
const allowedAttributes = quoted('ALLOWED_ATTR');
assert.ok(allowedAttributes.includes('href') && allowedAttributes.includes('data-own-control'));
for (const attribute of [
  'id', 'name', 'target', 'rel', 'action', 'formaction', 'srcset', 'usemap', 'ping', 'download', 'tabindex',
  'contenteditable', 'hidden', 'popover', 'xlink:href', 'fill', 'stroke', 'transform', 'value', 'checked', 'disabled',
]) {
  assert.ok(!allowedAttributes.includes(attribute), `replies cannot set ${attribute}`);
}
assert.match(markdown, /ALLOW_DATA_ATTR: false,/);
assert.match(markdown, /ALLOW_ARIA_ATTR: false,/);

const helperSource = markdown.match(/function externalLinkUrl\([^)]*\): string \| null \{[\s\S]*?\n\}/)?.[0];
assert.ok(helperSource, 'externalLinkUrl helper exists');
const helperJs = ts.transpileModule(helperSource, { compilerOptions: { target: ts.ScriptTarget.ES2022 } }).outputText;
const externalLinkUrl = Function(`${helperJs}\nreturn externalLinkUrl;`)();
const link = href => ({ getAttribute: name => (name === 'href' ? href : null) });

assert.equal(externalLinkUrl(link('https://example.com/a?b=c#d')), 'https://example.com/a?b=c#d');
assert.equal(externalLinkUrl(link('HTTP://Example.com')), 'http://example.com/');
assert.equal(externalLinkUrl(link('  https://example.com/padded  ')), 'https://example.com/padded');
for (const href of [
  null, '', '#section', '/relative', 'relative/page', '../up', '?query', '//example.com/scheme-relative',
  'mailto:someone@example.com', 'ftp://example.com/file', 'file:///etc/hosts', 'tel:123', 'lemonade://open',
  'javascript:alert(1)', 'data:text/html,hello', 'blob:https://example.com/id', 'https://', 'https//example.com',
]) {
  assert.equal(externalLinkUrl(link(href)), null, `${href} is not opened`);
}

const clickHandler = markdown.slice(markdown.indexOf('const handleClick ='), markdown.indexOf('const handleKeyDown ='));
assert.match(markdown, /useLayoutEffect\(\(\) => \{\s*const container = containerRef\.current;/, 'the listeners are in place before the first paint');

assert.equal(markdown.match(/\$\{OWN_CONTROL\}/g)?.length, 4, 'each rendered control is marked');
assert.match(markdown, /crypto\.getRandomValues\(new Uint8Array\(16\)\)/);
assert.match(clickHandler, /if \(!isOwnControl\(copyBtn\)\) return;/);
assert.match(clickHandler, /if \(!isOwnControl\(optBtn\)\) return;/);
assert.match(clickHandler, /isOwnControl\(submitBtn\) && isOwnControl\(input\) && input\?\.value\.trim\(\)/);
assert.match(markdown, /classList\.contains\('options-block__input'\) && isOwnControl\(target\) && e\.key === 'Enter'/);
assert.match(clickHandler, /querySelector\(':scope > pre > code'\)/, 'Copy takes the code of its own block');

const styleProperties = markdown.match(/const KATEX_STYLE_PROPS = new Set\(\[([\s\S]*?)\]\);/)?.[1].match(/'[^']+'/g).map(item => item.slice(1, -1));
assert.ok(styleProperties?.includes('height') && styleProperties.includes('vertical-align'));
for (const property of [
  'position', 'z-index', 'display', 'opacity', 'visibility', 'pointer-events', 'transform', 'inset', 'float', 'clip-path',
  'background', 'background-image', 'content', 'filter', 'mask', 'font-size', 'line-height', 'max-width', 'overflow',
  'contain', 'isolation', 'mix-blend-mode', 'outline', 'box-shadow', 'cursor', 'animation', 'transition',
]) {
  assert.ok(!styleProperties.includes(property), `a formula cannot set ${property} by name`);
}

assert.match(markdown, /<div className="message__markup" dangerouslySetInnerHTML=/);
const rule = (css, selector, name) => {
  const escaped = selector.replace(/[.*+?^${}()|[\]\\]/g, '\\$&').replace(/,\s*/g, ',\\s*');
  const body = css.match(new RegExp(`(?:^|\\})\\s*(?:/\\*[\\s\\S]*?\\*/\\s*)?${escaped}\\s*\\{([^}]*)\\}`, 'm'))?.[1];
  assert.ok(body, `${name} has a rule for ${selector}`);
  return Object.fromEntries(body.split(';').map(part => part.trim()).filter(Boolean).map(part => {
    const colon = part.indexOf(':');
    return [part.slice(0, colon).trim(), part.slice(colon + 1).trim().replace(/\s+/g, ' ')];
  }));
};
const sharedRules = [
  '.message__markup',
  '.message__markup::before, .message__markup::after',
  '.message__markup::before',
  '.message__markup::after',
  '.message__author + .message__content .message__markup',
  '.message__content:has(+ .message__actions) .message__markup',
  '.message__content:has(+ .message__metrics) .message__markup',
  '.message__markup .katex, .message__markup .katex-display',
  '.message__markup .options-block, .message__markup .code-block, .message__markup pre',
  '.message__content a[href]',
  ...[3, 4, 5].map(digits => `.message__markup ol.list--digits-${digits}`),
];
for (const selector of sharedRules) {
  assert.deepEqual(
    rule(criticalStyles, selector, 'critical.generated.css'), rule(styles, selector, 'styles.css'),
    `both stylesheets agree on ${selector}`,
  );
}
const markup = rule(styles, '.message__markup', 'styles.css');
assert.equal(markup.position, 'relative');
assert.equal(markup['z-index'], '0', 'the layers of a reply stay inside it');
assert.equal(markup.contain, 'paint', 'reply markup stays inside the message');
assert.equal(markup['overflow-x'], 'auto', 'wide reply markup scrolls');
assert.equal(markup['overflow-y'], 'hidden');
assert.deepEqual(rule(styles, '.message__markup .katex, .message__markup .katex-display', 'styles.css'), { position: 'relative', 'z-index': '0' });
assert.deepEqual(
  rule(styles, '.message__markup .options-block, .message__markup .code-block, .message__markup pre', 'styles.css'),
  { position: 'relative', 'z-index': '1' },
);
for (const [name, css] of [['styles.css', styles], ['critical.generated.css', criticalStyles]]) {
  assert.doesNotMatch(css, /\.message__markup[^{}]*\.katex[^{}]*\{[^}]*display:/, `${name} leaves the display of formulas alone`);
}
// The first paint uses the critical stylesheet alone, so the backgrounds that
// cover what lies under a block must be in it.
assert.equal(rule(criticalStyles, '.message__markup .code-block', 'critical.generated.css').background, 'var(--surface-base)');
assert.match(criticalStyles, /\.options-block\s*\{[^}]*background:\s*var\(--bg-secondary\)/);
assert.match(criticalStyles, /\.message__content pre\s*\{[^}]*background:\s*var\(--surface-raised\)/);
assert.equal(rule(styles, '.code-block', 'styles.css').background, 'var(--surface-base)');

const interceptor = shim.match(/const CLICK_INTERCEPTOR_JS: &str = r#"([\s\S]*?)"#;/)?.[1];
assert.ok(interceptor, 'the desktop link script was found');
assert.doesNotThrow(() => new Function(interceptor), 'the desktop link script parses');
assert.doesNotMatch(shim, /is_external_url/);
const policyHandlers = shim.split('decide_policy').slice(1);
assert.equal(policyHandlers.length, 1);
assert.match(policyHandlers[0].split('\n    });')[0], /window_guard::is_app_page\(/, 'navigation is decided in one place');
assert.doesNotMatch(cargo, /decide-policy/);

console.log('chat reply content contracts passed');

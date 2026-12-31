import React, { useMemo, useRef, useLayoutEffect } from 'react';
import MarkdownIt from 'markdown-it';
import hljs from 'highlight.js';
import texmath from 'markdown-it-texmath';
import katex from 'katex';
import '../styles/hljs-styles.css';
import DOMPurify from 'dompurify';
import 'katex/dist/katex.min.css';
import { copyTextToClipboard } from '../clipboard';
import { useI18n } from '../i18n';

interface MarkdownMessageProps {
  content: string;
  onOptionSelect?: (text: string) => void;
}

const COPY_LABEL = 'Copy';
const COPIED_LABEL = 'Copied';
const COPY_FAILED_LABEL = 'Copy failed';

/* ── Controls rendered by this component ──────────────────── */

// A message is untrusted text, so the click handlers act only on controls that
// carry this page load's token.
const OWN_CONTROL_ATTR = 'data-own-control';
const OWN_CONTROL_TOKEN = Array.from(
  crypto.getRandomValues(new Uint8Array(16)),
  byte => byte.toString(16).padStart(2, '0'),
).join('');
const OWN_CONTROL = `${OWN_CONTROL_ATTR}="${OWN_CONTROL_TOKEN}"`;

function isOwnControl(element: Element | null): boolean {
  return element?.getAttribute(OWN_CONTROL_ATTR) === OWN_CONTROL_TOKEN;
}

/* ── Links ────────────────────────────────────────────────── */

function targetElement(target: EventTarget | null): Element | null {
  if (target instanceof Element) return target;
  if (target instanceof Node) return target.parentElement;
  return null;
}

function closestLink(target: EventTarget | null): Element | null {
  return targetElement(target)?.closest('a[href]') ?? null;
}

// A web link is an absolute http or https address. The address is read as
// written, never resolved against the page.
function externalLinkUrl(link: Element): string | null {
  const href = link.getAttribute('href');
  if (!href) return null;
  try {
    const url = new URL(href);
    return url.protocol === 'http:' || url.protocol === 'https:' ? url.href : null;
  } catch {
    return null;
  }
}

/* ── DOMPurify ────────────────────────────────────────────── */

// Only what markdown-it, KaTeX, highlight.js, and this component emit.
const PURIFY_CONFIG: DOMPurify.Config = {
  ALLOWED_TAGS: [
    'h1', 'h2', 'h3', 'h4', 'h5', 'h6', 'p', 'br', 'hr',
    'ul', 'ol', 'li', 'blockquote', 'pre', 'code',
    'strong', 'em', 's', 'a', 'img',
    'table', 'thead', 'tbody', 'tr', 'th', 'td',
    'div', 'span', 'button', 'input',
    // KaTeX draws roots, stretchy arrows, and strike-through lines as SVG.
    'svg', 'path', 'line',
  ],
  ALLOWED_ATTR: [
    'href', 'src', 'alt', 'title', 'start',
    'class', 'style', 'type', 'placeholder', 'data-option', OWN_CONTROL_ATTR,
    'aria-label', 'aria-hidden',
    'xmlns', 'width', 'height', 'viewBox', 'preserveAspectRatio', 'd',
    'x1', 'y1', 'x2', 'y2', 'stroke-width',
  ],
  ALLOW_DATA_ATTR: false,
  ALLOW_ARIA_ATTR: false,
};

// Inline styles come only from table alignment and from KaTeX, which sets
// these properties on its own elements. Each style attribute is rebuilt from
// what the browser parsed, so nothing else survives in any spelling.
const TABLE_ALIGN_RE = /^text-align:\s*(left|center|right)\s*;?$/i;
const UNSAFE_STYLE_VALUE_RE = /url\s*\(|image-set\s*\(|var\s*\(|expression\s*\(|[;{}]/i;
const KATEX_STYLE_PROPS = new Set([
  'top', 'bottom', 'left', 'right',
  'width', 'min-width', 'height',
  'margin-top', 'margin-right', 'margin-bottom', 'margin-left',
  'padding-top', 'padding-right', 'padding-bottom', 'padding-left',
  'border-top-width', 'border-right-width', 'border-bottom-width', 'border-left-width',
  'border-top-style', 'border-right-style', 'border-bottom-style', 'border-left-style',
  'border-top-color', 'border-right-color', 'border-bottom-color', 'border-left-color',
  'color', 'background-color',
  'vertical-align', 'text-shadow',
]);
// A vertical margin may only add room, so that a formula never moves what
// follows it upwards. Negative and computed values are left out.
const VERTICAL_MARGIN_PROPS = new Set(['margin-top', 'margin-bottom']);
const PLAIN_LENGTH_RE = /^\d*\.?\d+(?:[a-z]+|%)?$/i;

function sanitizeInlineStyle(node: Element, tagName: string): void {
  if (!node.hasAttribute('style')) return;

  if (tagName === 'th' || tagName === 'td') {
    const match = TABLE_ALIGN_RE.exec(node.getAttribute('style') || '');
    if (match) {
      node.setAttribute('style', `text-align:${match[1].toLowerCase()}`);
    } else {
      node.removeAttribute('style');
    }
    return;
  }

  if (!node.closest('.katex, .katex-error') || !('style' in node)) {
    node.removeAttribute('style');
    return;
  }

  const css = (node as HTMLElement | SVGElement).style;
  const kept: string[] = [];
  // Firefox lists `vertical-align` by its longhands, so it is asked for by name.
  for (const prop of new Set([...css, 'vertical-align'])) {
    const value = css.getPropertyValue(prop).trim();
    // KaTeX shifts a few operators with an inline `position: relative`.
    const allowed = prop === 'position' ? value === 'relative' : KATEX_STYLE_PROPS.has(prop);
    if (!allowed || !value || UNSAFE_STYLE_VALUE_RE.test(value)) continue;
    if (VERTICAL_MARGIN_PROPS.has(prop) && !PLAIN_LENGTH_RE.test(value)) continue;
    kept.push(`${prop}:${value}`);
  }
  if (kept.length > 0) {
    node.setAttribute('style', kept.join(';'));
  } else {
    node.removeAttribute('style');
  }
}

// An instance of its own, so that the hook applies to no other renderer.
const purify = DOMPurify(window);

// An element is removed here, after DOMPurify's own checks of it. DOMPurify
// refuses to go on when an element it has yet to check is already detached.
purify.addHook('afterSanitizeAttributes', (node) => {
  const tagName = node.tagName.toLowerCase();
  const isControl = tagName === 'button' || tagName === 'input';
  const isForeignLink = tagName === 'a' && node.namespaceURI !== 'http://www.w3.org/1999/xhtml';
  if ((isControl && !isOwnControl(node)) || isForeignLink) {
    node.remove();
    return;
  }
  sanitizeInlineStyle(node, tagName);
  if (tagName !== 'a') return;
  const url = externalLinkUrl(node);
  if (url) {
    node.setAttribute('href', url);
  } else {
    node.removeAttribute('href');
  }
});

export function sanitizeReplyHtml(html: string): string {
  return purify.sanitize(html, PURIFY_CONFIG);
}

function openLinkOutside(link: Element): void {
  const url = externalLinkUrl(link);
  if (!url) return;
  const hostApi = (window as unknown as { api?: { isWebApp?: boolean; openExternal?: (url: string) => void } }).api;
  if (hostApi?.openExternal && hostApi.isWebApp !== true) {
    hostApi.openExternal(url);
    return;
  }
  window.open(url, '_blank', 'noopener,noreferrer');
}

const MarkdownMessage: React.FC<MarkdownMessageProps> = ({ content, onOptionSelect }) => {
  const { t } = useI18n();
  const containerRef = useRef<HTMLDivElement>(null);

  const md = useMemo(() => {
    const instance = new MarkdownIt({
      html: false,
      linkify: true,
      typographer: true,
      breaks: true,
      highlight(str: string, lang: string): string {
        // Options blocks get rendered as interactive buttons
        if (lang === 'options') {
          try {
            const parsed: unknown = JSON.parse(str);
            if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) throw new Error('not an options object');
            const spec = parsed as Record<string, unknown>;
            const question = typeof spec.question === 'string' ? spec.question : '';
            const listed = spec.choices || spec.options;
            const choices: string[] = (Array.isArray(listed) ? listed : [])
              .filter(choice => typeof choice === 'string' || typeof choice === 'number')
              .map(String);
            let optHtml = '<div class="options-block">';
            if (question) optHtml += `<div class="options-block__question">${instance.utils.escapeHtml(question)}</div>`;
            optHtml += '<div class="options-block__choices">';
            for (const choice of choices) {
              optHtml += `<button type="button" class="options-block__btn" ${OWN_CONTROL} data-option="${instance.utils.escapeHtml(choice)}">${instance.utils.escapeHtml(choice)}</button>`;
            }
            optHtml += '</div>';
            if (spec.allowCustom !== false) {
              const customPlaceholder: string = instance.utils.escapeHtml(t('Or type your own…'));
              const sendLabel: string = instance.utils.escapeHtml(t('Send'));
              optHtml += `<div class="options-block__custom"><input class="options-block__input" ${OWN_CONTROL} placeholder="${customPlaceholder}" /><button type="button" class="options-block__submit" ${OWN_CONTROL}>${sendLabel}</button></div>`;
            }
            optHtml += '</div>';
            return optHtml;
          } catch {
            // Invalid JSON — fall through to normal code block
          }
        }

        const langLabel: string = instance.utils.escapeHtml(lang || 'text');
        let highlighted: string;
        if (lang && hljs.getLanguage(lang)) {
          try { highlighted = hljs.highlight(str, { language: lang }).value; } catch { highlighted = instance.utils.escapeHtml(str); }
        } else {
          highlighted = instance.utils.escapeHtml(str);
        }
        const copyLabel: string = instance.utils.escapeHtml(t(COPY_LABEL));
        const copyCodeLabel: string = instance.utils.escapeHtml(t('Copy code'));
        return `<div class="code-block"><div class="code-block__header"><span class="code-block__lang">${langLabel}</span><button type="button" class="code-block__copy" ${OWN_CONTROL} title="${copyLabel}" aria-label="${copyCodeLabel}">${copyLabel}</button></div><pre><code>${highlighted}</code></pre></div>`;
      },
    });

    instance.use(texmath, {
      engine: katex,
      delimiters: 'dollars',
      katexOptions: { throwOnError: false, displayMode: false, trust: false, maxSize: 10 },
    });

    // The number of a list item hangs in the indent of its list, so a list
    // whose numbers have more than two digits is marked to get a wider one.
    // Five digits and more share one mark.
    instance.renderer.rules.ordered_list_open = (tokens, idx, options, _env, self) => {
      const list = tokens[idx];
      let items = 0;
      for (let i = idx + 1; i < tokens.length && tokens[i].level > list.level; i++) {
        if (tokens[i].type === 'list_item_open' && tokens[i].level === list.level + 1) items += 1;
      }
      const digits = String(Number(list.attrGet('start') ?? 1) + items - 1).length;
      if (digits > 2) list.attrJoin('class', `list--digits-${Math.min(digits, 5)}`);
      return self.renderToken(tokens, idx, options);
    };

    // Override fence to use our custom highlight wrapper
    instance.renderer.rules.fence = (tokens, idx) => {
      const token = tokens[idx];
      return instance.options.highlight!(token.content, token.info.trim(), '') || '';
    };

    return instance;
  }, [t]);

  const html = useMemo(
    () => sanitizeReplyHtml(md.render(content || '')),
    [md, content],
  );

  // Handle links, copy buttons and option buttons. The listeners are in place
  // before the first paint, so no click reaches a link without them.
  useLayoutEffect(() => {
    const container = containerRef.current;
    if (!container) return;

    const handleClick = (e: MouseEvent) => {
      const target = targetElement(e.target);
      if (!target) return;

      // A link never navigates the app itself.
      const link = closestLink(target);
      if (link) {
        e.preventDefault();
        openLinkOutside(link);
        return;
      }

      // Copy button
      const copyBtn = target.closest('.code-block__copy') as HTMLButtonElement | null;
      if (copyBtn) {
        e.preventDefault();
        e.stopPropagation();
        if (!isOwnControl(copyBtn)) return;
        const codeBlock = copyBtn.closest('.code-block');
        const code = codeBlock?.querySelector(':scope > pre > code');
        if (!code) return;

        const codeText = code.textContent || '';
        void copyTextToClipboard(codeText).then(() => {
          copyBtn.textContent = t(COPIED_LABEL);
          copyBtn.title = t(COPIED_LABEL);
          copyBtn.classList.add('copied');
          copyBtn.classList.remove('copy-failed');
        }).catch(() => {
          copyBtn.textContent = t(COPY_FAILED_LABEL);
          copyBtn.title = t('Could not copy code to the clipboard');
          copyBtn.classList.add('copy-failed');
          copyBtn.classList.remove('copied');
        }).finally(() => {
          window.setTimeout(() => {
            copyBtn.textContent = t(COPY_LABEL);
            copyBtn.title = t(COPY_LABEL);
            copyBtn.classList.remove('copied', 'copy-failed');
          }, 2000);
        });
        return;
      }

      // Option button
      const optBtn = target.closest('.options-block__btn') as HTMLButtonElement | null;
      if (optBtn && onOptionSelect) {
        if (!isOwnControl(optBtn)) return;
        onOptionSelect(optBtn.getAttribute('data-option') || optBtn.textContent || '');
        return;
      }

      // Custom option submit
      const submitBtn = target.closest('.options-block__submit') as HTMLButtonElement | null;
      if (submitBtn && onOptionSelect) {
        const input = submitBtn.parentElement?.querySelector('.options-block__input') as HTMLInputElement | null;
        if (isOwnControl(submitBtn) && isOwnControl(input) && input?.value.trim()) {
          onOptionSelect(input.value.trim());
          input.value = '';
        }
        return;
      }
    };

    // Middle and other non-primary clicks arrive as auxclick, not click.
    const handleAuxClick = (e: MouseEvent) => {
      if (e.button !== 1) return;
      const link = closestLink(e.target);
      if (!link) return;
      e.preventDefault();
      openLinkOutside(link);
    };

    // Handle Enter key in custom option input
    const handleKeyDown = (e: KeyboardEvent) => {
      const target = targetElement(e.target);
      if (!target) return;
      if (target.classList.contains('options-block__input') && isOwnControl(target) && e.key === 'Enter' && onOptionSelect) {
        const input = target as HTMLInputElement;
        if (input.value.trim()) {
          onOptionSelect(input.value.trim());
          input.value = '';
        }
      }
    };

    container.addEventListener('click', handleClick);
    container.addEventListener('auxclick', handleAuxClick);
    container.addEventListener('keydown', handleKeyDown);
    return () => {
      container.removeEventListener('click', handleClick);
      container.removeEventListener('auxclick', handleAuxClick);
      container.removeEventListener('keydown', handleKeyDown);
    };
  }, [onOptionSelect, t]);


  return (
    <div ref={containerRef} className="message__content">
      <div className="message__markup" dangerouslySetInnerHTML={{ __html: html }} />
    </div>
  );
};

export default React.memo(MarkdownMessage, (previous, next) => (
  previous.content === next.content
  && previous.onOptionSelect === next.onOptionSelect
));

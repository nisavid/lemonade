import { expect, type BrowserContext, type Locator, type Page } from '@playwright/test';
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import ts from 'typescript';

export const model = 'Qwen3.8-27B-GGUF';
export const pixel = 'data:image/gif;base64,R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7';
export const fence = '```';

export const optionsFence = (spec: Record<string, unknown>) => `${fence}options\n${JSON.stringify(spec)}\n${fence}`;
export const codeFence = (code: string, lang = 'bash') => `${fence}${lang}\n${code}\n${fence}`;

const event = (delta: Record<string, unknown>, finishReason: string | null = null) =>
  `data: ${JSON.stringify({ id: 'mock-reply', choices: [{ index: 0, delta, finish_reason: finishReason }] })}\n\n`;

export async function mockServer(page: Page) {
  await page.addInitScript(() => localStorage.setItem('lemonade:mcp_enabled', 'false'));
  await page.route(/\/api\/v1\/health(?:\?.*)?$/, route => route.fulfill({
    json: {
      status: 'ok', version: 'test', model_loaded: model,
      all_models_loaded: [{ model_name: model, type: 'llm', recipe: 'llamacpp', device: 'vulkan' }],
    },
  }));
  await page.route(/\/api\/v1\/models(?:\?.*)?$/, route => route.fulfill({
    json: { data: [{ id: model, name: model, type: 'llm', recipe: 'llamacpp', labels: ['chat'] }] },
  }));
}

// Replies with the given texts in order and records what the chat sent. A
// reply given as a list arrives in that many chunks.
export async function mockReplies(page: Page, replies: Array<string | string[]>): Promise<string[]> {
  const sent: string[] = [];
  await page.route(/\/api\/v1\/chat\/completions$/, async route => {
    const messages = route.request().postDataJSON().messages as Array<{ role: string; content: unknown }>;
    sent.push(String(messages[messages.length - 1].content));
    const reply = replies[Math.min(sent.length, replies.length) - 1];
    const chunks = Array.isArray(reply) ? reply : [reply];
    await route.fulfill({
      status: 200, contentType: 'text/event-stream',
      body: chunks.map(content => event({ content })).join('') + event({}, 'stop') + 'data: [DONE]\n\n',
    });
  });
  return sent;
}

export async function waitForModel(page: Page) {
  await expect(page.locator('.composer__input')).toHaveAttribute('placeholder', /Message Qwen3\.8-27B-GGUF/);
}

export async function ask(page: Page, text: string) {
  await waitForModel(page);
  await page.locator('.composer__input').fill(text);
  await page.locator('.composer__send').click();
}

export const replyContent = (page: Page) => page.locator('.message--assistant .message__content').last();

type SavedMessage = { role: string; content: string; thinking?: string; stats?: Record<string, unknown> };

// addInitScript runs on every navigation; the sessionStorage guard seeds once
// so a reload sees what the app itself kept.
export async function openSavedChat(page: Page, messages: SavedMessage[], theme: 'dark' | 'light' = 'dark') {
  await mockServer(page);
  await page.addInitScript(([messages, theme]) => {
    if (sessionStorage.getItem('saved-chat-seeded')) return;
    sessionStorage.setItem('saved-chat-seeded', '1');
    localStorage.setItem('lemonade_theme', theme as string);
    localStorage.setItem('lemonade:conversations', JSON.stringify({
      version: 3,
      conversations: [{
        id: 'saved-chat', title: 'Saved chat', model: null, updatedAt: Date.now(), schemaVersion: 3, messages,
      }],
    }));
    localStorage.setItem('lemonade:active_conversation', 'saved-chat');
  }, [messages, theme] as const);
  await page.goto('/');
  await expect(replyContent(page)).toBeVisible();
  // Rows fade in with a transform, which would be a layer of its own.
  await expect.poll(() => page.evaluate(() => document.getAnimations().filter(animation => animation.playState === 'running' && (animation as CSSAnimation).animationName === 'msgIn').length)).toBe(0);
}

export async function openSavedReply(page: Page, reply: string, theme: 'dark' | 'light' = 'dark') {
  await openSavedChat(page, [{ role: 'user', content: 'Question' }, { role: 'assistant', content: reply }], theme);
}

export async function serveOutsidePages(context: BrowserContext) {
  await context.route(/^(?:https?|ftp):\/\/(?:[^/]*\.)?example\.(?:com|org)\//, route => route.fulfill({
    contentType: 'text/html', body: '<title>Outside page</title>',
  }));
}

// Runs the action, then checks that it opened one tab at the address, that
// the tab has no opener, and that the app is still the page it was.
export async function expectOutsideTab(page: Page, action: () => Promise<unknown>, url: string) {
  const context = page.context();
  const appUrl = page.url();
  const before = context.pages().length;
  const [opened] = await Promise.all([context.waitForEvent('page'), action()]);
  await opened.waitForLoadState();
  expect(context.pages()).toHaveLength(before + 1);
  expect(page.url()).toBe(appUrl);
  expect(opened.url()).toBe(url);
  expect(await opened.evaluate(() => window.opener)).toBeNull();
  await opened.close();
}

// Nothing may open and the app may not move; a later real link proves that
// earlier actions opened no tab of their own.
export async function expectNothingOpens(page: Page, actions: Array<() => Promise<unknown>>, proof: Locator, proofUrl: string) {
  const appUrl = page.url();
  for (const action of actions) {
    await action();
    expect(page.url()).toBe(appUrl);
  }
  await expectOutsideTab(page, () => proof.click(), proofUrl);
  await page.waitForTimeout(250);
  expect(page.context().pages()).toHaveLength(1);
  expect(page.url()).toBe(appUrl);
}

// Shows a saved trace in the inspect view and opens one of its tabs.
export async function openInspectedTrace(page: Page, trace: Record<string, unknown>, tab: 'Messages' | 'Improve') {
  await mockServer(page);
  await page.goto('/#/monitor/telemetry');
  const rows = page.locator('.inspect-rail__list .workspace-list-row');
  // The store loads saved traces after startup, which replaces earlier state.
  await expect(async () => {
    await page.evaluate(trace => {
      const full = {
        id: 'trace-1', traceId: 'trace-1', spanId: 'span-1', kind: 'LLM', operation: 'chat.completions',
        status: 'ok', model: 'mock-model', timestamp: new Date().toLocaleTimeString(), startTimeMs: Date.now(), dur: 10,
        ...trace,
      };
      (window as unknown as { inspectStore: { setState: (state: unknown) => void } }).inspectStore
        .setState({ traces: [full], selectedTraceId: full.id });
    }, trace);
    await expect(rows).toHaveCount(1, { timeout: 1000 });
    await page.getByRole('tab', { name: tab }).click({ timeout: 1000 });
  }).toPass();
}

// Loads the reply filter from the component's source into an empty page of
// the app's origin, where `sanitizeReplyHtml` and the shared DOMPurify are
// then globals.
export async function loadReplyFilter(page: Page) {
  const source = readFileSync(join(__dirname, '../../src/components/MarkdownMessage.tsx'), 'utf8');
  const { outputText } = ts.transpileModule(source, {
    compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2020, jsx: ts.JsxEmit.React, esModuleInterop: true },
  });
  await page.route('**/reply-filter', route => route.fulfill({ contentType: 'text/html', body: '<!doctype html><title>Reply filter</title>' }));
  await page.goto('/reply-filter');
  await page.addScriptTag({ path: require.resolve('dompurify/dist/purify.min.js') });
  await page.evaluate(code => {
    const modules: Record<string, unknown> = {
      dompurify: (window as unknown as { DOMPurify: unknown }).DOMPurify,
      react: { memo: (component: unknown) => component },
    };
    const module = { exports: {} as Record<string, unknown> };
    new Function('require', 'module', 'exports', code)((name: string) => modules[name] ?? {}, module, module.exports);
    Object.assign(window, { sanitizeReplyHtml: module.exports.sanitizeReplyHtml });
  }, outputText);
}

export type Coverage = { name: string; samples: number; reached: number; covered: number };

// For every element of the last reply that matches, samples points inside
// it and counts those where a formula has a box (`reached`) and those that
// do not resolve to the element (`covered`).
export function coverage(page: Page, selector: string): Promise<Coverage[]> {
  return page.evaluate(selector => {
    const reply = [...document.querySelectorAll('.message--assistant .message__content')].pop()!;
    return [...reply.querySelectorAll(selector)].map(element => {
      element.scrollIntoView({ block: 'center' });
      const formulaBoxes = [...reply.querySelectorAll('.katex *')].map(part => part.getBoundingClientRect());
      const box = element.getBoundingClientRect();
      // Rounded corners, the element's own and those of its block, belong to
      // whatever is behind them.
      const radius = (part: Element) => parseFloat(getComputedStyle(part).borderTopLeftRadius) || 0;
      const inset = Math.min(box.height / 2, radius(element)) + 2;
      const block = element.closest('.options-block, .code-block, pre') ?? element;
      const blockBox = block.getBoundingClientRect();
      const corner = radius(block) + 2;
      const inBlockCorner = (x: number, y: number) => (x < blockBox.left + corner || x > blockBox.right - corner)
        && (y < blockBox.top + corner || y > blockBox.bottom - corner);
      let samples = 0;
      let reached = 0;
      let covered = 0;
      for (let x = box.left + inset; x <= box.right - inset; x += 4) {
        for (let y = box.top + 2; y <= box.bottom - 2; y += 3) {
          if (inBlockCorner(x, y)) continue;
          samples += 1;
          if (formulaBoxes.some(formula => x >= formula.left && x <= formula.right && y >= formula.top && y <= formula.bottom)) reached += 1;
          const hit = document.elementFromPoint(x, y);
          if (!hit || !element.contains(hit)) covered += 1;
        }
      }
      return { name: `${element.tagName.toLowerCase()}.${String(element.getAttribute('class') || '').split(' ')[0]}`, samples, reached, covered };
    });
  }, selector);
}

// The formulas must reach every element, or the check would prove nothing.
export async function expectOnTopOfFormulas(page: Page, selector: string, count: number) {
  const result = await coverage(page, selector);
  expect(result).toHaveLength(count);
  for (const item of result) {
    expect(item.samples, `${item.name} was sampled`).toBeGreaterThan(0);
    expect(item.reached, `a formula reaches ${item.name}`).toBeGreaterThan(0);
    expect(item.covered, `nothing covers ${item.name}`).toBe(0);
  }
}

// A screenshot of the element without its rounded corners, where what lies
// behind it shows, taken with the given parts of the page hidden.
async function drawn(page: Page, target: Locator, hidden: string[]) {
  await target.scrollIntoViewIfNeeded();
  await page.mouse.move(0, 0);
  const clip = await target.evaluate(element => {
    const area = element.getBoundingClientRect();
    const inset = Math.ceil(parseFloat(getComputedStyle(element).borderTopLeftRadius) || 0) + 1;
    return { x: area.left + inset, y: area.top + inset, width: area.width - 2 * inset, height: area.height - 2 * inset };
  });
  expect(clip.width).toBeGreaterThan(20);
  expect(clip.height).toBeGreaterThan(10);
  return pictureWith(page, clip, hidden.map(selector => `${selector} { visibility: hidden !important; }`).join('\n'));
}

// What the block shows is the same with the given parts of the reply hidden,
// so none of them is drawn over it. With the block itself hidden they do show
// in its place, so the comparison is a real one. A control that comes back
// into view settles over a few frames, so the pictures are taken again until
// they agree.
export async function expectDrawnOnTop(page: Page, block: Locator, blockSelector: string, under = '.message__markup .katex') {
  const still = await page.addStyleTag({ content: '*, *::before, *::after { transition: none !important; }' });
  await expect(async () => {
    const place = await drawn(page, block, [blockSelector]);
    const emptyPlace = await drawn(page, block, [blockSelector, under]);
    expect(place.equals(emptyPlace), 'the other parts of the reply reach the block').toBe(false);
    const shown = await drawn(page, block, []);
    const alone = await drawn(page, block, [under]);
    expect(shown.equals(alone), 'nothing else is drawn over the block').toBe(true);
  }).toPass({ timeout: 20000 });
  await still.evaluate(element => (element as Element).remove());
}

// A picture of an area of the page, taken with extra styles in force.
export async function pictureWith(page: Page, clip: { x: number; y: number; width: number; height: number }, css: string) {
  const style = await page.addStyleTag({ content: css || ':root {}' });
  const image = await page.screenshot({ clip, animations: 'disabled', caret: 'hide' });
  await style.evaluate(element => (element as Element).remove());
  return image;
}

export async function expectOpaque(target: Locator) {
  const color = await target.evaluate(element => getComputedStyle(element).backgroundColor);
  expect(color).toMatch(/^rgb\(|^rgba\([^)]*,\s*1\)$/);
}

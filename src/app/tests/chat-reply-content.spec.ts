import { expect, test, type Locator, type Page } from '@playwright/test';
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import {
  ask, codeFence, expectNothingOpens, expectOutsideTab, loadReplyFilter, mockReplies, mockServer, openInspectedTrace,
  openSavedChat, openSavedReply, optionsFence, pictureWith, pixel, replyContent, serveOutsidePages, waitForModel,
} from './fixtures/chat-reply';

const rawHtml = [
  '<div style="position:fixed;inset:0">box</div>',
  '<button class="options-block__btn" data-option="x">Reply button</button>',
  '<input type="text" id="effective-sampling-temperature">',
  '<div id="api" data-tauri-drag-region>drag</div>',
  '<div class="code-block"><code style="display:none">other</code><div class="code-block__copy">copy</div></div>',
  '<svg><a href="https://example.com/drawing"><rect/></a></svg>',
  '<a href="https://example.com/target" target="_blank" rel="opener">target link</a>',
  '<details><summary>s</summary>b</details>',
  'line<br>break and H<sub>2</sub>O',
  '<form action="https://example.com/form"><use href="#x"></use><foreignObject></foreignObject></form>',
].join('\n\n');

// Quote marks are left out of the expected text because the typographer
// curls them.
const rawHtmlText = [
  '<div style=', '>box</div>', '<button class=', '>Reply button</button>', '<input type=', '<div id=',
  'data-tauri-drag-region>drag</div>', '>other</code><div class=', '<svg><a href=', '<rect/></a></svg>',
  '>target link</a>', '<details><summary>s</summary>b</details>', 'line<br>break and H<sub>2</sub>O',
  '<form action=', '></use><foreignObject></foreignObject></form>',
];

async function expectRawHtmlAsText(content: ReturnType<typeof replyContent>, markdownLinks: string[] = []) {
  await expect(content.locator(
    'button, input, [id], [data-tauri-drag-region], svg, details, summary, form, sub, br, [style], [target], [rel], .code-block, .code-block__copy',
  )).toHaveCount(0);
  for (const text of rawHtmlText) await expect(content).toContainText(text);
  // A web address inside the text still becomes a link of its own.
  const links = await content.locator('a').evaluateAll(all => all.map(link => ({
    href: link.getAttribute('href'), text: link.textContent, children: link.childElementCount, attributes: link.getAttributeNames(),
  })));
  for (const link of links.filter(link => !markdownLinks.includes(link.text || ''))) {
    expect(link.href).toMatch(/^https:\/\/example\.com\//);
    expect(link.text).toMatch(/^https:\/\/example\.com\//);
    expect(link.children).toBe(0);
    expect(link.attributes).toEqual(['href']);
  }
}

test('markup in a reply is shown as text', async ({ page }) => {
  await openSavedReply(page, rawHtml);
  await expectRawHtmlAsText(replyContent(page));
});

test('markup before an options block is shown as text and sends nothing', async ({ page }) => {
  await mockServer(page);
  const reply = [
    "<div><button class=\"options-block__btn\" data-option=\"Other text\" title='",
    optionsFence({ question: 'More?', choices: ["don't y=", 'Show more'] }),
  ].join('\n\n');
  const sent = await mockReplies(page, [reply, 'Done.']);
  await page.goto('/');
  await ask(page, 'Give me options');

  const content = replyContent(page);
  const buttons = content.locator('.options-block__btn');
  await expect(buttons).toHaveText(["don't y=", 'Show more']);
  await expect(content.locator('[data-option="Other text"], [title]')).toHaveCount(0);
  await expect(content.locator('button')).toHaveCount(3);
  const markup = content.locator('p', { hasText: '<div><button class=' });
  await expect(markup).toContainText('Other text');

  await markup.click();
  await page.waitForTimeout(250);
  expect(sent).toEqual(['Give me options']);

  await buttons.nth(1).click();
  await expect.poll(() => sent).toEqual(['Give me options', 'Show more']);
});

test('the language label of a code block is text and Copy takes the code', async ({ page, context }) => {
  await context.grantPermissions(['clipboard-read', 'clipboard-write']);
  await openSavedReply(page, [
    codeFence('echo ok', 'bash</span><code/style="display:none">other&#10;</code><span>'),
    codeFence('const ok = 1;', 'js</span><a/href="https://example.com/label">link</a><b>bold</b><span>'),
  ].join('\n\n'));

  const blocks = replyContent(page).locator('.code-block');
  await expect(blocks).toHaveCount(2);
  await expect(blocks.locator('a, b, [style]')).toHaveCount(0);
  await expect(blocks.nth(0).locator('code')).toHaveCount(1);
  await expect(blocks.nth(1).locator('code')).toHaveCount(1);
  await expect(blocks.nth(0).locator('.code-block__lang')).toHaveText('bash</span><code/style="display:none">other&#10;</code><span>');
  await expect(blocks.nth(1).locator('.code-block__lang')).toHaveText('js</span><a/href="https://example.com/label">link</a><b>bold</b><span>');

  await blocks.nth(0).getByRole('button', { name: 'Copy code' }).click();
  await expect(blocks.nth(0).locator('.code-block__copy')).toHaveText('Copied');
  expect(await page.evaluate(() => navigator.clipboard.readText())).toBe('echo ok\n');
  await blocks.nth(1).getByRole('button', { name: 'Copy code' }).click();
  await expect(blocks.nth(1).locator('.code-block__copy')).toHaveText('Copied');
  expect(await page.evaluate(() => navigator.clipboard.readText())).toBe('const ok = 1;\n');
});

const webLinks = [
  '[plain link](https://example.com/plain)',
  '[**bold link**](https://example.com/bold)',
  `[![pixel](${pixel})](https://example.com/image)`,
  'Angle <https://example.com/auto> link',
  'Bare https://example.com/linkify link',
  '[upper link](HTTPS://Example.com/upper)',
].join('\n\n');

const otherLinks = [
  '[relative link](/relative/page)',
  '[fragment link](#logs)',
  '[mail link](mailto:someone@example.com)',
  '[file link](ftp://example.com/file)',
  '[scheme-relative link](//example.com/scheme-relative)',
  'Angle <user@example.com> address',
  'Bare other@example.com address',
].join('\n\n');

const otherLinkTexts = [
  'relative link', 'fragment link', 'mail link', 'file link', 'scheme-relative link', 'user@example.com', 'other@example.com',
];

test('web links in a reply open in a new tab and the chat stays open', async ({ page, context }) => {
  // As in the web app, the host opens a link with window.open.
  await page.addInitScript(() => {
    Object.assign(window, { api: { isWebApp: true, openExternal: (url: string) => window.open(url, '_blank') } });
  });
  await serveOutsidePages(context);
  await mockServer(page);
  await mockReplies(page, [webLinks]);
  await page.goto('/');
  await ask(page, 'Show me some links');

  const content = replyContent(page);
  const plain = content.getByRole('link', { name: 'plain link', exact: true });
  await expect(plain).toBeVisible();
  await expectOutsideTab(page, () => plain.click(), 'https://example.com/plain');
  await expectOutsideTab(page, () => content.locator('strong', { hasText: 'bold link' }).click(), 'https://example.com/bold');
  await expectOutsideTab(page, () => content.locator('img[alt="pixel"]').click(), 'https://example.com/image');
  await expectOutsideTab(page, () => content.getByRole('link', { name: 'https://example.com/auto' }).click(), 'https://example.com/auto');
  await expectOutsideTab(page, () => content.getByRole('link', { name: 'https://example.com/linkify' }).click(), 'https://example.com/linkify');
  await expectOutsideTab(page, () => content.getByRole('link', { name: 'upper link', exact: true }).click(), 'https://example.com/upper');

  await expectOutsideTab(page, async () => { await plain.focus(); await page.keyboard.press('Enter'); }, 'https://example.com/plain');
  await expectOutsideTab(page, () => plain.click({ button: 'middle' }), 'https://example.com/plain');
  await expectOutsideTab(page, () => plain.click({ modifiers: ['ControlOrMeta'] }), 'https://example.com/plain');
  await expectOutsideTab(page, () => plain.click({ modifiers: ['Shift'] }), 'https://example.com/plain');
  await expectOutsideTab(page, () => content.locator('strong', { hasText: 'bold link' }).click({ button: 'middle' }), 'https://example.com/bold');

  await plain.click({ button: 'right' });
  await page.keyboard.press('Escape');
  await page.waitForTimeout(250);
  expect(context.pages()).toHaveLength(1);
});

test('links that are not web addresses have no address and do nothing', async ({ page, context }) => {
  await context.grantPermissions(['clipboard-read', 'clipboard-write']);
  await serveOutsidePages(context);
  await mockServer(page);
  const sent = await mockReplies(page, [[
    otherLinks, '[plain link](https://example.com/plain)', codeFence('const ok = 1;', 'js'),
    optionsFence({ question: 'Which one?', choices: ['Real choice'] }),
  ].join('\n\n'), 'Noted.']);
  await page.goto('/');
  await ask(page, 'Show me some links');

  const content = replyContent(page);
  await expect(content.locator('.options-block__btn')).toBeVisible();
  const stripped = (text: string) => content.locator('a').filter({ hasText: new RegExp(`^${text.replace(/[.@-]/g, '\\$&')}$`) });
  for (const text of otherLinkTexts) {
    await expect(stripped(text)).toHaveCount(1);
    await expect(stripped(text)).not.toHaveAttribute('href');
  }
  await expect(content.locator('a[href]')).toHaveCount(1);

  // Without an address a link looks like the text around it.
  const look = (target: Locator) => target.evaluate(element => {
    const style = getComputedStyle(element);
    return [style.color, style.textDecorationLine, style.cursor];
  });
  const textLook = await look(content.locator('p').first());
  for (const text of otherLinkTexts) expect(await look(stripped(text)), text).toEqual(textLook);
  const linkLook = await look(content.locator('a[href]'));
  expect(linkLook[0]).not.toBe(textLook[0]);
  expect(linkLook.slice(1)).toEqual(['underline', 'pointer']);

  await page.evaluate(() => {
    const seen: boolean[] = [];
    Object.assign(window, { clicksPrevented: seen });
    for (const type of ['click', 'auxclick']) document.addEventListener(type, clicked => { seen.push(clicked.defaultPrevented); });
  });
  await expectNothingOpens(page, otherLinkTexts.flatMap(text => [
    () => stripped(text).click(),
    () => stripped(text).click({ button: 'middle' }),
    () => stripped(text).click({ modifiers: ['ControlOrMeta'] }),
    () => stripped(text).press('Enter'),
  ]), content.getByRole('link', { name: 'plain link', exact: true }), 'https://example.com/plain');
  // A click on a link without an address is left to the page.
  const prevented = await page.evaluate(() => (window as unknown as { clicksPrevented: boolean[] }).clicksPrevented);
  expect(prevented.slice(0, -1)).toEqual(otherLinkTexts.flatMap(() => [false, false, false]));
  expect(prevented[prevented.length - 1]).toBe(true);

  await content.getByRole('button', { name: 'Copy code' }).click();
  await expect(content.locator('.code-block__copy')).toHaveText('Copied');
  expect(await page.evaluate(() => navigator.clipboard.readText())).toBe('const ok = 1;\n');
  await content.getByRole('button', { name: 'Real choice' }).click();
  await expect.poll(() => sent).toEqual(['Show me some links', 'Real choice']);
});

const desktopScript = () => {
  // The desktop host injects this script into every frame of its window.
  const shim = readFileSync(join(__dirname, '../src-tauri/src/webview_shim.rs'), 'utf8');
  const script = shim.match(/const CLICK_INTERCEPTOR_JS: &str = r#"([\s\S]*?)"#;/)?.[1];
  expect(script).toBeTruthy();
  return script!;
};

const openedOutside = (page: Page) => page.evaluate(() => (window as unknown as { openedOutside: string[] }).openedOutside);

test('the desktop host opens only web links in the system browser', async ({ page, context }) => {
  await page.addInitScript(() => {
    const opened: string[] = [];
    Object.assign(window, {
      openedOutside: opened,
      api: { isWebApp: false, openExternal: (url: string) => { opened.push(url); } },
    });
  });
  await page.addInitScript(desktopScript());
  await serveOutsidePages(context);
  await openSavedReply(page, `${webLinks}\n\n${otherLinks}`);

  const appUrl = page.url();
  const content = replyContent(page);
  await expect(content.locator('a')).toHaveCount(13);
  const links = await content.locator('a').all();
  for (const link of links) {
    await link.click();
    await link.click({ button: 'middle' });
    expect(page.url()).toBe(appUrl);
  }
  await content.locator('strong', { hasText: 'bold link' }).click();
  await content.locator('a[href]').first().click({ button: 'right' });
  await page.keyboard.press('Escape');

  const web = [
    'https://example.com/plain', 'https://example.com/bold', 'https://example.com/image', 'https://example.com/auto',
    'https://example.com/linkify', 'https://example.com/upper',
  ];
  await expect.poll(() => openedOutside(page)).toEqual([...web.flatMap(url => [url, url]), 'https://example.com/bold']);
  expect(page.url()).toBe(appUrl);
  expect(context.pages()).toHaveLength(1);
});

test('audio with a data address is saved from a blob address', async ({ page }) => {
  await mockServer(page);
  await page.route(/\/api\/v1\/health(?:\?.*)?$/, route => route.fulfill({
    json: { status: 'ok', version: 'test', all_models_loaded: [{ model_name: 'Speech', type: 'tts', recipe: 'kokoro', device: 'cpu' }] },
  }));
  await page.route(/\/api\/v1\/models(?:\?.*)?$/, route => route.fulfill({
    json: { data: [{ id: 'Speech', name: 'Speech', recipe: 'kokoro', labels: ['tts'], downloaded: true, suggested: true }] },
  }));
  await page.route(/\/api\/v1\/models\/Speech\/options$/, route => route.fulfill({
    json: { model_name: 'Speech', recipe: 'kokoro', saved: {}, effective: {}, defaults: {} },
  }));
  await page.route(/\/api\/v1\/audio\/speech$/, route => route.fulfill({ contentType: 'audio/wav', body: 'sound' }));
  // The chat gets these addresses for its first two sounds, not `blob:` ones.
  await page.addInitScript(() => {
    const addresses = ['data:audio/ogg;codecs=opus;base64,c291bmQ=', 'data:audio/wav;base64,?'];
    const create = URL.createObjectURL;
    URL.createObjectURL = source => (source as Blob).type === 'audio/wav' && addresses.shift() || create.call(URL, source);
  });
  const errors: Error[] = [];
  page.on('pageerror', error => errors.push(error));
  const downloads: string[] = [];
  page.on('download', download => downloads.push(download.url()));
  await page.goto('/');
  const links = page.getByRole('link', { name: 'Download audio' });
  await expect(page.locator('.composer__input')).toHaveAttribute('placeholder', /Speech/);
  for (const count of [1, 2]) {
    await page.locator('.composer__input').fill('Say this');
    await page.locator('.composer__send').click();
    await expect(links).toHaveCount(count);
  }
  await expect(links.first()).toHaveAttribute('href', /^data:/);

  const saved = page.waitForEvent('download');
  await links.first().click();
  const download = await saved;
  expect(download.url()).toMatch(/^blob:/);
  expect(download.suggestedFilename()).toBe('Speech.wav');
  expect(readFileSync(await download.path(), 'utf8')).toBe('sound');

  // Malformed data saves nothing and raises no error in the page.
  const warned = page.waitForEvent('console', message => message.text().startsWith('Could not save the audio'));
  await links.last().click();
  await warned;
  expect(downloads).toHaveLength(1);
  expect(errors).toEqual([]);
});

test('the desktop link script reads each address as written', async ({ page, context }) => {
  await serveOutsidePages(context);
  // The page's own listener records what the script leaves to the app, and
  // keeps the page where it is.
  await page.route('**/desktop-links', route => route.fulfill({
    contentType: 'text/html',
    body: `<!doctype html><title>Desktop page</title>
      <script>
        window.openedOutside = [];
        window.leftToTheApp = [];
        window.api = { openExternal: url => window.openedOutside.push(url) };
        for (const type of ['click', 'auxclick']) {
          document.addEventListener(type, event => {
            window.leftToTheApp.push([type, event.button, event.target.id, event.defaultPrevented].join(' '));
            event.preventDefault();
          });
        }
      </script>
      <style>a, svg { display: block; } rect { width: 90px; height: 20px; }</style>
      <a id="plain" href="https://example.com/plain">plain</a>
      <a href="https://example.com/bold"><b id="bold">bold</b></a>
      <svg width="300" height="24">
        <a href="https://example.com/drawing"><rect id="drawing" fill="#888"></rect></a>
        <a xlink:href="https://example.com/older-drawing"><rect id="older-drawing" x="100" fill="#444"></rect></a>
      </svg>
      <a href="https://example.com/outer"><svg width="100" height="24"><a><rect id="inner" fill="#888"></rect></a></svg></a>
      <svg width="100" height="24"><a><rect id="alone" fill="#888"></rect></a></svg>
      <a id="relative" href="/relative">relative</a>
      <a id="hash" href="#hash">hash</a>
      <a id="scheme-relative" href="//example.com/scheme-relative">scheme-relative</a>
      <a id="mail" href="mailto:someone@example.com">mail</a>
      <svg width="100" height="24"><a href="" xlink:href="https://example.com/ignored"><rect id="empty" fill="#888"></rect></a></svg>`,
  }));
  await page.addInitScript(desktopScript());
  await page.goto('/desktop-links');

  const appUrl = page.url();
  const notWeb = ['alone', 'relative', 'hash', 'scheme-relative', 'mail', 'empty'];
  for (const id of notWeb) {
    await page.locator(`#${id}`).click();
    await page.locator(`#${id}`).click({ button: 'middle' });
  }
  expect(await openedOutside(page)).toEqual([]);

  for (const id of ['plain', 'bold', 'drawing', 'older-drawing', 'inner']) await page.locator(`#${id}`).click();
  await page.locator('#plain').click({ button: 'middle' });
  await page.locator('#inner').click({ button: 'middle' });
  await page.locator('#plain').click({ button: 'right' });
  await page.keyboard.press('Escape');

  await expect.poll(() => openedOutside(page)).toEqual([
    'https://example.com/plain',
    'https://example.com/bold',
    'https://example.com/drawing',
    'https://example.com/older-drawing',
    'https://example.com/outer',
    'https://example.com/plain',
    'https://example.com/outer',
  ]);
  expect(await page.evaluate(() => (window as unknown as { leftToTheApp: string[] }).leftToTheApp)).toEqual([
    ...notWeb.flatMap(id => [`click 0 ${id} false`, `auxclick 1 ${id} false`]),
    'auxclick 2 plain false',
  ]);

  // A frame hands its links to the top frame in a message, which reads the
  // address by the same rule.
  await page.evaluate(() => { (window as unknown as { openedOutside: string[] }).openedOutside.length = 0; });
  for (const href of ['ftp://example.com/file', '/relative', 'https://example.com/from-a-frame']) {
    await page.evaluate(href => window.postMessage({ __lemonadeOpenExternal: true, href }, '*'), href);
  }
  await expect.poll(() => openedOutside(page)).toEqual(['https://example.com/from-a-frame']);
  expect(page.url()).toBe(appUrl);
  expect(context.pages()).toHaveLength(1);
});

const inspectedReply = `${rawHtml}\n\n[**bold link**](https://example.com/bold)\n\n[relative link](/relative/page)\n\n[mail link](mailto:someone@example.com)`;

async function expectInspectedReply(page: Page, content: ReturnType<typeof replyContent>) {
  const appUrl = page.url();
  await expectRawHtmlAsText(content, ['bold link', 'relative link', 'mail link']);
  for (const text of ['relative link', 'mail link']) {
    await expect(content.locator('a', { hasText: text })).not.toHaveAttribute('href');
    await content.locator('a', { hasText: text }).click();
  }
  await expectOutsideTab(page, () => content.locator('strong', { hasText: 'bold link' }).click(), 'https://example.com/bold');
  expect(page.url()).toBe(appUrl);
  expect(page.context().pages()).toHaveLength(1);
}

test('an inspected message follows the same rules', async ({ page, context }) => {
  await serveOutsidePages(context);
  await openInspectedTrace(page, {
    messages: [{ role: 'user', content: 'Question' }, { role: 'assistant', content: inspectedReply }],
    output: inspectedReply,
  }, 'Messages');
  const card = page.locator('.message-card').last();
  await card.locator('.message-card__toggle-segmented').getByRole('button', { name: 'Rendered' }).click();
  await expectInspectedReply(page, card.locator('.message__content'));
});

test('an inspected raw response follows the same rules', async ({ page, context }) => {
  await serveOutsidePages(context);
  await openInspectedTrace(page, {
    messages: [{ role: 'user', content: 'Question' }, { role: 'assistant', content: 'Answer' }],
    output: 'Answer',
    improveRawOutput: inspectedReply,
    improveData: {
      critique: [],
      parameter_diff: { temperature: { suggested: 0.2, rationale: 'Lower is steadier.' }, system_vs_user_split: false },
      optimized_prompt: { system_instructions: null, user_prompt: 'Question' },
      key_improvements: [],
    },
  }, 'Improve');
  await page.getByRole('button', { name: 'Raw Response' }).click();
  await expectInspectedReply(page, page.locator('.raw-response-markdown .message__content'));
});

const optionsBlock = optionsFence({ question: 'Which one?', choices: ['Real choice', 'Other choice'] });

async function expectOptionsWork(page: Page, sent: string[], before: string[]) {
  const replies = await page.locator('.message--assistant').count();
  await replyContent(page).getByRole('button', { name: 'Real choice' }).click();
  await expect.poll(() => sent).toEqual([...before, 'Real choice']);
  await expect(page.locator('.message--assistant').last()).toContainText('Noted.');

  await replyContent(page).getByPlaceholder('Or type your own…').fill('Sent with the button');
  await replyContent(page).getByRole('button', { name: 'Send', exact: true }).click();
  await expect.poll(() => sent).toEqual([...before, 'Real choice', 'Sent with the button']);
  await expect(page.locator('.message--assistant')).toHaveCount(replies + 2);

  await replyContent(page).getByPlaceholder('Or type your own…').fill('Sent with Enter');
  await replyContent(page).getByPlaceholder('Or type your own…').press('Enter');
  await expect.poll(() => sent).toEqual([...before, 'Real choice', 'Sent with the button', 'Sent with Enter']);
}

test('an options block sends the choice or the typed answer', async ({ page }) => {
  await mockServer(page);
  const sent = await mockReplies(page, [optionsBlock, `Noted.\n\n${optionsBlock}`]);
  await page.goto('/');
  await ask(page, 'Give me options');
  await expect(replyContent(page).getByRole('button', { name: 'Real choice' })).toBeVisible();
  await expectOptionsWork(page, sent, ['Give me options']);
});

test('a saved options block works the same after a reload', async ({ page }) => {
  const sent = await mockReplies(page, [`Noted.\n\n${optionsBlock}`]);
  await openSavedReply(page, optionsBlock);
  await page.reload();
  await expect(replyContent(page).getByRole('button', { name: 'Real choice' })).toBeVisible();
  await waitForModel(page);
  await expectOptionsWork(page, sent, []);
});

test('markup around an options block is text and the block stays as it is', async ({ page }) => {
  const sent = await mockReplies(page, ['Noted.']);
  await openSavedReply(page, `<div style="opacity:0;position:absolute;inset:0">\n\n${optionsBlock}\n\n</div>`);
  const content = replyContent(page);
  await expect(content).toContainText('<div style=');
  await expect(content).toContainText('</div>');
  await expect(content.locator('[style]')).toHaveCount(0);

  const block = content.locator('.options-block');
  await expect(block).toBeVisible();
  expect(await block.evaluate(element => element.parentElement!.className)).toBe('message__markup');
  expect(await block.evaluate(element => [getComputedStyle(element).opacity, getComputedStyle(element).position])).toEqual(['1', 'relative']);
  await waitForModel(page);
  await block.getByRole('button', { name: 'Other choice' }).click();
  await expect.poll(() => sent).toEqual(['Other choice']);
});

test('an options block with unusable choices shows no broken button', async ({ page }) => {
  const sent = await mockReplies(page, ['Noted.']);
  await openSavedReply(page, [
    optionsFence({ question: 'Not a list', choices: 'not-an-array' }),
    optionsFence({ question: 'Mixed', choices: [1, null, { a: 1 }, 'Text choice'], allowCustom: false }),
    optionsFence(['not', 'an', 'object'] as unknown as Record<string, unknown>),
  ].join('\n\n'));
  const content = replyContent(page);
  const blocks = content.locator('.options-block');
  await expect(blocks).toHaveCount(2);
  await expect(blocks.nth(0).locator('.options-block__btn')).toHaveCount(0);
  await expect(blocks.nth(0).locator('.options-block__input')).toBeVisible();
  // A number is a usable choice and is shown as its text.
  await expect(blocks.nth(1).locator('.options-block__btn')).toHaveText(['1', 'Text choice']);
  await expect(blocks.nth(1).locator('.options-block__input')).toHaveCount(0);
  // What is not an options object stays a plain code block.
  await expect(content.locator('.code-block code')).toHaveText('["not","an","object"]\n');

  await waitForModel(page);
  await blocks.nth(1).getByRole('button', { name: '1', exact: true }).click();
  await expect.poll(() => sent).toEqual(['1']);
});

test('a link works as soon as a streamed reply has settled', async ({ page, context }) => {
  await serveOutsidePages(context);
  await mockServer(page);
  const sent = await mockReplies(page, [
    ['Here is a ', '[streamed ', 'link](https://exam', 'ple.com/streamed) and a choice.\n\n', optionsBlock.slice(0, 20), optionsBlock.slice(20)],
    'Noted.',
  ]);
  await page.goto('/');
  await ask(page, 'Stream a link');

  const link = replyContent(page).getByRole('link', { name: 'streamed link', exact: true });
  await expectOutsideTab(page, () => link.click(), 'https://example.com/streamed');
  await expect(page.locator('.message--assistant .message__actions')).toBeVisible();
  await expectOutsideTab(page, () => link.click({ button: 'middle' }), 'https://example.com/streamed');
  await replyContent(page).getByRole('button', { name: 'Real choice' }).click();
  await expect.poll(() => sent).toEqual(['Stream a link', 'Real choice']);
});

// The number of a list item hangs in the indent of its list, to the left of
// the item. The checks below go by pictures of that place: as shown, with
// the edge where a message is cut off moved far to the left, and with the
// numbers left out.
const hundredItems = Array.from({ length: 100 }, (_, index) => `${index + 1}. item`).join('\n');
const longNumberLists = [
  '99. ninety-nine\n100. hundred',
  '2024. A good year',
  '- outer\n\n  100. inner\n  101. inner',
  '1. outer\n\n   2024. inner',
  '> 2024. quoted\n> 2025. quoted',
  '> - outer\n>\n>   2024. inner',
  '12345. five digits',
  '999999999. nine digits\n1. ten digits',
];
const UNCUT = '.message__markup { margin-left: -120px !important; padding-left: 120px !important; }'
  + ' .message__thinking-content { margin-left: -120px !important; padding-left: 132px !important; }';
const NO_NUMBERS = '.message__content li::marker { color: transparent !important; }';

for (const width of [1280, 420]) {
  test(`list numbers of three and more digits are drawn whole in a window ${width} px wide`, async ({ page }) => {
    test.setTimeout(180000);
    await page.setViewportSize({ width, height: 800 });
    await openSavedChat(page, [
      ...longNumberLists.flatMap(content => [{ role: 'user', content }, { role: 'assistant', content, thinking: content }]),
      { role: 'user', content: hundredItems },
      { role: 'assistant', content: hundredItems },
      { role: 'assistant', content: 'Last.' },
    ]);
    await page.locator('details.message__thinking').evaluateAll(all => all.forEach(details => { (details as HTMLDetailsElement).open = true; }));

    // The last item of every list whose numbers reach 100.
    const items = page.locator('.message ol > li:last-child').filter({ hasNot: page.locator('ol') });
    const all = await items.evaluateAll(all => all.map(item => {
      const list = item.parentElement as HTMLOListElement;
      const place = item.closest('.message--user') ? 'own message' : item.closest('.message__thinking-content') ? 'reasoning' : 'reply';
      return `${list.start + list.children.length - 1} in ${place}`;
    }));
    const long = all.flatMap((name, index) => (parseInt(name, 10) >= 100 ? [index] : []));
    expect(long.map(index => all[index])).toEqual([
      ...[100, 2024, 101, 2024, 2025, 2024, 12345, 1000000000].flatMap(number => [`${number} in own message`, `${number} in reasoning`, `${number} in reply`]),
      '100 in own message', '100 in reply',
    ]);

    const cut: string[] = [];
    for (const index of long) {
      const item = items.nth(index);
      const whole = async () => {
        await item.scrollIntoViewIfNeeded();
        await page.mouse.move(0, 0);
        const clip = await item.evaluate(element => {
          const area = element.getBoundingClientRect();
          const style = getComputedStyle(element);
          const line = parseFloat(style.lineHeight) || parseFloat(style.fontSize) * 1.5;
          const left = Math.max(0, Math.floor(area.left) - 110);
          return { x: left, y: Math.floor(area.top), width: Math.floor(area.left) - left, height: Math.ceil(Math.min(area.height, line)) };
        });
        const shown = await pictureWith(page, clip, '');
        const uncut = await pictureWith(page, clip, UNCUT);
        const empty = await pictureWith(page, clip, `${UNCUT} ${NO_NUMBERS}`);
        expect(uncut.equals(empty), `the number ${all[index]} is in the picture`).toBe(false);
        return shown.equals(uncut);
      };
      // A picture taken while the page still settles is taken again.
      if (!(await whole() || await whole() || await whole())) cut.push(all[index]);
    }
    expect(cut, 'numbers that are not drawn whole').toEqual([]);
  });
}

test('lists with one and two digit numbers keep their indent', async ({ page }) => {
  const lists = '9. nine\n10. ten\n\n- bullet\n\n98. ninety-eight\n99. ninety-nine';
  await openSavedChat(page, [{ role: 'user', content: lists }, { role: 'assistant', content: lists, thinking: lists }]);
  const indents = await page.locator('.message__markup > :is(ol, ul)').evaluateAll(all => all.map(list => [
    list.closest('.message__thinking-content') ? 'reasoning' : 'message', list.getAttribute('class'), getComputedStyle(list).paddingLeft,
  ]));
  expect(indents).toEqual([
    ...Array.from({ length: 3 }, () => ['message', null, '24px']),
    ...Array.from({ length: 3 }, () => ['reasoning', null, '18px']),
    ...Array.from({ length: 3 }, () => ['message', null, '24px']),
  ]);
});

type Filter = { sanitizeReplyHtml: (html: string) => string; DOMPurify: { sanitize: (html: string) => string } };

test('the reply filter keeps only what the renderer emits', async ({ page }) => {
  await loadReplyFilter(page);
  const filtered = (html: string) => page.evaluate(html => (window as unknown as Filter).sanitizeReplyHtml(html), html);

  // Controls that the renderer did not mark are removed with their content.
  expect(await filtered('<p>kept</p><button class="options-block__btn" data-option="x">gone</button><input class="options-block__input">')).toBe('<p>kept</p>');
  expect(await filtered('<button data-own-control="other">gone</button>')).toBe('');
  // Only an absolute web address stays on a link.
  expect(await filtered('<a href="https://example.com/a" target="_top" rel="opener" id="x" onclick="x()">a</a>')).toBe('<a href="https://example.com/a">a</a>');
  expect(await filtered('<a href="/relative">a</a><a href="mailto:someone@example.com">b</a><a href="//example.com/c">c</a><a href="javascript:x()">d</a>'))
    .toBe('<a>a</a><a>b</a><a>c</a><a>d</a>');
  // Drawing markup is kept only as far as formulas need it.
  expect(await filtered('<svg><a href="https://example.com/a"><path d="M0 0"></path></a><rect></rect><use href="#x"></use><foreignObject><p>x</p></foreignObject><button>x</button><input></svg>'))
    .toBe('<svg></svg>');
  expect(await filtered('<form><details><iframe src="https://example.com/"></iframe><img src="https://example.com/x.png" usemap="#m" alt="i"><map name="m"><area href="https://example.com/a"></map></details></form>'))
    .toBe('<img src="https://example.com/x.png" alt="i">');
  expect(await filtered('<p id="api" data-tauri-drag-region aria-hidden="true" data-option="x" class="note">text</p>')).toBe('<p aria-hidden="true" data-option="x" class="note">text</p>');

  // Inline styles stay on table alignment and inside a formula only.
  expect(await filtered('<div style="position:fixed;z-index:9999">x</div>')).toBe('<div>x</div>');
  expect(await filtered('<table><tbody><tr><td style="text-align:center">a</td><td style="text-align:center;position:fixed">b</td><th style="TEXT-ALIGN: Right;">c</th></tr></tbody></table>'))
    .toBe('<table><tbody><tr><td style="text-align:center">a</td><td>b</td><th style="text-align:right">c</th></tr></tbody></table>');
  const formula = await filtered(
    '<span class="katex"><span style="top:-2em;z-index:9999;position:fixed;background-color:red;background-image:url(https://example.com/x.png);'
    + 'color:var(--accent);z-\\69ndex:9999;opacity:0;pointer-events:none;transform:scale(9);display:none;height:1em !important"></span>'
    + '<span style="position:relative;top:0.1em"></span><span style="position:absolute;clip-path:inset(0)"></span></span>',
  );
  expect(formula).toBe(
    '<span class="katex"><span style="top:-2em;background-color:red;height:1em"></span>'
    + '<span style="position:relative;top:0.1em"></span><span></span></span>',
  );
  // A margin above or below a part of a formula may only add room.
  const margins = await filtered(
    '<span class="katex"><span style="margin-top:-1em"></span><span style="margin-bottom:-0.1px"></span>'
    + '<span style="margin:-1em 0.5em"></span><span style="margin-top:calc(1em - 9em);margin-bottom:max(-9em, -1px)"></span>'
    + '<span style="margin-top:0.5em;margin-bottom:0;margin-left:-0.2em;margin-right:-1em"></span><span style="margin-top:.25EM"></span></span>',
  );
  expect(margins).toBe(
    '<span class="katex"><span></span><span></span><span style="margin-right:0.5em;margin-left:0.5em"></span><span></span>'
    + '<span style="margin-top:0.5em;margin-bottom:0px;margin-left:-0.2em;margin-right:-1em"></span><span style="margin-top:0.25em"></span></span>',
  );

  // The filter shared with other views keeps its own rules.
  expect(await page.evaluate(() => (window as unknown as Filter).DOMPurify.sanitize('<a href="/relative" style="color:red">a</a><button>b</button>')))
    .toBe('<a href="/relative" style="color:red">a</a><button>b</button>');
});

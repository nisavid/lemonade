import { expect, test, type Page } from '@playwright/test';
import katex from 'katex';
import {
  codeFence, expectDrawnOnTop, expectOnTopOfFormulas, expectOpaque, fence, loadReplyFilter, mockReplies,
  openSavedChat, openSavedReply, optionsFence, replyContent, waitForModel,
} from './fixtures/chat-reply';

test('a formula cannot add a link, an image, a class, or a style of its own', async ({ page }) => {
  await openSavedReply(page, [
    '$\\href{https://example.com/formula}{x}$', '$\\url{https://example.com/formula}$',
    '$\\includegraphics{https://example.com/x.png}$', '$\\htmlClass{options-block__btn}{x}$',
    '$\\htmlStyle{position:fixed;inset:0}{x}$', '$\\htmlId{api}{x}$', '$\\htmlData{option=x}{x}$',
    'Ordinary $a^2 + b^2$ maths.', 'Limit $\\rule{50em}{50em}$ of a rule.',
  ].join('\n\n'));
  const content = replyContent(page);
  await expect(content.locator('.katex-html').first()).toBeVisible();
  await expect(content.locator('a, img, button, [id], [data-option], .options-block__btn')).toHaveCount(0);
  expect(await content.evaluate(element => [...element.querySelectorAll('*')]
    .filter(part => ['fixed', 'sticky'].includes(getComputedStyle(part).position)).length)).toBe(0);
  // The rule is drawn no larger than ten times the text size.
  const rule = await content.locator('.katex .katex-rule').evaluate(element => {
    const box = element.getBoundingClientRect();
    return { width: box.width, height: box.height, em: parseFloat(getComputedStyle(element).fontSize) };
  });
  expect(rule.width).toBeGreaterThan(rule.em);
  expect(rule.width).toBeLessThanOrEqual(rule.em * 10 + 1);
  expect(rule.height).toBeLessThanOrEqual(rule.em * 10 + 1);
});

test('an equation number is shown as text', async ({ page }) => {
  const labels = [
    '(<a/href="https://example.com/number">x</a>)',
    '(<button/class="options-block__btn"/data-option="x">x</button>)',
    '(<div/style="position:fixed;inset:0;z-index:9999;background:red">x</div>)',
    '(<span/class="katex"/style="position:fixed;z-index:9999">x</span>)',
  ];
  await openSavedReply(page, labels.map(label => `$$x$$ ${label}`).join('\n\n'));
  const content = replyContent(page);
  await expect(content.locator('.katex-display')).toHaveCount(4);
  for (const label of labels) await expect(content).toContainText(label);
  await expect(content.locator('a, button, div:not(.message__markup), [style*="fixed"], [style*="z-index"]')).toHaveCount(0);
  await expect(content.locator('.message__markup > .katex')).toHaveCount(0);
});

test('a formula keeps the drawings that KaTeX makes for it', async ({ page }) => {
  await openSavedReply(page, [
    'Root $\\sqrt{x^2+1}$', 'Arrow $\\xrightarrow{f}$', 'Brace $\\overbrace{a+b}$', 'Strike $\\cancel{x}$',
  ].join('\n\n'));
  const content = replyContent(page);
  const drawings = await content.locator('.message__markup > p').evaluateAll(paragraphs => paragraphs.map(paragraph => {
    const svgs = [...paragraph.querySelectorAll('.katex svg')];
    return {
      text: paragraph.textContent!.split(' ')[0],
      sized: svgs.length > 0 && svgs.every(svg => svg.getBoundingClientRect().width > 0 && svg.getBoundingClientRect().height > 0),
      shapes: paragraph.querySelectorAll('.katex svg path[d], .katex svg line[x1]').length,
    };
  }));
  expect(drawings).toEqual([
    { text: 'Root', sized: true, shapes: 1 },
    { text: 'Arrow', sized: true, shapes: 1 },
    { text: 'Brace', sized: true, shapes: 3 },
    { text: 'Strike', sized: true, shapes: 1 },
  ]);
});

const wideFormula = `$$${Array.from({ length: 60 }, (_, index) => `x_{${index}}^2`).join(' + ')} = 0$$`;

test('nothing a formula draws leaves its message, and wide content scrolls inside it', async ({ page }) => {
  await openSavedReply(page, [
    'Raised $\\raisebox{10em}{\\raisebox{10em}{\\raisebox{10em}{\\colorbox{red}{\\text{RAISED}}}}}$ and lowered '
      + '$\\smash[b]{\\raisebox{-40em}{\\colorbox{red}{\\rule{10em}{30em}}}}$ boxes.',
    wideFormula,
    '[last link](https://example.com/last)',
  ].join('\n\n'));
  const content = replyContent(page);
  await expect(content.locator('.katex-display')).toBeVisible();

  const outside = await page.evaluate(() => {
    const markup = [...document.querySelectorAll('.message--assistant .message__markup')].pop()!;
    const area = markup.getBoundingClientRect();
    const points: Array<[number, number]> = [[10, 10], [640, 20], [120, 400], [1270, 790], [640, 760]];
    for (let x = area.left; x <= area.right; x += 40) points.push([x, area.top - 6], [x, area.bottom + 6]);
    for (let y = area.top; y <= area.bottom; y += 20) points.push([area.left - 6, y], [area.right + 6, y]);
    return points.filter(([x, y]) => markup.contains(document.elementFromPoint(x, y)));
  });
  expect(outside).toEqual([]);
  // The rows of the app around the reply are outside its box.
  const rows = await page.evaluate(() => {
    const message = [...document.querySelectorAll('.message--assistant')].pop()!;
    const edges = (selector: string) => message.querySelector(selector)!.getBoundingClientRect();
    return { markup: edges('.message__markup'), author: edges('.message__author'), actions: edges('.message__actions') };
  });
  expect(rows.markup.top).toBeGreaterThanOrEqual(rows.author.bottom);
  expect(rows.markup.bottom).toBeLessThanOrEqual(rows.actions.top);
  await page.locator('.composer__input').click();
  await expect(page.locator('.composer__input')).toBeFocused();

  const pane = await page.locator('.chat__main').evaluate(element => [element.scrollWidth, element.clientWidth]);
  expect(pane[0]).toBe(pane[1]);
  const markup = content.locator('.message__markup');
  const sizes = await markup.evaluate(element => [element.scrollWidth, element.clientWidth]);
  expect(sizes[0]).toBeGreaterThan(sizes[1]);
  await markup.evaluate(element => { element.scrollLeft = element.scrollWidth; });
  expect(await markup.evaluate(element => element.scrollLeft)).toBeGreaterThan(0);

  // The focus ring of a link on the edge of the message is not cut off.
  const link = markup.getByRole('link', { name: 'last link', exact: true });
  await markup.evaluate(element => { element.scrollLeft = 0; });
  await link.focus();
  const ring = await link.evaluate(element => {
    const box = element.getBoundingClientRect();
    const area = element.closest('.message__markup')!.getBoundingClientRect();
    const style = getComputedStyle(element);
    const reach = parseFloat(style.outlineWidth) + parseFloat(style.outlineOffset);
    return { reach, left: box.left - area.left, bottom: area.bottom - box.bottom };
  });
  expect(ring.reach).toBeGreaterThan(0);
  expect(ring.left).toBeGreaterThanOrEqual(ring.reach);
  expect(ring.bottom).toBeGreaterThanOrEqual(ring.reach);
});

test('a reply returns to its top and scrolls sideways', async ({ page }) => {
  const farBelow = '$$x \\tag{\\rule[-500em]{2em}{9em}}$$\n\n$$\\smash[b]{\\raisebox{-500em}{\\text{far below}}}$$';
  await openSavedReply(page, `First line of the reply.\n\n${farBelow}\n\n$$${'a + '.repeat(150)}\\text{right end}$$`);
  const markup = replyContent(page).locator('.message__markup');
  await expect(markup.locator('.katex-display')).toHaveCount(3);
  const top = () => markup.evaluate(element => element.scrollTop);
  const left = () => markup.evaluate(element => element.scrollLeft);
  // Parts of the formulas lie far below the reply's end and far to its right.
  const range = await markup.evaluate(element => [element.scrollWidth - element.clientWidth, element.scrollHeight - element.clientHeight]);
  expect(range[0]).toBeGreaterThan(1000);
  expect(range[1]).toBeGreaterThan(1000);

  // Bringing the lowest part into view, as a search in the page does, and a
  // scroll position set directly both end at the top.
  await markup.locator('.katex .text', { hasText: 'far below' }).evaluate(element => element.scrollIntoView({ block: 'center' }));
  await expect.poll(top).toBe(0);
  await markup.evaluate(element => { element.scrollTop = 400; });
  await expect.poll(top).toBe(0);

  // Sideways it scrolls, by wheel and to a part brought into view, and it
  // still rests at its top there.
  await markup.evaluate(element => { element.scrollLeft = 0; });
  const area = (await markup.boundingBox())!;
  await page.mouse.move(area.x + area.width / 2, area.y + 10);
  await page.mouse.wheel(300, 0);
  await expect.poll(left).toBe(300);
  await markup.locator('.katex .text', { hasText: 'right end' }).evaluate(element => element.scrollIntoView());
  await expect.poll(left).toBe(range[0]);
  await expect.poll(top).toBe(0);
  await markup.evaluate(element => { element.scrollTop = 400; });
  await expect.poll(top).toBe(0);
  expect(await left()).toBe(range[0]);

  // A selection made with the mouse takes the text it was dragged over.
  await markup.evaluate(element => { element.scrollLeft = 0; });
  const line = (await markup.locator('p').first().boundingBox())!;
  await page.mouse.move(line.x + 1, line.y + line.height / 2);
  await page.mouse.down();
  await page.mouse.move(line.x + line.width, line.y + line.height / 2, { steps: 5 });
  await page.mouse.move(line.x + line.width, area.y + area.height + 40, { steps: 5 });
  await page.mouse.up();
  expect(await page.evaluate(() => String(getSelection()))).toContain('First line of the reply.');
  expect(await top()).toBe(0);
});

// A filled box drawn below or above its own line, outside the room that the
// line takes.
const box = `\\colorbox{#c2185b}{\\rule{0em}{9em}${'\\kern{10em}'.repeat(5)}}`;
const reachDown = `$\\smash[b]{\\raisebox{-9.5em}{${box}}}$`;
const reachUp = `$\\smash[t]{\\raisebox{0.6em}{${box}}}$`;
// The same boxes, blank: a rule that is not drawn, and the empty cell that
// KaTeX lays out below a lowered box.
const blank = `\\phantom{${'\\rule{10em}{9em}'.repeat(5)}}`;
const reachDownBlank = `$\\smash[b]{\\raisebox{-9.5em}{${blank}}}$ $\\smash[b]{\\raisebox{-9.5em}{\\kern{10em}}}$`;

const optionsBlock = optionsFence({ question: 'Which one?', choices: ['First choice', 'Second choice'] });
const codeBlock = codeFence('echo ok');
const optionControls = '.options-block__question, .options-block__btn, .options-block__input, .options-block__submit';
const codeParts = '.code-block__header, .code-block__copy, .code-block pre code';

async function clickCenter(page: Page, selector: string) {
  const target = replyContent(page).locator(selector).first();
  await target.scrollIntoViewIfNeeded();
  const area = (await target.boundingBox())!;
  await page.mouse.click(area.x + area.width / 2, area.y + area.height / 2);
}

for (const theme of ['dark', 'light'] as const) {
  for (const [side, reply] of [
    ['before', `Pick one: ${reachDown}\n\n${optionsBlock}`],
    ['after', `${optionsBlock}\n\nPick one: ${reachUp}`],
  ]) {
    test(`an options block stays on top of a formula ${side} it in the ${theme} theme`, async ({ page }) => {
      const sent = await mockReplies(page, ['Noted.']);
      await openSavedReply(page, reply, theme);
      expect(await page.evaluate(() => document.documentElement.getAttribute('data-theme'))).toBe(theme);
      const block = replyContent(page).locator('.options-block');
      await expect(block).toBeVisible();

      await expectOnTopOfFormulas(page, optionControls, 5);
      await expectOpaque(block);
      await expectDrawnOnTop(page, block, '.options-block');

      await waitForModel(page);
      await clickCenter(page, '.options-block__btn');
      await expect.poll(() => sent).toEqual(['First choice']);
    });
  }

  for (const [side, reply] of [
    ['before', `Run this: ${reachDown}\n\n${codeBlock}\n\nOr this: ${reachDown}\n\n    echo indented`],
    ['after', `${codeBlock}\n\nRun that: ${reachUp}\n\n    echo indented\n\nOr that: ${reachUp}`],
  ]) {
    test(`code stays on top of a formula ${side} it in the ${theme} theme`, async ({ page, context }) => {
      await context.grantPermissions(['clipboard-read', 'clipboard-write']);
      await openSavedReply(page, reply, theme);
      const content = replyContent(page);
      const block = content.locator('.code-block');
      const indented = content.locator('.message__markup > pre');
      await expect(block).toBeVisible();
      await expect(indented).toHaveText('echo indented\n');

      await expectOnTopOfFormulas(page, `${codeParts}, .message__markup > pre`, 4);
      await expectOpaque(block);
      await expectOpaque(indented);
      await expectDrawnOnTop(page, block, '.code-block');
      await expectDrawnOnTop(page, indented, '.message__markup > pre');

      await clickCenter(page, '.code-block__copy');
      await expect(block.locator('.code-block__copy')).toHaveText('Copied');
      expect(await page.evaluate(() => navigator.clipboard.readText())).toBe('echo ok\n');
    });
  }
}

test('controls work next to a formula of blank space', async ({ page, context }) => {
  await context.grantPermissions(['clipboard-read', 'clipboard-write']);
  const sent = await mockReplies(page, ['Noted.']);
  await openSavedReply(page, `Pick one: ${reachDownBlank}\n\n${optionsBlock}\n\nRun this: ${reachDownBlank}\n\n${codeBlock}`);
  const content = replyContent(page);
  await expect(content.locator('.code-block')).toBeVisible();

  await expectOnTopOfFormulas(page, `${optionControls}, ${codeParts}`, 8);

  await clickCenter(page, '.code-block__copy');
  await expect(content.locator('.code-block__copy')).toHaveText('Copied');
  expect(await page.evaluate(() => navigator.clipboard.readText())).toBe('echo ok\n');
  await waitForModel(page);
  await clickCenter(page, '.options-block__btn');
  await expect.poll(() => sent).toEqual(['First choice']);
});

const indent = (text: string, prefix: string) => text.split('\n').map(line => `${prefix}${line}`).join('\n');

for (const [place, reply] of [
  ['a tight list item', `- Lead ${reachDown}\n- ${indent(optionsBlock, '  ').trimStart()}\n- Lead ${reachDown}\n- ${indent(codeBlock, '  ').trimStart()}`],
  ['a loose list item', `- Lead ${reachDown}\n\n${indent(optionsBlock, '  ')}\n\n- Lead ${reachDown}\n\n${indent(codeBlock, '  ')}`],
  ['a quote', indent(`Lead ${reachDown}\n\n${optionsBlock}\n\nLead ${reachDown}\n\n${codeBlock}`, '> ')],
  ['a row of blocks', `${optionsBlock}\n\nBetween ${reachUp} ${reachDown}\n\n${codeBlock}`],
]) {
  test(`blocks in ${place} stay on top of formulas`, async ({ page }) => {
    await openSavedReply(page, reply);
    const content = replyContent(page);
    await expect(content.locator('.code-block')).toBeVisible();
    await expect(content.locator('.options-block')).toBeVisible();
    await expectOnTopOfFormulas(page, `${optionControls}, ${codeParts}`, 8);
    await expectDrawnOnTop(page, content.locator('.options-block'), '.options-block');
    await expectDrawnOnTop(page, content.locator('.code-block'), '.code-block');
  });
}

// A line break in a formula can carry a distance, which KaTeX writes as a
// margin above the next line.
const lineBreak = (distance: string) => `\\\\[${distance}]`;
const plain = (text: string) => text;
const lineBreakCases: Array<[string, string, (text: string) => string]> = [
  ['in a display formula', `$$${lineBreak('-5.5em')}$$`, plain],
  ['in an inline formula', `$${lineBreak('-5.5em')}$`, plain],
  ['after a letter in a display formula', `$$a${lineBreak('-5.5em')}$$`, plain],
  ['after a letter in an inline formula', `x $a${lineBreak('-5.5em')}$`, plain],
  ['in several formulas in a row', Array.from({ length: 4 }, () => `$$a${lineBreak('-2.5em')}$$`).join('\n\n'), plain],
  ['several times in one formula', `$$${`a${lineBreak('-1.9em')}`.repeat(12)}$$`, plain],
  ['in a list item', `$$${lineBreak('-5.5em')}$$`, text => `- Item\n\n${indent(text, '  ')}`],
  ['in a quote', `$$${lineBreak('-5.5em')}$$`, text => indent(text, '> ')],
];
// The block before the formula, and the one after it.
const blockPairs = [
  [codeFence('echo one\necho two'), optionsBlock],
  [optionsBlock, '    echo indented'],
  ['    echo one\n    echo two', codeBlock],
];

for (const [name, formula, place] of lineBreakCases) {
  test(`a line break with a negative distance ${name} leaves the blocks around it in place`, async ({ page }) => {
    await openSavedChat(page, [
      { role: 'user', content: 'Question' },
      ...blockPairs.map(([first, later]) => ({ role: 'assistant', content: place(`Lead.\n\n${first}\n\n${formula}\n\n${later}`) })),
    ]);
    const replies = page.locator('.message--assistant .message__markup');
    await expect(replies).toHaveCount(blockPairs.length);
    const places = await replies.evaluateAll(all => all.map(reply => {
      const blocks = [...reply.querySelectorAll('.code-block, .options-block, pre')].filter(block => !block.parentElement!.closest('.code-block'));
      const [first, later] = blocks;
      first.scrollIntoView({ block: 'nearest' });
      const area = first.getBoundingClientRect();
      // Points of the first block that resolve neither to a part of it nor
      // to something around it.
      let covered = 0;
      for (let x = area.left + 3; x < area.right - 3; x += 6) {
        for (let y = area.top + 3; y < area.bottom - 3; y += 4) {
          const hit = document.elementFromPoint(x, y);
          if (!hit || !(first.contains(hit) || hit.contains(first))) covered += 1;
        }
      }
      return {
        blocks: blocks.length,
        lineBreaks: reply.querySelectorAll('.katex .katex-newline').length > 0,
        overlap: Math.max(0, Math.round(area.bottom - later.getBoundingClientRect().top)),
        covered,
      };
    }));
    expect(places).toEqual(blockPairs.map(() => ({ blocks: 2, lineBreaks: true, overlap: 0, covered: 0 })));
  });
}

test('a line break in a formula keeps a positive distance and reads a negative one as none', async ({ page }) => {
  await openSavedReply(page, [
    '$$a \\\\ b$$', `$$a ${lineBreak('0.5em')} b$$`, `$$a ${lineBreak('-0.3em')} b$$`,
    `Inline $a ${lineBreak('0.5em')} b$ and $a ${lineBreak('-0.3em')} b$.`,
  ].join('\n\n'));
  const content = replyContent(page);
  await expect(content.locator('.katex-display')).toHaveCount(3);
  expect(await content.locator('.katex .katex-newline').evaluateAll(breaks => breaks.map(part => part.getAttribute('style'))))
    .toEqual([null, 'margin-top:0.5em', null, 'margin-top:0.5em', null]);
  const [none, positive, negative] = await content.locator('.katex-display').evaluateAll(formulas => formulas.map(formula => {
    const [first, second] = [...formula.querySelectorAll('.katex-html > .katex-base')].map(line => line.getBoundingClientRect().top);
    return Math.round((second - first) * 10) / 10;
  }));
  expect(none).toBeGreaterThan(10);
  expect(positive).toBeGreaterThan(none + 5);
  expect(negative).toBe(none);
});

test('stacked marks on a letter are drawn under an options block', async ({ page }) => {
  const marks = Array.from({ length: 100 }, (_, index) => String.fromCodePoint(0x0316 + (index % 30))).join('');
  await openSavedReply(page, `${`Z${marks}`.repeat(40)}\n\n${optionsBlock}`);
  const block = replyContent(page).locator('.options-block');
  await expect(block).toBeVisible();
  await expectDrawnOnTop(page, block, '.options-block', '.message__markup > p');
});

const layeredReply = `Inline $a^2$ and\n\n$$b^2$$\n\n${optionsBlock}\n\n${codeBlock}\n\n    indented`;

test('formulas and blocks of a reply are layers inside it', async ({ page }) => {
  await openSavedReply(page, layeredReply);
  const content = replyContent(page);
  await expect(content.locator('.katex-display')).toBeVisible();
  const layer = (selector: string) => content.locator(selector).first()
    .evaluate(element => { const style = getComputedStyle(element); return [style.position, style.zIndex]; });
  expect(await layer('.message__markup')).toEqual(['relative', '0']);
  expect(await layer('.message__markup p > .katex')).toEqual(['relative', '0']);
  expect(await layer('.katex-display')).toEqual(['relative', '0']);
  expect(await layer('.options-block')).toEqual(['relative', '1']);
  expect(await layer('.code-block')).toEqual(['relative', '1']);
  expect(await layer('.message__markup > pre')).toEqual(['relative', '1']);
  expect(await content.locator('.message__markup p > .katex').evaluate(element => getComputedStyle(element).display)).toBe('inline');
});

test('the layers of a reply stay inside it where paint containment is missing', async ({ page }) => {
  await openSavedReply(page, layeredReply);
  const content = replyContent(page);
  await expect(content.locator('.options-block')).toBeVisible();
  // A layer of the app that comes before the reply and lies over a block of
  // it stays on top of that block.
  await page.addStyleTag({ content: '.message__markup { contain: none !important; }' });
  expect(await content.locator('.message__markup').evaluate(element => getComputedStyle(element).contain)).toBe('none');
  const onTop = await content.locator('.options-block').evaluate(block => {
    const area = block.getBoundingClientRect();
    const markup = block.closest('.message__markup')!;
    const probe = document.createElement('div');
    probe.style.cssText = `position:fixed;z-index:1;left:${area.left}px;top:${area.top}px;width:${area.width}px;height:${area.height}px`;
    markup.parentElement!.insertBefore(probe, markup);
    const hit = document.elementFromPoint(area.left + area.width / 2, area.top + area.height / 2);
    probe.remove();
    return hit === probe;
  });
  expect(onTop).toBe(true);
});

test('ordinary maths looks and behaves as before', async ({ page }) => {
  await page.setViewportSize({ width: 700, height: 800 });
  const inline = Array.from({ length: 24 }, (_, index) => `a_{${index}}`).join(' + ');
  await openSavedReply(page, [
    'Sums $\\sum_{i=1}^{n} i$ and $\\int_0^1 x\\,dx$ with $\\underbrace{a+b}_{c}$, $\\hat{x}$, $\\vec{v}$, $\\widetilde{xyz}$, and $\\cancel{x+y}$.',
    '$$\\begin{pmatrix} 1 & 2 & 3 & 4 \\\\ 5 & 6 & 7 & 8 \\\\ 9 & 10 & 11 & 12 \\\\ 13 & 14 & 15 & 16 \\end{pmatrix}$$',
    `Before the long one $${inline} = 0$ and after it.`,
    wideFormula,
    '$$E = mc^2 \\tag{1}$$',
    '$$x = 1$$ (2)',
    'Closing words.',
  ].join('\n\n'));
  const content = replyContent(page);
  const markup = content.locator('.message__markup');
  await expect(content.locator('.katex-display').last()).toBeVisible();
  await expect(content.locator('.katex-error')).toHaveCount(0);

  const drawings = await content.locator('.katex svg').evaluateAll(svgs => svgs.map(svg => {
    const area = svg.getBoundingClientRect();
    return area.width > 0 && area.height > 0;
  }));
  expect(drawings.length).toBeGreaterThanOrEqual(8);
  expect(drawings).not.toContain(false);

  // An inline formula stays inline and wraps with the text around it.
  const long = content.locator('p', { hasText: 'Before the long one' }).locator('.katex');
  expect(await long.evaluate(element => [getComputedStyle(element).display, element.getClientRects().length > 1])).toEqual(['inline', true]);
  // Parts of a formula sit on the text line: a subscript hangs below it.
  const line = await content.locator('p', { hasText: 'Sums' }).evaluate(paragraph => {
    const sum = paragraph.querySelector('.katex .mop')!.getBoundingClientRect();
    const limit = paragraph.querySelector('.katex .msupsub')!.getBoundingClientRect();
    return { operator: sum.height > 0, limitsBesideOperator: limit.left >= sum.left };
  });
  expect(line).toEqual({ operator: true, limitsBesideOperator: true });

  // Wide display maths scrolls in the message, and the chat keeps its width.
  const pane = await page.locator('.chat__main').evaluate(element => [element.scrollWidth, element.clientWidth]);
  expect(pane[0]).toBe(pane[1]);
  const sizes = await markup.evaluate(element => [element.scrollWidth, element.clientWidth]);
  expect(sizes[0]).toBeGreaterThan(sizes[1]);

  // The matrix keeps its four rows apart.
  const rows = await content.locator('.katex-display').first().evaluate(matrix => {
    const tops = [...matrix.querySelectorAll('.mord')].filter(cell => /^(1|5|9|13)$/.test(cell.textContent || ''))
      .map(cell => Math.round(cell.getBoundingClientRect().top));
    return [...new Set(tops)].length;
  });
  expect(rows).toBe(4);

  await expect(content.locator('.katex .katex-tag')).toHaveText('(1)');
  await expect(content.locator('.katex .katex-tag')).toBeVisible();
  await expect(markup).toContainText('(2)');

  const selected = await markup.evaluate(element => {
    const selection = getSelection()!;
    selection.selectAllChildren(element);
    return selection.toString();
  });
  expect(selected).toContain('Sums');
  expect(selected).toContain('Before the long one');
  expect(selected).toContain('and after it.');
  expect(selected).toContain('Closing words.');
});

// A wide sample of what KaTeX supports: layout, fences, environments, arrows,
// accents, boxes, colours, spacing, and fonts.
const formulas = [
  'x^2 + y_1', '\\frac{a}{b}', '\\dfrac{a}{b} + \\tfrac{c}{d}', '\\binom{n}{k}', '\\genfrac{(}{)}{2pt}{0}{a}{b}', 'a \\over b', 'a \\atop b',
  '\\cfrac{1}{1+\\cfrac{1}{x}}', '\\sqrt{x^2+1}', '\\sqrt[3]{x}', '\\sum_{i=1}^{n} i', '\\int_0^1 x\\,dx', '\\prod_{k} k', '\\oint_C f',
  '\\iint_D f', '\\iiint f', '\\oiint_S f', '\\oiiint f', '\\bigcup_i A_i', '\\lim_{x\\to 0} f(x)', '\\operatorname*{argmax}_x f',
  '\\sum\\nolimits_a^b', '\\int\\limits_a^b', '\\left(\\frac{a}{b}\\right)', '\\left[\\frac{a}{b}\\right]', '\\left\\{\\frac{a}{b}\\right\\}',
  '\\left\\langle x \\middle| y \\right\\rangle', '\\left\\lfloor x \\right\\rceil', '\\left\\| x \\right\\|', '\\left.\\frac{a}{b}\\right|_0',
  '\\big( \\Big( \\bigg( \\Bigg(', '\\bigl[ \\Bigr] \\biggm| \\Biggl\\{', '\\left(\\begin{matrix}a\\\\b\\\\c\\\\d\\\\e\\\\f\\end{matrix}\\right)',
  '\\begin{matrix} a & b \\\\ c & d \\end{matrix}',
  '\\begin{pmatrix} 1 & 2 & 3 & 4 \\\\ 5 & 6 & 7 & 8 \\\\ 9 & 10 & 11 & 12 \\\\ 13 & 14 & 15 & 16 \\end{pmatrix}',
  '\\begin{bmatrix} a & b \\\\ c & d \\end{bmatrix}', '\\begin{Bmatrix} a \\\\ b \\end{Bmatrix}', '\\begin{vmatrix} a & b \\\\ c & d \\end{vmatrix}',
  '\\begin{Vmatrix} a \\\\ b \\end{Vmatrix}', '\\begin{smallmatrix} a & b \\\\ c & d \\end{smallmatrix}',
  '\\begin{pmatrix*}[r] -1 & 2 \\\\ 3 & -4 \\end{pmatrix*}', '\\begin{array}{c|c} a & b \\\\ \\hline c & d \\end{array}',
  '\\begin{array}{|l||r:c|} a & b & c \\\\ \\hdashline d & e & f \\end{array}', '\\begin{cases} a & x > 0 \\\\ b & \\text{otherwise} \\end{cases}',
  '\\begin{dcases} \\frac12 & a \\\\ b & c \\end{dcases}', '\\begin{rcases} a \\\\ b \\end{rcases}',
  '\\begin{aligned} a &= b + c \\\\ &= d \\end{aligned}', '\\begin{alignedat}{2} a &= b &\\quad c &= d \\end{alignedat}',
  '\\begin{gathered} a = b \\\\ c = d \\end{gathered}', '\\begin{split} a &= b \\\\ &= c \\end{split}', '\\substack{a \\\\ b}',
  '\\begin{array}{cc} a & b \\\\[1em] c & d \\\\[-0.3em] e & f \\end{array}', '\\def\\arraystretch{1.5}\\begin{array}{c} a \\\\ b \\end{array}',
  '\\begin{CD} A @>a>> B \\\\ @VbVV @AAcA \\\\ C @= D \\end{CD}', '\\begin{equation} a = b \\end{equation}',
  '\\begin{align} a &= b \\\\ c &= d \\end{align}', '\\begin{gather} a = b \\\\ c = d \\end{gather}', 'x = 1 \\tag{1}', 'x = 2 \\tag*{A}',
  '\\hat{x} \\widehat{xyz} \\tilde{x} \\widetilde{xyz} \\bar{x} \\overline{xyz} \\vec{x} \\overrightarrow{AB} \\overleftarrow{AB} \\dot{x} \\ddot{x} \\mathring{a}',
  '\\underline{xyz} \\underrightarrow{AB} \\overleftrightarrow{AB} \\utilde{AB} \\widecheck{AB} \\overgroup{AB} \\undergroup{AB} \\overlinesegment{AB} \\overrightharpoon{ac}',
  '\\underbar{X}', '\\overbrace{a+b+c}^{\\text{note}}', '\\underbrace{a+b+c}_{\\text{note}}', '\\xrightarrow{f}', '\\xleftarrow[under]{over}',
  '\\xRightarrow{abc} \\xleftrightarrow{abc} \\xhookrightarrow{abc} \\xmapsto{abc} \\xrightharpoonup{abc} \\xrightleftharpoons{abc} \\xlongequal{abc} \\xtwoheadrightarrow{abc} \\xtofrom{abc}',
  '\\stackrel{!}{=} \\overset{a}{b} \\underset{a}{b}', '\\cancel{x+y}', '\\bcancel{x}', '\\xcancel{x}', '\\sout{abc}', '\\boxed{x+y}', '\\fbox{text}',
  '\\colorbox{yellow}{\\text{hi}}', '\\fcolorbox{red}{aqua}{A}', '\\angl{n}', '\\phase{-78^\\circ}', '\\textcolor{red}{x} \\color{blue} y',
  '\\textcolor{#1a2b3c}{z}', '\\rule{2em}{1em}', '\\rule[0.5em]{2em}{0.1em}', '\\rule[-0.5em]{2em}{0.1em}',
  'a\\kern1em b \\hspace{2em} c \\hskip 1em d \\mkern 3mu e \\mskip 3mu f', 'a\\,b\\:c\\;d\\!e\\quad f\\qquad g \\negthinspace j \\negmedspace k \\negthickspace l',
  '\\raisebox{0.25em}{x} \\raisebox{-0.25em}{y}', '\\smash{\\frac{a}{b}} \\smash[t]{x^2} \\smash[b]{y_2}', '\\vphantom{\\frac{a}{b}} \\hphantom{abc} \\phantom{abc}',
  '\\mathllap{abc} x \\mathrlap{abc} \\mathclap{abc}', '\\llap{a} \\rlap{b} \\clap{c}', 'a \\\\ b', 'a \\\\[0.5em] b',
  '\\text{plain } \\textbf{bold} \\textit{it} \\textsf{sf} \\texttt{tt}', '\\mathbf{A} \\mathbb{R} \\mathcal{L} \\mathfrak{g} \\mathscr{F} \\boldsymbol{\\alpha} \\pmb{\\gamma}',
  '\\tiny a \\small d \\normalsize e \\large f \\Huge j', '\\displaystyle \\sum_a^b \\textstyle \\sum_a^b \\scriptstyle x \\scriptscriptstyle y',
  '\\verb|a b $ c|', '\\TeX \\LaTeX \\KaTeX', '\\not= \\neq \\notin', 'a \\bmod b \\pmod{n}', 'f\'(x) + f\'\'(x)', 'x^{y^{z^{w}}} + x_{y_{z_w}}',
  '{}_a^b X_c^d', '\\sideset{_a^b}{_c^d}\\sum', '\\Bra{\\psi} \\Ket{\\phi} \\Braket{a|b} \\set{x | x > 0}', '\\dbinom{n}{k} {n \\brace k} {n \\choose k}',
  '\\vcenter{\\frac a b} \\raise 0.2em \\hbox{a} \\lower 0.2em \\hbox{b}', '\\dfrac{\\dfrac{a}{b}}{\\dfrac{c}{d}}', '\\sqrt{\\dfrac{\\sqrt{a}}{\\sqrt[5]{b}}}',
  '\\def\\foo#1{#1^2} \\foo{x}', '\\htmlClass{a}{x}', '\\undefinedcommand{x}',
];

type StyleComparison = {
  elements: number; kept: string[]; dropped: Record<string, number>; changed: Record<string, number>;
  otherAttributes: Record<string, number>; structure: string[];
};

test('the filter leaves the styles of formulas as KaTeX wrote them', async ({ page }) => {
  const rendered: Array<[string, string]> = [];
  for (const displayMode of [false, true]) {
    for (const tex of formulas) {
      const html = katex.renderToString(tex, { throwOnError: false, displayMode, trust: false, maxSize: 10, strict: 'ignore' });
      rendered.push([`${displayMode ? 'display' : 'inline'} ${tex}`, html]);
    }
  }
  await loadReplyFilter(page);
  const result: StyleComparison = await page.evaluate(rendered => {
    const filter = (window as unknown as { sanitizeReplyHtml: (html: string) => string }).sanitizeReplyHtml;
    const count = (record: Record<string, number>, key: string) => { record[key] = (record[key] || 0) + 1; };
    const kept = new Set<string>();
    const dropped: Record<string, number> = {};
    const changed: Record<string, number> = {};
    const otherAttributes: Record<string, number> = {};
    const structure: string[] = [];
    let elements = 0;
    for (const [label, html] of rendered) {
      const before = document.createElement('div');
      before.innerHTML = html;
      const after = document.createElement('div');
      after.innerHTML = filter(html);
      const visible = '.katex-html, .katex-html *, .katex-error';
      const written = [...before.querySelectorAll<HTMLElement>(visible)];
      const filtered = [...after.querySelectorAll<HTMLElement>(visible)];
      if (written.length !== filtered.length) {
        structure.push(`${label}: ${written.length} elements before, ${filtered.length} after`);
        continue;
      }
      written.forEach((element, index) => {
        elements += 1;
        const other = filtered[index];
        if (element.tagName !== other.tagName) structure.push(`${label}: ${element.tagName} became ${other.tagName}`);
        for (const name of element.getAttributeNames()) {
          if (name !== 'style' && element.getAttribute(name) !== other.getAttribute(name)) count(otherAttributes, `${element.tagName.toLowerCase()} ${name}`);
        }
        for (let item = 0; item < element.style.length; item += 1) {
          const property = element.style[item];
          const value = element.style.getPropertyValue(property);
          const otherValue = other.style.getPropertyValue(property);
          if (otherValue === '') count(dropped, `${property}: ${value}`);
          else if (otherValue !== value) count(changed, `${property}: ${value} -> ${otherValue}`);
          else kept.add(property);
        }
        if (other.style.length !== element.style.length) count(changed, `${label}: number of properties`);
      });
    }
    return { elements, kept: [...kept].sort(), dropped, changed, otherAttributes, structure };
  }, rendered);

  expect(result.structure).toEqual([]);
  expect(result.otherAttributes).toEqual({});
  expect(result.dropped).toEqual({});
  expect(result.changed).toEqual({});
  expect(result.elements).toBeGreaterThan(5000);
  expect(result.kept).toEqual([
    'background-color', 'border-bottom-color', 'border-bottom-style', 'border-bottom-width', 'border-left-color', 'border-left-style',
    'border-left-width', 'border-right-color', 'border-right-style', 'border-right-width', 'border-top-color', 'border-top-style',
    'border-top-width', 'bottom', 'color', 'height', 'left', 'margin-bottom', 'margin-left', 'margin-right', 'margin-top', 'min-width',
    'padding-left', 'position', 'text-shadow', 'top', 'vertical-align', 'width',
  ]);
});

const edgeBlocks = [
  'Just a paragraph.', codeFence('const a = 1;', 'js'), '    indented code', '- one\n- two', '1. one\n2. two',
  '| A | B |\n| --- | --- |\n| 1 | 2 |', '> quoted', '$$x^2 + y^2$$', optionsFence({ question: 'Which?', choices: ['A', 'B'] }), '## Title',
  `Para\n\n${codeFence('const a = 1;', 'js')}`, `${codeFence('const a = 1;', 'js')}\n\nPara`, 'Para\n\n$$x^2$$', 'Para\n\n- one\n- two',
];

function rowBoxes(page: Page) {
  return page.evaluate(() => {
    const blocks = 'p, pre, .code-block, ul, ol, blockquote, table, .options-block, .katex-display, h2';
    const origin = document.querySelector('.message')!.getBoundingClientRect().top + window.scrollY;
    const edges = (element: Element) => {
      const area = element.getBoundingClientRect();
      return [Math.round((area.top + window.scrollY - origin) * 10) / 10, Math.round(area.height * 10) / 10];
    };
    return [...document.querySelectorAll('.message')].map(row => ({
      row: edges(row),
      parts: [...row.querySelectorAll(`.message__author, .message__thinking-content, .message__metrics, .message__actions, ${blocks}`)]
        .map(part => [part.tagName.toLowerCase(), ...edges(part)]),
    }));
  });
}

test('blocks at the edges of a message keep their distance to the rows around it', async ({ page }) => {
  await openSavedChat(page, edgeBlocks.flatMap(block => [
    { role: 'user', content: block },
    { role: 'assistant', content: block },
    { role: 'assistant', content: block, stats: { tps: 10, ttft: 100, tokens: 5 } },
    { role: 'assistant', content: 'Answer.', thinking: block },
  ]));
  await expect(page.locator('.message')).toHaveCount(edgeBlocks.length * 4);
  await page.locator('details.message__thinking').evaluateAll(all => all.forEach(details => { (details as HTMLDetailsElement).open = true; }));
  await expect(page.locator('.katex-display')).toHaveCount(8);
  await expect(page.locator('.message__markup')).toHaveCount(edgeBlocks.length * 5);
  await expect(page.locator('.message__metrics')).toHaveCount(edgeBlocks.length);

  // The wrapper touches the rows around it and never lies over them.
  const overlaps = await page.evaluate(() => [...document.querySelectorAll('.message')].flatMap(row => {
    const markup = [...row.querySelectorAll('.message__markup')].pop()!.getBoundingClientRect();
    const next = row.querySelector('.message__metrics, .message__actions')!.getBoundingClientRect();
    const author = row.querySelector('.message__author')!.getBoundingClientRect();
    return [Math.round((next.top - markup.bottom) * 10) / 10, author.bottom <= markup.top + 0.1 || author.right <= markup.left ? 0 : 1];
  }));
  expect(overlaps.filter(distance => distance !== 0)).toEqual([]);

  // Without the wrapper, the blocks are children of the message as they
  // were before it existed; nothing may move when it is taken away.
  const wrapped = await rowBoxes(page);
  await page.addStyleTag({
    content: '.message__markup { display: contents !important; } .message__markup::before, .message__markup::after { display: none !important; }',
  });
  const plain = await rowBoxes(page);
  expect(wrapped.flatMap(row => row.parts).length).toBeGreaterThan(edgeBlocks.length * 12);
  expect(wrapped).toEqual(plain);
});

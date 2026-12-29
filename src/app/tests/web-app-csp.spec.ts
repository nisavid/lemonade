import { expect, test, type Locator, type Page } from '@playwright/test';

declare global {
  interface Window {
    __cspViolations: string[];
    __untrustedScriptRan?: boolean;
  }
}

const APP_URL = `http://127.0.0.1:${process.env.LEMONADE_TEST_PORT || '13305'}/`;
const PIXEL = 'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==';

const violations = (page: Page) => page.evaluate(() => window.__cspViolations);
const reply = (page: Page) => page.locator('.message--assistant').last();

// A canvas is there before its first frame, and an empty one is fully transparent.
const isPainted = (canvas: Locator) => canvas.evaluate((element: HTMLCanvasElement) => {
  if (!element.width || !element.height) return false;
  const copy = document.createElement('canvas');
  copy.width = element.width;
  copy.height = element.height;
  const context = copy.getContext('2d')!;
  context.drawImage(element, 0, 0);
  return context.getImageData(0, 0, copy.width, copy.height).data.some((value, i) => i % 4 === 3 && value > 0);
});

function triangleGlb(): Buffer {
  const positions = Buffer.from(new Float32Array([0, 0, 0, 1, 0, 0, 0, 1, 0]).buffer);
  const json = Buffer.from(JSON.stringify({
    asset: { version: '2.0' }, scene: 0, scenes: [{ nodes: [0] }], nodes: [{ mesh: 0 }],
    meshes: [{ primitives: [{ attributes: { POSITION: 0 } }] }],
    buffers: [{ byteLength: positions.length }],
    bufferViews: [{ buffer: 0, byteLength: positions.length }],
    accessors: [{ bufferView: 0, componentType: 5126, count: 3, type: 'VEC3', min: [0, 0, 0], max: [1, 1, 0] }],
  }));
  const padded = Buffer.concat([json, Buffer.alloc((4 - json.length % 4) % 4, ' ')]);
  const words = (...values: number[]) => Buffer.from(new Uint32Array(values).buffer);
  return Buffer.concat([
    words(0x46546c67, 2, 28 + padded.length + positions.length),
    words(padded.length, 0x4e4f534a), padded,
    words(positions.length, 0x004e4942), positions,
  ]);
}

async function openApp(page: Page): Promise<void> {
  const response = await page.goto(APP_URL);
  expect(response?.headers()['content-security-policy']).toContain("script-src 'self' 'nonce-");
}

async function openWithModel(page: Page, label: string, type: string, recipe: string): Promise<void> {
  const name = 'test-model';
  await page.route(/\/api\/v1\/health(?:\?.*)?$/, route => route.fulfill({
    json: { status: 'ok', version: 'test', all_models_loaded: [{ model_name: name, type, recipe, device: 'cpu' }] },
  }));
  await page.route(/\/api\/v1\/models(?:\/[^?]*)?(?:\?.*)?$/, route => route.fulfill({
    json: new URL(route.request().url()).pathname.endsWith('/options')
      ? { model_name: name, recipe, saved: {}, effective: { model_name: name }, defaults: { model_name: name } }
      : { data: [{ id: name, name, labels: [label], recipe, downloaded: true, suggested: true }] },
  }));
  await openApp(page);
}

async function send(page: Page, text: string): Promise<void> {
  await page.locator('.composer__input').fill(text);
  await page.locator('.composer__send').click();
}

async function generateModel3d(page: Page): Promise<void> {
  await page.route(/\/api\/v1\/3d\/generations$/, route => route.fulfill({
    contentType: 'model/gltf-binary', body: triangleGlb(),
  }));
  await openWithModel(page, '3d', 'mesh', 'trellis');
  await page.locator('.composer__model3d-settings select').first().selectOption('image');
  await page.locator('.composer input[type="file"]').first().setInputFiles({
    name: 'pixel.png', mimeType: 'image/png', buffer: Buffer.from(PIXEL, 'base64'),
  });
  await page.locator('.composer__send').click();
}

test.describe('Web app Content Security Policy @real-server', () => {
  test.beforeEach(async ({ page }) => {
    test.skip(process.env.LEMONADE_REAL_SERVER !== '1',
      'Needs the page as lemond serves it. Set LEMONADE_REAL_SERVER=1 and start lemond first.');
    await page.addInitScript(() => {
      window.__cspViolations = [];
      document.addEventListener('securitypolicyviolation', event => {
        window.__cspViolations.push(`${event.effectiveDirective} ${event.blockedURI}`);
      });
    });
  });

  test('the served page starts cleanly and blocks inline scripts without the nonce', async ({ page }) => {
    await openApp(page);
    await expect(page.locator('#lemonade-app-css')).toHaveAttribute('rel', 'stylesheet');
    await expect(page.locator('.titlebar__nav')).toBeVisible();
    expect(await violations(page)).toEqual([]);

    await page.evaluate(() => {
      const script = document.createElement('script');
      script.textContent = 'window.__untrustedScriptRan = true';
      document.head.appendChild(script);
      const host = document.createElement('div');
      host.innerHTML = '<img src="data:," onerror="window.__untrustedScriptRan = true">';
      document.body.appendChild(host);
    });
    await expect.poll(() => violations(page)).toEqual(['script-src-elem inline', 'script-src-attr inline']);
    expect(await page.evaluate(() => window.__untrustedScriptRan)).toBeUndefined();
  });

  test('workers load only from the server', async ({ page }) => {
    await openApp(page);
    const started = await page.evaluate(() => new Promise<boolean>(resolve => {
      const worker = new Worker(URL.createObjectURL(new Blob(['postMessage(null)'], { type: 'text/javascript' })));
      worker.onmessage = () => resolve(true);
      worker.onerror = () => resolve(false);
    }));
    expect(started).toBe(false);
    await expect.poll(() => violations(page)).toEqual(['worker-src blob']);
  });

  test('chat renders math, code, and images', async ({ page }) => {
    const content = `$x^2$\n\n\`\`\`js\nconst a = 1;\n\`\`\`\n\n![pixel](data:image/png;base64,${PIXEL})`;
    await page.route(/\/api\/v1\/chat\/completions$/, route => route.fulfill({
      contentType: 'text/event-stream',
      body: `data: ${JSON.stringify({ choices: [{ index: 0, delta: { content }, finish_reason: 'stop' }] })}\n\ndata: [DONE]\n\n`,
    }));
    await openWithModel(page, 'chat', 'llm', 'llamacpp');
    await send(page, 'hello');
    await expect(reply(page).locator('.katex')).toBeVisible();
    await expect(reply(page).locator('.code-block code')).toHaveText('const a = 1;');
    await expect(reply(page).getByRole('img', { name: 'pixel' })).toHaveJSProperty('naturalWidth', 1);
    expect(await violations(page)).toEqual([]);
  });

  test('a generated image is shown and kept for the conversation', async ({ page }) => {
    await page.route(/\/api\/v1\/images\/generations$/, route => route.fulfill({ json: { data: [{ b64_json: PIXEL }] } }));
    await openWithModel(page, 'image', 'image', 'sd-cpp');
    await send(page, 'a lemon');
    await expect(reply(page).locator('.message__image--generated')).toHaveJSProperty('naturalWidth', 1);
    expect(await violations(page)).toEqual([]);
  });

  test('a generated 3D model is previewed and exported', async ({ page }) => {
    await generateModel3d(page);
    const canvas = reply(page).locator('model-viewer #webgl-canvas');
    await expect.poll(() => isPainted(canvas), { timeout: 30_000 }).toBe(true);
    const download = page.waitForEvent('download');
    await reply(page).getByRole('button', { name: 'Export STL' }).click();
    expect((await download).suggestedFilename()).toMatch(/\.stl$/);
    expect(await violations(page)).toEqual([]);
  });

  test('a generated 3D model is previewed by the worker without WebGL', async ({ page }) => {
    await page.addInitScript(() => {
      const getContext = HTMLCanvasElement.prototype.getContext;
      HTMLCanvasElement.prototype.getContext = function (this: HTMLCanvasElement, type: string, ...args: unknown[]) {
        return type.includes('webgl') ? null : Reflect.apply(getContext, this, [type, ...args]);
      } as typeof getContext;
    });
    await generateModel3d(page);
    const canvas = reply(page).locator('canvas.model3d-viewer');
    await expect.poll(() => isPainted(canvas), { timeout: 30_000 }).toBe(true);
    expect(await violations(page)).toEqual([]);
  });
});

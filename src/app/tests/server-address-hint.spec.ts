import { test, expect, type Page } from '@playwright/test';

const HINT = 'The desktop app tries only that address. If the server runs on another port, enter its URL here.';
const DEFAULT_URL = 'http://127.0.0.1:13305';

type Answer = 'none' | 'unauthorized' | 'no-models' | 'ok';

async function openApp(page: Page, { answer, desktop = true, savedUrl, saveError }: { answer: Answer; desktop?: boolean; savedUrl?: string; saveError?: string }) {
  const server = { answer };
  await page.addInitScript(({ desktop, savedUrl, saveError }) => {
    const settings = savedUrl ? { baseURL: { value: savedUrl } } : {};
    window.api = { isWebApp: !desktop, getSettings: async () => settings, saveSettings: async () => { if (saveError) throw new Error(saveError); } };
  }, { desktop, savedUrl, saveError });
  await page.route(/\/api\/v1\//, async route => {
    if (server.answer === 'none') return route.abort('connectionrefused');
    if (server.answer === 'unauthorized') return route.fulfill({ status: 401, json: { error: 'Invalid or missing API key' } });
    if (server.answer === 'no-models' && route.request().url().includes('/models')) return route.fulfill({ status: 500, json: { error: 'Model list failed' } });
    return route.fulfill({ json: route.request().url().includes('/health') ? { status: 'ok', all_models_loaded: [] } : { data: [] } });
  });
  await page.goto('/');
  return server;
}

const warning = (page: Page) => page.locator('.connect__error');
const notice = (page: Page) => page.locator('.connect__notice');
const connectButton = (page: Page) => page.getByRole('button', { name: 'Connect', exact: true });
const offlineButton = (page: Page) => page.getByRole('button', { name: /^Offline/ });

for (const [name, savedUrl] of [['default', undefined], ['saved', 'http://127.0.0.1:9000']] as const) {
  test(`the Offline button leads to the address hint for the ${name} address`, async ({ page }) => {
    await openApp(page, { answer: 'none', savedUrl });
    await offlineButton(page).click();
    await expect(page).toHaveURL(/#\/connect\/server$/);
    await expect(warning(page)).toContainText(`Could not reach ${savedUrl ?? DEFAULT_URL}/`);
    await expect(warning(page)).toContainText(HINT);
  });
}

test('the address hint is absent when the server refuses the API key', async ({ page }) => {
  await openApp(page, { answer: 'unauthorized' });
  await offlineButton(page).click();
  await expect(warning(page)).toContainText('The server requires an API key');
  await expect(warning(page)).not.toContainText(HINT);
});

test('the address hint is absent in the browser build', async ({ page }) => {
  await openApp(page, { answer: 'none', desktop: false });
  await offlineButton(page).click();
  await expect(warning(page)).toContainText('Could not reach');
  await expect(warning(page)).not.toContainText(HINT);
});

test('a failed model list is shown while the connection stays good', async ({ page }) => {
  await openApp(page, { answer: 'no-models' });
  await page.locator('.titlebar__nav').getByText('Settings').click();
  await expect(warning(page)).toContainText(['Model list failed']);
  await expect(warning(page)).not.toContainText(HINT);
  await expect(page.locator('#host-input')).toHaveAttribute('aria-invalid', 'false');

  await connectButton(page).click();
  await expect(notice(page)).toContainText(`Connected to ${DEFAULT_URL}`);
  await expect(warning(page)).toContainText(['Model list failed']);
});

test('clearing local data keeps the warning and its address hint', async ({ page }) => {
  await openApp(page, { answer: 'none' });
  await offlineButton(page).click();
  page.on('dialog', dialog => dialog.accept());
  await page.getByRole('button', { name: 'Clear permitted local data' }).click();
  await expect(notice(page)).toContainText('were cleared');
  await expect(warning(page)).toContainText(HINT);
});

test('a bad address and the connection failure are both shown', async ({ page }) => {
  await openApp(page, { answer: 'none' });
  await offlineButton(page).click();
  await page.locator('#host-input').fill('ftp://x');
  await connectButton(page).click();
  await expect(warning(page)).toContainText(['Server URL must start with', HINT]);
  await page.locator('#host-input').fill(DEFAULT_URL);
  await connectButton(page).click();
  await expect(warning(page)).toContainText([HINT]);
});

test('a failure to save settings outlasts connection changes', async ({ page }) => {
  await page.clock.install();
  const saveError = 'Settings could not be saved';
  const server = await openApp(page, { answer: 'ok', saveError });
  await page.locator('.titlebar__nav').getByText('Settings').click();
  await connectButton(page).click();
  await expect(warning(page)).toContainText([saveError]);

  server.answer = 'none';
  await page.clock.runFor(15000);
  await expect(warning(page)).toContainText([saveError, HINT]);

  server.answer = 'ok';
  await page.clock.runFor(15000);
  await expect(offlineButton(page)).toHaveCount(0);
  await expect(warning(page)).toContainText([saveError]);
});

test('the warning follows the connection while Settings is open', async ({ page }) => {
  await page.clock.install();
  const server = await openApp(page, { answer: 'ok' });
  const connected = page.getByRole('status', { name: 'Connected', exact: true });
  await expect(connected).toBeVisible();
  await expect(offlineButton(page)).toHaveCount(0);
  await page.locator('.titlebar__nav').getByText('Settings').click();
  await expect(page.locator('#host-input')).toHaveValue(DEFAULT_URL);
  await expect(warning(page)).toHaveCount(0);
  await connectButton(page).click();
  await expect(notice(page)).toContainText(`Connected to ${DEFAULT_URL}`);

  server.answer = 'none';
  await page.clock.runFor(15000);
  await expect(warning(page)).toContainText(HINT);
  await expect(notice(page)).toHaveCount(0);

  server.answer = 'unauthorized';
  await page.clock.runFor(15000);
  await expect(warning(page)).toContainText('The server requires an API key');
  await expect(warning(page)).not.toContainText(HINT);

  server.answer = 'ok';
  await page.clock.runFor(15000);
  await expect(connected).toBeVisible();
  await expect(warning(page)).toHaveCount(0);
});

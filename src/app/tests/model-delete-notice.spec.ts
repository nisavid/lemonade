import AxeBuilder from '@axe-core/playwright';
import { expect, test, type Locator, type Page } from '@playwright/test';

const REFUSAL = "Model 'refused-model' was not deleted. Its folder "
  + '/var/cache/hf/hub/models--unsloth--Qwen3-Coder-Next-Instruct-Abliterated-Reasoning-Distill-2507-GGUF/snapshots/'
  + "9f1c2b7e4d5a68130c9e7f2b1a4d6c8e0f3b5a79 also belongs to 'user.unfinished', which is incomplete. "
  + 'Download or delete that model first.';

const LIBRARY = [
  { id: 'refused-model', display_name: 'Refused Model' },
  { id: 'shared-model', display_name: 'Shared Model' },
  { id: 'user.custom-model', display_name: 'Custom Model', labels: ['custom'] },
  { id: 'user.custom-collection', display_name: 'Custom Collection', labels: ['custom'], recipe: 'collection.omni', components: ['shared-model'] },
  { id: 'user.custom-router', display_name: 'Custom Router', labels: ['custom'], recipe: 'collection.router', components: ['shared-model'] },
].map(model => ({ name: model.id, labels: ['chat'], recipe: 'llamacpp', downloaded: true, checkpoint: 'org/repo:Q4', ...model }));

type Reply = { status?: number; json: unknown };

test.beforeEach(({ page }) => page.route('**/api/v1/**', route => route.fulfill({ status: 404, json: {} })));

async function openModels(page: Page, replies: Record<string, Reply>, health: object = {}): Promise<void> {
  await page.route('**/api/v1/health**', route => route.fulfill({
    json: { status: 'ok', version: 'test', all_models_loaded: [], ...health },
  }));
  await page.route(/\/api\/v1\/models(?:\?.*)?$/, route => route.fulfill({ json: { data: LIBRARY } }));
  await page.route('**/api/v1/delete', route => route.fulfill(
    replies[(route.request().postDataJSON() as { model_name: string }).model_name],
  ));
  page.on('dialog', dialog => dialog.accept());
  await page.goto('/');
  await page.locator('.titlebar__nav').getByText('Models').click();
}

async function deleteModel(page: Page, name: string): Promise<void> {
  await page.locator('.model-list-panel__list .workspace-list-row').filter({ hasText: name }).click();
  await page.locator('.model-detail-panel').getByRole('button', { name: /^Delete (custom model definition|downloaded files) for/ }).click();
}

test('a refused delete shows the reason until it is dismissed', async ({ page }) => {
  await page.clock.install();
  await openModels(page, { 'refused-model': { status: 409, json: { error: REFUSAL } } });
  await deleteModel(page, 'Refused Model');

  const notice = page.getByRole('alert').filter({ hasText: 'was not deleted' });
  await expect(notice).toHaveText(`Could not delete Refused Model: ${REFUSAL}`);
  await page.clock.runFor(60_000);
  await expect(notice).toBeVisible();

  const dismiss = notice.getByRole('button', { name: 'Dismiss notification' });
  await dismiss.focus();
  await page.keyboard.press('Enter');
  await expect(notice).toHaveCount(0);
});

for (const [id, name] of [['user.custom-model', 'Custom Model'], ['user.custom-collection', 'Custom Collection']]) {
  test(`a failed delete of ${name} shows the server message`, async ({ page }) => {
    await openModels(page, { [id]: { status: 500, json: { error: { message: 'The disk is read-only.' } } } });
    await deleteModel(page, name);
    await expect(page.getByRole('alert').filter({ hasText: name }))
      .toHaveText(`Could not delete ${name}: The disk is read-only.`);
  });
}

test('a failed router delete shows the server message without the request URL', async ({ page }) => {
  await openModels(page, { 'user.custom-router': { status: 409, json: { error: 'The router is in use.' } } });
  await deleteModel(page, 'Custom Router');
  await page.getByRole('button', { name: 'Delete router', exact: true }).click();
  await expect(page.getByRole('dialog').getByRole('alert')).toHaveText('The router is in use.');
});

test('failures of several deletes stay together until each is retried or dismissed', async ({ page }) => {
  const replies: Record<string, Reply> = {
    'refused-model': { status: 409, json: { error: REFUSAL } },
    'user.custom-model': { status: 500, json: { error: 'The disk is read-only.' } },
  };
  await openModels(page, replies);
  await deleteModel(page, 'Refused Model');
  await deleteModel(page, 'Custom Model');

  const notice = page.locator('.manager__toast');
  await expect(notice).toContainText('Could not delete Refused Model');
  await expect(notice).toContainText('Could not delete Custom Model');

  replies['refused-model'] = { json: { status: 'success', message: 'Deleted model: refused-model' } };
  await deleteModel(page, 'Refused Model');
  await expect(notice).not.toContainText('Refused Model');
  await expect(notice).toContainText('Could not delete Custom Model');
});

test('a delete that keeps files says how many, for which models, and the freed space', async ({ page }) => {
  await openModels(page, {
    'shared-model': {
      json: {
        status: 'success',
        message: 'Deleted model: shared-model',
        bytes_freed: 4_509_715_661,
        kept: [
          { path: '/models/a.gguf', read_by: ['user.first', 'user.second'] },
          { path: '/models/b', read_by: ['user.second'] },
        ],
      },
    },
    'refused-model': {
      json: { status: 'success', message: 'Deleted', kept: [{ path: '/models/a.gguf', read_by: ['user.first'] }] },
    },
  });
  await deleteModel(page, 'Shared Model');
  const notice = page.locator('.manager__toast');
  await expect(notice).toHaveText('Deleted Shared Model. 2 files or folders stay because they are used by user.first, user.second. Freed 4.20 GB.');
  await expect(notice).toHaveAttribute('role', 'status');
  await notice.getByRole('button', { name: 'Dismiss notification' }).click();

  await deleteModel(page, 'Refused Model');
  await expect(notice).toHaveText('Deleted Refused Model. 1 file or folder stays because it is used by user.first.');
});

test('a delete that keeps nothing shows no notice', async ({ page }) => {
  await openModels(page, {
    'shared-model': { json: { status: 'success', message: 'Deleted model: shared-model' } },
    'refused-model': { json: { status: 'success', message: 'Deleted model: refused-model', bytes_freed: 10, kept: [] } },
  });
  for (const name of ['Shared Model', 'Refused Model']) {
    const reply = page.waitForResponse('**/api/v1/delete');
    await deleteModel(page, name);
    await (await reply).finished();
    await expect(page.getByRole('button', { name: /^Delete downloaded files for/ })).toBeEnabled();
    await expect(page.locator('.manager__toast')).toHaveCount(0);
  }
});

for (const theme of ['light', 'dark'] as const) {
  test(`a long refusal fits a 700 px window in the ${theme} theme`, async ({ page }) => {
    await page.addInitScript(value => localStorage.setItem('lemonade_theme', value), theme);
    await openModels(page, { 'refused-model': { status: 409, json: { error: `${REFUSAL} `.repeat(12) } } });
    await page.setViewportSize({ width: 700, height: 600 });
    await deleteModel(page, 'Refused Model');

    const notice = page.getByRole('alert').filter({ hasText: 'was not deleted' });
    await expect(notice).toBeVisible();
    await expect(page.locator('html')).toHaveAttribute('data-theme', theme);
    const fits = await notice.evaluate(element => {
      const box = element.getBoundingClientRect();
      const message = element.querySelector('.manager__toast-message')!;
      return box.left >= 0 && box.top >= 0 && box.right <= innerWidth && box.bottom <= innerHeight
        && message.scrollWidth <= message.clientWidth;
    });
    expect(fits).toBe(true);
    await notice.getByRole('button', { name: 'Dismiss notification' }).click();
    await expect(notice).toHaveCount(0);
  });
}

async function openPausedDownload(page: Page, type: 'model' | 'backend', modelName: string, replies: Record<string, Reply>): Promise<void> {
  let downloads: object[] = [{
    id: `${type}:${modelName}`, type, model_name: modelName, status: 'paused', running: false,
    file: 'model.gguf', file_index: 1, total_files: 1, bytes_downloaded: 150, bytes_total: 1000, percent: 15,
  }];
  await page.route('**/api/v1/downloads**', route => route.fulfill({ json: { downloads } }));
  await page.route('**/api/v1/downloads/control', route => {
    downloads = [];
    return route.fulfill({ json: { status: 'ok' } });
  });
  await openModels(page, replies);
  await page.locator('.titlebar__download-toggle').click();
}

test('a refused partial-download delete keeps the row until a later delete succeeds', async ({ page }) => {
  const replies: Record<string, Reply> = { 'user.Paused-Model': { status: 409, json: { error: REFUSAL } } };
  await openPausedDownload(page, 'model', 'user.Paused-Model', replies);
  const row = page.locator('.download-item').filter({ hasText: 'Paused-Model' });
  const remove = row.getByRole('button', { name: 'Delete partial download' });
  await remove.click();

  const notice = page.getByRole('alert').filter({ hasText: 'was not deleted' });
  await expect(notice).toHaveText(`Could not delete Paused-Model: ${REFUSAL}`);
  await expect(remove).toBeEnabled();

  replies['user.Paused-Model'] = { json: { status: 'success', message: 'Deleted model: user.Paused-Model' } };
  await remove.click();
  await expect(row).toHaveCount(0);
  await expect(notice).toHaveCount(0);
});

test('a failed backend uninstall names the backend and keeps the row', async ({ page }) => {
  await page.route('**/api/v1/uninstall', route => route.fulfill({ status: 500, json: { error: 'The disk is read-only.' } }));
  await openPausedDownload(page, 'backend', 'llamacpp:rocm', {});
  const remove = page.locator('.download-item').getByRole('button', { name: 'Delete partial download' });
  await remove.click();
  await expect(page.getByRole('alert').filter({ hasText: 'read-only' }))
    .toHaveText('Could not delete llama.cpp (rocm): The disk is read-only.');
  await expect(remove).toBeEnabled();
});

test('a refused partial-download delete shows the reason after the manager closes', async ({ page }) => {
  await openPausedDownload(page, 'model', 'user.Paused-Model', { 'user.Paused-Model': { status: 409, json: { error: REFUSAL } } });
  await page.getByRole('button', { name: 'Delete partial download' }).click();

  const notice = page.getByRole('alert').filter({ hasText: 'was not deleted' });
  await expect(notice).toHaveText(`Could not delete Paused-Model: ${REFUSAL}`);
  await page.getByRole('button', { name: 'Close download manager' }).click();
  await expect(notice).toBeVisible();
  await notice.getByRole('button', { name: 'Dismiss notification' }).click();
  await expect(notice).toHaveCount(0);
});

function holdDelete(page: Page, reply: Reply): { requests: () => number; release: () => void } {
  let release = () => {};
  let count = 0;
  const released = new Promise<void>(resolve => { release = resolve; });
  void page.route('**/api/v1/delete', async route => {
    count += 1;
    await released;
    await route.fulfill(reply);
  });
  return { requests: () => count, release };
}

async function expectUncovered(notice: Locator): Promise<void> {
  await expect.poll(() => notice.evaluate(element => {
    const covered = [...element.children].filter(child => {
      const box = child.getBoundingClientRect();
      return ![0.1, 0.5, 0.9].every(part => (
        child.contains(document.elementFromPoint(box.left + box.width / 2, box.top + box.height * part))
      ));
    });
    return covered.map(child => child.className);
  })).toEqual([]);
}

test('refusals from the download manager and the model list share one notice', async ({ page }) => {
  await openPausedDownload(page, 'model', 'user.Paused-Model', {
    'user.Paused-Model': { status: 409, json: { error: 'The download is in use.' } },
    'refused-model': { status: 409, json: { error: REFUSAL } },
  });
  await page.getByRole('button', { name: 'Close download manager' }).click();
  await deleteModel(page, 'Refused Model');
  const notice = page.locator('.manager__toast');
  await expect(notice).toContainText('Could not delete Refused Model');

  await page.locator('.titlebar__download-toggle').click();
  await page.getByRole('button', { name: 'Delete partial download' }).click();
  await expect(notice).toContainText('Could not delete Paused-Model: The download is in use.');
  await expect(notice).toHaveCount(1);
  await expect(notice).toContainText('Could not delete Refused Model');
  await expectUncovered(notice);
});

test('a refusal that arrives after leaving Models is visible', async ({ page }) => {
  await openModels(page, {});
  const pending = holdDelete(page, { status: 409, json: { error: REFUSAL } });
  await deleteModel(page, 'Refused Model');
  await expect.poll(pending.requests).toBe(1);
  await page.locator('.titlebar__nav').getByText('Chat').click();
  pending.release();
  await expect(page.getByRole('alert').filter({ hasText: 'Could not delete Refused Model' })).toBeVisible();
});

test('a delete that succeeds from the model list clears the failure from the download manager', async ({ page }) => {
  const replies: Record<string, Reply> = { 'shared-model': { status: 409, json: { error: 'The model is in use.' } } };
  await openPausedDownload(page, 'model', 'shared-model', replies);
  await page.getByRole('button', { name: 'Delete partial download' }).click();
  const notice = page.locator('.manager__toast');
  await expect(notice).toContainText('The model is in use.');
  await page.getByRole('button', { name: 'Remove from list' }).click();
  await page.getByRole('button', { name: 'Close download manager' }).click();

  replies['shared-model'] = { json: { status: 'success', message: 'Deleted model: shared-model' } };
  await deleteModel(page, 'Shared Model');
  await expect(notice).toHaveCount(0);
});

for (const width of [1280, 700]) {
  test(`the notice and the toast of a running update are both readable at ${width} px`, async ({ page }) => {
    const sync = { status: 'in_progress', sync_id: 1, completed_sync_id: 0 };
    await page.route('**/internal/models/sync**', route => route.fulfill({ json: sync }));
    await openModels(page, { 'refused-model': { status: 409, json: { error: REFUSAL } } }, { model_sync: sync });
    const update = page.locator('.manager__toast--sync');
    await expect(update).toContainText('Updating…');

    await page.setViewportSize({ width, height: 800 });
    await deleteModel(page, 'Refused Model');
    const notice = page.locator('.manager__toast--delete');
    await expect(notice).toBeVisible();
    await expectUncovered(notice);
    await expectUncovered(update);
    await notice.getByRole('button', { name: 'Dismiss notification' }).click();
    await expect(notice).toHaveCount(0);
  });
}

test('a custom model cannot be deleted again while its delete runs', async ({ page }) => {
  await openModels(page, {});
  const pending = holdDelete(page, { json: { status: 'success', message: 'Deleted model: user.custom-model' } });
  await deleteModel(page, 'Custom Model');
  const remove = page.getByRole('button', { name: /^Delete custom model definition for/ });
  await expect.poll(pending.requests).toBe(1);
  await expect(remove).toBeDisabled();
  pending.release();
  await expect(remove).toHaveCount(0);
  expect(pending.requests()).toBe(1);
});

test('a long notice can be focused and scrolled with the keyboard', async ({ page }) => {
  await openModels(page, { 'refused-model': { status: 409, json: { error: `${REFUSAL} `.repeat(12) } } });
  await deleteModel(page, 'Refused Model');
  const message = page.locator('.manager__toast--delete .manager__toast-message');
  await expect(message).toHaveAttribute('tabindex', '0');
  await message.focus();
  await page.keyboard.press('End');
  await expect.poll(() => message.evaluate(element => element.scrollTop)).toBeGreaterThan(0);
  const { violations } = await new AxeBuilder({ page }).include('.manager__toast--delete').analyze();
  expect(violations).toEqual([]);
});

const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const ts = require('typescript');

require.extensions['.ts'] = (module, filename) => {
  module._compile(ts.transpileModule(fs.readFileSync(filename, 'utf8'), {
    compilerOptions: { target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.CommonJS, esModuleInterop: true },
    fileName: filename,
  }).outputText, filename);
};

const DEFAULT_URL = 'http://127.0.0.1:13305';
const origins = new Set();
global.fetch = async url => {
  const { origin, pathname } = new URL(String(url));
  origins.add(origin);
  return Response.json(pathname.endsWith('/health') ? { status: 'ok', all_models_loaded: [] } : { data: [] });
};

const storage = new Map();
global.localStorage = {
  getItem: key => storage.get(key) ?? null,
  setItem: (key, value) => { storage.set(key, String(value)); },
  removeItem: key => { storage.delete(key); },
};

const portListeners = [];
global.window = {
  location: { hostname: 'tauri.localhost', port: '', pathname: '/' },
  api: {
    isWebApp: false,
    getSettings: async () => ({}),
    saveSettings: async () => {},
    getServerPort: async () => 8000,
    discoverServerPort: async () => 8000,
    onServerPortUpdated: callback => { portListeners.push(callback); return () => {}; },
  },
};

// Stays set if a step never settles and Node exits early.
process.exitCode = 1;
(async () => {
  delete process.env.LEMONADE_BASE_URL;
  const { api } = require(path.resolve(__dirname, '../src/api.ts'));

  // With no saved address, the app keeps the default address.
  await api.loadConnectionSettings();
  assert.equal(api.baseUrl, DEFAULT_URL);
  assert.equal(await api.connect(), true);
  portListeners.forEach(notify => notify(8020));
  assert.equal(api.baseUrl, DEFAULT_URL);
  await api.refresh();
  assert.deepEqual([...origins], [DEFAULT_URL]);

  process.exitCode = 0;
  console.log('Server address checks passed.');
})();

'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { ProfileStore } = require('../settings');

test('profiles keep multiple keys and never expose them in the public summary', (t) => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'neo-profiles-'));
  t.after(() => fs.rmSync(root, { recursive: true, force: true }));
  const store = new ProfileStore(path.join(root, 'profiles.json'));
  const first = store.saveProfile({
    label: 'DeepSeek',
    provider: 'deepseek',
    baseUrl: 'https://api.deepseek.com/v1',
    model: 'deepseek-chat',
    apiKey: 'secret-one-aaaa',
  });
  const second = store.saveProfile({
    label: 'Backup',
    baseUrl: 'https://example.com/v1',
    model: 'other-model',
    apiKey: 'secret-two-bbbb',
  });
  store.bindWorkspace('/tmp/work-a', second);
  const summary = store.publicState(['/tmp/work-a', '/tmp/work-b']);
  assert.equal(summary.profiles.length, 2);
  assert.equal(JSON.stringify(summary).includes('secret-one-aaaa'), false);
  assert.equal(JSON.stringify(summary).includes('secret-two-bbbb'), false);
  assert.equal(summary.profiles[0].keyHint, '••••aaaa');
  assert.equal(store.envFor('/tmp/work-a').NEO_API_KEY, 'secret-two-bbbb');
  assert.equal(store.envFor('/tmp/work-b').NEO_MODEL, 'deepseek-chat');
  store.saveProfile({
    id: first,
    label: 'DeepSeek',
    baseUrl: 'https://api.deepseek.com/v1',
    model: 'deepseek-chat',
    apiKey: '',
  });
  assert.equal(store.envFor('/tmp/work-b').NEO_API_KEY, 'secret-one-aaaa');
  const mode = fs.statSync(path.join(root, 'profiles.json')).mode & 0o777;
  assert.equal(mode, 0o600);
});

'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { execFileSync } = require('node:child_process');

const { NeoBackend, assertSessionId, cleanTitle, formatNeoError, friendlyFailure } = require('../backend');

function fixture() {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'neo-desktop-test-'));
  const workspace = path.join(root, 'workspace');
  fs.mkdirSync(path.join(workspace, '.git'), { recursive: true });
  fs.mkdirSync(path.join(workspace, '.neo', 'sessions'), { recursive: true });
  fs.writeFileSync(path.join(workspace, '.git', 'HEAD'), 'ref: refs/heads/main\n');
  fs.writeFileSync(
    path.join(workspace, '.neo', 'sessions', 'ship.json'),
    JSON.stringify({
      version: 1,
      id: 'ship',
      messages: [
        { role: 'user', content: '检查飞船状态' },
        { role: 'assistant', content: '状态正常。' },
        { role: 'user', content: '列出现在还有什么待办' },
        { role: 'assistant', content: '还需完成导航检查。' },
      ],
    }),
  );

  const config = path.join(root, 'config.json5');
  fs.writeFileSync(config, `{
    // 密钥只用于假进程测试，桌面返回值不得包含它。
    model: {
      provider: "local-test",
      name: "test-model",
      api_key: "super-secret-value",
    },
  }\n`);

  const binary = path.join(root, 'fake-neo');
  fs.writeFileSync(binary, `#!/usr/bin/env node
const args = process.argv.slice(2);
const message = args[args.length - 1];
if (message === 'llm failure') { console.log(JSON.stringify({error:{message:'模型服务限流（HTTP 429）',type:'neo_llm_error',code:'llm_rate_limited',retryable:true,http_status:429,attempts:3,hint:'稍后重试或降低并发。',provider_code:'rate_limit_exceeded',request_id:'req-desktop-1'}})); process.exit(1); }
else if (message === 'slow task') setTimeout(() => {}, 10000);
else if (args.includes('-j')) console.log(JSON.stringify({
  model: 'test-model',
  choices: [{ message: { content: '收到：' + message } }],
  neo: { session: 'ship', tools: ['read_file ok', 'grep ok'] }
}));
else console.log(JSON.stringify({ name: 'generated', task: message, steps: [] }));
`);
  fs.chmodSync(binary, 0o755);

  const backend = new NeoBackend({
    repoRoot: root,
    version: '9.9.9',
    env: {
      NEO_BINARY: binary,
      NEO_CONFIG: config,
      NEO_MODEL: '',
      NEO_API_KEY: '',
      NEO_HOME: '',
    },
  });
  return { root, workspace, backend, config };
}

test('runtime summary reports readiness without returning the API key', (t) => {
  const { root, workspace, backend } = fixture();
  t.after(() => fs.rmSync(root, { recursive: true, force: true }));
  const summary = backend.runtimeSummary(workspace);
  assert.equal(summary.ready, true);
  assert.equal(summary.version, '9.9.9');
  assert.equal(summary.model.name, 'test-model');
  assert.equal(summary.model.provider, 'local-test');
  assert.equal(summary.model.keyConfigured, true);
  assert.equal(summary.workspace.branch, 'main');
  assert.equal(JSON.stringify(summary).includes('super-secret-value'), false);
});

test('sessions use the same files and identifiers as the Neo CLI', (t) => {
  const { root, workspace, backend } = fixture();
  t.after(() => fs.rmSync(root, { recursive: true, force: true }));
  const sessions = backend.listSessions(workspace);
  assert.equal(sessions.length, 1);
  assert.equal(sessions[0].id, 'ship');
  assert.equal(sessions[0].title, '检查飞船状态');
  assert.equal(sessions[0].turnCount, 2);
  assert.deepEqual(backend.readSession(workspace, 'ship').messages, [
    { role: 'user', content: '检查飞船状态' },
    { role: 'assistant', content: '状态正常。' },
    { role: 'user', content: '列出现在还有什么待办' },
    { role: 'assistant', content: '还需完成导航检查。' },
  ]);
  fs.writeFileSync(
    path.join(workspace, '.neo', 'sessions', 'digest.json'),
    JSON.stringify({
      version: 1,
      id: 'digest',
      messages: [
        { role: 'user', content: '查天气' },
        { role: 'assistant', content: '晴。\n\n[tool results from this turn]\nweather_wttr\nNew York' },
      ],
    }),
  );
  assert.deepEqual(backend.readSession(workspace, 'digest').messages[1], { role: 'assistant', content: '晴。' });
  assert.equal(backend.createSessionId(workspace).id.startsWith('thread-'), true);
  backend.deleteSession(workspace, 'ship');
  backend.deleteSession(workspace, 'digest');
  assert.deepEqual(backend.listSessions(workspace), []);
  assert.throws(() => assertSessionId('../outside'), /会话标识无效/);
});

test('chat calls neo -j in the selected workspace and parses its structured result', async (t) => {
  const { root, workspace, backend } = fixture();
  t.after(() => fs.rmSync(root, { recursive: true, force: true }));
  const result = await backend.run({
    workspace,
    sessionId: 'ship',
    mode: 'chat',
    message: '继续检查',
    requestId: 'request-chat-1',
  });
  assert.equal(result.ok, true);
  assert.equal(result.content, '收到：继续检查');
  assert.equal(result.sessionId, 'ship');
  assert.deepEqual(result.tools, ['read_file ok', 'grep ok']);
  assert.equal(Number.isInteger(result.durationMs), true);
});

test('plan returns formatted structured output and does not require a chat session', async (t) => {
  const { root, workspace, backend } = fixture();
  t.after(() => fs.rmSync(root, { recursive: true, force: true }));
  const result = await backend.run({
    workspace,
    mode: 'plan',
    message: '整理发布步骤',
    requestId: 'request-plan-1',
  });
  assert.equal(result.structured, true);
  assert.deepEqual(JSON.parse(result.content), {
    name: 'generated',
    task: '整理发布步骤',
    steps: [],
  });
});

test('a running Neo request can be stopped', async (t) => {
  const { root, workspace, backend } = fixture();
  t.after(() => fs.rmSync(root, { recursive: true, force: true }));
  const running = backend.run({
    workspace,
    sessionId: 'ship',
    mode: 'chat',
    message: 'slow task',
    requestId: 'request-slow-1',
  });
  for (let attempt = 0; attempt < 30 && !backend.processes.has('request-slow-1'); attempt++) {
    await new Promise((resolve) => setTimeout(resolve, 10));
  }
  assert.equal(backend.cancel('request-slow-1').cancelled, true);
  const result = await running;
  assert.equal(result.cancelled, true);
  assert.equal(backend.processes.size, 0);
});

test('workspace file search ignores generated directories and ranks basename matches', async (t) => {
  const { root, workspace, backend } = fixture();
  t.after(() => fs.rmSync(root, { recursive: true, force: true }));
  fs.mkdirSync(path.join(workspace, 'src', 'core'), { recursive: true });
  fs.mkdirSync(path.join(workspace, 'node_modules', 'package'), { recursive: true });
  fs.writeFileSync(path.join(workspace, 'src', 'core', 'main.c'), 'int main(void) { return 0; }\n');
  fs.writeFileSync(path.join(workspace, 'README.md'), '# Demo\n');
  fs.writeFileSync(path.join(workspace, 'node_modules', 'package', 'main.c'), 'ignored');

  const all = await backend.workspaceFiles(workspace);
  assert.equal(all.includes('src/core/main.c'), true);
  assert.equal(all.includes('node_modules/package/main.c'), false);
  assert.equal(all.some((file) => file.startsWith('.neo/') || file.startsWith('.git/')), false);
  assert.equal((await backend.searchWorkspaceFiles(workspace, 'main'))[0], 'src/core/main.c');

  const outside = path.join(root, 'outside.txt');
  fs.writeFileSync(outside, 'secret');
  const selected = backend.relativeWorkspaceFiles(workspace, [
    path.join(workspace, 'README.md'),
    outside,
    path.join(workspace, '..', 'outside.txt'),
  ]);
  assert.deepEqual(selected, { files: ['README.md'], rejected: 2 });
});

test('Git changes expose modified and untracked files with a diff', async (t) => {
  const { root, workspace, backend } = fixture();
  t.after(() => fs.rmSync(root, { recursive: true, force: true }));
  try {
    execFileSync('git', ['--version'], { stdio: 'ignore' });
  } catch {
    t.skip('git is not installed');
    return;
  }
  fs.rmSync(path.join(workspace, '.git'), { recursive: true, force: true });
  execFileSync('git', ['init', '-q'], { cwd: workspace });
  execFileSync('git', ['config', 'user.name', 'Neo Test'], { cwd: workspace });
  execFileSync('git', ['config', 'user.email', 'neo@example.invalid'], { cwd: workspace });
  fs.mkdirSync(path.join(workspace, 'src'), { recursive: true });
  fs.writeFileSync(path.join(workspace, 'src', 'app.js'), 'const value = 1;\n');
  execFileSync('git', ['add', 'src/app.js'], { cwd: workspace });
  execFileSync('git', ['commit', '-q', '-m', 'initial'], { cwd: workspace });
  fs.writeFileSync(path.join(workspace, 'src', 'app.js'), 'const value = 2;\n');
  fs.writeFileSync(path.join(workspace, 'notes.txt'), 'untracked note\n');

  const changes = await backend.getGitChanges(workspace);
  assert.equal(changes.isRepo, true);
  assert.equal(changes.files.some((file) => file.path === 'src/app.js' && file.status === 'M'), true);
  assert.equal(changes.files.some((file) => file.path === 'notes.txt' && file.status === 'U'), true);
  assert.match(changes.diff, /-const value = 1;/);
  assert.match(changes.diff, /\+const value = 2;/);
  const nonRepo = await backend.getGitChanges(root);
  assert.equal(nonRepo.isRepo, false);
});

test('display titles are bounded and collapse whitespace', () => {
  assert.equal(cleanTitle('  # 标题\n\n正文  ', 6), '标题 正文');
  assert.equal(cleanTitle('一二三四五六七八', 4), '一二三四…');
});

test('structured Neo errors retain cause, retryability, provider code, and request id', () => {
  const doc = {
    error: {
      message: '模型服务限流（HTTP 429）',
      code: 'llm_rate_limited',
      hint: '稍后重试或降低并发。',
      retryable: true,
      http_status: 429,
      attempts: 3,
      provider_code: 'rate_limit_exceeded',
      request_id: 'req-123',
    },
  };
  const message = formatNeoError(doc, 'fallback');
  assert.match(message, /模型服务限流/);
  assert.match(message, /稍后重试/);
  assert.match(message, /可重试/);
  assert.match(message, /HTTP 429/);
  assert.match(message, /rate_limit_exceeded/);
  assert.match(message, /req-123/);
  assert.equal(friendlyFailure('', JSON.stringify(doc), 'fallback'), message);
});

test('plain stderr fallback keeps the actionable LLM error block', () => {
  const stderr = '\nneo: LLM 错误 [llm_auth] 模型服务鉴权失败（HTTP 401）\nneo: 建议: 检查 API Key\nneo: 请求 ID: req-auth\n';
  const message = friendlyFailure(stderr, '', 'failed');
  assert.match(message, /llm_auth/);
  assert.match(message, /检查 API Key/);
  assert.match(message, /req-auth/);
  assert.doesNotMatch(message, /failed$/);
});

test('desktop run rejects with the structured LLM diagnosis and records a sanitized log', async (t) => {
  const { root, workspace, backend } = fixture();
  t.after(() => fs.rmSync(root, { recursive: true, force: true }));
  await assert.rejects(
    backend.run({
      workspace,
      sessionId: 'ship',
      mode: 'chat',
      message: 'llm failure',
      requestId: 'request-llm-error',
    }),
    (error) => {
      assert.match(error.message, /模型服务限流（HTTP 429）/);
      assert.match(error.message, /稍后重试或降低并发/);
      assert.match(error.message, /rate_limit_exceeded/);
      assert.match(error.message, /req-desktop-1/);
      return true;
    },
  );
  const log = path.join(workspace, '.neo', 'logs', 'desktop-llm-errors.jsonl');
  const record = JSON.parse(fs.readFileSync(log, 'utf8').trim().split('\n').pop());
  assert.equal(record.mode, 'chat');
  assert.match(record.message, /模型服务限流/);
  assert.equal(JSON.stringify(record).includes('super-secret-value'), false);
});

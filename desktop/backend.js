'use strict';

const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { execFile, spawn } = require('node:child_process');

const SESSION_ID = /^[A-Za-z0-9_-]{1,64}$/;
const REQUEST_ID = /^[A-Za-z0-9_-]{1,96}$/;
const MAX_PROCESS_OUTPUT = 16 * 1024 * 1024;
const WORKSPACE_IGNORE = new Set([
  '.git', '.neo', 'node_modules', 'dist', 'build', 'coverage', 'target',
  '.next', '.nuxt', '.cache', '.venv', 'venv', '__pycache__',
]);
const WORKSPACE_FILE_LIMIT = 8000;

function toPosix(value) {
  return value.split(path.sep).join('/');
}

function gitCapture(cwd, args, maxBytes = 360000, timeout = 6000) {
  return new Promise((resolve) => {
    execFile('git', ['-c', 'core.quotePath=false', ...args], {
      cwd,
      encoding: 'utf8',
      maxBuffer: maxBytes,
      timeout,
      windowsHide: true,
      env: { ...process.env, GIT_OPTIONAL_LOCKS: '0', LC_ALL: 'C' },
    }, (error, stdout, stderr) => {
      const truncated = Boolean(error && error.code === 'ERR_CHILD_PROCESS_STDIO_MAXBUFFER');
      resolve({
        ok: !error || truncated,
        code: error ? error.code : 0,
        stdout: String(stdout || ''),
        stderr: String(stderr || ''),
        truncated,
      });
    });
  });
}

function statusLabel(x, y) {
  if (x === '?' && y === '?') return 'U';
  if (x === 'R') return 'R';
  if (x === 'C') return 'C';
  if (x === 'A' || y === 'A') return 'A';
  if (x === 'D' || y === 'D') return 'D';
  if (x === 'M' || y === 'M') return 'M';
  return (x + y).trim() || '?';
}

function parseGitStatus(text) {
  let branch = '';
  const files = [];
  for (const line of String(text || '').split(/\r?\n/)) {
    if (!line) continue;
    if (line.startsWith('## ')) {
      branch = line.slice(3).split('...')[0].split(' ')[0];
      continue;
    }
    if (line.length < 4) continue;
    const x = line[0];
    const y = line[1];
    let file = line.slice(3);
    if (file.includes(' -> ')) file = file.split(' -> ').pop();
    files.push({
      path: file,
      status: statusLabel(x, y),
      staged: x !== ' ' && x !== '?',
      unstaged: y !== ' ' && y !== '?',
    });
  }
  return { branch, files };
}

function assertSessionId(id) {
  if (typeof id !== 'string' || !SESSION_ID.test(id)) {
    throw new Error('会话标识无效');
  }
  return id;
}

function normalizeWorkspace(value) {
  if (typeof value !== 'string' || !value.trim()) throw new Error('工作区路径无效');
  let resolved;
  try {
    resolved = fs.realpathSync(value);
  } catch {
    throw new Error('工作区目录不存在');
  }
  if (!fs.statSync(resolved).isDirectory()) throw new Error('工作区路径不是目录');
  return resolved;
}

function cleanTitle(text, max = 48) {
  const value = String(text || '')
    .replace(/```[\s\S]*?```/g, ' ')
    .replace(/[#>*_`[\]()]/g, ' ')
    .replace(/\s+/g, ' ')
    .trim();
  if (!value) return '';
  return [...value].length > max ? `${[...value].slice(0, max).join('')}…` : value;
}

function stripComments(source) {
  let out = '';
  let quote = null;
  let escaped = false;
  let lineComment = false;
  let blockComment = false;

  for (let i = 0; i < source.length; i++) {
    const ch = source[i];
    const next = source[i + 1];
    if (lineComment) {
      if (ch === '\n') {
        lineComment = false;
        out += ch;
      }
      continue;
    }
    if (blockComment) {
      if (ch === '*' && next === '/') {
        blockComment = false;
        i++;
      } else if (ch === '\n') {
        out += ch;
      }
      continue;
    }
    if (quote) {
      out += ch;
      if (escaped) {
        escaped = false;
      } else if (ch === '\\') {
        escaped = true;
      } else if (ch === quote) {
        quote = null;
      }
      continue;
    }
    if (ch === '"' || ch === "'") {
      quote = ch;
      out += ch;
    } else if (ch === '/' && next === '/') {
      lineComment = true;
      i++;
    } else if (ch === '/' && next === '*') {
      blockComment = true;
      i++;
    } else {
      out += ch;
    }
  }
  return out;
}

function objectBlock(source, key) {
  const pattern = new RegExp(`(?:^|[,{\\s])(?:"?${key}"?)\\s*:\\s*\\{`, 'm');
  const match = pattern.exec(source);
  if (!match) return '';
  const start = source.indexOf('{', match.index);
  let depth = 0;
  let quote = null;
  let escaped = false;

  for (let i = start; i < source.length; i++) {
    const ch = source[i];
    if (quote) {
      if (escaped) escaped = false;
      else if (ch === '\\') escaped = true;
      else if (ch === quote) quote = null;
      continue;
    }
    if (ch === '"' || ch === "'") {
      quote = ch;
    } else if (ch === '{') {
      depth++;
    } else if (ch === '}') {
      depth--;
      if (depth === 0) return source.slice(start, i + 1);
    }
  }
  return '';
}

function stringField(block, key) {
  const pattern = new RegExp(
    `(?:^|[,{\\s])"?'?${key}'?"?\\s*:\\s*(?:"((?:\\\\.|[^"])*)"|'((?:\\\\.|[^'])*)')`,
    'm',
  );
  const match = pattern.exec(block);
  if (!match) return '';
  const raw = match[1] !== undefined ? match[1] : match[2];
  return raw
    .replace(/\\"/g, '"')
    .replace(/\\'/g, "'")
    .replace(/\\\\/g, '\\');
}

function modelSummary(configPath, env) {
  let parsed = { name: '', provider: '', configured: false };
  try {
    const text = stripComments(fs.readFileSync(configPath, 'utf8'));
    const block = objectBlock(text, 'model');
    if (block) {
      parsed.name = stringField(block, 'name');
      parsed.provider = stringField(block, 'provider');
      const key = stringField(block, 'api_key');
      parsed.configured = Boolean(key && !/^(?:your[_-]|replace|changeme)/i.test(key));
    }
  } catch {
    // 配置存在但无法解析时，界面仍可启动；真正的错误由 neo 子进程报告。
  }
  if (env.NEO_API_KEY) parsed.configured = Boolean(env.NEO_API_KEY.trim());
  return {
    name: env.NEO_MODEL || parsed.name || '未配置',
    provider: parsed.provider || (env.NEO_MODEL ? '环境变量' : ''),
    keyConfigured: parsed.configured,
  };
}

function gitBranch(workspace) {
  try {
    let gitDir = path.join(workspace, '.git');
    const stat = fs.statSync(gitDir);
    if (stat.isFile()) {
      const pointer = fs.readFileSync(gitDir, 'utf8').trim();
      if (!pointer.startsWith('gitdir:')) return '';
      gitDir = path.resolve(workspace, pointer.slice(7).trim());
    }
    const head = fs.readFileSync(path.join(gitDir, 'HEAD'), 'utf8').trim();
    if (head.startsWith('ref: refs/heads/')) return head.slice('ref: refs/heads/'.length);
    return /^[0-9a-f]{7,64}$/i.test(head) ? head.slice(0, 8) : '';
  } catch {
    return '';
  }
}

function formatNeoError(doc, fallback) {
  const error = doc && doc.error ? doc.error : doc;
  if (!error || typeof error !== 'object' || typeof error.message !== 'string') return '';
  const parts = [error.message];
  if (error.hint && error.hint !== error.message) parts.push(`建议：${error.hint}`);
  const meta = [];
  if (error.retryable) meta.push('可重试');
  if (Number.isFinite(error.http_status) && error.http_status > 0) meta.push(`HTTP ${error.http_status}`);
  if (Number.isFinite(error.attempts) && error.attempts > 0) meta.push(`尝试 ${error.attempts} 次`);
  if (error.provider_code) meta.push(`上游码 ${error.provider_code}`);
  if (error.request_id) meta.push(`请求 ID ${error.request_id}`);
  if (meta.length) parts.push(`[${meta.join(' · ')}]`);
  return parts.join(' · ').slice(0, 1400) || fallback || 'Neo 请求失败';
}

function friendlyFailure(stderr, stdout, fallback) {
  try {
    const doc = JSON.parse(stdout.trim());
    const formatted = formatNeoError(doc, fallback);
    if (formatted) return formatted;
  } catch {
    // 非 JSON 输出按普通进程错误处理。
  }
  const lines = String(stderr || '')
    .replace(/\x1b\[[0-9;]*m/g, '')
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter(Boolean);
  const start = lines.map((line) => /^neo:\s*LLM 错误/i.test(line)).lastIndexOf(true);
  const selected = start >= 0 ? lines.slice(start, start + 4) : lines.slice(-4);
  const text = selected.join(' · ').replace(/^neo:\s*/i, '');
  return text.slice(0, 800) || fallback;
}

function killedBySignal(signal) {
  return signal === 'SIGTERM' || signal === 'SIGKILL' || signal === 'SIGINT';
}

class NeoBackend {
  constructor(options = {}) {
    this.repoRoot = normalizeWorkspace(options.repoRoot || path.resolve(__dirname, '..'));
    this.env = { ...process.env, ...(options.env || {}) };
    const binary = this.env.NEO_BINARY || path.join(this.repoRoot, 'neo');
    this.neoPath = path.resolve(this.repoRoot, binary);
    const configured = this.env.NEO_CONFIG || path.join('config', 'config.json5');
    this.configPath = path.resolve(this.repoRoot, configured);
    this.spawnImpl = options.spawnImpl || spawn;
    this.version = options.version || '0.1.0';
    this.processes = new Map();
    this.fileCache = new Map();
    this.profileEnv = null;
  }

  setProfileEnv(resolver) {
    this.profileEnv = typeof resolver === 'function' ? resolver : null;
  }

  runEnv(workspace) {
    const extra = this.profileEnv ? this.profileEnv(workspace) || {} : {};
    return { ...this.env, ...extra, NEO_HOME: this.env.NEO_HOME || this.repoRoot };
  }

  runtimeSummary(workspace) {
    const ws = normalizeWorkspace(workspace);
    let binaryReady = false;
    try {
      fs.accessSync(this.neoPath, fs.constants.X_OK);
      binaryReady = true;
    } catch {
      binaryReady = false;
    }
    const configReady = fs.existsSync(this.configPath) && fs.statSync(this.configPath).isFile();
    return {
      ready: binaryReady && configReady,
      binary: { ready: binaryReady, path: this.neoPath },
      config: { ready: configReady, path: this.configPath },
      model: modelSummary(this.configPath, this.runEnv(ws)),
      workspace: {
        path: ws,
        name: path.basename(ws) || ws,
        branch: gitBranch(ws),
      },
      platform: process.platform,
      version: this.version,
    };
  }

  listSessions(workspace) {
    const ws = normalizeWorkspace(workspace);
    const dir = path.join(ws, '.neo', 'sessions');
    let entries;
    try {
      entries = fs.readdirSync(dir, { withFileTypes: true });
    } catch (error) {
      if (error.code === 'ENOENT') return [];
      throw new Error('无法读取当前工作区的会话');
    }

    const sessions = [];
    for (const entry of entries) {
      if (!entry.isFile() || !entry.name.endsWith('.json')) continue;
      const id = entry.name.slice(0, -5);
      if (!SESSION_ID.test(id)) continue;
      try {
        const file = path.join(dir, entry.name);
        const doc = JSON.parse(fs.readFileSync(file, 'utf8'));
        const messages = Array.isArray(doc.messages)
          ? doc.messages.filter((item) => item && (item.role === 'user' || item.role === 'assistant'))
          : [];
        const firstUser = messages.find((item) => item.role === 'user');
        const lastAssistant = [...messages].reverse().find((item) => item.role === 'assistant');
        sessions.push({
          id,
          title: cleanTitle(firstUser && firstUser.content) || '未命名会话',
          preview: cleanTitle(lastAssistant && lastAssistant.content, 80),
          messageCount: messages.length,
          turnCount: Math.floor(messages.length / 2),
          updatedAt: fs.statSync(file).mtime.toISOString(),
        });
      } catch {
        // 一个损坏的会话文件不应让整个列表不可用。
      }
    }
    return sessions.sort((a, b) => b.updatedAt.localeCompare(a.updatedAt));
  }

  readSession(workspace, id) {
    const ws = normalizeWorkspace(workspace);
    assertSessionId(id);
    const file = path.join(ws, '.neo', 'sessions', `${id}.json`);
    try {
      const doc = JSON.parse(fs.readFileSync(file, 'utf8'));
      const messages = Array.isArray(doc.messages)
        ? doc.messages
            .filter((item) => item && (item.role === 'user' || item.role === 'assistant'))
            .map((item) => ({
              role: item.role,
              // 会话文件里附带的工具摘要只给下一轮模型看，界面仍显示原来的回复。
              content: String(item.content || '').replace(/\n\n\[tool results from this turn\]\n[\s\S]*$/, ''),
            }))
        : [];
      return { id, messages };
    } catch (error) {
      if (error.code === 'ENOENT') return { id, messages: [] };
      throw new Error('无法读取该会话');
    }
  }

  deleteSession(workspace, id) {
    const ws = normalizeWorkspace(workspace);
    assertSessionId(id);
    const file = path.join(ws, '.neo', 'sessions', `${id}.json`);
    try {
      fs.unlinkSync(file);
    } catch (error) {
      if (error.code !== 'ENOENT') throw new Error('无法删除该会话');
    }
    return { ok: true };
  }

  createSessionId(workspace) {
    const ws = normalizeWorkspace(workspace);
    const now = new Date();
    const pad = (value) => String(value).padStart(2, '0');
    const stamp = `${now.getFullYear()}${pad(now.getMonth() + 1)}${pad(now.getDate())}-${pad(now.getHours())}${pad(now.getMinutes())}${pad(now.getSeconds())}`;
    const dir = path.join(ws, '.neo', 'sessions');
    for (let suffix = 0; suffix < 100; suffix++) {
      const candidate = `thread-${stamp}${suffix ? `-${suffix}` : ''}`;
      if (!fs.existsSync(path.join(dir, `${candidate}.json`))) return { id: candidate };
    }
    return { id: `thread-${Date.now()}` };
  }

  async workspaceFiles(workspace) {
    const ws = normalizeWorkspace(workspace);
    const cached = this.fileCache.get(ws);
    if (cached && Date.now() - cached.at < 15000) return cached.files;

    const files = [];
    const queue = [{ dir: ws, relative: '', depth: 0 }];
    let truncated = false;
    while (queue.length && files.length < WORKSPACE_FILE_LIMIT) {
      const current = queue.shift();
      let entries;
      try {
        entries = await fs.promises.readdir(current.dir, { withFileTypes: true });
      } catch {
        continue;
      }
      entries.sort((a, b) => a.name.localeCompare(b.name));
      for (const entry of entries) {
        if (files.length >= WORKSPACE_FILE_LIMIT) {
          truncated = true;
          break;
        }
        const relative = current.relative ? `${current.relative}/${entry.name}` : entry.name;
        if (entry.isDirectory()) {
          if (current.depth >= 7 || WORKSPACE_IGNORE.has(entry.name)) continue;
          queue.push({ dir: path.join(current.dir, entry.name), relative, depth: current.depth + 1 });
        } else if (entry.isFile()) {
          files.push(relative);
        }
      }
    }
    files.sort((a, b) => a.localeCompare(b));
    this.fileCache.set(ws, { at: Date.now(), files, truncated });
    return files;
  }

  async searchWorkspaceFiles(workspace, query) {
    const files = await this.workspaceFiles(workspace);
    const normalized = String(query || '').trim().toLocaleLowerCase();
    if (!normalized) return files.slice(0, 60);
    const tokens = normalized.split(/\s+/).filter(Boolean);
    const ranked = [];
    for (const file of files) {
      const lower = file.toLocaleLowerCase();
      if (!tokens.every((token) => lower.includes(token))) continue;
      const base = lower.split('/').pop();
      let score = 10;
      if (base === normalized) score = 1000;
      else if (base.startsWith(normalized)) score = 600;
      else if (base.includes(normalized)) score = 350;
      else if (lower.startsWith(normalized)) score = 250;
      else if (lower.includes(normalized)) score = 100;
      score -= file.split('/').length;
      ranked.push({ file, score });
    }
    ranked.sort((a, b) => b.score - a.score || a.file.localeCompare(b.file));
    return ranked.slice(0, 60).map((item) => item.file);
  }

  relativeWorkspaceFiles(workspace, selectedPaths) {
    const ws = normalizeWorkspace(workspace);
    const files = [];
    let rejected = 0;
    for (const selected of selectedPaths || []) {
      try {
        const resolved = fs.realpathSync(selected);
        if (!fs.statSync(resolved).isFile()) throw new Error('not a file');
        const relative = path.relative(ws, resolved);
        if (!relative || relative.startsWith('..') || path.isAbsolute(relative)) throw new Error('outside workspace');
        const value = toPosix(relative);
        if (!files.includes(value)) files.push(value);
      } catch {
        rejected++;
      }
    }
    return { files, rejected };
  }

  async getGitChanges(workspace) {
    const ws = normalizeWorkspace(workspace);
    const probe = await gitCapture(ws, ['rev-parse', '--is-inside-work-tree'], 4096, 3000);
    if (!probe.ok || probe.stdout.trim() !== 'true') {
      return {
        isRepo: false,
        reason: probe.code === 'ENOENT' ? 'git_unavailable' : 'not_repository',
        branch: '',
        files: [],
        diff: '',
        truncated: false,
      };
    }

    const [status, staged, unstaged] = await Promise.all([
      gitCapture(ws, ['status', '--porcelain=v1', '--branch', '--untracked-files=normal'], 360000),
      gitCapture(ws, ['diff', '--cached', '--no-ext-diff', '--no-color', '--unified=3', '--', '.'], 360000),
      gitCapture(ws, ['diff', '--no-ext-diff', '--no-color', '--unified=3', '--', '.'], 360000),
    ]);
    const parsed = parseGitStatus(status.stdout);
    const sections = [];
    if (staged.stdout.trim()) sections.push(`── STAGED ──\n${staged.stdout.trimEnd()}`);
    if (unstaged.stdout.trim()) sections.push(`── UNSTAGED ──\n${unstaged.stdout.trimEnd()}`);
    let diff = sections.join('\n\n');
    let truncated = status.truncated || staged.truncated || unstaged.truncated;
    if (diff.length > 720000) {
      diff = diff.slice(0, 720000);
      truncated = true;
    }
    if (truncated) diff += '\n\n… 改动输出过大，仅显示前一部分。';
    return {
      isRepo: true,
      reason: '',
      branch: parsed.branch || gitBranch(ws),
      files: parsed.files,
      diff,
      truncated,
    };
  }

  run(request) {
    const workspace = normalizeWorkspace(request && request.workspace);
    const mode = request.mode || 'chat';
    if (!['chat', 'plan', 'run'].includes(mode)) throw new Error('不支持的任务模式');
    const message = typeof request.message === 'string' ? request.message.trim() : '';
    if (!message) throw new Error('请输入任务内容');
    if (message.length > 100000) throw new Error('任务内容过长，请拆分为多次请求');

    const requestId = request.requestId;
    if (typeof requestId !== 'string' || !REQUEST_ID.test(requestId)) throw new Error('请求标识无效');
    if (this.processes.has(requestId)) throw new Error('请求正在运行');
    if (!fs.existsSync(this.neoPath)) throw new Error('还没有构建 Neo，请先在仓库根目录运行 make');
    if (!fs.existsSync(this.configPath)) throw new Error('还没有 Neo 配置，请先准备 config/config.json5');

    let sessionId = null;
    const args = ['-c', this.configPath];
    if (mode === 'chat') {
      sessionId = assertSessionId(request.sessionId);
      args.push('-j', '-S', sessionId);
      if (typeof request.role === 'string' && request.role.trim()) args.push('--role', request.role.trim());
    } else {
      args.push(mode);
    }
    // 未知 '-' 开头参数会被 CLI 当成选项；补一个空格让正文完整送达模型。
    args.push(message.startsWith('-') ? ` ${message}` : message);

    return new Promise((resolve, reject) => {
      const startedAt = Date.now();
      let stdout = '';
      let stderr = '';
      let settled = false;
      let cancelled = false;
      let overflow = false;
      let child;

      try {
        child = this.spawnImpl(this.neoPath, args, {
          cwd: workspace,
          env: this.runEnv(workspace),
          detached: process.platform !== 'win32',
          windowsHide: true,
          stdio: ['ignore', 'pipe', 'pipe'],
        });
      } catch (error) {
        reject(new Error(`无法启动 Neo：${error.message}`));
        return;
      }

      const entry = { child, cancelled: false };
      this.processes.set(requestId, entry);
      const finish = (callback) => {
        if (settled) return;
        settled = true;
        this.processes.delete(requestId);
        callback();
      };
      const terminate = () => {
        if (!child.pid) return;
        try {
          if (process.platform !== 'win32') process.kill(-child.pid, 'SIGTERM');
          else child.kill('SIGTERM');
        } catch {
          try { child.kill('SIGTERM'); } catch { /* 进程已经退出 */ }
        }
      };
      const consume = (chunk, which) => {
        const next = chunk.toString('utf8');
        if (which === 'stdout') stdout += next;
        else stderr += next;
        if (stdout.length + stderr.length > MAX_PROCESS_OUTPUT) {
          overflow = true;
          terminate();
        }
      };
      child.stdout.on('data', (chunk) => consume(chunk, 'stdout'));
      child.stderr.on('data', (chunk) => consume(chunk, 'stderr'));
      child.on('error', (error) => {
        finish(() => reject(new Error(`无法启动 Neo：${error.message}`)));
      });
      child.on('close', (code, signal) => {
        finish(() => {
          if (cancelled) {
            resolve({ ok: false, cancelled: true, mode, requestId, durationMs: Date.now() - startedAt });
            return;
          }
          if (overflow) {
            reject(new Error('Neo 输出超过 16 MB，任务已停止'));
            return;
          }
          if (code !== 0) {
            const reason = code === null && killedBySignal(signal) ? '任务已停止' : 'Neo 请求失败';
            const message = friendlyFailure(stderr, stdout, reason);
            this.recordFailure(workspace, {
              at: new Date().toISOString(),
              mode,
              requestId,
              sessionId,
              durationMs: Date.now() - startedAt,
              message,
            });
            reject(new Error(message));
            return;
          }
          try {
            resolve(this.parseResult({ mode, stdout, stderr, requestId, startedAt, sessionId }));
          } catch (error) {
            reject(error);
          }
        });
      });

      // 取消方法直接改这个对象，避免与 IPC 之间持有可变 Promise 状态。
      entry.stop = () => {
        entry.cancelled = true;
        cancelled = true;
        terminate();
      };
    });
  }

  parseResult({ mode, stdout, stderr, requestId, startedAt, sessionId }) {
    const clean = stdout.trim();
    const diagnostics = stderr.trim().slice(0, 12000);
    if (mode === 'chat') {
      let doc;
      try {
        doc = JSON.parse(clean);
      } catch {
        throw new Error('Neo 返回了无法识别的 JSON');
      }
      if (doc.error) throw new Error(formatNeoError(doc, 'Neo 请求失败'));
      const choice = doc.choices && doc.choices[0];
      const content = choice && choice.message && choice.message.content;
      return {
        ok: true,
        mode,
        requestId,
        sessionId: doc.neo && doc.neo.session || sessionId,
        content: typeof content === 'string' ? content : '',
        model: doc.model || '',
        tools: doc.neo && Array.isArray(doc.neo.tools) ? doc.neo.tools.map(String) : [],
        diagnostics,
        durationMs: Date.now() - startedAt,
      };
    }

    let content = clean;
    let isStructured = false;
    try {
      content = JSON.stringify(JSON.parse(clean), null, 2);
      isStructured = true;
    } catch {
      // 执行结果可能是普通文本或 Markdown。
    }
    if (!content) content = mode === 'plan' ? 'Neo 没有返回计划内容。' : '任务已结束，没有文本输出。';
    return {
      ok: true,
      mode,
      requestId,
      content,
      structured: isStructured,
      diagnostics,
      durationMs: Date.now() - startedAt,
    };
  }

  cancel(requestId) {
    const entry = this.processes.get(requestId);
    if (!entry || typeof entry.stop !== 'function') return { cancelled: false };
    entry.stop();
    return { cancelled: true };
  }

  recordFailure(workspace, record) {
    try {
      const dir = path.join(workspace, '.neo', 'logs');
      fs.mkdirSync(dir, { recursive: true });
      fs.appendFileSync(path.join(dir, 'desktop-llm-errors.jsonl'), `${JSON.stringify(record)}\n`, { mode: 0o600 });
    } catch {
      // 诊断日志是辅助信息，不能覆盖原请求错误。
    }
  }

  dispose() {
    for (const entry of this.processes.values()) {
      if (typeof entry.stop === 'function') entry.stop();
    }
    this.processes.clear();
  }
}

module.exports = {
  NeoBackend,
  assertSessionId,
  cleanTitle,
  formatNeoError,
  friendlyFailure,
  modelSummary,
  normalizeWorkspace,
  stripComments,
};

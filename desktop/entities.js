'use strict';

/*
 * 本地实体运行时：把一次目标执行物化为可恢复的 Agent 实体与 DAG run。
 * Neo 仍负责规划、能力调用和 Policy；这里只消费结构化事件、保存证据并发出快照。
 */
const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');
const { spawn } = require('node:child_process');
const { StringDecoder } = require('node:string_decoder');
const { cleanTitle, normalizeWorkspace } = require('./backend');

const ENTITY_ID = /^entity-[A-Za-z0-9_-]{1,80}$/;
const MAX_RESULT = 512000;
const MAX_EVENTS = 500;

function compactTime(date = new Date()) {
  const pad = (value) => String(value).padStart(2, '0');
  return `${date.getFullYear()}${pad(date.getMonth() + 1)}${pad(date.getDate())}-${pad(date.getHours())}${pad(date.getMinutes())}${pad(date.getSeconds())}`;
}

function suffix() {
  return crypto.randomBytes(3).toString('hex');
}

function stripAnsi(value) {
  return String(value || '').replace(/\x1b\[[0-9;]*m/g, '');
}

function writeJson(file, value) {
  fs.mkdirSync(path.dirname(file), { recursive: true });
  const temp = `${file}.tmp`;
  fs.writeFileSync(temp, `${JSON.stringify(value, null, 2)}\n`, { mode: 0o600 });
  fs.renameSync(temp, file);
}

function copy(value) {
  return JSON.parse(JSON.stringify(value));
}

function statusSummary(state) {
  const nodes = state.run && Array.isArray(state.run.nodes) ? state.run.nodes : [];
  return {
    id: state.id,
    title: state.title,
    goal: state.goal,
    workspace: state.workspace,
    status: state.status,
    createdAt: state.createdAt,
    updatedAt: state.updatedAt,
    currentRunId: state.currentRunId,
    nodeCount: nodes.length,
    completedCount: nodes.filter((node) => node.status === 'done').length,
    activeCount: nodes.filter((node) => node.status === 'running' || node.status === 'waiting').length,
    pendingApproval: Boolean(state.pendingApproval),
  };
}

function stepTitle(step) {
  if (!step || typeof step !== 'object') return '步骤';
  const id = String(step.id || 'step');
  if (step.type === 'tool' && step.tool) return id;
  return id;
}

function stepDetail(step) {
  if (!step || typeof step !== 'object') return '';
  if (step.type === 'tool') {
    const target = step.args && (step.args.path || step.args.query || step.args.command);
    return target ? `调用 ${step.tool || 'tool'} · ${String(target).slice(0, 120)}` : `调用 ${step.tool || 'tool'}`;
  }
  if (step.type === 'llm') return String(step.prompt || '模型推理步骤').slice(0, 220);
  if (step.type === 'route') return String(step.on || step.match || '按上一步输出选择分支').slice(0, 180);
  if (step.type === 'loop') return `迭代 ${Array.isArray(step.over) ? step.over.join(', ') : '上游步骤'}`;
  return '';
}

function friendlyProcessError(text) {
  const lines = stripAnsi(text)
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter((line) => line && !line.startsWith('{') && !/^\[\d+\]/.test(line))
    .slice(-5);
  return (lines.join(' ').replace(/^neo:\s*/i, '') || '实体运行失败').slice(0, 900);
}

class EntityRuntime {
  constructor(options = {}) {
    this.repoRoot = normalizeWorkspace(options.repoRoot);
    this.neoPath = options.neoPath;
    this.configPath = options.configPath;
    this.env = { ...process.env, ...(options.env || {}) };
    this.spawnImpl = options.spawnImpl || spawn;
    this.profileEnv = typeof options.profileEnv === 'function' ? options.profileEnv : null;
    this.emit = options.emit || (() => {});
    this.processes = new Map();
    this.sequence = 0;
  }

  entitiesDir(workspace) {
    return path.join(normalizeWorkspace(workspace), '.neo', 'entities');
  }

  entityDir(workspace, id) {
    if (typeof id !== 'string' || !ENTITY_ID.test(id)) throw new Error('实体标识无效');
    return path.join(this.entitiesDir(workspace), id);
  }

  statePath(workspace, id) {
    return path.join(this.entityDir(workspace, id), 'state.json');
  }

  processKey(workspace, id) {
    return `${normalizeWorkspace(workspace)}\n${id}`;
  }

  list(workspace) {
    const dir = this.entitiesDir(workspace);
    let entries;
    try {
      entries = fs.readdirSync(dir, { withFileTypes: true });
    } catch (error) {
      if (error.code === 'ENOENT') return [];
      throw new Error('无法读取 Agent 实体');
    }
    const entities = [];
    for (const entry of entries) {
      if (!entry.isDirectory() || !ENTITY_ID.test(entry.name)) continue;
      try {
        const state = this.load(workspace, entry.name);
        this.recoverStale(state);
        entities.push(statusSummary(state));
      } catch {
        // 单个损坏的实体不影响其他实体。
      }
    }
    return entities.sort((a, b) => b.updatedAt.localeCompare(a.updatedAt));
  }

  load(workspace, id) {
    const file = this.statePath(workspace, id);
    let state;
    try {
      state = JSON.parse(fs.readFileSync(file, 'utf8'));
    } catch (error) {
      if (error.code === 'ENOENT') throw new Error('Agent 实体不存在');
      throw new Error('无法读取 Agent 实体状态');
    }
    if (!state || state.id !== id || !state.goal) throw new Error('Agent 实体状态损坏');
    state.workspace = normalizeWorkspace(workspace);
    state.runIds = Array.isArray(state.runIds) ? state.runIds : [];
    return state;
  }

  save(state) {
    state.updatedAt = new Date().toISOString();
    writeJson(this.statePath(state.workspace, state.id), state);
  }

  recoverStale(state) {
    if (!['running', 'paused'].includes(state.status)) return;
    if (this.processes.has(this.processKey(state.workspace, state.id))) return;
    state.status = 'interrupted';
    state.pendingApproval = null;
    if (state.run) {
      state.run.finishedAt = state.run.finishedAt || new Date().toISOString();
      state.run.error = 'Neo 桌面进程已退出，本次运行未继续。';
      for (const node of state.run.nodes || []) {
        if (['running', 'waiting'].includes(node.status)) node.status = 'interrupted';
        else if (node.status === 'queued') node.status = 'cancelled';
      }
    }
    this.save(state);
  }

  get(workspace, id) {
    const state = this.load(workspace, id);
    this.recoverStale(state);
    return copy(state);
  }

  create(workspace, goal) {
    const ws = normalizeWorkspace(workspace);
    const text = String(goal || '').trim();
    if (!text) throw new Error('请输入实体目标');
    if (text.length > 20000) throw new Error('实体目标过长');
    let id;
    for (let attempt = 0; attempt < 20; attempt++) {
      id = `entity-${compactTime()}-${suffix()}`;
      if (!fs.existsSync(path.join(this.entitiesDir(ws), id))) break;
    }
    const now = new Date().toISOString();
    const state = {
      version: 1,
      id,
      title: cleanTitle(text, 56),
      goal: text,
      workspace: ws,
      status: 'idle',
      createdAt: now,
      updatedAt: now,
      currentRunId: null,
      runIds: [],
      run: null,
      pendingApproval: null,
    };
    fs.mkdirSync(this.entityDir(ws, id), { recursive: true });
    this.save(state);
    return state;
  }

  remove(workspace, id) {
    const ws = normalizeWorkspace(workspace);
    if (this.processes.has(this.processKey(ws, id))) throw new Error('实体仍在运行，请先停止');
    fs.rmSync(this.entityDir(ws, id), { recursive: true, force: true });
    return { ok: true };
  }

  start(request = {}) {
    const workspace = normalizeWorkspace(request.workspace);
    let state = request.entityId ? this.load(workspace, request.entityId) : this.create(workspace, request.goal);
    this.recoverStale(state);
    if (['running', 'paused'].includes(state.status)) throw new Error('该实体正在运行');
    const runId = `run-${compactTime()}-${suffix()}`;
    const runDir = path.join(this.entityDir(workspace, state.id), 'runs', runId);
    fs.mkdirSync(runDir, { recursive: true });
    const now = new Date().toISOString();
    state.status = 'running';
    state.currentRunId = runId;
    state.pendingApproval = null;
    state.runIds = [runId, ...(state.runIds || [])].slice(0, 30);
    state.run = {
      id: runId,
      status: 'running',
      startedAt: now,
      finishedAt: null,
      dagName: '',
      planFile: path.join(runDir, 'dag.json'),
      resultFile: path.join(runDir, 'result.md'),
      nodes: [{
        id: '__plan__',
        title: '规划并校验 DAG',
        kind: 'plan',
        tool: '',
        status: 'running',
        dependsOn: [],
        detail: 'Neo 正在把实体目标物化为可执行 DAG。',
        startedAt: now,
        finishedAt: null,
        durationMs: null,
        retries: 0,
        activities: [],
      }],
      events: [],
      result: '',
      error: '',
    };
    this.addEvent(state, { type: 'entity.started', title: '实体开始执行', detail: '创建新的 DAG run' });
    const entry = {
      state,
      workspace,
      runDir,
      child: null,
      stdout: '',
      stderr: '',
      stderrTail: '',
      stderrBuffer: '',
      stdoutBuffer: '',
      stderrDecoder: new StringDecoder('utf8'),
      stdoutDecoder: new StringDecoder('utf8'),
      materialized: false,
      cancelled: false,
      approvalSeen: false,
      finished: false,
    };

    const args = ['-c', this.configPath, 'run', '-v', '-o', state.run.planFile,
      state.goal.startsWith('-') ? ` ${state.goal}` : state.goal];
    try {
      entry.child = this.spawnImpl(this.neoPath, args, {
        cwd: workspace,
        env: {
          ...this.env,
          ...(this.profileEnv ? this.profileEnv(workspace) || {} : {}),
          NEO_HOME: this.env.NEO_HOME || this.repoRoot,
          NEO_EVENTS: '1',
          NEO_EVENTS_PATH: '',
        },
        detached: process.platform !== 'win32',
        windowsHide: true,
        stdio: ['pipe', 'pipe', 'pipe'],
      });
    } catch (error) {
      this.finish(entry, null, null, error);
      return copy(state);
    }
    this.processes.set(this.processKey(workspace, state.id), entry);
    this.saveAndPublish(state);
    this.attach(entry);
    return copy(state);
  }

  attach(entry) {
    const child = entry.child;
    child.stdout.on('data', (chunk) => {
      entry.stdout += entry.stdoutDecoder.write(chunk);
      if (entry.stdout.length > MAX_RESULT * 2) entry.stdout = entry.stdout.slice(-MAX_RESULT);
    });
    child.stderr.on('data', (chunk) => {
      const raw = entry.stderrDecoder.write(chunk);
      entry.stderr = `${entry.stderr}${raw}`.slice(-1000000);
      entry.stderrTail = `${entry.stderrTail}${raw}`.slice(-16000);
      entry.stderrBuffer += raw;
      const lines = entry.stderrBuffer.split(/\r?\n/);
      entry.stderrBuffer = lines.pop() || '';
      for (const line of lines) this.consumeStderr(entry, line);
      // 同一块 stderr 往往同时带 step_start 与无换行的审批提示；先消费行事件，再进入等待态。
      this.scanApproval(entry);
      if (entry.stderrBuffer.length > 8000) {
        this.consumeStderr(entry, entry.stderrBuffer);
        entry.stderrBuffer = '';
      }
    });
    child.on('error', (error) => this.finish(entry, null, null, error));
    child.on('close', (code, signal) => {
      entry.stdout += entry.stdoutDecoder.end();
      entry.stderr += entry.stderrDecoder.end();
      if (entry.stderrBuffer.trim()) this.consumeStderr(entry, entry.stderrBuffer);
      this.finish(entry, code, signal, null);
    });
  }

  consumeStderr(entry, line) {
    const clean = stripAnsi(line).trim();
    if (!clean) return;
    if (clean.startsWith('{')) {
      try {
        this.consumeEvent(entry, JSON.parse(clean));
        return;
      } catch {
        // 非事件 JSON 时继续按可读 stderr 处理。
      }
    }
    const validated = /validated DAG '([^']+)' \((\d+) steps\)/.exec(clean);
    if (validated) {
      entry.state.run.dagName = validated[1];
      this.materializePlan(entry);
      return;
    }
    const retry = /neo: DAG:[^:]+ step:([^:]+): retry attempt (\d+)\/(\d+)/.exec(clean);
    if (retry) {
      const node = this.node(entry.state, retry[1]);
      if (node) {
        node.retries = Math.max(node.retries || 0, Number(retry[2]) - 1);
        this.addEvent(entry.state, { type: 'node.retry', nodeId: node.id, title: `${node.title} 正在重试`, detail: `第 ${retry[2]} 次尝试` });
        this.saveAndPublish(entry.state);
      }
    }
  }

  consumeEvent(entry, event) {
    const state = entry.state;
    if (!event || typeof event.name !== 'string') return;
    if (event.name === 'dag_materialized') {
      this.materializePlan(entry);
    } else if (event.name === 'dag_step_start') {
      this.materializePlan(entry);
      this.nodeStarted(entry, event.step, event.step_type, event.tool);
    } else if (event.name === 'dag_step_end') {
      this.nodeEnded(entry, event.step, event.ok, event.ms, event.step_type, event.tool);
    } else if (event.name === 'dag_step_skip') {
      const node = this.node(state, event.step);
      if (node && !['done', 'failed'].includes(node.status)) {
        node.status = 'skipped';
        node.finishedAt = new Date().toISOString();
        this.addEvent(state, { type: 'node.skipped', nodeId: node.id, title: `${node.title} 已跳过`, detail: '分支未命中或检查点已恢复' });
        this.saveAndPublish(state);
      }
    } else if (event.name === 'tool_call') {
      this.toolStarted(entry, String(event.detail || 'tool'));
    } else if (event.name === 'tool_result') {
      this.toolFinished(entry, String(event.detail || 'tool'), Boolean(event.ok), event.ms);
    } else if (event.name === 'error') {
      this.addEvent(state, { type: 'runtime.error', title: 'Neo 报告错误', detail: String(event.detail || '').slice(0, 220), tone: 'error' });
      this.saveAndPublish(state);
    }
  }

  materializePlan(entry) {
    if (entry.materialized) return;
    const file = entry.state.run.planFile;
    let doc;
    try {
      doc = JSON.parse(fs.readFileSync(file, 'utf8'));
    } catch {
      return;
    }
    let dag = doc;
    if (Array.isArray(doc.dags) && doc.dags.length) {
      dag = doc.dags.find((item) => item.name === entry.state.run.dagName) || doc.dags[0];
    }
    const steps = dag && Array.isArray(dag.steps) ? dag.steps : [];
    entry.materialized = true;
    entry.state.run.dagName = entry.state.run.dagName || dag.name || 'generated';
    if (doc.plan && typeof doc.plan === 'object') {
      const contract = doc.plan;
      entry.state.run.plan = {
        planId: String(contract.plan_id || contract.planId || ''),
        parentPlanId: contract.parent_plan_id ? String(contract.parent_plan_id) : null,
        promptVersion: String(contract.prompt_version || contract.promptVersion || ''),
        objective: String(contract.objective || ''),
        constraints: Array.isArray(contract.constraints) ? contract.constraints.map(String).slice(0, 12) : [],
        assumptions: Array.isArray(contract.assumptions) ? contract.assumptions.map(String).slice(0, 12) : [],
        acceptance: Array.isArray(contract.acceptance) ? contract.acceptance.map(String).slice(0, 12) : [],
        budget: contract.budget && typeof contract.budget === 'object' ? contract.budget : null,
      };
    }
    const planning = this.node(entry.state, '__plan__');
    if (planning) {
      planning.status = 'done';
      planning.finishedAt = new Date().toISOString();
      planning.durationMs = Math.max(0, Date.parse(planning.finishedAt) - Date.parse(planning.startedAt || planning.finishedAt));
      planning.detail = `已生成 ${steps.length} 个 DAG 节点`;
    }
    const old = new Map(entry.state.run.nodes.map((node) => [node.id, node]));
    const nodes = entry.state.run.nodes.filter((node) => node.id === '__plan__');
    for (const step of steps) {
      const id = String(step.id || `step-${nodes.length}`);
      const prior = old.get(id);
      const dependencies = Array.isArray(step.depends_on) ? step.depends_on.map(String) : [];
      nodes.push({
        id,
        title: stepTitle(step),
        kind: String(step.type || 'llm'),
        tool: step.type === 'tool' && step.tool ? String(step.tool) : '',
        status: prior ? prior.status : 'queued',
        dependsOn: ['__plan__', ...dependencies.filter((value) => value !== '__plan__')],
        detail: stepDetail(step),
        startedAt: prior ? prior.startedAt : null,
        finishedAt: prior ? prior.finishedAt : null,
        durationMs: prior ? prior.durationMs : null,
        retries: prior ? prior.retries || 0 : 0,
        activities: prior ? prior.activities || [] : [],
      });
    }
    // 没有依赖声明的节点在运行时立即成为就绪节点，界面用 __plan__ 保持从规划到执行的拓扑。
    entry.state.run.nodes = nodes;
    this.addEvent(entry.state, {
      type: 'dag.materialized',
      title: `DAG “${entry.state.run.dagName}” 已物化`,
      detail: `${nodes.length - 1} 个节点，已通过 Neo 校验`,
    });
    this.saveAndPublish(entry.state);
  }

  node(state, id) {
    return state.run && state.run.nodes.find((item) => item.id === id);
  }

  ensureNode(entry, id, type, tool) {
    let node = this.node(entry.state, id);
    if (node) return node;
    node = {
      id,
      title: id,
      kind: type || 'step',
      tool: tool || '',
      status: 'queued',
      dependsOn: ['__plan__'],
      detail: tool ? `调用 ${tool}` : '由 Neo 运行时报告',
      startedAt: null,
      finishedAt: null,
      durationMs: null,
      retries: 0,
      activities: [],
    };
    entry.state.run.nodes.push(node);
    return node;
  }

  nodeStarted(entry, id, type, tool) {
    if (!id) return;
    const node = this.ensureNode(entry, String(id), type, tool);
    if (node.kind === 'plan') return;
    node.status = 'running';
    node.startedAt = node.startedAt || new Date().toISOString();
    node.finishedAt = null;
    if (type) node.kind = type;
    if (tool) node.tool = tool;
    entry.state.status = 'running';
    entry.state.run.status = 'running';
    entry.state.pendingApproval = null;
    this.addEvent(entry.state, { type: 'node.started', nodeId: node.id, title: `${node.title} 开始执行`, detail: node.detail });
    this.saveAndPublish(entry.state);
  }

  nodeEnded(entry, id, ok, ms, type, tool) {
    if (!id) return;
    const node = this.ensureNode(entry, String(id), type, tool);
    node.status = ok ? 'done' : 'failed';
    node.finishedAt = new Date().toISOString();
    node.durationMs = typeof ms === 'number' ? ms : Math.max(0, Date.parse(node.finishedAt) - Date.parse(node.startedAt || node.finishedAt));
    this.addEvent(entry.state, {
      type: ok ? 'node.completed' : 'node.failed',
      nodeId: node.id,
      title: ok ? `${node.title} 已完成` : `${node.title} 执行失败`,
      detail: `${(node.durationMs / 1000).toFixed(1)} 秒`,
      tone: ok ? 'ok' : 'error',
    });
    this.saveAndPublish(entry.state);
  }

  currentRunningNode(state) {
    const nodes = state.run ? state.run.nodes : [];
    for (let index = nodes.length - 1; index >= 0; index--) {
      if (nodes[index].status === 'running') return nodes[index];
    }
    return nodes[nodes.length - 1] || null;
  }

  toolStarted(entry, name) {
    const node = this.currentRunningNode(entry.state);
    if (!node) return;
    node.activities = node.activities || [];
    node.activities.push({ id: `activity-${++this.sequence}`, name, status: 'running', startedAt: new Date().toISOString(), durationMs: null });
    if (node.activities.length > 40) node.activities.shift();
    this.addEvent(entry.state, { type: 'capability.started', nodeId: node.id, title: `调用 ${name}`, detail: '由 Capability Matrix 与 Policy 执行' });
    this.saveAndPublish(entry.state);
  }

  toolFinished(entry, name, ok, ms) {
    const node = this.currentRunningNode(entry.state);
    if (!node) return;
    const activity = [...(node.activities || [])].reverse().find((item) => item.name === name && item.status === 'running');
    if (activity) {
      activity.status = ok ? 'done' : 'failed';
      activity.durationMs = typeof ms === 'number' ? ms : null;
      activity.finishedAt = new Date().toISOString();
    }
    this.addEvent(entry.state, {
      type: ok ? 'capability.completed' : 'capability.failed',
      nodeId: node.id,
      title: ok ? `${name} 调用完成` : `${name} 调用失败`,
      detail: typeof ms === 'number' ? `${(ms / 1000).toFixed(1)} 秒` : '',
      tone: ok ? 'ok' : 'error',
    });
    this.saveAndPublish(entry.state);
  }

  scanApproval(entry) {
    if (entry.approvalSeen || entry.finished) return;
    const clean = stripAnsi(entry.stderrTail);
    const match = /neo: approve ([^\r\n]+?)\? \[y\/N\]/.exec(clean);
    if (!match) return;
    entry.approvalSeen = true;
    const node = this.currentRunningNode(entry.state);
    if (node) node.status = 'waiting';
    entry.state.status = 'waiting';
    entry.state.run.status = 'waiting';
    entry.state.pendingApproval = {
      id: `approval-${++this.sequence}`,
      prompt: match[1].trim(),
      nodeId: node ? node.id : null,
      requestedAt: new Date().toISOString(),
    };
    this.addEvent(entry.state, {
      type: 'approval.requested',
      nodeId: node ? node.id : null,
      title: '等待你的批准',
      detail: match[1].trim(),
      tone: 'waiting',
    });
    this.saveAndPublish(entry.state);
  }

  respondApproval(workspace, id, allow) {
    const ws = normalizeWorkspace(workspace);
    const entry = this.processes.get(this.processKey(ws, id));
    if (!entry || !entry.state.pendingApproval || !entry.child || !entry.child.stdin) throw new Error('当前没有待处理的审批');
    entry.child.stdin.write(allow ? 'yes\n' : 'no\n');
    const node = this.currentRunningNode(entry.state);
    if (node && node.status === 'waiting') node.status = 'running';
    entry.state.status = 'running';
    entry.state.run.status = 'running';
    entry.state.pendingApproval = null;
    this.addEvent(entry.state, {
      type: 'approval.resolved',
      nodeId: node ? node.id : null,
      title: allow ? '已批准本次操作' : '已拒绝本次操作',
      detail: allow ? 'Neo 将继续当前节点' : 'Neo 将按拒绝结果处理',
      tone: allow ? 'ok' : 'waiting',
    });
    this.saveAndPublish(entry.state);
    return { ok: true };
  }

  addEvent(state, event) {
    if (!state.run) return;
    const record = {
      id: `event-${Date.now()}-${++this.sequence}`,
      ts: new Date().toISOString(),
      ...event,
    };
    state.run.events.push(record);
    if (state.run.events.length > MAX_EVENTS) state.run.events.splice(0, state.run.events.length - MAX_EVENTS);
    const file = path.join(this.entityDir(state.workspace, state.id), 'runs', state.run.id, 'events.jsonl');
    fs.mkdirSync(path.dirname(file), { recursive: true });
    fs.appendFileSync(file, `${JSON.stringify(record)}\n`);
  }

  saveAndPublish(state) {
    this.save(state);
    if (state.run) {
      const file = path.join(this.entityDir(state.workspace, state.id), 'runs', state.run.id, 'nodes.jsonl');
      fs.mkdirSync(path.dirname(file), { recursive: true });
      fs.appendFileSync(file, `${JSON.stringify({ ts: state.updatedAt, nodes: state.run.nodes })}\n`);
    }
    this.emit({ type: 'entity.updated', workspace: state.workspace, entity: copy(state) });
  }

  pause(workspace, id) {
    const ws = normalizeWorkspace(workspace);
    const entry = this.processes.get(this.processKey(ws, id));
    if (!entry) throw new Error('该实体当前没有运行中的进程');
    if (process.platform === 'win32') throw new Error('当前平台暂不支持暂停实体进程');
    process.kill(-entry.child.pid, 'SIGSTOP');
    entry.state.status = 'paused';
    entry.state.run.status = 'paused';
    this.addEvent(entry.state, { type: 'entity.paused', title: '实体已暂停', detail: 'Neo 子进程组已收到 SIGSTOP' });
    this.saveAndPublish(entry.state);
    return copy(entry.state);
  }

  resume(workspace, id) {
    const ws = normalizeWorkspace(workspace);
    const entry = this.processes.get(this.processKey(ws, id));
    if (!entry) throw new Error('该实体当前没有运行中的进程');
    if (process.platform === 'win32') throw new Error('当前平台暂不支持恢复实体进程');
    process.kill(-entry.child.pid, 'SIGCONT');
    entry.state.status = entry.state.pendingApproval ? 'waiting' : 'running';
    entry.state.run.status = entry.state.status;
    this.addEvent(entry.state, { type: 'entity.resumed', title: '实体已恢复', detail: 'Neo 子进程组已收到 SIGCONT' });
    this.saveAndPublish(entry.state);
    return copy(entry.state);
  }

  cancel(workspace, id) {
    const ws = normalizeWorkspace(workspace);
    const entry = this.processes.get(this.processKey(ws, id));
    if (!entry) throw new Error('该实体当前没有运行中的进程');
    entry.cancelled = true;
    try {
      if (process.platform !== 'win32') {
        process.kill(-entry.child.pid, 'SIGCONT');
        process.kill(-entry.child.pid, 'SIGTERM');
      } else entry.child.kill('SIGTERM');
    } catch {
      try { entry.child.kill('SIGTERM'); } catch { /* 已退出 */ }
    }
    return { ok: true };
  }

  finish(entry, code, signal, spawnError) {
    if (entry.finished) return;
    entry.finished = true;
    const state = entry.state;
    this.processes.delete(this.processKey(entry.workspace, state.id));
    const now = new Date().toISOString();
    state.pendingApproval = null;
    state.run.finishedAt = now;
    if (entry.stdout.trim()) state.run.result = entry.stdout.trim().slice(0, MAX_RESULT);
    if (state.run.result) fs.writeFileSync(state.run.resultFile, `${state.run.result}\n`);
    if (entry.stderr) fs.writeFileSync(path.join(entry.runDir, 'stderr.log'), entry.stderr.slice(-1000000));

    let finalStatus;
    if (entry.cancelled) {
      finalStatus = 'cancelled';
      state.run.error = '实体运行已由用户停止。';
      for (const node of state.run.nodes) {
        if (['running', 'waiting'].includes(node.status)) node.status = 'cancelled';
        else if (node.status === 'queued') node.status = 'skipped';
      }
    } else if (spawnError || code !== 0) {
      finalStatus = 'failed';
      state.run.error = spawnError ? `无法启动 Neo：${spawnError.message}` : friendlyProcessError(entry.stderr);
      for (const node of state.run.nodes) {
        if (node.status === 'running' || node.status === 'waiting') node.status = 'failed';
        else if (node.status === 'queued') node.status = 'skipped';
      }
    } else {
      finalStatus = 'completed';
      const planning = this.node(state, '__plan__');
      if (planning && planning.status === 'running') {
        planning.status = 'done';
        planning.finishedAt = now;
      }
      for (const node of state.run.nodes) {
        if (node.status === 'running' || node.status === 'waiting') {
          node.status = 'done';
          node.finishedAt = now;
        } else if (node.status === 'queued') {
          node.status = 'skipped';
        }
      }
    }
    state.status = finalStatus;
    state.run.status = finalStatus;
    this.addEvent(state, {
      type: `entity.${finalStatus}`,
      title: finalStatus === 'completed' ? '实体目标已完成' : finalStatus === 'cancelled' ? '实体已停止' : '实体运行失败',
      detail: state.run.error || (state.run.dagName ? `DAG ${state.run.dagName}` : ''),
      tone: finalStatus === 'completed' ? 'ok' : finalStatus === 'cancelled' ? 'waiting' : 'error',
    });
    this.saveAndPublish(state);
  }

  dispose() {
    for (const entry of this.processes.values()) {
      try {
        if (process.platform !== 'win32') process.kill(-entry.child.pid, 'SIGTERM');
        else entry.child.kill('SIGTERM');
      } catch { /* 已退出 */ }
    }
  }
}

module.exports = { EntityRuntime, statusSummary };

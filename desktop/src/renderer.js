'use strict';

const api = window.neoDesktop;

const MODES = {
  chat: {
    label: '对话',
    icon: 'i-message',
    description: '沿用当前会话与 Capability Matrix',
    note: '',
  },
  plan: {
    label: '规划',
    icon: 'i-map',
    description: '生成可检查的 DAG，不执行任务',
    note: 'Neo 将生成并校验 DAG；规划结果不会写入聊天会话。',
  },
  run: {
    label: '执行',
    icon: 'i-play',
    description: '匹配具名 DAG，或规划后执行',
    note: 'Neo 会优先运行同名 DAG，否则规划后执行；结果不会写入聊天会话。',
  },
};

const SLASH_COMMANDS = [
  { id: 'plan', label: '/plan', description: '切换到规划模式，生成并校验 DAG', icon: 'i-map', mode: 'plan' },
  { id: 'run', label: '/run', description: '切换到执行模式，运行 DAG 或规划后执行', icon: 'i-play', mode: 'run' },
  { id: 'chat', label: '/chat', description: '切回普通对话', icon: 'i-message', mode: 'chat' },
  { id: 'new', label: '/new', description: '开始一个新会话', icon: 'i-plus', action: 'new' },
  { id: 'files', label: '/files', description: '快速搜索并引用工作区文件', icon: 'i-file', action: 'files' },
  { id: 'changes', label: '/changes', description: '查看当前工作区 Git 改动', icon: 'i-branch', action: 'changes' },
];

const state = {
  runtime: null,
  currentWorkspace: '',
  workspaces: [],
  sessions: [],
  currentSessionId: null,
  messages: [],
  mode: 'chat',
  busy: false,
  requestId: null,
  pending: null,
  pendingTimer: null,
  deleteTarget: null,
  search: '',
  attachments: [],
  mention: null,
  mentionTimer: null,
  mentionSeq: 0,
  drawerTab: 'context',
  changes: null,
  changesDirty: true,
  palette: null,
  paletteTimer: null,
  paletteSeq: 0,
  view: 'chat',
  entities: [],
  activeEntityId: null,
  activeEntity: null,
  selectedNodeId: null,
};

const els = {};

function cacheElements() {
  const ids = [
    'new-thread', 'new-shortcut', 'search-shortcut', 'session-search', 'session-list', 'session-count', 'session-empty',
    'workspace-button', 'workspace-menu', 'sidebar-workspace-name', 'sidebar-branch', 'thread-status-dot', 'thread-title',
    'thread-subtitle', 'engine-pill', 'engine-label', 'context-toggle', 'conversation', 'conversation-inner', 'mode-note',
    'message-input', 'mode-button', 'mode-icon-use', 'mode-label', 'mode-menu', 'send-button', 'send-hint', 'context-drawer',
    'context-close', 'context-session-title', 'context-session-id', 'context-model', 'context-provider',
    'context-engine-status', 'context-workspace-copy', 'context-workspace-path', 'context-branch', 'context-config-name',
    'scrim', 'delete-modal', 'delete-description', 'delete-cancel', 'delete-confirm', 'toast-region', 'context-footnote-button',
    'command-button', 'settings-button', 'settings-modal', 'settings-close', 'settings-close-backdrop',
    'profile-list', 'profile-label', 'profile-provider', 'profile-base-url', 'profile-model', 'profile-api-key',
    'profile-id', 'profile-new', 'profile-save', 'workspace-bindings', 'settings-add-workspace',
    'changes-toggle', 'changes-count', 'composer-popover', 'attachment-row', 'attach-button',
    'tab-context', 'tab-changes', 'drawer-eyebrow', 'drawer-title', 'context-pane', 'changes-pane', 'changes-summary',
    'changes-branch', 'changes-refresh', 'changes-body', 'drawer-changes-count', 'palette-layer', 'palette-backdrop',
    'palette-input', 'palette-icon-use', 'palette-list',
    'view-chat', 'view-entities', 'entity-sidebar-count', 'new-action-label', 'entity-stage', 'entity-stage-inner',
    'mode-control', 'session-heading-label', 'composer-footnote-copy',
  ];
  for (const id of ids) els[id.replaceAll('-', '_')] = document.getElementById(id);
}

function icon(name, className = 'icon') {
  const svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
  svg.setAttribute('class', className);
  svg.setAttribute('aria-hidden', 'true');
  const use = document.createElementNS('http://www.w3.org/2000/svg', 'use');
  use.setAttribute('href', `#${name}`);
  svg.append(use);
  return svg;
}

function cleanErrorMessage(error) {
  return String(error && error.message ? error.message : error || '发生了未知错误')
    .replace(/^Error invoking remote method '[^']+':\s*/i, '')
    .replace(/^Error:\s*/i, '')
    .trim();
}

function toast(message, duration = 2600) {
  const item = document.createElement('div');
  item.className = 'toast';
  item.textContent = message;
  els.toast_region.append(item);
  setTimeout(() => item.remove(), duration);
}

function relativeTime(iso) {
  const time = new Date(iso).getTime();
  if (!Number.isFinite(time)) return '';
  const seconds = Math.max(0, Math.floor((Date.now() - time) / 1000));
  if (seconds < 60) return '刚刚';
  if (seconds < 3600) return `${Math.floor(seconds / 60)} 分钟前`;
  if (seconds < 86400) return `${Math.floor(seconds / 3600)} 小时前`;
  if (seconds < 86400 * 7) return `${Math.floor(seconds / 86400)} 天前`;
  const date = new Date(time);
  return `${date.getMonth() + 1}月${date.getDate()}日`;
}

function lastSessionKey() {
  return `neo.desktop.last.${state.currentWorkspace}`;
}

function rememberSession(id) {
  try {
    if (id) localStorage.setItem(lastSessionKey(), id);
    else localStorage.removeItem(lastSessionKey());
  } catch {
    // 禁用本地存储时仍可在当前运行期间正常切换会话。
  }
}

function savedSessionId() {
  try { return localStorage.getItem(lastSessionKey()); } catch { return null; }
}

const ENTITY_STATUS = {
  idle: ['待运行', 'idle'],
  running: ['运行中', 'running'],
  waiting: ['等待审批', 'waiting'],
  paused: ['已暂停', 'paused'],
  completed: ['已完成', 'done'],
  failed: ['失败', 'failed'],
  cancelled: ['已停止', 'cancelled'],
  interrupted: ['已中断', 'failed'],
};

function entityCounts(entity) {
  const nodes = entity && entity.run && Array.isArray(entity.run.nodes) ? entity.run.nodes : [];
  return {
    total: nodes.length,
    done: nodes.filter((node) => node.status === 'done').length,
    active: nodes.filter((node) => ['running', 'waiting'].includes(node.status)).length,
  };
}

function lastEntityKey() {
  return `neo.desktop.entity.${state.currentWorkspace}`;
}

function rememberEntity(id) {
  try {
    if (id) localStorage.setItem(lastEntityKey(), id);
    else localStorage.removeItem(lastEntityKey());
  } catch { /* 无持久存储时仍保留当前内存选择 */ }
}

function upsertEntity(entity) {
  if (!entity || !entity.id) return;
  const index = state.entities.findIndex((item) => item.id === entity.id);
  if (index >= 0) state.entities[index] = entity;
  else state.entities.unshift(entity);
  state.entities.sort((a, b) => String(b.updatedAt || '').localeCompare(String(a.updatedAt || '')));
  if (state.view === 'entities') renderEntitySidebar();
}

function renderEntitySidebar() {
  const query = state.search.trim().toLocaleLowerCase();
  const entities = state.entities.filter((entity) => !query || `${entity.title} ${entity.goal} ${entity.id}`.toLocaleLowerCase().includes(query));
  els.session_list.replaceChildren();
  els.session_count.textContent = String(state.entities.length);
  els.entity_sidebar_count.hidden = state.entities.length === 0;
  els.entity_sidebar_count.textContent = String(state.entities.length);
  els.session_list.hidden = entities.length === 0;
  els.session_empty.hidden = entities.length > 0;
  els.session_empty.textContent = query ? '没有匹配的实体' : '还没有 Agent 实体';
  for (const entity of entities) {
    const counts = entityCounts(entity);
    const status = ENTITY_STATUS[entity.status] || [entity.status, 'idle'];
    const row = document.createElement('div');
    row.className = `session-item entity-item${entity.id === state.activeEntityId ? ' active' : ''} entity-status-${status[1]}`;
    row.tabIndex = 0;
    row.setAttribute('role', 'button');
    row.setAttribute('aria-label', `打开实体：${entity.title}`);
    const marker = document.createElement('span');
    marker.className = 'session-item-icon entity-avatar';
    marker.append(icon('i-neo-mark'));
    const copy = document.createElement('span');
    copy.className = 'session-copy';
    const title = document.createElement('span');
    title.className = 'session-title';
    title.textContent = entity.title || entity.goal;
    const meta = document.createElement('span');
    meta.className = 'session-meta';
    meta.textContent = `${status[0]} · ${counts.done}/${counts.total || 1} 节点`;
    copy.append(title, meta);
    row.append(marker, copy);
    row.addEventListener('click', () => selectEntity(entity.id));
    row.addEventListener('keydown', (event) => {
      if (event.key === 'Enter' || event.key === ' ') {
        event.preventDefault();
        selectEntity(entity.id);
      }
    });
    els.session_list.append(row);
  }
}

function entityEmptyStage() {
  const empty = document.createElement('div');
  empty.className = 'entity-empty';
  const mark = document.createElement('div');
  mark.className = 'entity-empty-mark';
  mark.append(icon('i-neo-mark', 'icon neo-logo'));
  const kicker = document.createElement('span');
  kicker.className = 'welcome-kicker';
  kicker.textContent = 'MATERIALIZED AGENT';
  const title = document.createElement('h1');
  title.textContent = '把目标交给一个持续存在的 Neo 实体';
  const copy = document.createElement('p');
  copy.textContent = '实体会把目标物化为 DAG run，随着规划、节点执行、能力调用和审批持续更新。执行事件与证据保存在当前工作区，重启窗口后仍可查看。';
  const flow = document.createElement('div');
  flow.className = 'entity-flow';
  for (const [index, label, detail] of [
    ['01', '目标', '形成实体身份与持久状态'],
    ['02', '物化', '规划并校验主 DAG'],
    ['03', '演化', '节点开始、扩展与证据持续出现'],
    ['04', '留痕', '保存事件、节点快照与结果'],
  ]) {
    const item = document.createElement('div');
    const number = document.createElement('b');
    number.textContent = index;
    const strong = document.createElement('strong');
    strong.textContent = label;
    const small = document.createElement('span');
    small.textContent = detail;
    item.append(number, strong, small);
    flow.append(item);
  }
  empty.append(mark, kicker, title, copy, flow);
  return empty;
}

function nodeStatusLabel(status) {
  return {
    queued: '排队', running: '执行中', waiting: '等待审批', done: '完成', failed: '失败', skipped: '跳过', cancelled: '停止', interrupted: '中断',
  }[status] || status || '未知';
}

function nodeKindLabel(node) {
  if (node.kind === 'plan') return 'PLAN';
  if (node.kind === 'tool') return node.tool ? `TOOL · ${node.tool}` : 'TOOL';
  if (node.kind === 'llm') return 'LLM';
  if (node.kind === 'route') return 'ROUTE';
  if (node.kind === 'loop') return 'LOOP';
  return String(node.kind || 'NODE').toUpperCase();
}

function formatDuration(ms) {
  if (!Number.isFinite(ms)) return '—';
  if (ms < 1000) return `${Math.max(0, Math.round(ms))} ms`;
  if (ms < 60000) return `${(ms / 1000).toFixed(1)} 秒`;
  return `${Math.floor(ms / 60000)} 分 ${Math.round((ms % 60000) / 1000)} 秒`;
}

function entityNodeDuration(node) {
  if (Number.isFinite(node.durationMs)) return formatDuration(node.durationMs);
  if (node.status === 'running' && node.startedAt) return formatDuration(Date.now() - Date.parse(node.startedAt));
  return '—';
}

function graphLayout(nodes) {
  const byId = new Map(nodes.map((node) => [node.id, node]));
  const memo = new Map();
  const levelOf = (node, visiting = new Set()) => {
    if (memo.has(node.id)) return memo.get(node.id);
    if (visiting.has(node.id)) return 0;
    visiting.add(node.id);
    let level = node.id === '__plan__' ? 0 : 1;
    for (const dependency of node.dependsOn || []) {
      const parent = byId.get(dependency);
      if (parent) level = Math.max(level, levelOf(parent, visiting) + 1);
    }
    visiting.delete(node.id);
    memo.set(node.id, node.id === '__plan__' ? 0 : level);
    return memo.get(node.id);
  };
  const columns = new Map();
  for (const node of nodes) {
    const level = levelOf(node);
    if (!columns.has(level)) columns.set(level, []);
    columns.get(level).push(node);
  }
  const cardWidth = 194;
  const cardHeight = 82;
  const gapX = 78;
  const gapY = 24;
  const padding = 34;
  const positions = new Map();
  let maxRows = 1;
  for (const [level, column] of columns) {
    maxRows = Math.max(maxRows, column.length);
    column.forEach((node, index) => {
      positions.set(node.id, {
        x: padding + level * (cardWidth + gapX),
        y: padding + index * (cardHeight + gapY),
        width: cardWidth,
        height: cardHeight,
      });
    });
  }
  const maxLevel = Math.max(0, ...columns.keys());
  return {
    positions,
    width: padding * 2 + (maxLevel + 1) * cardWidth + maxLevel * gapX,
    height: padding * 2 + maxRows * cardHeight + Math.max(0, maxRows - 1) * gapY,
  };
}

function renderEntityGraph(run, selectedId) {
  const nodes = run.nodes || [];
  const layout = graphLayout(nodes);
  const scroll = document.createElement('div');
  scroll.className = 'entity-graph-scroll';
  const canvas = document.createElement('div');
  canvas.className = 'entity-graph-canvas';
  canvas.style.width = `${layout.width}px`;
  canvas.style.height = `${layout.height}px`;
  const svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
  svg.setAttribute('class', 'entity-edges');
  svg.setAttribute('width', String(layout.width));
  svg.setAttribute('height', String(layout.height));
  svg.setAttribute('viewBox', `0 0 ${layout.width} ${layout.height}`);
  for (const node of nodes) {
    const child = layout.positions.get(node.id);
    if (!child) continue;
    for (const dependency of node.dependsOn || []) {
      const parent = layout.positions.get(dependency);
      if (!parent) continue;
      const x1 = parent.x + parent.width;
      const y1 = parent.y + parent.height / 2;
      const x2 = child.x;
      const y2 = child.y + child.height / 2;
      const bend = Math.max(36, (x2 - x1) * 0.48);
      const path = document.createElementNS('http://www.w3.org/2000/svg', 'path');
      path.setAttribute('d', `M ${x1} ${y1} C ${x1 + bend} ${y1}, ${x2 - bend} ${y2}, ${x2} ${y2}`);
      path.setAttribute('class', `entity-edge edge-${node.status}`);
      svg.append(path);
    }
  }
  canvas.append(svg);
  for (const node of nodes) {
    const position = layout.positions.get(node.id);
    if (!position) continue;
    const card = document.createElement('button');
    card.type = 'button';
    card.className = `entity-node node-${node.status}${node.id === selectedId ? ' selected' : ''}`;
    card.style.left = `${position.x}px`;
    card.style.top = `${position.y}px`;
    card.style.width = `${position.width}px`;
    card.style.height = `${position.height}px`;
    const top = document.createElement('span');
    top.className = 'entity-node-top';
    const dot = document.createElement('i');
    dot.className = 'entity-node-dot';
    const kind = document.createElement('span');
    kind.className = 'entity-node-kind';
    kind.textContent = nodeKindLabel(node);
    const status = document.createElement('span');
    status.className = 'entity-node-status';
    status.textContent = nodeStatusLabel(node.status);
    top.append(dot, kind, status);
    const title = document.createElement('strong');
    title.textContent = node.title;
    title.title = node.title;
    const bottom = document.createElement('span');
    bottom.className = 'entity-node-bottom';
    const detail = document.createElement('small');
    detail.textContent = node.detail || node.id;
    const duration = document.createElement('time');
    duration.textContent = entityNodeDuration(node);
    bottom.append(detail, duration);
    card.append(top, title, bottom);
    card.addEventListener('click', () => {
      state.selectedNodeId = node.id;
      renderEntityStage({ preserveScroll: true });
    });
    canvas.append(card);
  }
  scroll.append(canvas);
  return scroll;
}

function renderEntityInspector(entity, selectedNode) {
  const inspector = document.createElement('aside');
  inspector.className = 'entity-inspector';
  if (selectedNode) {
    const heading = document.createElement('div');
    heading.className = 'entity-inspector-heading';
    const kicker = document.createElement('span');
    kicker.textContent = 'NODE INSPECTOR';
    const status = document.createElement('b');
    status.className = `entity-state-pill state-${selectedNode.status}`;
    status.textContent = nodeStatusLabel(selectedNode.status);
    heading.append(kicker, status);
    const title = document.createElement('h3');
    title.textContent = selectedNode.title;
    const detail = document.createElement('p');
    detail.textContent = selectedNode.detail || 'Neo 运行时节点';
    const meta = document.createElement('dl');
    meta.className = 'entity-node-meta';
    for (const [label, value] of [
      ['标识', selectedNode.id],
      ['类型', nodeKindLabel(selectedNode)],
      ['耗时', entityNodeDuration(selectedNode)],
      ['重试', String(selectedNode.retries || 0)],
      ['依赖', (selectedNode.dependsOn || []).filter((id) => id !== '__plan__').join(', ') || '规划阶段'],
    ]) {
      const row = document.createElement('div');
      const dt = document.createElement('dt');
      dt.textContent = label;
      const dd = document.createElement('dd');
      dd.textContent = value;
      row.append(dt, dd);
      meta.append(row);
    }
    inspector.append(heading, title, detail, meta);
    if (selectedNode.activities && selectedNode.activities.length) {
      const activityTitle = document.createElement('h4');
      activityTitle.textContent = '能力调用';
      const activities = document.createElement('div');
      activities.className = 'entity-activities';
      for (const activity of selectedNode.activities.slice(-10).reverse()) {
        const row = document.createElement('div');
        row.className = `activity-${activity.status}`;
        const iconDot = document.createElement('i');
        const name = document.createElement('span');
        name.textContent = activity.name;
        const elapsed = document.createElement('time');
        elapsed.textContent = Number.isFinite(activity.durationMs) ? formatDuration(activity.durationMs) : activity.status === 'running' ? '执行中' : '—';
        row.append(iconDot, name, elapsed);
        activities.append(row);
      }
      inspector.append(activityTitle, activities);
    }
  }
  const timelineTitle = document.createElement('h4');
  timelineTitle.textContent = '执行时间线';
  const timeline = document.createElement('div');
  timeline.className = 'entity-timeline';
  const events = [...(entity.run.events || [])].slice(-16).reverse();
  for (const event of events) {
    const row = document.createElement('div');
    row.className = `timeline-event tone-${event.tone || 'info'}`;
    const marker = document.createElement('i');
    const copy = document.createElement('span');
    const title = document.createElement('strong');
    title.textContent = event.title;
    const detail = document.createElement('small');
    detail.textContent = event.detail || new Date(event.ts).toLocaleTimeString('zh-CN', { hour12: false });
    copy.append(title, detail);
    const time = document.createElement('time');
    time.textContent = new Date(event.ts).toLocaleTimeString('zh-CN', { hour: '2-digit', minute: '2-digit', second: '2-digit', hour12: false });
    row.append(marker, copy, time);
    row.addEventListener('click', () => {
      if (event.nodeId && entity.run.nodes.some((node) => node.id === event.nodeId)) {
        state.selectedNodeId = event.nodeId;
        renderEntityStage({ preserveScroll: true });
      }
    });
    timeline.append(row);
  }
  inspector.append(timelineTitle, timeline);
  return inspector;
}

async function entityAction(action) {
  const entity = state.activeEntity;
  if (!entity) return;
  try {
    let updated;
    if (action === 'pause') updated = await api.pauseEntity({ workspace: state.currentWorkspace, id: entity.id });
    else if (action === 'resume') updated = await api.resumeEntity({ workspace: state.currentWorkspace, id: entity.id });
    else if (action === 'cancel') await api.cancelEntity({ workspace: state.currentWorkspace, id: entity.id });
    else if (action === 'approve' || action === 'reject') {
      await api.respondEntityApproval({ workspace: state.currentWorkspace, id: entity.id, allow: action === 'approve' });
    } else if (action === 'rerun') updated = await api.startEntity({ workspace: state.currentWorkspace, entityId: entity.id, goal: entity.goal });
    if (updated) {
      upsertEntity(updated);
      state.activeEntity = updated;
      state.selectedNodeId = (updated.run && updated.run.nodes.find((node) => ['running', 'waiting'].includes(node.status)) || updated.run.nodes[0] || {}).id || null;
      renderEntityStage();
    }
  } catch (error) {
    toast(cleanErrorMessage(error));
  }
}

function renderEntityStage(options = {}) {
  const container = els.entity_stage_inner;
  const previousScroll = options.preserveScroll ? container.querySelector('.entity-graph-scroll') : null;
  const scrollLeft = previousScroll ? previousScroll.scrollLeft : 0;
  const scrollTop = previousScroll ? previousScroll.scrollTop : 0;
  container.replaceChildren();
  const entity = state.activeEntity;
  if (!entity || !entity.run) {
    container.classList.add('is-empty');
    container.append(entityEmptyStage());
    renderIdentity();
    return;
  }
  container.classList.remove('is-empty');
  const run = entity.run;
  const nodes = run.nodes || [];
  if (!nodes.some((node) => node.id === state.selectedNodeId)) {
    const preferred = nodes.find((node) => ['running', 'waiting'].includes(node.status)) || nodes[nodes.length - 1];
    state.selectedNodeId = preferred ? preferred.id : null;
  }
  const selectedNode = nodes.find((node) => node.id === state.selectedNodeId) || null;
  const counts = entityCounts(entity);
  const statusInfo = ENTITY_STATUS[entity.status] || [entity.status, 'idle'];

  const hero = document.createElement('header');
  hero.className = 'entity-hero';
  const identity = document.createElement('div');
  identity.className = 'entity-hero-copy';
  const eyebrow = document.createElement('span');
  eyebrow.className = 'entity-eyebrow';
  eyebrow.textContent = `AGENT ENTITY / ${entity.id}`;
  const title = document.createElement('h1');
  title.textContent = entity.goal;
  const meta = document.createElement('div');
  meta.className = 'entity-hero-meta';
  for (const text of [
    `DAG ${run.dagName || '等待物化'}`,
    `${counts.done}/${counts.total || 1} 节点完成`,
    `RUN ${run.id}`,
  ]) {
    const span = document.createElement('span');
    span.textContent = text;
    meta.append(span);
  }
  identity.append(eyebrow, title, meta);
  const controls = document.createElement('div');
  controls.className = 'entity-controls';
  const badge = document.createElement('span');
  badge.className = `entity-status-badge entity-status-${statusInfo[1]}`;
  badge.append(document.createElement('i'));
  const badgeText = document.createElement('b');
  badgeText.textContent = statusInfo[0];
  badge.append(badgeText);
  controls.append(badge);
  const addControl = (label, action, iconName, style = '') => {
    const button = document.createElement('button');
    button.type = 'button';
    button.className = `entity-control ${style}`;
    button.append(icon(iconName));
    const span = document.createElement('span');
    span.textContent = label;
    button.append(span);
    button.addEventListener('click', () => entityAction(action));
    controls.append(button);
  };
  if (entity.status === 'running') {
    addControl('暂停', 'pause', 'i-stop');
    addControl('停止', 'cancel', 'i-x', 'danger');
  } else if (entity.status === 'paused') {
    addControl('继续', 'resume', 'i-play');
    addControl('停止', 'cancel', 'i-x', 'danger');
  } else if (entity.status === 'waiting') {
    addControl('批准', 'approve', 'i-check', 'approve');
    addControl('拒绝', 'reject', 'i-x', 'danger');
    addControl('停止', 'cancel', 'i-x', 'danger');
  } else {
    addControl('再次运行', 'rerun', 'i-refresh');
  }
  hero.append(identity, controls);
  container.append(hero);

  if (run.plan) {
    const contract = document.createElement('section');
    contract.className = 'entity-plan-contract';
    const contractHead = document.createElement('div');
    contractHead.className = 'plan-contract-head';
    const label = document.createElement('span');
    label.textContent = `PLAN · ${run.plan.planId || 'ad-hoc'}${run.plan.promptVersion ? ` · ${run.plan.promptVersion}` : ''}`;
    const budget = document.createElement('span');
    budget.textContent = run.plan.budget && run.plan.budget.max_steps
      ? `预算 ${run.plan.budget.max_steps} 节点`
      : '目标契约';
    contractHead.append(label, budget);
    const objective = document.createElement('strong');
    objective.textContent = run.plan.objective || entity.goal;
    const checks = document.createElement('div');
    checks.className = 'plan-acceptance-list';
    for (const check of run.plan.acceptance || []) {
      const item = document.createElement('span');
      item.append(icon('i-check'));
      const text = document.createElement('b');
      text.textContent = check;
      item.append(text);
      checks.append(item);
    }
    contract.append(contractHead, objective);
    if ((run.plan.acceptance || []).length) contract.append(checks);
    if ((run.plan.assumptions || []).length) {
      const assumptions = document.createElement('small');
      assumptions.textContent = `假设：${run.plan.assumptions.join('；')}`;
      contract.append(assumptions);
    }
    container.append(contract);
  }

  if (entity.pendingApproval) {
    const approval = document.createElement('div');
    approval.className = 'entity-approval-banner';
    approval.append(icon('i-shield'));
    const copy = document.createElement('div');
    const strong = document.createElement('strong');
    strong.textContent = 'Neo 正在等待你的决定';
    const detail = document.createElement('span');
    detail.textContent = entity.pendingApproval.prompt;
    copy.append(strong, detail);
    const yes = document.createElement('button');
    yes.type = 'button';
    yes.className = 'button approve';
    yes.textContent = '批准本次操作';
    yes.addEventListener('click', () => entityAction('approve'));
    const no = document.createElement('button');
    no.type = 'button';
    no.className = 'button secondary';
    no.textContent = '拒绝';
    no.addEventListener('click', () => entityAction('reject'));
    approval.append(copy, no, yes);
    container.append(approval);
  }
  if (run.error) {
    const error = document.createElement('div');
    error.className = 'entity-error';
    error.append(icon('i-x'));
    const text = document.createElement('span');
    text.textContent = run.error;
    error.append(text);
    container.append(error);
  }

  const workbench = document.createElement('div');
  workbench.className = 'entity-workbench';
  const graphPanel = document.createElement('section');
  graphPanel.className = 'entity-graph-panel';
  const graphHeader = document.createElement('div');
  graphHeader.className = 'entity-panel-heading';
  const graphTitle = document.createElement('div');
  const strong = document.createElement('strong');
  strong.textContent = '实时 DAG';
  const small = document.createElement('span');
  small.textContent = '节点随 Neo 结构化事件物化与更新';
  graphTitle.append(strong, small);
  const legend = document.createElement('div');
  legend.className = 'entity-legend';
  for (const [cls, label] of [['running', '执行中'], ['waiting', '审批'], ['done', '完成'], ['failed', '失败']]) {
    const item = document.createElement('span');
    item.className = cls;
    item.textContent = label;
    legend.append(item);
  }
  graphHeader.append(graphTitle, legend);
  graphPanel.append(graphHeader, renderEntityGraph(run, state.selectedNodeId));
  workbench.append(graphPanel, renderEntityInspector(entity, selectedNode));
  container.append(workbench);

  if (run.result || entity.status === 'completed') {
    const result = document.createElement('details');
    result.className = 'entity-result';
    const summary = document.createElement('summary');
    summary.append(icon('i-check'));
    const label = document.createElement('span');
    label.textContent = entity.status === 'completed' ? '查看实体结果与证据' : '结果';
    summary.append(label);
    const content = document.createElement('div');
    content.className = 'markdown';
    renderMarkdown(content, run.result || '运行完成，没有文本结果。');
    result.append(summary, content);
    container.append(result);
  }
  if (previousScroll) {
    const nextScroll = container.querySelector('.entity-graph-scroll');
    if (nextScroll) {
      nextScroll.scrollLeft = scrollLeft;
      nextScroll.scrollTop = scrollTop;
    }
  }
  renderIdentity();
}

async function selectEntity(id) {
  try {
    const entity = await api.getEntity({ workspace: state.currentWorkspace, id });
    state.activeEntityId = id;
    state.activeEntity = entity;
    upsertEntity(entity);
    rememberEntity(id);
    const nodes = entity.run && entity.run.nodes ? entity.run.nodes : [];
    state.selectedNodeId = (nodes.find((node) => ['running', 'waiting'].includes(node.status)) || nodes[nodes.length - 1] || {}).id || null;
    renderEntityStage();
    renderEntitySidebar();
    updateComposer();
  } catch (error) {
    toast(cleanErrorMessage(error));
  }
}

function newEntityDraft() {
  state.activeEntityId = null;
  state.activeEntity = null;
  state.selectedNodeId = null;
  rememberEntity(null);
  renderEntitySidebar();
  renderEntityStage();
  els.message_input.value = '';
  resizeInput();
  updateComposer();
  els.message_input.focus();
}

function switchView(view) {
  const next = view === 'entities' ? 'entities' : 'chat';
  if (state.view === next) return;
  state.view = next;
  state.search = '';
  els.session_search.value = '';
  els.view_chat.classList.toggle('active', next === 'chat');
  els.view_entities.classList.toggle('active', next === 'entities');
  els.view_chat.setAttribute('aria-selected', String(next === 'chat'));
  els.view_entities.setAttribute('aria-selected', String(next === 'entities'));
  els.conversation.hidden = next === 'entities';
  els.entity_stage.hidden = next !== 'entities';
  els.new_action_label.textContent = next === 'entities' ? '新实体' : '新会话';
  els.session_search.placeholder = next === 'entities' ? '搜索 Agent 实体' : '搜索会话';
  els.session_heading_label.textContent = next === 'entities' ? 'Agent 实体' : '最近会话';
  if (next === 'entities') {
    let preferred = null;
    try { preferred = localStorage.getItem(lastEntityKey()); } catch { preferred = null; }
    const selected = state.entities.find((entity) => entity.id === preferred) || state.entities[0] || null;
    if (selected) selectEntity(selected.id);
    else {
      state.activeEntity = null;
      state.activeEntityId = null;
      renderEntityStage();
    }
    renderEntitySidebar();
  } else {
    renderSidebar();
    renderConversation();
  }
  closePopovers();
  updateComposer();
  renderIdentity();
  els.message_input.focus();
}

async function startEntityFromComposer() {
  if (!state.runtime || !state.runtime.ready) {
    toast('Neo 本地运行环境尚未就绪');
    openDrawer('context');
    return;
  }
  const goal = els.message_input.value.trim();
  if (!goal) return;
  els.message_input.value = '';
  resizeInput();
  closeMention();
  updateComposer();
  try {
    const entity = await api.startEntity({ workspace: state.currentWorkspace, goal });
    state.activeEntityId = entity.id;
    state.activeEntity = entity;
    state.selectedNodeId = '__plan__';
    upsertEntity(entity);
    rememberEntity(entity.id);
    renderEntitySidebar();
    renderEntityStage();
    updateComposer();
  } catch (error) {
    els.message_input.value = goal;
    resizeInput();
    updateComposer();
    toast(cleanErrorMessage(error));
  }
}

function handleEntityEvent(event) {
  if (!event || event.type !== 'entity.updated' || event.workspace !== state.currentWorkspace) return;
  const previous = state.entities.find((item) => item.id === event.entity.id);
  upsertEntity(event.entity);
  if (event.entity.id !== state.activeEntityId) {
    if (previous && previous.status !== event.entity.status && ['completed', 'failed', 'waiting'].includes(event.entity.status)) {
      const label = ENTITY_STATUS[event.entity.status] ? ENTITY_STATUS[event.entity.status][0] : event.entity.status;
      toast(`实体“${event.entity.title}”${label}`);
    }
    return;
  }
  state.activeEntity = event.entity;
  const firstRunning = event.entity.run && event.entity.run.nodes.find((node) => node.status === 'running');
  if (state.selectedNodeId === '__plan__' && firstRunning) state.selectedNodeId = firstRunning.id;
  renderEntityStage({ preserveScroll: true });
}

function renderSidebar() {
  if (state.view === 'entities') {
    renderEntitySidebar();
    return;
  }
  const query = state.search.trim().toLocaleLowerCase();
  const sessions = state.sessions.filter((session) => {
    if (!query) return true;
    return `${session.title} ${session.preview} ${session.id}`.toLocaleLowerCase().includes(query);
  });
  els.session_list.replaceChildren();
  els.session_count.textContent = String(state.sessions.length);
  els.session_list.hidden = sessions.length === 0;
  els.session_empty.hidden = sessions.length > 0;
  els.session_empty.textContent = query ? '没有匹配的会话' : '还没有会话记录';

  for (const session of sessions) {
    const row = document.createElement('div');
    row.className = `session-item${session.id === state.currentSessionId ? ' active' : ''}`;
    row.tabIndex = 0;
    row.setAttribute('role', 'button');
    row.setAttribute('aria-label', `打开会话：${session.title}`);
    row.dataset.sessionId = session.id;

    const marker = document.createElement('span');
    marker.className = 'session-item-icon';
    marker.append(icon('i-message'));
    const copy = document.createElement('span');
    copy.className = 'session-copy';
    const title = document.createElement('span');
    title.className = 'session-title';
    title.textContent = session.title;
    const meta = document.createElement('span');
    meta.className = 'session-meta';
    meta.textContent = `${session.turnCount} 轮 · ${relativeTime(session.updatedAt)}`;
    copy.append(title, meta);

    const remove = document.createElement('button');
    remove.className = 'session-delete';
    remove.type = 'button';
    remove.title = '删除会话';
    remove.setAttribute('aria-label', `删除会话：${session.title}`);
    remove.append(icon('i-trash'));
    remove.addEventListener('click', (event) => {
      event.stopPropagation();
      askDeleteSession(session);
    });

    row.addEventListener('click', () => selectSession(session.id));
    row.addEventListener('keydown', (event) => {
      if (event.key === 'Enter' || event.key === ' ') {
        event.preventDefault();
        selectSession(session.id);
      }
    });
    row.append(marker, copy, remove);
    els.session_list.append(row);
  }
}

function currentTitle() {
  const selected = state.sessions.find((item) => item.id === state.currentSessionId);
  if (selected) return selected.title;
  const firstUser = state.messages.find((message) => message.role === 'user');
  if (firstUser) {
    const text = firstUser.content.replace(/\s+/g, ' ').trim();
    return [...text].length > 48 ? `${[...text].slice(0, 48).join('')}…` : text;
  }
  return '新会话';
}

function renderIdentity() {
  const workspace = state.runtime && state.runtime.workspace;
  if (state.view === 'entities') {
    const entity = state.activeEntity;
    const title = entity ? entity.title || entity.goal : 'Agent 实体';
    els.thread_title.textContent = title;
    els.thread_title.title = title;
    els.context_session_title.textContent = title;
    els.context_session_id.textContent = entity ? entity.id : '尚未创建实体';
    const status = entity ? (ENTITY_STATUS[entity.status] || [entity.status, 'idle'])[0] : '物化工作台';
    els.thread_subtitle.textContent = entity && entity.run
      ? `${status} · DAG ${entity.run.dagName || '等待物化'}`
      : workspace ? `${workspace.name} · 物化工作台` : '物化工作台';
    document.title = entity ? `${title} — Neo 实体` : 'Agent 实体 — Neo';
    return;
  }
  const title = currentTitle();
  els.thread_title.textContent = title;
  els.context_session_title.textContent = title;
  els.context_session_id.textContent = state.currentSessionId || '发送首条消息后创建';
  els.thread_title.title = title;
  document.title = state.currentSessionId ? `${title} — Neo` : 'Neo';
  els.thread_subtitle.textContent = workspace && workspace.branch
    ? `${workspace.name} · ${workspace.branch}`
    : workspace ? workspace.name : '本地工作区';
}

function applyRuntime(runtime) {
  state.runtime = runtime;
  const ready = Boolean(runtime && runtime.ready);
  els.engine_pill.classList.toggle('ready', ready);
  els.engine_pill.classList.toggle('error', !ready);
  els.engine_label.textContent = ready ? 'Neo 已连接' : '需要配置';
  els.thread_status_dot.classList.toggle('ready', ready);

  els.sidebar_workspace_name.textContent = runtime.workspace.name;
  els.sidebar_branch.textContent = runtime.workspace.branch ? `分支 ${runtime.workspace.branch}` : '本地工作区';
  els.context_workspace_path.textContent = runtime.workspace.path;
  els.context_workspace_path.title = runtime.workspace.path;
  els.context_branch.textContent = runtime.workspace.branch || '非 Git 目录';
  els.context_model.textContent = runtime.model.name;
  els.context_provider.textContent = runtime.model.provider || '由 Neo 配置';
  els.context_config_name.textContent = runtime.config.path.split(/[\\/]/).pop() || 'config.json5';
  els.context_config_name.title = runtime.config.path;

  let status = '已就绪';
  if (!runtime.ready) {
    const missing = [];
    if (!runtime.binary.ready) missing.push('Neo 可执行文件');
    if (!runtime.config.ready) missing.push('配置文件');
    status = `缺少${missing.join('和')}`;
  } else if (!runtime.model.keyConfigured) {
    status = '配置已加载，待确认 API Key';
  }
  els.context_engine_status.textContent = status;
  els.engine_pill.title = ready ? `${runtime.model.name} · ${runtime.workspace.path}` : status;
}

function renderWorkspaceMenu() {
  const menu = els.workspace_menu;
  menu.replaceChildren();
  const label = document.createElement('div');
  label.className = 'popover-label';
  label.textContent = '工作区';
  menu.append(label);

  for (const workspace of state.workspaces) {
    const option = document.createElement('button');
    option.type = 'button';
    option.className = `menu-option${workspace.path === state.currentWorkspace ? ' selected' : ''}`;
    option.setAttribute('role', 'menuitem');
    option.append(icon('i-folder'));
    const copy = document.createElement('span');
    copy.className = 'menu-option-copy';
    const strong = document.createElement('strong');
    strong.textContent = workspace.name;
    const small = document.createElement('small');
    small.textContent = workspace.path;
    copy.append(strong, small);
    option.append(copy);
    if (workspace.path === state.currentWorkspace) option.append(icon('i-check', 'icon check-icon'));
    option.addEventListener('click', async () => {
      closeWorkspaceMenu();
      if (workspace.path !== state.currentWorkspace) await switchWorkspace(workspace.path);
    });
    menu.append(option);
  }
  const divider = document.createElement('div');
  divider.className = 'menu-divider';
  const open = document.createElement('button');
  open.type = 'button';
  open.className = 'menu-option';
  open.setAttribute('role', 'menuitem');
  open.append(icon('i-plus'));
  const copy = document.createElement('span');
  copy.className = 'menu-option-copy';
  const strong = document.createElement('strong');
  strong.textContent = '打开其他文件夹…';
  copy.append(strong);
  open.append(copy);
  open.addEventListener('click', async () => {
    closeWorkspaceMenu();
    await pickWorkspace();
  });
  menu.append(divider, open);

  if (state.workspaces.length > 1) {
    const remove = document.createElement('button');
    remove.type = 'button';
    remove.className = 'menu-option';
    remove.setAttribute('role', 'menuitem');
    remove.append(icon('i-trash'));
    const removeCopy = document.createElement('span');
    removeCopy.className = 'menu-option-copy';
    const removeStrong = document.createElement('strong');
    removeStrong.textContent = '从列表移除当前工作区';
    removeCopy.append(removeStrong);
    remove.append(removeCopy);
    remove.addEventListener('click', async () => {
      closeWorkspaceMenu();
      applyBootstrap(await api.removeWorkspace(state.currentWorkspace));
    });
    menu.append(remove);
  }
}

function clearProfileForm() {
  els.profile_id.value = '';
  els.profile_label.value = '';
  els.profile_provider.value = '';
  els.profile_base_url.value = '';
  els.profile_model.value = '';
  els.profile_api_key.value = '';
}

function renderSettings() {
  const settings = state.settings || { profiles: [], workspaces: [] };
  els.profile_list.replaceChildren();
  for (const profile of settings.profiles || []) {
    const row = document.createElement('div');
    row.className = 'profile-row';
    const copy = document.createElement('div');
    const strong = document.createElement('strong');
    strong.textContent = profile.label;
    const small = document.createElement('small');
    small.textContent = `${profile.model} · ${profile.keyConfigured ? profile.keyHint : '未保存密钥'}${profile.id === settings.activeProfileId ? ' · 当前启用' : ''}`;
    copy.append(strong, small);
    const actions = document.createElement('div');
    const use = document.createElement('button');
    use.type = 'button';
    use.className = 'button secondary';
    use.textContent = '启用';
    use.addEventListener('click', async () => {
      applyBootstrap(await api.activateProfile(profile.id));
      renderSettings();
    });
    const edit = document.createElement('button');
    edit.type = 'button';
    edit.className = 'button secondary';
    edit.textContent = '编辑';
    edit.addEventListener('click', () => {
      els.profile_id.value = profile.id;
      els.profile_label.value = profile.label;
      els.profile_provider.value = profile.provider || '';
      els.profile_base_url.value = profile.baseUrl || '';
      els.profile_model.value = profile.model || '';
      els.profile_api_key.value = '';
    });
    const del = document.createElement('button');
    del.type = 'button';
    del.className = 'button secondary';
    del.textContent = '删除';
    del.addEventListener('click', async () => {
      applyBootstrap(await api.deleteProfile(profile.id));
      renderSettings();
    });
    actions.append(use, edit, del);
    row.append(copy, actions);
    els.profile_list.append(row);
  }

  els.workspace_bindings.replaceChildren();
  for (const workspace of state.workspaces) {
    const row = document.createElement('div');
    row.className = 'profile-row';
    const copy = document.createElement('div');
    const strong = document.createElement('strong');
    strong.textContent = workspace.name;
    const small = document.createElement('small');
    small.textContent = workspace.path;
    copy.append(strong, small);
    const select = document.createElement('select');
    const fallback = document.createElement('option');
    fallback.value = '';
    fallback.textContent = '跟随当前启用档案';
    select.append(fallback);
    const bound = (settings.workspaces || []).find((item) => item.path === workspace.path);
    for (const profile of settings.profiles || []) {
      const option = document.createElement('option');
      option.value = profile.id;
      option.textContent = profile.label;
      select.append(option);
    }
    select.value = bound && bound.profileId ? bound.profileId : '';
    select.addEventListener('change', async () => {
      applyBootstrap(await api.bindWorkspaceProfile({ workspace: workspace.path, profileId: select.value }));
      renderSettings();
    });
    row.append(copy, select);
    els.workspace_bindings.append(row);
  }
}

function openSettings() {
  renderSettings();
  els.settings_modal.hidden = false;
}

function closeSettings() {
  els.settings_modal.hidden = true;
  els.profile_api_key.value = '';
}

function renderModeMenu() {
  els.mode_menu.replaceChildren();
  const label = document.createElement('div');
  label.className = 'popover-label';
  label.textContent = '任务模式';
  els.mode_menu.append(label);
  for (const [key, mode] of Object.entries(MODES)) {
    const button = document.createElement('button');
    button.type = 'button';
    button.className = `menu-option${key === state.mode ? ' selected' : ''}`;
    button.setAttribute('role', 'menuitemradio');
    button.setAttribute('aria-checked', String(key === state.mode));
    button.append(icon(mode.icon));
    const copy = document.createElement('span');
    copy.className = 'menu-option-copy';
    const strong = document.createElement('strong');
    strong.textContent = mode.label;
    const small = document.createElement('small');
    small.textContent = mode.description;
    copy.append(strong, small);
    button.append(copy);
    if (key === state.mode) button.append(icon('i-check', 'icon check-icon'));
    button.addEventListener('click', () => {
      state.mode = key;
      closeModeMenu();
      renderModeMenu();
      updateComposer();
    });
    els.mode_menu.append(button);
  }
}

function updateComposer() {
  if (state.view === 'entities') {
    els.mode_control.hidden = true;
    els.attach_button.hidden = true;
    els.mode_note.hidden = false;
    els.mode_note.textContent = '实体目标会被物化为 DAG run；节点、能力调用、审批与证据会持续显示并保存在工作区。';
    els.message_input.placeholder = '描述一个要 Neo 持续完成的目标…';
    els.message_input.disabled = false;
    els.send_button.classList.remove('is-stop');
    els.send_button.setAttribute('aria-label', '启动 Agent 实体');
    els.send_button.title = '启动 Agent 实体';
    const ready = Boolean(state.runtime && state.runtime.ready);
    els.send_button.disabled = !ready || !els.message_input.value.trim();
    els.send_hint.textContent = 'Enter 启动';
    if (!ready) els.message_input.placeholder = '请先完成 Neo 本地配置';
    els.composer_footnote_copy.textContent = '实体事件、节点快照与结果保存在 .neo/entities';
    return;
  }
  els.mode_control.hidden = false;
  els.attach_button.hidden = false;
  els.composer_footnote_copy.replaceChildren();
  const neo = document.createElement('strong');
  neo.textContent = 'Neo';
  els.composer_footnote_copy.append(neo, document.createTextNode(' 本机执行 · '));
  for (const [key, label] of [['@', ' 文件'], ['/', ' 快捷命令']]) {
    const badge = document.createElement('kbd');
    badge.textContent = key;
    els.composer_footnote_copy.append(badge, document.createTextNode(label));
    if (key === '@') els.composer_footnote_copy.append(document.createTextNode(' · '));
  }
  const mode = MODES[state.mode];
  els.mode_label.textContent = mode.label;
  els.mode_icon_use.setAttribute('href', `#${mode.icon}`);
  els.mode_note.hidden = !mode.note;
  els.mode_note.textContent = mode.note;
  els.message_input.placeholder = state.mode === 'chat'
    ? '描述你想完成的任务…'
    : state.mode === 'plan' ? '描述要拆解的目标…' : '描述要执行的目标或 DAG 名称…';
  els.message_input.disabled = false;
  els.send_button.classList.toggle('is-stop', state.busy);
  els.send_button.setAttribute('aria-label', state.busy ? '停止任务' : '发送');
  els.send_button.title = state.busy ? '停止任务' : '发送';
  const ready = Boolean(state.runtime && state.runtime.ready);
  els.send_button.disabled = state.busy ? false : !ready || !els.message_input.value.trim();
  els.send_hint.textContent = state.busy ? '任务运行中' : 'Enter 发送';
  if (!ready) els.message_input.placeholder = '请先完成 Neo 本地配置';
}

function resizeInput() {
  const input = els.message_input;
  input.style.height = 'auto';
  input.style.height = `${Math.min(input.scrollHeight, 180)}px`;
}

function renderAttachments() {
  els.attachment_row.replaceChildren();
  els.attachment_row.hidden = state.attachments.length === 0;
  for (const file of state.attachments) {
    const chip = document.createElement('div');
    chip.className = 'attachment-chip';
    chip.title = file;
    chip.append(icon('i-file'));
    const name = document.createElement('span');
    name.textContent = file;
    const remove = document.createElement('button');
    remove.type = 'button';
    remove.setAttribute('aria-label', `移除 ${file}`);
    remove.append(icon('i-x'));
    remove.addEventListener('click', () => {
      state.attachments = state.attachments.filter((item) => item !== file);
      renderAttachments();
      els.message_input.focus();
    });
    chip.append(name, remove);
    els.attachment_row.append(chip);
  }
}

function addAttachments(files) {
  for (const file of files || []) {
    if (!file || state.attachments.includes(file)) continue;
    if (state.attachments.length >= 8) {
      toast('一次最多附加 8 个工作区文件');
      break;
    }
    state.attachments.push(file);
  }
  renderAttachments();
}

async function pickAttachments() {
  if (state.busy) {
    toast('当前任务完成后才能添加文件');
    return;
  }
  closeMention();
  try {
    const result = await api.pickFiles(state.currentWorkspace);
    addAttachments(result.files);
    if (result.rejected) toast(`已忽略 ${result.rejected} 个当前工作区之外的文件`);
    if (result.files.length) els.message_input.focus();
  } catch (error) {
    toast(cleanErrorMessage(error));
  }
}

function closeMention() {
  state.mention = null;
  clearTimeout(state.mentionTimer);
  state.mentionSeq++;
  els.composer_popover.hidden = true;
  els.composer_popover.replaceChildren();
}

function mentionToken() {
  const input = els.message_input;
  const cursor = input.selectionStart;
  const before = input.value.slice(0, cursor);
  const slash = /^(\s*)\/([A-Za-z-]*)$/.exec(before);
  if (slash) {
    return { kind: 'slash', query: slash[2], start: before.length - slash[2].length - 1, end: cursor };
  }
  const file = /(?:^|\s)@([^\s@]*)$/.exec(before);
  if (file) {
    return { kind: 'file', query: file[1], start: cursor - file[1].length - 1, end: cursor };
  }
  return null;
}

function renderMention() {
  const mention = state.mention;
  if (!mention) return;
  const popover = els.composer_popover;
  popover.replaceChildren();
  popover.hidden = false;
  const heading = document.createElement('div');
  heading.className = 'composer-popover-title';
  const left = document.createElement('span');
  left.textContent = mention.kind === 'slash' ? '快捷命令' : '工作区文件';
  const right = document.createElement('span');
  right.textContent = mention.kind === 'slash' ? 'TAB / ENTER' : '@ 引用';
  heading.append(left, right);
  popover.append(heading);

  if (mention.loading) {
    const loading = document.createElement('div');
    loading.className = 'palette-empty';
    loading.textContent = '正在搜索工作区文件…';
    popover.append(loading);
    return;
  }
  if (!mention.items.length) {
    const empty = document.createElement('div');
    empty.className = 'palette-empty';
    empty.textContent = '没有匹配结果';
    popover.append(empty);
    return;
  }
  mention.items.forEach((item, index) => {
    const option = document.createElement('button');
    option.type = 'button';
    option.className = `composer-option${index === mention.index ? ' active' : ''}`;
    option.setAttribute('role', 'option');
    option.setAttribute('aria-selected', String(index === mention.index));
    const badge = document.createElement('span');
    badge.className = 'composer-option-icon';
    if (mention.kind === 'file') badge.append(icon('i-file'));
    else badge.append(icon(item.icon));
    const copy = document.createElement('span');
    copy.className = 'composer-option-copy';
    const strong = document.createElement('strong');
    const small = document.createElement('small');
    if (mention.kind === 'file') {
      strong.textContent = item.split('/').pop();
      small.textContent = item;
    } else {
      strong.textContent = item.label;
      small.textContent = item.description;
    }
    copy.append(strong, small);
    option.append(badge, copy);
    option.addEventListener('mouseenter', () => {
      if (state.mention !== mention || mention.index === index) return;
      mention.index = index;
      renderMention();
    });
    option.addEventListener('click', () => selectMention(item));
    popover.append(option);
  });
  const active = popover.querySelectorAll('.composer-option')[mention.index];
  if (active) active.scrollIntoView({ block: 'nearest' });
}

function updateMention() {
  if (state.busy || state.view === 'entities') {
    closeMention();
    return;
  }
  const token = mentionToken();
  if (!token) {
    closeMention();
    return;
  }
  if (token.kind === 'slash') {
    const query = token.query.toLocaleLowerCase();
    const items = SLASH_COMMANDS.filter((item) => item.label.toLocaleLowerCase().includes(query));
    state.mention = { ...token, items, index: 0, loading: false };
    renderMention();
    return;
  }

  const sequence = ++state.mentionSeq;
  state.mention = { ...token, items: [], index: 0, loading: true };
  renderMention();
  clearTimeout(state.mentionTimer);
  state.mentionTimer = setTimeout(async () => {
    try {
      const items = await api.searchFiles({ workspace: state.currentWorkspace, query: token.query });
      if (sequence !== state.mentionSeq || !state.mention) return;
      state.mention.items = items;
      state.mention.loading = false;
      state.mention.index = 0;
      renderMention();
    } catch {
      if (sequence === state.mentionSeq && state.mention) {
        state.mention.loading = false;
        state.mention.items = [];
        renderMention();
      }
    }
  }, 70);
}

function replaceComposerRange(start, end, replacement) {
  const input = els.message_input;
  input.value = `${input.value.slice(0, start)}${replacement}${input.value.slice(end)}`;
  const cursor = start + replacement.length;
  input.setSelectionRange(cursor, cursor);
  resizeInput();
  updateComposer();
  input.focus();
}

async function runSlashAction(action) {
  if (action === 'new') newThread();
  else if (action === 'files') openPalette('files');
  else if (action === 'changes') openDrawer('changes');
}

function selectMention(item) {
  const mention = state.mention;
  if (!mention) return;
  if (mention.kind === 'file') {
    replaceComposerRange(mention.start, mention.end, `@${item} `);
    closeMention();
    return;
  }
  if (item.mode) {
    state.mode = item.mode;
    renderModeMenu();
    replaceComposerRange(mention.start, mention.end, `${item.label} `);
  } else {
    replaceComposerRange(mention.start, mention.end, '');
    const action = item.action;
    closeMention();
    runSlashAction(action);
    return;
  }
  closeMention();
}

function handleComposerInput() {
  if (state.view === 'entities') {
    closeMention();
    resizeInput();
    updateComposer();
    return;
  }
  const leading = /^\/(chat|plan|run)\s/.exec(els.message_input.value);
  if (leading) {
    const nextMode = leading[1];
    if (state.mode !== nextMode) {
      state.mode = nextMode;
      renderModeMenu();
    }
  }
  resizeInput();
  updateComposer();
  updateMention();
}

function outgoingTask(raw) {
  const command = /^\/(chat|plan|run)(?:\s+([\s\S]+))?$/.exec(raw);
  if (command) {
    return { mode: command[1], message: (command[2] || '').trim() };
  }
  return { mode: state.mode, message: raw };
}

function decoratedPrompt(message, attachments) {
  if (!attachments.length) return message;
  return `${message}\n\n请同时检查以下工作区文件：\n${attachments.map((file) => `- \`${file}\``).join('\n')}`;
}

function paletteCommands() {
  return [
    { id: 'new', label: '新建会话', subtitle: '开始一段不继承历史的 Neo 会话', icon: 'i-plus', shortcut: 'Ctrl/⌘ N' },
    { id: 'mode-chat', label: '切换为对话模式', subtitle: '沿用会话上下文并进入工具循环', icon: 'i-message' },
    { id: 'mode-plan', label: '切换为规划模式', subtitle: '生成并校验 DAG，不执行任务', icon: 'i-map' },
    { id: 'mode-run', label: '切换为执行模式', subtitle: '运行具名 DAG，或规划后执行', icon: 'i-play' },
    { id: 'files', label: '快速打开文件', subtitle: '搜索工作区文件并插入 @ 引用', icon: 'i-file', shortcut: 'Ctrl/⌘ P' },
    { id: 'attach', label: '添加上下文文件…', subtitle: '通过系统文件选择器附加工作区文件', icon: 'i-paperclip', shortcut: 'Ctrl/⌘ O' },
    { id: 'changes', label: '查看工作区改动', subtitle: '打开 Git 文件列表与 unified diff', icon: 'i-branch', shortcut: 'Ctrl/⌘ ⇧ G' },
    { id: 'context', label: '查看运行上下文', subtitle: '检查模型、工作区、配置与执行边界', icon: 'i-panel' },
    { id: 'workspace', label: '打开其他工作区…', subtitle: '切换 Neo 的当前目录与会话目录', icon: 'i-folder', shortcut: 'Ctrl/⌘ ⇧ O' },
    { id: 'search', label: '搜索会话', subtitle: '在左侧会话列表中筛选当前工作区记录', icon: 'i-search', shortcut: 'Ctrl/⌘ K' },
  ];
}

function closePalette() {
  clearTimeout(state.paletteTimer);
  state.paletteSeq++;
  state.palette = null;
  els.palette_layer.hidden = true;
  els.palette_input.value = '';
}

async function loadPaletteFiles(query, immediate = false) {
  const sequence = ++state.paletteSeq;
  if (!state.palette || state.palette.kind !== 'files') return;
  state.palette.loading = true;
  state.palette.index = 0;
  renderPalette();
  const run = async () => {
    try {
      const items = await api.searchFiles({ workspace: state.currentWorkspace, query });
      if (sequence !== state.paletteSeq || !state.palette || state.palette.kind !== 'files') return;
      state.palette.items = items;
      state.palette.loading = false;
      state.palette.index = 0;
      renderPalette();
    } catch (error) {
      if (sequence !== state.paletteSeq || !state.palette) return;
      state.palette.loading = false;
      state.palette.error = cleanErrorMessage(error);
      renderPalette();
    }
  };
  clearTimeout(state.paletteTimer);
  if (immediate) await run();
  else state.paletteTimer = setTimeout(run, 65);
}

function openPalette(kind) {
  closePopovers();
  closeMention();
  state.palette = {
    kind,
    items: kind === 'commands' ? paletteCommands() : [],
    index: 0,
    query: '',
    loading: kind === 'files',
    error: '',
  };
  els.palette_layer.hidden = false;
  els.palette_input.value = '';
  els.palette_input.placeholder = kind === 'commands' ? '输入命令名称…' : '搜索工作区文件…';
  els.palette_icon_use.setAttribute('href', kind === 'commands' ? '#i-command' : '#i-file');
  renderPalette();
  els.palette_input.focus();
  if (kind === 'files') loadPaletteFiles('', true);
}

function filteredPaletteItems() {
  const palette = state.palette;
  if (!palette || palette.kind !== 'commands') return palette ? palette.items : [];
  const query = palette.query.toLocaleLowerCase();
  if (!query) return palette.items;
  return palette.items
    .filter((item) => `${item.label} ${item.subtitle}`.toLocaleLowerCase().includes(query))
    .sort((a, b) => {
      const aLabel = a.label.toLocaleLowerCase().includes(query) ? 1 : 0;
      const bLabel = b.label.toLocaleLowerCase().includes(query) ? 1 : 0;
      return bLabel - aLabel;
    });
}

function renderPalette() {
  const palette = state.palette;
  if (!palette) return;
  const items = filteredPaletteItems();
  if (palette.index >= items.length) palette.index = Math.max(0, items.length - 1);
  els.palette_list.replaceChildren();
  if (palette.loading) {
    const loading = document.createElement('div');
    loading.className = 'palette-empty';
    loading.textContent = '正在扫描工作区文件…';
    els.palette_list.append(loading);
    return;
  }
  if (palette.error) {
    const error = document.createElement('div');
    error.className = 'palette-empty';
    error.textContent = palette.error;
    els.palette_list.append(error);
    return;
  }
  if (!items.length) {
    const empty = document.createElement('div');
    empty.className = 'palette-empty';
    empty.textContent = palette.query ? `没有找到“${palette.query}”` : '没有可用结果';
    els.palette_list.append(empty);
    return;
  }
  items.forEach((item, index) => {
    const fileItem = palette.kind === 'files';
    const button = document.createElement('button');
    button.type = 'button';
    button.className = `palette-item${index === palette.index ? ' active' : ''}`;
    button.setAttribute('role', 'option');
    button.setAttribute('aria-selected', String(index === palette.index));
    const badge = document.createElement('span');
    badge.className = 'palette-item-icon';
    badge.append(icon(fileItem ? 'i-file' : item.icon));
    const copy = document.createElement('span');
    copy.className = 'palette-item-copy';
    const strong = document.createElement('strong');
    const small = document.createElement('small');
    strong.textContent = fileItem ? item.split('/').pop() : item.label;
    small.textContent = fileItem ? item : item.subtitle;
    copy.append(strong, small);
    button.append(badge, copy);
    if (!fileItem && item.shortcut) {
      const shortcut = document.createElement('kbd');
      shortcut.textContent = item.shortcut.replace('Ctrl/⌘', document.body.dataset.platform === 'darwin' ? '⌘' : 'Ctrl');
      button.append(shortcut);
    }
    button.addEventListener('mouseenter', () => {
      if (palette.index === index) return;
      palette.index = index;
      renderPalette();
    });
    button.addEventListener('click', () => executePaletteItem(item));
    els.palette_list.append(button);
  });
  const active = els.palette_list.querySelectorAll('.palette-item')[palette.index];
  if (active) active.scrollIntoView({ block: 'nearest' });
}

function insertFileReference(file) {
  const input = els.message_input;
  const start = input.selectionStart || 0;
  const end = input.selectionEnd || start;
  const prefix = start > 0 && !/\s/.test(input.value[start - 1]) ? ' ' : '';
  replaceComposerRange(start, end, `${prefix}@${file} `);
}

async function executePaletteItem(item) {
  const palette = state.palette;
  if (!palette) return;
  if (palette.kind === 'files') {
    closePalette();
    insertFileReference(item);
    return;
  }
  closePalette();
  if (item.id === 'new') newThread();
  else if (item.id.startsWith('mode-')) {
    state.mode = item.id.slice(5);
    renderModeMenu();
    updateComposer();
    els.message_input.focus();
  } else if (item.id === 'files') openPalette('files');
  else if (item.id === 'attach') pickAttachments();
  else if (item.id === 'changes') openDrawer('changes');
  else if (item.id === 'context') openDrawer('context');
  else if (item.id === 'workspace') pickWorkspace();
  else if (item.id === 'search') {
    els.session_search.focus();
    els.session_search.select();
  }
}

function setDrawerTab(tab) {
  state.drawerTab = tab === 'changes' ? 'changes' : 'context';
  const changes = state.drawerTab === 'changes';
  els.tab_context.classList.toggle('active', !changes);
  els.tab_changes.classList.toggle('active', changes);
  els.tab_context.setAttribute('aria-selected', String(!changes));
  els.tab_changes.setAttribute('aria-selected', String(changes));
  els.context_pane.hidden = changes;
  els.changes_pane.hidden = !changes;
  els.drawer_eyebrow.textContent = changes ? 'SOURCE CONTROL' : 'CONTEXT';
  els.drawer_title.textContent = changes ? '工作区改动' : '运行上下文';
  els.changes_toggle.classList.toggle('active', changes && els.context_drawer.classList.contains('open'));
  if (changes) refreshChanges();
}

function openDrawer(tab = 'context') {
  setContextOpen(true);
  setDrawerTab(tab);
}

function updateChangesBadges(count) {
  const value = Number.isFinite(count) ? count : 0;
  els.changes_count.hidden = value === 0;
  els.drawer_changes_count.hidden = value === 0;
  els.changes_count.textContent = value > 99 ? '99+' : String(value);
  els.drawer_changes_count.textContent = value > 99 ? '99+' : String(value);
}

function changesMessage(title, copy) {
  const element = document.createElement('div');
  element.className = 'changes-empty';
  const strong = document.createElement('strong');
  strong.textContent = title;
  const span = document.createElement('span');
  span.textContent = copy;
  element.append(strong, span);
  return element;
}

function renderChanges() {
  const changes = state.changes;
  els.changes_body.replaceChildren();
  if (!changes) {
    els.changes_summary.textContent = '正在读取工作区改动';
    els.changes_branch.textContent = 'git status';
    els.changes_body.append(changesMessage('扫描中…', '正在读取 Git 状态与 diff。'));
    return;
  }
  if (changes.error) {
    els.changes_summary.textContent = '无法读取改动';
    els.changes_branch.textContent = 'Git';
    els.changes_body.append(changesMessage('读取失败', changes.error));
    return;
  }
  if (!changes.isRepo) {
    els.changes_summary.textContent = '当前目录不是 Git 工作区';
    els.changes_branch.textContent = 'SOURCE CONTROL';
    els.changes_body.append(changesMessage(
      '没有版本控制信息',
      changes.reason === 'git_unavailable' ? '本机没有找到 git 命令。' : '在 Git 仓库中打开文件夹后，这里会显示文件和 diff。',
    ));
    return;
  }
  els.changes_summary.textContent = changes.files.length ? `${changes.files.length} 个文件有待提交改动` : '工作区干净';
  els.changes_branch.textContent = changes.branch ? `分支 ${changes.branch}` : 'detached HEAD';
  if (!changes.files.length) {
    els.changes_body.append(changesMessage('没有待提交改动', '当前 tracked 文件与未跟踪文件均没有变化。'));
    return;
  }

  const list = document.createElement('div');
  list.className = 'git-file-list';
  for (const file of changes.files.slice(0, 240)) {
    const row = document.createElement('div');
    row.className = 'git-file-row';
    row.title = file.path;
    const status = document.createElement('b');
    status.className = `git-file-status ${{ U: 'untracked', A: 'added', M: 'modified', D: 'deleted' }[file.status] || ''}`;
    status.textContent = file.status;
    const name = document.createElement('span');
    name.textContent = file.path;
    row.append(status, name);
    list.append(row);
  }
  els.changes_body.append(list);
  if (changes.files.length > 240) {
    const note = document.createElement('div');
    note.className = 'diff-note';
    note.textContent = `另有 ${changes.files.length - 240} 个文件未在列表中显示。`;
    els.changes_body.append(note);
  }
  if (!changes.diff.trim()) {
    const note = document.createElement('div');
    note.className = 'context-card';
    note.textContent = '这些文件尚未进入 diff（例如未跟踪文件），可由 Neo 读取或处理后再查看。';
    els.changes_body.append(note);
    return;
  }
  const diff = document.createElement('div');
  diff.className = 'diff-view';
  const lines = changes.diff.split('\n');
  const shown = lines.slice(0, 2400);
  for (const line of shown) {
    const row = document.createElement('span');
    let kind = '';
    if (/^@@/.test(line)) kind = ' hunk';
    else if (/^\+/.test(line) && !/^\+\+\+/.test(line)) kind = ' add';
    else if (/^-/.test(line) && !/^---/.test(line)) kind = ' remove';
    else if (/^(?:diff --git|index |--- |\+\+\+ |new file|deleted file|rename |similarity |── )/.test(line)) kind = ' meta';
    row.className = `diff-line${kind}`;
    row.textContent = line || ' ';
    diff.append(row);
  }
  els.changes_body.append(diff);
  if (shown.length < lines.length) {
    const note = document.createElement('div');
    note.className = 'diff-note';
    note.textContent = `diff 较长，仅显示前 ${shown.length} 行。`;
    els.changes_body.append(note);
  }
}

async function refreshChanges(force = true) {
  if (!force && !state.changesDirty) return;
  state.changesDirty = false;
  if (!state.changes || state.changes.error) {
    state.changes = null;
    if (state.drawerTab === 'changes') renderChanges();
  }
  try {
    const result = await api.getChanges(state.currentWorkspace);
    state.changes = result;
    updateChangesBadges(result.isRepo ? result.files.length : 0);
    if (state.drawerTab === 'changes') renderChanges();
  } catch (error) {
    state.changes = { error: cleanErrorMessage(error) };
    if (state.drawerTab === 'changes') renderChanges();
  }
}

function createCodeBlock(code, language, extraClass = '') {
  const wrapper = document.createElement(extraClass === 'plan-block' ? 'div' : 'pre');
  wrapper.className = extraClass;
  const header = document.createElement('div');
  header.className = 'code-header';
  const caption = document.createElement('span');
  caption.textContent = language || 'text';
  const copy = document.createElement('button');
  copy.type = 'button';
  copy.className = 'copy-button';
  copy.append(icon('i-copy'));
  const copyLabel = document.createElement('span');
  copyLabel.textContent = '复制';
  copy.append(copyLabel);
  copy.addEventListener('click', () => copyText(code, copy));
  header.append(caption, copy);
  const element = document.createElement('code');
  element.textContent = code;
  wrapper.append(header, element);
  return wrapper;
}

async function copyText(text, button) {
  try {
    await navigator.clipboard.writeText(text);
  } catch {
    const helper = document.createElement('textarea');
    helper.value = text;
    helper.className = 'clipboard-helper';
    document.body.append(helper);
    helper.select();
    document.execCommand('copy');
    helper.remove();
  }
  if (!button) return;
  const label = button.querySelector('span');
  const use = button.querySelector('use');
  if (label) label.textContent = '已复制';
  if (use) use.setAttribute('href', '#i-check');
  setTimeout(() => {
    if (!button.isConnected) return;
    if (label) label.textContent = '复制';
    if (use) use.setAttribute('href', '#i-copy');
  }, 1400);
}

function safeLink(value) {
  try {
    const url = new URL(value);
    return ['http:', 'https:', 'mailto:'].includes(url.protocol) ? url.toString() : null;
  } catch {
    return null;
  }
}

function appendInline(parent, text) {
  const pattern = /`([^`\n]+)`|\*\*([^*\n]+)\*\*|__([^_\n]+)__|\[([^\]\n]+)\]\(([^)\s]+)\)/g;
  let cursor = 0;
  let match;
  while ((match = pattern.exec(text))) {
    if (match.index > cursor) parent.append(document.createTextNode(text.slice(cursor, match.index)));
    if (match[1] !== undefined) {
      const code = document.createElement('code');
      code.textContent = match[1];
      parent.append(code);
    } else if (match[2] !== undefined || match[3] !== undefined) {
      const strong = document.createElement('strong');
      appendInline(strong, match[2] !== undefined ? match[2] : match[3]);
      parent.append(strong);
    } else {
      const url = safeLink(match[5]);
      if (!url) {
        parent.append(document.createTextNode(match[0]));
      } else {
        const link = document.createElement('a');
        link.href = url;
        link.textContent = match[4];
        link.title = url;
        link.addEventListener('click', (event) => {
          event.preventDefault();
          api.openExternal(url).catch((error) => toast(cleanErrorMessage(error)));
        });
        parent.append(link);
      }
    }
    cursor = pattern.lastIndex;
  }
  if (cursor < text.length) parent.append(document.createTextNode(text.slice(cursor)));
}

function isTableStart(lines, index) {
  if (index + 1 >= lines.length || !lines[index].includes('|')) return false;
  const separator = lines[index + 1].trim();
  return /^\|?\s*:?-{3,}:?\s*(?:\|\s*:?-{3,}:?\s*)+\|?$/.test(separator);
}

function splitTableRow(line) {
  let value = line.trim();
  if (value.startsWith('|')) value = value.slice(1);
  if (value.endsWith('|')) value = value.slice(0, -1);
  return value.split('|').map((cell) => cell.trim());
}

function isBlockStart(lines, index) {
  const line = lines[index];
  return /^```/.test(line)
    || /^#{1,6}\s+/.test(line)
    || /^\s*(?:[-*+]|\d+\.)\s+/.test(line)
    || /^>\s?/.test(line)
    || /^(?:---+|\*\*\*+)\s*$/.test(line)
    || isTableStart(lines, index);
}

function markdownToFragment(source) {
  const root = document.createDocumentFragment();
  const lines = String(source || '').replace(/\r\n?/g, '\n').split('\n');
  let index = 0;

  while (index < lines.length) {
    const line = lines[index];
    if (!line.trim()) {
      index++;
      continue;
    }

    const fence = /^```\s*([^\s`]*)/.exec(line);
    if (fence) {
      const code = [];
      index++;
      while (index < lines.length && !/^```\s*$/.test(lines[index])) code.push(lines[index++]);
      if (index < lines.length) index++;
      root.append(createCodeBlock(code.join('\n'), fence[1] || 'text'));
      continue;
    }

    const heading = /^(#{1,6})\s+(.+)$/.exec(line);
    if (heading) {
      const element = document.createElement(`h${Math.min(heading[1].length, 4)}`);
      appendInline(element, heading[2]);
      root.append(element);
      index++;
      continue;
    }

    if (/^(?:---+|\*\*\*+)\s*$/.test(line)) {
      root.append(document.createElement('hr'));
      index++;
      continue;
    }

    if (isTableStart(lines, index)) {
      const table = document.createElement('table');
      const head = document.createElement('thead');
      const headRow = document.createElement('tr');
      for (const cellText of splitTableRow(line)) {
        const cell = document.createElement('th');
        appendInline(cell, cellText);
        headRow.append(cell);
      }
      head.append(headRow);
      const body = document.createElement('tbody');
      index += 2;
      while (index < lines.length && lines[index].includes('|') && lines[index].trim()) {
        const row = document.createElement('tr');
        for (const cellText of splitTableRow(lines[index])) {
          const cell = document.createElement('td');
          appendInline(cell, cellText);
          row.append(cell);
        }
        body.append(row);
        index++;
      }
      table.append(head, body);
      root.append(table);
      continue;
    }

    const listMatch = /^\s*([-*+]|\d+\.)\s+/.exec(line);
    if (listMatch) {
      const ordered = /\d/.test(listMatch[1]);
      const list = document.createElement(ordered ? 'ol' : 'ul');
      while (index < lines.length) {
        const itemMatch = ordered ? /^\s*\d+\.\s+(.+)$/.exec(lines[index]) : /^\s*[-*+]\s+(.+)$/.exec(lines[index]);
        if (!itemMatch) break;
        const item = document.createElement('li');
        appendInline(item, itemMatch[1]);
        list.append(item);
        index++;
      }
      root.append(list);
      continue;
    }

    if (/^>\s?/.test(line)) {
      const quote = document.createElement('blockquote');
      const linesInQuote = [];
      while (index < lines.length && /^>\s?/.test(lines[index])) linesInQuote.push(lines[index++].replace(/^>\s?/, ''));
      const paragraph = document.createElement('p');
      linesInQuote.forEach((value, lineIndex) => {
        if (lineIndex) paragraph.append(document.createElement('br'));
        appendInline(paragraph, value);
      });
      quote.append(paragraph);
      root.append(quote);
      continue;
    }

    const paragraph = document.createElement('p');
    const paragraphLines = [];
    while (index < lines.length && lines[index].trim()) {
      if (paragraphLines.length && isBlockStart(lines, index)) break;
      paragraphLines.push(lines[index++]);
    }
    paragraphLines.forEach((value, lineIndex) => {
      if (lineIndex) paragraph.append(document.createElement('br'));
      appendInline(paragraph, value);
    });
    root.append(paragraph);
  }
  return root;
}

function renderMarkdown(container, text) {
  container.replaceChildren(markdownToFragment(text));
}

function renderToolTrace(tools) {
  if (!Array.isArray(tools) || !tools.length) return null;
  const details = document.createElement('details');
  details.className = 'tool-trace';
  const summary = document.createElement('summary');
  summary.append(icon('i-command'));
  const label = document.createElement('span');
  label.textContent = `已调用 ${tools.length} 个能力`;
  summary.append(label);
  const list = document.createElement('ol');
  list.className = 'tool-trace-list';
  for (const item of tools) {
    const li = document.createElement('li');
    li.textContent = String(item);
    list.append(li);
  }
  details.append(summary, list);
  return details;
}

function renderAssistantMessage(message) {
  const article = document.createElement('article');
  article.className = 'message message-assistant';
  const avatar = document.createElement('div');
  avatar.className = 'assistant-avatar';
  avatar.append(icon('i-spark'));
  const body = document.createElement('div');
  body.className = 'assistant-body';
  const heading = document.createElement('div');
  heading.className = 'assistant-heading';
  const name = document.createElement('strong');
  name.textContent = 'Neo';
  heading.append(name);
  if (message.model) {
    const model = document.createElement('span');
    model.textContent = message.model;
    heading.append(model);
  }
  if (message.mode && message.mode !== 'chat') {
    const badge = document.createElement('span');
    badge.className = 'message-label';
    badge.textContent = MODES[message.mode] ? MODES[message.mode].label : message.mode.toUpperCase();
    heading.append(badge);
  }
  body.append(heading);

  if (message.durationMs) {
    const note = document.createElement('div');
    note.className = 'message-note';
    note.textContent = `${(message.durationMs / 1000).toFixed(message.durationMs < 10000 ? 1 : 0)} 秒`;
    body.append(note);
  }

  if (message.structured) {
    body.append(createCodeBlock(message.content, message.mode === 'plan' ? 'neo plan' : 'neo', 'plan-block'));
  } else if (message.mode === 'plan') {
    body.append(createCodeBlock(message.content, 'neo plan', 'plan-block'));
  } else {
    const content = document.createElement('div');
    content.className = 'markdown';
    renderMarkdown(content, message.content);
    body.append(content);
  }
  const trace = renderToolTrace(message.tools);
  if (trace) body.append(trace);
  article.append(avatar, body);
  return article;
}

function renderPending() {
  const pending = state.pending;
  if (!pending) return null;
  const article = document.createElement('article');
  article.className = 'message message-assistant';
  const avatar = document.createElement('div');
  avatar.className = 'assistant-avatar';
  avatar.append(icon('i-spark'));
  const body = document.createElement('div');
  body.className = 'assistant-body';
  const heading = document.createElement('div');
  heading.className = 'assistant-heading';
  const name = document.createElement('strong');
  name.textContent = 'Neo';
  const mode = document.createElement('span');
  mode.textContent = MODES[pending.mode].label;
  heading.append(name, mode);
  const card = document.createElement('div');
  card.className = 'pending-card';
  const orbit = document.createElement('span');
  orbit.className = 'pending-orbit';
  const copy = document.createElement('span');
  copy.className = 'pending-copy';
  const strong = document.createElement('strong');
  strong.textContent = pending.mode === 'chat' ? '正在理解任务并调用能力…' : pending.mode === 'plan' ? '正在生成并校验计划…' : '正在执行任务…';
  const elapsed = document.createElement('span');
  elapsed.id = 'pending-elapsed';
  elapsed.textContent = '0.0 秒';
  copy.append(strong, elapsed);
  card.append(orbit, copy);
  body.append(heading, card);
  article.append(avatar, body);
  return article;
}

function renderWelcome() {
  const welcome = document.createElement('div');
  welcome.className = 'welcome';
  const mark = document.createElement('div');
  mark.className = 'welcome-mark';
  mark.append(icon('i-neo-mark', 'icon neo-logo'));
  const kicker = document.createElement('div');
  kicker.className = 'welcome-kicker';
  kicker.textContent = 'LOCAL AGENT WORKSPACE';
  const title = document.createElement('h1');
  title.textContent = '今天想让 Neo 完成什么？';
  const copy = document.createElement('p');
  copy.textContent = '把目标说清楚。Neo 会在当前工作区里选择已有能力，遵守 Policy，并用同一个会话继续推进任务。';
  const suggestions = document.createElement('div');
  suggestions.className = 'suggestions';
  const cards = [
    { icon: 'i-map', title: '梳理当前工作区', text: '概览目录、关键入口与运行方式', prompt: '梳理当前工作区的目录结构、关键入口和运行方式，指出最重要的三个文件。', mode: 'chat' },
    { icon: 'i-branch', title: '检查工作区状态', text: '查看未提交改动与潜在风险', prompt: '检查当前工作区的未提交改动，概述每个改动的影响和潜在风险。', mode: 'chat' },
    { icon: 'i-terminal', title: '规划一项任务', text: '先得到可检查的 DAG，再决定是否执行', prompt: '把这项任务拆成可验证的执行计划：', mode: 'plan' },
  ];
  for (const item of cards) {
    const button = document.createElement('button');
    button.type = 'button';
    button.className = 'suggestion-card';
    const badge = document.createElement('span');
    badge.className = 'suggestion-icon';
    badge.append(icon(item.icon));
    const strong = document.createElement('strong');
    strong.textContent = item.title;
    const text = document.createElement('span');
    text.textContent = item.text;
    button.append(badge, strong, text);
    button.addEventListener('click', () => {
      state.mode = item.mode;
      els.message_input.value = item.prompt;
      updateComposer();
      resizeInput();
      els.message_input.focus();
      els.message_input.setSelectionRange(item.prompt.length, item.prompt.length);
    });
    suggestions.append(button);
  }
  welcome.append(mark, kicker, title, copy, suggestions);
  return welcome;
}

function renderConversation({ scroll = true } = {}) {
  const inner = els.conversation_inner;
  inner.replaceChildren();
  if (!state.messages.length && !state.pending) {
    inner.classList.add('is-empty');
    inner.append(renderWelcome());
  } else {
    inner.classList.remove('is-empty');
    for (const message of state.messages) {
      if (message.role === 'user') {
        const article = document.createElement('article');
        article.className = 'message message-user';
        const bubble = document.createElement('div');
        bubble.className = 'user-bubble';
        bubble.textContent = message.content;
        article.append(bubble);
        if (Array.isArray(message.attachments) && message.attachments.length) {
          const files = document.createElement('div');
          files.className = 'user-attachments';
          for (const file of message.attachments) {
            const chip = document.createElement('span');
            chip.append(icon('i-file'));
            const name = document.createElement('b');
            name.textContent = file;
            chip.append(name);
            files.append(chip);
          }
          article.append(files);
        }
        inner.append(article);
      } else if (message.role === 'assistant') {
        inner.append(renderAssistantMessage(message));
      } else if (message.role === 'error') {
        const article = document.createElement('article');
        article.className = 'message message-assistant';
        const avatar = document.createElement('div');
        avatar.className = 'assistant-avatar';
        avatar.append(icon('i-spark'));
        const card = document.createElement('div');
        card.className = 'error-card';
        const copy = document.createElement('div');
        copy.className = 'error-copy';
        const messageText = document.createElement('span');
        messageText.textContent = message.content;
        copy.append(messageText);
        if (message.retryText) {
          const retry = document.createElement('button');
          retry.type = 'button';
          retry.className = 'error-recovery';
          retry.textContent = '放回输入框';
          retry.addEventListener('click', () => {
            state.mode = message.mode || 'chat';
            state.attachments = Array.isArray(message.attachments) ? [...message.attachments] : [];
            els.message_input.value = message.retryText;
            resizeInput();
            renderAttachments();
            renderModeMenu();
            updateComposer();
            els.message_input.focus();
          });
          copy.append(retry);
        }
        card.append(icon('i-x'), copy);
        article.append(avatar, card);
        inner.append(article);
      } else if (message.role === 'notice') {
        const note = document.createElement('div');
        note.className = 'message stopped-card';
        note.textContent = message.content;
        inner.append(note);
      }
    }
    const pending = renderPending();
    if (pending) inner.append(pending);
  }
  renderIdentity();
  if (scroll) {
    requestAnimationFrame(() => {
      els.conversation.scrollTop = els.conversation.scrollHeight;
    });
  }
}

function updatePendingElapsed() {
  if (!state.pending) return;
  const element = document.getElementById('pending-elapsed');
  if (!element) return;
  const seconds = (Date.now() - state.pending.startedAt) / 1000;
  element.textContent = `${seconds.toFixed(seconds < 10 ? 1 : 0)} 秒`;
}

async function selectSession(id, { forceNew = false } = {}) {
  if (state.busy) {
    toast('当前任务完成后才能切换会话');
    return;
  }
  if (!forceNew && id === state.currentSessionId) return;
  try {
    const session = await api.getSession({ workspace: state.currentWorkspace, id });
    state.currentSessionId = id;
    state.messages = session.messages.map((message) => ({ role: message.role, content: message.content }));
    rememberSession(id);
    renderSidebar();
    renderConversation();
  } catch (error) {
    toast(cleanErrorMessage(error));
  }
}

function newThread() {
  if (state.view === 'entities') {
    newEntityDraft();
    return;
  }
  if (state.busy) {
    toast('请先停止或等待当前任务完成');
    return;
  }
  state.currentSessionId = null;
  state.messages = [];
  state.mode = 'chat';
  state.attachments = [];
  rememberSession(null);
  closePopovers();
  closeMention();
  closePalette();
  renderAttachments();
  renderSidebar();
  renderConversation();
  updateComposer();
  els.message_input.value = '';
  resizeInput();
  els.message_input.focus();
}

function applyBootstrap(data) {
  state.currentWorkspace = data.currentWorkspace;
  state.workspaces = data.workspaces;
  state.settings = data.settings || { profiles: [], workspaces: [] };
  state.sessions = data.sessions;
  state.entities = Array.isArray(data.entities) ? data.entities : [];
  state.attachments = [];
  state.changes = null;
  state.changesDirty = true;
  applyRuntime(data.runtime);
  renderWorkspaceMenu();
  const remembered = savedSessionId();
  const selected = data.sessions.find((session) => session.id === remembered) || data.sessions[0] || null;
  state.currentSessionId = selected ? selected.id : null;
  state.messages = [];
  if (selected) {
    rememberSession(selected.id);
    api.getSession({ workspace: state.currentWorkspace, id: selected.id })
      .then((session) => {
        state.messages = session.messages.map((message) => ({ role: message.role, content: message.content }));
        renderConversation();
      })
      .catch((error) => toast(cleanErrorMessage(error)));
  }
  renderSidebar();
  renderConversation();
  renderAttachments();
  updateChangesBadges(0);
  closeMention();
  closePalette();
  updateComposer();
  refreshChanges(true);
  if (state.view === 'entities') {
    const preferred = state.activeEntityId;
    const selected = state.entities.find((entity) => entity.id === preferred) || state.entities[0] || null;
    if (selected) selectEntity(selected.id);
    else {
      state.activeEntity = null;
      state.activeEntityId = null;
      renderEntityStage();
      renderEntitySidebar();
    }
  }
}

async function switchWorkspace(workspace) {
  if (state.busy) {
    toast('当前任务完成后才能切换工作区');
    return;
  }
  try {
    const data = await api.switchWorkspace(workspace);
    applyBootstrap(data);
  } catch (error) {
    toast(cleanErrorMessage(error));
  }
}

async function pickWorkspace() {
  if (state.busy) {
    toast('当前任务完成后才能切换工作区');
    return;
  }
  try {
    const data = await api.pickWorkspace();
    if (data) applyBootstrap(data);
  } catch (error) {
    toast(cleanErrorMessage(error));
  }
}

function closeWorkspaceMenu() {
  els.workspace_menu.hidden = true;
  els.workspace_button.setAttribute('aria-expanded', 'false');
}

function closeModeMenu() {
  els.mode_menu.hidden = true;
  els.mode_button.setAttribute('aria-expanded', 'false');
}

function closePopovers() {
  closeWorkspaceMenu();
  closeModeMenu();
}

function setContextOpen(open) {
  els.context_drawer.classList.toggle('open', open);
  els.context_drawer.setAttribute('aria-hidden', String(!open));
  els.context_toggle.classList.toggle('active', open && state.drawerTab === 'context');
  els.changes_toggle.classList.toggle('active', open && state.drawerTab === 'changes');
  els.scrim.hidden = !open;
}

function askDeleteSession(session) {
  if (state.busy) {
    toast('当前任务完成后才能删除会话');
    return;
  }
  state.deleteTarget = session;
  els.delete_description.textContent = `“${session.title}”将从当前工作区移除，此操作无法撤销。`;
  els.delete_modal.hidden = false;
  els.delete_cancel.focus();
}

function closeDeleteModal() {
  state.deleteTarget = null;
  els.delete_modal.hidden = true;
}

async function confirmDelete() {
  if (!state.deleteTarget) return;
  const target = state.deleteTarget;
  els.delete_confirm.disabled = true;
  try {
    await api.deleteSession({ workspace: state.currentWorkspace, id: target.id });
    closeDeleteModal();
    state.sessions = state.sessions.filter((session) => session.id !== target.id);
    if (state.currentSessionId === target.id) {
      state.currentSessionId = null;
      state.messages = [];
      rememberSession(null);
    }
    renderSidebar();
    renderConversation();
    toast('会话已删除');
  } catch (error) {
    toast(cleanErrorMessage(error));
  } finally {
    els.delete_confirm.disabled = false;
  }
}

async function refreshSessions() {
  try {
    state.sessions = await api.listSessions(state.currentWorkspace);
    renderSidebar();
    renderIdentity();
  } catch {
    // 会话列表刷新失败不影响已经收到的回复。
  }
}

async function sendMessage() {
  if (state.busy) {
    await stopTask();
    return;
  }
  const raw = els.message_input.value.trim();
  if (!raw) return;
  const action = /^\/(new|files|changes|context)$/i.exec(raw);
  if (action) {
    const command = action[1].toLowerCase();
    els.message_input.value = '';
    resizeInput();
    closeMention();
    updateComposer();
    if (command === 'new') newThread();
    else if (command === 'files') openPalette('files');
    else if (command === 'changes') openDrawer('changes');
    else openDrawer('context');
    return;
  }
  const parsed = outgoingTask(raw);
  const mode = parsed.mode;
  const message = parsed.message;
  if (!message) {
    state.mode = mode;
    renderModeMenu();
    updateComposer();
    return;
  }
  if (!state.runtime || !state.runtime.ready) {
    toast('Neo 本地运行环境尚未就绪，请查看运行上下文');
    setContextOpen(true);
    return;
  }
  if (state.mode !== mode) {
    state.mode = mode;
    renderModeMenu();
    updateComposer();
  }
  const attachments = [...state.attachments];
  const prompt = decoratedPrompt(message, attachments);

  let sessionId = state.currentSessionId;
  try {
    if (mode === 'chat' && !sessionId) {
      const created = await api.createSessionId(state.currentWorkspace);
      sessionId = created.id;
      state.currentSessionId = sessionId;
      rememberSession(sessionId);
      renderSidebar();
    }
  } catch (error) {
    toast(cleanErrorMessage(error));
    return;
  }

  const requestId = crypto.randomUUID();
  state.messages.push({ role: 'user', content: message, attachments });
  state.busy = true;
  state.requestId = requestId;
  state.pending = { mode, startedAt: Date.now() };
  state.attachments = [];
  els.message_input.value = '';
  resizeInput();
  closeMention();
  renderAttachments();
  updateComposer();
  renderSidebar();
  renderConversation();
  clearInterval(state.pendingTimer);
  state.pendingTimer = setInterval(updatePendingElapsed, 100);

  try {
    const result = await api.run({
      workspace: state.currentWorkspace,
      sessionId: sessionId || undefined,
      mode,
      message: prompt,
      requestId,
    });
    clearInterval(state.pendingTimer);
    state.busy = false;
    state.requestId = null;
    state.pending = null;
    updateComposer();

    if (result.cancelled) {
      state.messages.push({ role: 'notice', content: '任务已停止。' });
    } else {
      state.messages.push({
        role: 'assistant',
        content: result.content,
        tools: result.tools || [],
        model: result.model || (mode === 'chat' && state.runtime ? state.runtime.model.name : ''),
        mode: result.mode,
        durationMs: result.durationMs,
        structured: Boolean(result.structured),
      });
      if (result.diagnostics) {
        console.warn('neo diagnostics:', result.diagnostics);
      }
      if (mode === 'chat') await refreshSessions();
      state.changesDirty = true;
      refreshChanges(false);
    }
  } catch (error) {
    clearInterval(state.pendingTimer);
    state.busy = false;
    state.requestId = null;
    state.pending = null;
    state.messages.push({
      role: 'error',
      content: cleanErrorMessage(error),
      retryText: message,
      mode,
      attachments: [...attachments],
    });
    updateComposer();
  }
  renderConversation();
  renderIdentity();
}

async function stopTask() {
  if (!state.busy || !state.requestId) return;
  els.send_button.disabled = true;
  els.send_hint.textContent = '正在停止…';
  try {
    await api.cancel({ requestId: state.requestId });
  } catch (error) {
    toast(cleanErrorMessage(error));
    els.send_button.disabled = false;
  }
}

function attachEvents() {
  els.new_thread.addEventListener('click', newThread);
  els.view_chat.addEventListener('click', () => switchView('chat'));
  els.view_entities.addEventListener('click', () => switchView('entities'));
  els.session_search.addEventListener('input', () => {
    state.search = els.session_search.value;
    renderSidebar();
  });
  els.workspace_button.addEventListener('click', (event) => {
    event.stopPropagation();
    const willOpen = els.workspace_menu.hidden;
    closePopovers();
    closeMention();
    els.workspace_menu.hidden = !willOpen;
    els.workspace_button.setAttribute('aria-expanded', String(willOpen));
  });
  els.mode_button.addEventListener('click', (event) => {
    event.stopPropagation();
    const willOpen = els.mode_menu.hidden;
    closePopovers();
    closeMention();
    renderModeMenu();
    els.mode_menu.hidden = !willOpen;
    els.mode_button.setAttribute('aria-expanded', String(willOpen));
  });
  els.settings_button.addEventListener('click', openSettings);
  els.settings_close.addEventListener('click', closeSettings);
  els.settings_close_backdrop.addEventListener('click', closeSettings);
  els.profile_new.addEventListener('click', clearProfileForm);
  els.settings_add_workspace.addEventListener('click', async () => {
    await pickWorkspace();
    renderSettings();
  });
  els.profile_save.addEventListener('click', async () => {
    try {
      applyBootstrap(await api.saveProfile({
        id: els.profile_id.value,
        label: els.profile_label.value,
        provider: els.profile_provider.value,
        baseUrl: els.profile_base_url.value,
        model: els.profile_model.value,
        apiKey: els.profile_api_key.value,
      }));
      clearProfileForm();
      renderSettings();
      toast('档案已保存');
    } catch (error) {
      toast(cleanErrorMessage(error));
    }
  });
  els.command_button.addEventListener('click', () => openPalette('commands'));
  els.changes_toggle.addEventListener('click', () => {
    const isOpen = els.context_drawer.classList.contains('open') && state.drawerTab === 'changes';
    if (isOpen) setContextOpen(false);
    else openDrawer('changes');
  });
  els.context_toggle.addEventListener('click', () => {
    const isOpen = els.context_drawer.classList.contains('open') && state.drawerTab === 'context';
    if (isOpen) setContextOpen(false);
    else openDrawer('context');
  });
  els.context_close.addEventListener('click', () => setContextOpen(false));
  els.context_footnote_button.addEventListener('click', () => openDrawer('context'));
  els.scrim.addEventListener('click', () => setContextOpen(false));
  els.tab_context.addEventListener('click', () => setDrawerTab('context'));
  els.tab_changes.addEventListener('click', () => setDrawerTab('changes'));
  els.changes_refresh.addEventListener('click', () => refreshChanges(true));
  els.attach_button.addEventListener('click', pickAttachments);
  els.context_workspace_copy.addEventListener('click', async () => {
    await copyText(state.currentWorkspace, els.context_workspace_copy);
    toast('工作区路径已复制');
  });

  els.message_input.addEventListener('input', handleComposerInput);
  els.message_input.addEventListener('keydown', (event) => {
    if (state.mention) {
      if (event.key === 'ArrowDown' || event.key === 'ArrowUp') {
        event.preventDefault();
        const count = state.mention.items.length;
        if (count) {
          const delta = event.key === 'ArrowDown' ? 1 : -1;
          state.mention.index = (state.mention.index + delta + count) % count;
          renderMention();
        }
        return;
      }
      if ((event.key === 'Enter' || event.key === 'Tab') && state.mention.items.length) {
        event.preventDefault();
        selectMention(state.mention.items[state.mention.index]);
        return;
      }
      if (event.key === 'Escape') {
        event.preventDefault();
        closeMention();
        return;
      }
    }
    if (event.key === 'Enter' && !event.shiftKey && !event.isComposing) {
      event.preventDefault();
      if (state.view === 'entities') startEntityFromComposer();
      else if (!state.busy) sendMessage();
    }
  });
  els.send_button.addEventListener('click', () => {
    if (state.view === 'entities') startEntityFromComposer();
    else sendMessage();
  });

  els.palette_backdrop.addEventListener('click', closePalette);
  els.palette_input.addEventListener('input', () => {
    if (!state.palette) return;
    state.palette.query = els.palette_input.value.trim();
    if (state.palette.kind === 'files') loadPaletteFiles(state.palette.query);
    else {
      state.palette.index = 0;
      renderPalette();
    }
  });
  els.palette_input.addEventListener('keydown', (event) => {
    if (!state.palette) return;
    if (event.key === 'Escape') {
      event.preventDefault();
      closePalette();
      return;
    }
    const items = filteredPaletteItems();
    if (event.key === 'ArrowDown' || event.key === 'ArrowUp') {
      event.preventDefault();
      if (!items.length) return;
      const delta = event.key === 'ArrowDown' ? 1 : -1;
      state.palette.index = (state.palette.index + delta + items.length) % items.length;
      renderPalette();
    } else if (event.key === 'Enter' && items.length) {
      event.preventDefault();
      executePaletteItem(items[state.palette.index]);
    }
  });

  els.delete_cancel.addEventListener('click', closeDeleteModal);
  els.delete_confirm.addEventListener('click', confirmDelete);
  els.delete_modal.querySelector('[data-modal-close]').addEventListener('click', closeDeleteModal);

  document.addEventListener('click', (event) => {
    if (!els.workspace_menu.hidden && !els.workspace_menu.contains(event.target) && !els.workspace_button.contains(event.target)) closeWorkspaceMenu();
    if (!els.mode_menu.hidden && !els.mode_menu.contains(event.target) && !els.mode_button.contains(event.target)) closeModeMenu();
    if (state.mention && !els.composer_popover.contains(event.target) && !els.composer.contains(event.target)) closeMention();
  });
  document.addEventListener('keydown', (event) => {
    if (event.key === 'Escape') {
      if (!els.settings_modal.hidden) closeSettings();
      else if (!els.delete_modal.hidden) closeDeleteModal();
      else if (!els.palette_layer.hidden) closePalette();
      else if (state.mention) closeMention();
      else if (els.context_drawer.classList.contains('open')) setContextOpen(false);
      else closePopovers();
    }
  });

  api.onMenu('new-thread', newThread);
  api.onMenu('open-folder', pickWorkspace);
  api.onMenu('attach-files', pickAttachments);
  api.onMenu('command-palette', () => openPalette('commands'));
  api.onMenu('quick-open', () => openPalette('files'));
  api.onMenu('show-changes', () => openDrawer('changes'));
  api.onEntityEvent(handleEntityEvent);
  api.onMenu('focus-search', () => {
    els.session_search.focus();
    els.session_search.select();
  });
}

async function init() {
  cacheElements();
  renderModeMenu();
  attachEvents();
  try {
    const data = await api.bootstrap();
    const isMac = data.runtime.platform === 'darwin';
    document.body.dataset.platform = data.runtime.platform;
    els.new_shortcut.textContent = isMac ? '⌘N' : 'Ctrl N';
    els.search_shortcut.textContent = isMac ? '⌘K' : 'Ctrl K';
    els.send_hint.textContent = isMac ? 'Enter 发送' : 'Enter 发送';
    applyBootstrap(data);
    els.message_input.focus();
  } catch (error) {
    applyRuntime({ ready: false, workspace: { name: 'Neo', branch: '', path: '' }, model: { name: '—', provider: '' }, config: { path: '' }, binary: { ready: false } });
    els.conversation_inner.replaceChildren();
    const card = document.createElement('div');
    card.className = 'error-card';
    card.textContent = `桌面客户端初始化失败：${cleanErrorMessage(error)}`;
    els.conversation_inner.append(card);
  }
}

init();

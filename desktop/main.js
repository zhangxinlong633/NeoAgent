'use strict';

const fs = require('node:fs');
const path = require('node:path');
const { app, BrowserWindow, Menu, dialog, ipcMain, shell, nativeTheme } = require('electron');
const { NeoBackend, assertSessionId, normalizeWorkspace } = require('./backend');
const { EntityRuntime } = require('./entities');
const { ProfileStore } = require('./settings');

const APP_NAME = 'Neo';
const STATE_VERSION = 1;

// 自动化与隔离测试可指定独立状态目录，避免复用日常窗口的最近工作区。
if (process.env.NEO_GUI_USER_DATA) app.setPath('userData', path.resolve(process.env.NEO_GUI_USER_DATA));

let mainWindow = null;
let backend = null;
let entityRuntime = null;
let stateFile = '';
let state = null;
let profiles = null;

function fileExists(pathname) {
  try {
    return fs.statSync(pathname).isDirectory();
  } catch {
    return false;
  }
}

function uniqueWorkspaces(values) {
  const seen = new Set();
  const result = [];
  for (const value of values) {
    if (typeof value !== 'string' || !fileExists(value)) continue;
    let resolved;
    try { resolved = normalizeWorkspace(value); } catch { continue; }
    if (seen.has(resolved)) continue;
    seen.add(resolved);
    result.push(resolved);
  }
  return result;
}

function loadState() {
  const fallback = { version: STATE_VERSION, currentWorkspace: backend.repoRoot, workspaces: [backend.repoRoot] };
  try {
    const saved = JSON.parse(fs.readFileSync(stateFile, 'utf8'));
    const workspaces = uniqueWorkspaces([saved.currentWorkspace, ...(saved.workspaces || []), backend.repoRoot]);
    return {
      version: STATE_VERSION,
      workspaces,
      currentWorkspace: workspaces.includes(saved.currentWorkspace) ? saved.currentWorkspace : backend.repoRoot,
    };
  } catch {
    return fallback;
  }
}

function saveState() {
  try {
    fs.mkdirSync(path.dirname(stateFile), { recursive: true });
    const temp = `${stateFile}.tmp`;
    fs.writeFileSync(temp, `${JSON.stringify(state, null, 2)}\n`, { mode: 0o600 });
    fs.renameSync(temp, stateFile);
  } catch {
    // 状态只保存最近工作区；写入失败不应影响对话。
  }
}

function allowedWorkspace(value) {
  const resolved = normalizeWorkspace(value);
  if (!state.workspaces.includes(resolved)) throw new Error('请先通过“打开文件夹”选择该工作区');
  return resolved;
}

function workspaceLabel(value) {
  return path.basename(value) || value;
}

function bootstrapPayload() {
  const workspace = state.currentWorkspace;
  return {
    runtime: backend.runtimeSummary(workspace),
    currentWorkspace: workspace,
    workspaces: state.workspaces.map((value) => ({ path: value, name: workspaceLabel(value) })),
    sessions: backend.listSessions(workspace),
    entities: entityRuntime ? entityRuntime.list(workspace) : [],
    settings: profiles ? profiles.publicState(state.workspaces) : { profiles: [], workspaces: [] },
  };
}

function senderIsMain(event) {
  return mainWindow && !mainWindow.isDestroyed() && event.sender === mainWindow.webContents;
}

function handle(channel, callback) {
  ipcMain.handle(channel, async (event, payload) => {
    if (!senderIsMain(event)) throw new Error('无效的窗口来源');
    return callback(payload);
  });
}

function safeExternalUrl(value) {
  let url;
  try { url = new URL(String(value)); } catch { return null; }
  if (!['http:', 'https:', 'mailto:'].includes(url.protocol)) return null;
  return url.toString();
}

function registerIpc() {
  handle('app:bootstrap', () => bootstrapPayload());

  handle('workspace:pick', async () => {
    const result = await dialog.showOpenDialog(mainWindow, {
      title: '选择 Neo 工作区',
      defaultPath: state.currentWorkspace,
      properties: ['openDirectory', 'createDirectory'],
      buttonLabel: '打开工作区',
    });
    if (result.canceled || !result.filePaths[0]) return null;
    const selected = normalizeWorkspace(result.filePaths[0]);
    state.workspaces = uniqueWorkspaces([selected, ...state.workspaces]);
    state.currentWorkspace = selected;
    saveState();
    return bootstrapPayload();
  });

  handle('workspace:switch', (workspace) => {
    const selected = allowedWorkspace(workspace);
    state.currentWorkspace = selected;
    saveState();
    return bootstrapPayload();
  });

  handle('workspace:remove', (workspace) => {
    const selected = allowedWorkspace(workspace);
    if (state.workspaces.length < 2) throw new Error('至少保留一个工作区');
    state.workspaces = state.workspaces.filter((item) => item !== selected);
    if (state.currentWorkspace === selected) state.currentWorkspace = state.workspaces[0];
    profiles.bindWorkspace(selected, '');
    saveState();
    return bootstrapPayload();
  });

  handle('settings:get', () => profiles.publicState(state.workspaces));

  handle('settings:save-profile', (payload) => {
    profiles.saveProfile(payload || {});
    return bootstrapPayload();
  });

  handle('settings:delete-profile', (id) => {
    profiles.deleteProfile(String(id || ''));
    return bootstrapPayload();
  });

  handle('settings:activate-profile', (id) => {
    profiles.activate(String(id || ''));
    return bootstrapPayload();
  });

  handle('settings:bind-workspace', ({ workspace, profileId }) => {
    profiles.bindWorkspace(allowedWorkspace(workspace), profileId ? String(profileId) : '');
    return bootstrapPayload();
  });

  handle('sessions:list', (workspace) => backend.listSessions(allowedWorkspace(workspace)));
  handle('sessions:get', ({ workspace, id }) => backend.readSession(allowedWorkspace(workspace), assertSessionId(id)));
  handle('sessions:delete', ({ workspace, id }) => backend.deleteSession(allowedWorkspace(workspace), assertSessionId(id)));
  handle('sessions:create-id', (workspace) => backend.createSessionId(allowedWorkspace(workspace)));
  handle('workspace:search-files', ({ workspace, query }) =>
    backend.searchWorkspaceFiles(allowedWorkspace(workspace), query));
  handle('workspace:pick-files', async (workspace) => {
    const selectedWorkspace = allowedWorkspace(workspace);
    const result = await dialog.showOpenDialog(mainWindow, {
      title: '添加上下文文件',
      defaultPath: selectedWorkspace,
      properties: ['openFile', 'multiSelections'],
      buttonLabel: '添加文件',
    });
    if (result.canceled) return { files: [], rejected: 0 };
    return backend.relativeWorkspaceFiles(selectedWorkspace, result.filePaths);
  });
  handle('git:changes', (workspace) => backend.getGitChanges(allowedWorkspace(workspace)));

  handle('entities:list', (workspace) => entityRuntime.list(allowedWorkspace(workspace)));
  handle('entities:get', ({ workspace, id }) => entityRuntime.get(allowedWorkspace(workspace), id));
  handle('entities:start', (request) => entityRuntime.start({
    ...request,
    workspace: allowedWorkspace(request && request.workspace),
  }));
  handle('entities:pause', ({ workspace, id }) => entityRuntime.pause(allowedWorkspace(workspace), id));
  handle('entities:resume', ({ workspace, id }) => entityRuntime.resume(allowedWorkspace(workspace), id));
  handle('entities:cancel', ({ workspace, id }) => entityRuntime.cancel(allowedWorkspace(workspace), id));
  handle('entities:approval', ({ workspace, id, allow }) =>
    entityRuntime.respondApproval(allowedWorkspace(workspace), id, Boolean(allow)));
  handle('entities:delete', ({ workspace, id }) => entityRuntime.remove(allowedWorkspace(workspace), id));

  handle('neo:run', (request) => {
    if (!request || typeof request !== 'object') throw new Error('请求格式无效');
    return backend.run({ ...request, workspace: allowedWorkspace(request.workspace) });
  });
  handle('neo:cancel', ({ requestId }) => backend.cancel(String(requestId || '')));
  handle('app:open-external', (url) => {
    const safe = safeExternalUrl(url);
    if (!safe) throw new Error('不支持打开该链接');
    return shell.openExternal(safe);
  });
}

function sendMenu(name) {
  if (mainWindow && !mainWindow.isDestroyed()) mainWindow.webContents.send(`menu:${name}`);
}

function buildMenu() {
  const isMac = process.platform === 'darwin';
  const template = [
    ...(isMac ? [{
      label: APP_NAME,
      submenu: [
        { role: 'about', label: '关于 Neo' },
        { type: 'separator' },
        { role: 'hide', label: '隐藏 Neo' },
        { role: 'hideOthers', label: '隐藏其他' },
        { role: 'unhide', label: '全部显示' },
        { type: 'separator' },
        { role: 'quit', label: '退出 Neo' },
      ],
    }] : []),
    {
      label: '文件',
      submenu: [
        { label: '新会话', accelerator: 'CmdOrCtrl+N', click: () => sendMenu('new-thread') },
        { label: '打开工作区…', accelerator: 'CmdOrCtrl+Shift+O', click: () => sendMenu('open-folder') },
        { label: '添加上下文文件…', accelerator: 'CmdOrCtrl+O', click: () => sendMenu('attach-files') },
        { type: 'separator' },
        isMac ? { role: 'close', label: '关闭窗口' } : { role: 'quit', label: '退出' },
      ],
    },
    {
      label: '编辑',
      submenu: [
        { role: 'undo', label: '撤销' },
        { role: 'redo', label: '重做' },
        { type: 'separator' },
        { role: 'cut', label: '剪切' },
        { role: 'copy', label: '复制' },
        { role: 'paste', label: '粘贴' },
        { role: 'selectAll', label: '全选' },
        { type: 'separator' },
        { label: '搜索会话', accelerator: 'CmdOrCtrl+K', click: () => sendMenu('focus-search') },
        { label: '命令面板…', accelerator: 'CmdOrCtrl+Shift+P', click: () => sendMenu('command-palette') },
        { label: '快速打开文件…', accelerator: 'CmdOrCtrl+P', click: () => sendMenu('quick-open') },
      ],
    },
    {
      label: '显示',
      submenu: [
        { label: '查看工作区改动', accelerator: 'CmdOrCtrl+Shift+G', click: () => sendMenu('show-changes') },
        { type: 'separator' },
        { role: 'reload', label: '重新载入' },
        { role: 'resetZoom', label: '实际大小' },
        { role: 'zoomIn', label: '放大' },
        { role: 'zoomOut', label: '缩小' },
        { type: 'separator' },
        { role: 'togglefullscreen', label: '切换全屏' },
        ...(!app.isPackaged ? [{ type: 'separator' }, { role: 'toggleDevTools', label: '开发者工具' }] : []),
      ],
    },
    { role: 'windowMenu', label: '窗口' },
  ];
  Menu.setApplicationMenu(Menu.buildFromTemplate(template));
}

function createWindow() {
  const isMac = process.platform === 'darwin';
  mainWindow = new BrowserWindow({
    width: 1400,
    height: 900,
    minWidth: 960,
    minHeight: 640,
    show: false,
    backgroundColor: '#060b14',
    title: APP_NAME,
    ...(isMac ? {
      titleBarStyle: 'hiddenInset',
      trafficLightPosition: { x: 18, y: 19 },
    } : { autoHideMenuBar: true }),
    webPreferences: {
      preload: path.join(__dirname, 'preload.js'),
      contextIsolation: true,
      nodeIntegration: false,
      sandbox: true,
      spellcheck: true,
    },
  });

  mainWindow.once('ready-to-show', () => mainWindow.show());
  mainWindow.on('closed', () => { mainWindow = null; });
  mainWindow.webContents.setWindowOpenHandler(({ url }) => {
    const safe = safeExternalUrl(url);
    if (safe) shell.openExternal(safe);
    return { action: 'deny' };
  });
  mainWindow.webContents.on('will-navigate', (event, url) => {
    if (!url.startsWith('file:')) {
      event.preventDefault();
      const safe = safeExternalUrl(url);
      if (safe) shell.openExternal(safe);
    }
  });
  mainWindow.loadFile(path.join(__dirname, 'src', 'index.html'));

  if (process.env.NEO_GUI_SMOKE === '1') {
    mainWindow.webContents.once('did-finish-load', () => {
      setTimeout(async () => {
        try {
          const image = await mainWindow.webContents.capturePage();
          const target = process.env.NEO_GUI_SCREENSHOT || path.join(app.getPath('temp'), 'neo-desktop.png');
          fs.writeFileSync(target, image.toPNG());
        } finally {
          app.quit();
        }
      }, 1200);
    });
  }
}

const hasLock = app.requestSingleInstanceLock();
if (!hasLock) {
  app.quit();
} else {
  app.on('second-instance', () => {
    if (!mainWindow) return;
    if (mainWindow.isMinimized()) mainWindow.restore();
    mainWindow.focus();
  });

  app.whenReady().then(() => {
    app.setName(APP_NAME);
    nativeTheme.themeSource = 'dark';
    const pkg = JSON.parse(fs.readFileSync(path.join(__dirname, 'package.json'), 'utf8'));
    backend = new NeoBackend({ repoRoot: path.resolve(__dirname, '..'), version: pkg.version });
    profiles = new ProfileStore(path.join(app.getPath('userData'), 'desktop-profiles.json'));
    backend.setProfileEnv((workspace) => profiles.envFor(workspace));
    entityRuntime = new EntityRuntime({
      repoRoot: backend.repoRoot,
      neoPath: backend.neoPath,
      configPath: backend.configPath,
      env: backend.env,
      profileEnv: (workspace) => profiles.envFor(workspace),
      emit: (event) => {
        if (mainWindow && !mainWindow.isDestroyed()) mainWindow.webContents.send('entities:event', event);
      },
    });
    stateFile = path.join(app.getPath('userData'), 'desktop-state.json');
    state = loadState();
    registerIpc();
    buildMenu();
    createWindow();
  });

  app.on('activate', () => {
    if (BrowserWindow.getAllWindows().length === 0) createWindow();
  });

  app.on('window-all-closed', () => {
    if (process.platform !== 'darwin') app.quit();
  });

  app.on('before-quit', () => {
    if (backend) backend.dispose();
    if (entityRuntime) entityRuntime.dispose();
  });
}

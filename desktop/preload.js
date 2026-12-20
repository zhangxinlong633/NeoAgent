'use strict';

const { contextBridge, ipcRenderer } = require('electron');

const invoke = (channel) => (...args) => ipcRenderer.invoke(channel, ...args);

contextBridge.exposeInMainWorld('neoDesktop', {
  bootstrap: invoke('app:bootstrap'),
  pickWorkspace: invoke('workspace:pick'),
  switchWorkspace: invoke('workspace:switch'),
  removeWorkspace: invoke('workspace:remove'),
  getSettings: invoke('settings:get'),
  saveProfile: invoke('settings:save-profile'),
  deleteProfile: invoke('settings:delete-profile'),
  activateProfile: invoke('settings:activate-profile'),
  bindWorkspaceProfile: invoke('settings:bind-workspace'),
  listSessions: invoke('sessions:list'),
  getSession: invoke('sessions:get'),
  deleteSession: invoke('sessions:delete'),
  createSessionId: invoke('sessions:create-id'),
  searchFiles: invoke('workspace:search-files'),
  pickFiles: invoke('workspace:pick-files'),
  getChanges: invoke('git:changes'),
  listEntities: invoke('entities:list'),
  getEntity: invoke('entities:get'),
  startEntity: invoke('entities:start'),
  pauseEntity: invoke('entities:pause'),
  resumeEntity: invoke('entities:resume'),
  cancelEntity: invoke('entities:cancel'),
  respondEntityApproval: invoke('entities:approval'),
  deleteEntity: invoke('entities:delete'),
  run: invoke('neo:run'),
  cancel: invoke('neo:cancel'),
  openExternal: invoke('app:open-external'),
  onEntityEvent: (callback) => {
    const listener = (_event, payload) => callback(payload);
    ipcRenderer.on('entities:event', listener);
    return () => ipcRenderer.removeListener('entities:event', listener);
  },
  onMenu: (name, callback) => {
    if (![
      'new-thread', 'open-folder', 'focus-search', 'attach-files',
      'command-palette', 'quick-open', 'show-changes',
    ].includes(name)) return () => {};
    const listener = () => callback();
    ipcRenderer.on(`menu:${name}`, listener);
    return () => ipcRenderer.removeListener(`menu:${name}`, listener);
  },
});

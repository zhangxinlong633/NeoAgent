'use strict';

/*
 * 桌面端模型档案：多套 base_url / 模型名 / API Key，以及工作区与档案的绑定。
 * 密钥只写在本机 userData，权限 0600。对外摘要不返回密钥原文。
 */
const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');

const PROFILE_ID = /^[A-Za-z0-9_-]{1,40}$/;

function maskKey(key) {
  const text = String(key || '');
  if (text.length < 4) return text ? '已保存' : '';
  return `••••${text.slice(-4)}`;
}

function cleanText(value, max) {
  return String(value || '').trim().slice(0, max);
}

class ProfileStore {
  constructor(file) {
    this.file = file;
    this.data = this.load();
  }

  load() {
    try {
      const saved = JSON.parse(fs.readFileSync(this.file, 'utf8'));
      const profiles = Array.isArray(saved.profiles) ? saved.profiles.filter((item) => item && PROFILE_ID.test(item.id)) : [];
      return {
        version: 1,
        activeProfileId: profiles.some((item) => item.id === saved.activeProfileId) ? saved.activeProfileId : (profiles[0] && profiles[0].id) || '',
        profiles,
        workspaceProfiles: saved.workspaceProfiles && typeof saved.workspaceProfiles === 'object' ? saved.workspaceProfiles : {},
      };
    } catch {
      return { version: 1, activeProfileId: '', profiles: [], workspaceProfiles: {} };
    }
  }

  save() {
    fs.mkdirSync(path.dirname(this.file), { recursive: true });
    const temp = `${this.file}.tmp`;
    fs.writeFileSync(temp, `${JSON.stringify(this.data, null, 2)}\n`, { mode: 0o600 });
    fs.renameSync(temp, this.file);
  }

  find(id) {
    return this.data.profiles.find((item) => item.id === id) || null;
  }

  profileForWorkspace(workspace) {
    const bound = this.data.workspaceProfiles[workspace];
    return this.find(bound) || this.find(this.data.activeProfileId);
  }

  publicState(workspaces) {
    return {
      activeProfileId: this.data.activeProfileId,
      profiles: this.data.profiles.map((item) => ({
        id: item.id,
        label: item.label,
        provider: item.provider || '',
        baseUrl: item.baseUrl || '',
        model: item.model || '',
        keyConfigured: Boolean(item.apiKey),
        keyHint: maskKey(item.apiKey),
      })),
      workspaces: (workspaces || []).map((workspace) => ({
        path: workspace,
        profileId: this.data.workspaceProfiles[workspace] || '',
      })),
    };
  }

  saveProfile(input) {
    const label = cleanText(input && input.label, 40);
    const baseUrl = cleanText(input && input.baseUrl, 300);
    const model = cleanText(input && input.model, 120);
    const provider = cleanText(input && input.provider, 40);
    if (!label) throw new Error('请填写档案名称');
    if (!baseUrl || !/^https?:\/\//.test(baseUrl)) throw new Error('base_url 需要以 http:// 或 https:// 开头');
    if (!model) throw new Error('请填写模型名');
    let profile = input && input.id ? this.find(String(input.id)) : null;
    if (input && input.id && !profile) throw new Error('档案不存在');
    if (!profile) {
      profile = { id: crypto.randomBytes(6).toString('hex'), apiKey: '' };
      this.data.profiles.push(profile);
    }
    profile.label = label;
    profile.provider = provider;
    profile.baseUrl = baseUrl;
    profile.model = model;
    // 编辑时留空表示保留原密钥，避免界面回填明文。
    if (typeof input.apiKey === 'string' && input.apiKey.trim()) profile.apiKey = input.apiKey.trim();
    if (!profile.apiKey) throw new Error('请填写 API Key');
    if (!this.data.activeProfileId) this.data.activeProfileId = profile.id;
    this.save();
    return profile.id;
  }

  deleteProfile(id) {
    const before = this.data.profiles.length;
    this.data.profiles = this.data.profiles.filter((item) => item.id !== id);
    if (this.data.profiles.length === before) throw new Error('档案不存在');
    if (this.data.activeProfileId === id) this.data.activeProfileId = (this.data.profiles[0] && this.data.profiles[0].id) || '';
    for (const [workspace, profileId] of Object.entries(this.data.workspaceProfiles)) {
      if (profileId === id) delete this.data.workspaceProfiles[workspace];
    }
    this.save();
  }

  activate(id) {
    if (!this.find(id)) throw new Error('档案不存在');
    this.data.activeProfileId = id;
    this.save();
  }

  bindWorkspace(workspace, profileId) {
    if (profileId && !this.find(profileId)) throw new Error('档案不存在');
    if (!profileId) delete this.data.workspaceProfiles[workspace];
    else this.data.workspaceProfiles[workspace] = profileId;
    this.save();
  }

  envFor(workspace) {
    const profile = this.profileForWorkspace(workspace);
    if (!profile) return {};
    return {
      NEO_API_KEY: profile.apiKey,
      NEO_MODEL: profile.model,
      NEO_BASE_URL: profile.baseUrl,
    };
  }
}

module.exports = { ProfileStore, maskKey };

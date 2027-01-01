import { app, BrowserWindow, ipcMain, dialog, shell, clipboard, Menu, Tray, nativeImage, net } from 'electron';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { mkdirSync, symlinkSync, existsSync, realpathSync } from 'node:fs';
import { execFileSync } from 'node:child_process';
import path from 'node:path';
import os from 'node:os';
import { dataDirectory } from '../host/paths.mjs';
import { ensureDaemon, quitDaemon } from '../host/daemon-client.mjs';
import { DesktopLifecycle } from './lifecycle.mjs';
import { controlRequest } from '../host/control.mjs';
import { writePrivate } from '../host/settings.mjs';
import { ReleaseUpdater, quiesceForUpdate, startUpdateJob } from '../host/updates.mjs';
import { desktopLayout } from './runtime-layout.mjs';
import { discoverCodexProjects } from '../host/projects.mjs';
import { createRequire } from 'node:module';
import { probeSharing, stopWindowsSharing, switchDesktop } from './shared-launch.mjs';
import { MacDesktopSharing } from './macos-sharing.mjs';

const directory = dataDirectory();
const layout = desktopLayout({ resourcesPath: process.resourcesPath, appPath: app.getAppPath(), isPackaged: app.isPackaged });
const entry = path.join(path.dirname(fileURLToPath(import.meta.url)), 'ui', 'index.html');
const rendererUrl = pathToFileURL(entry).href;
let window; let tray; let quitting = false; let pairing;
let updater; let installingUpdate = false;
const sharing = process.platform === 'darwin' ? new MacDesktopSharing(layout, directory) : null;
let sharingProfile;
const lifecycle = new DesktopLifecycle({ hasTray: () => !!tray,
  confirm: options => window && !window.isDestroyed() ? dialog.showMessageBox(window, options) : dialog.showMessageBox(options),
  hide: () => window?.hide(), show: showWindow,
  shutdown: () => quitDaemon(directory, layout), quit: () => { quitting = true; app.quit(); },
  report: error => dialog.showMessageBox(window, { type: 'error', title: '未能关闭后台服务', message: error.message }) });
const allowed = new Set(['status', 'configure', 'login', 'cancelLogin', 'logout', 'start', 'stop', 'pair', 'revoke', 'interrupt']);
function trusted(event) {
  if (lifecycle.closing) throw new Error('应用正在关闭，正在停止后台服务。');
  if (!window || event.sender !== window.webContents || event.senderFrame !== window.webContents.mainFrame || event.senderFrame.url !== rendererUrl) {
    throw new Error('本机界面校验失败。');
  }
}
function safeAuthUrl(value) {
  const url = new URL(value);
  if (url.protocol !== 'https:' || url.username || url.password || !['auth.openai.com', 'auth0.openai.com', 'chatgpt.com'].includes(url.hostname)) {
    throw new Error('登录地址不在官方允许列表中。');
  }
  return url.href;
}
function showWindow() { if (window) { window.show(); window.focus(); } }
function formatWindowsSharing(probed, message) {
  return {
    platform: 'win32',
    state: probed.state,
    message: message || probed.message || probed.text,
    canStart: ['off', 'private'].includes(probed.state),
    canStop: Boolean(probed.canStop),
    ...(probed.stopKind ? { stopKind: probed.stopKind } : {}),
    ...(probed.canceled ? { canceled: true } : {})
  };
}
function stopSharingDialog(kind, appLabel, busyCount) {
  if (kind === 'stale') {
    return {
      type: 'warning',
      title: '清理残留共享进程',
      message: '是否清理残留的 Codex 共享进程？',
      detail: busyCount > 0 ?
        `注意：当前仍有 ${busyCount} 个任务正在执行或等待确认。确认后将仅结束确认由 ClawMate 启动的残留共享进程并清理失效控制文件，不会影响其他无关程序。` :
        '将仅结束确认由 ClawMate 启动的残留共享进程并清理失效控制文件，不会影响其他无关程序。',
      buttons: ['取消', '清理残留'],
      defaultId: 0,
      cancelId: 0,
      noLink: true
    };
  }
  return {
    type: busyCount > 0 ? 'warning' : 'question',
    title: '结束 Codex 共享',
    message: `是否结束 Codex 共享并关闭 ${appLabel}？`,
    detail: busyCount > 0 ?
      `注意：当前仍有 ${busyCount} 个任务正在执行或等待确认。结束共享并关闭 ${appLabel} 会中断正在执行的任务，未保存内容可能丢失。` :
      `将请求 ${appLabel} 正常退出并关闭共享后台，ClawMate 连接服务保持运行。若程序未能自动退出，请手动关闭后重试。`,
    buttons: ['取消', '结束共享并关闭'],
    defaultId: 0,
    cancelId: 0,
    noLink: true
  };
}
let switchingDesktop = false;
ipcMain.handle('companion:desktopSharing', async (event, method, threadId) => {
  trusted(event);
  if (!sharing && process.platform !== 'win32') return null;
  if (method === 'status') {
    if (sharing) {
      if (!sharingProfile) {
        await ensureDaemon(directory, layout);
        const snapshot = await controlRequest(directory, 'status');
        sharingProfile = { executable: snapshot.codexExecutable, home: snapshot.codexHome };
      }
      return { platform: 'darwin', ...await sharing.status(sharingProfile) };
    }
    return formatWindowsSharing(await probeSharing(directory));
  }
  if (method === 'stop') {
    if (switchingDesktop || installingUpdate) throw new Error('当前无法结束桌面共享。');
    switchingDesktop = true;
    try {
      const readStatus = async () => {
        trusted(event);
        if (installingUpdate) throw new Error('正在准备更新，请稍后再结束桌面共享。');
        await ensureDaemon(directory, layout);
        const snapshot = await controlRequest(directory, 'status');
        const busyCount = snapshot.tasks.filter(task => ['starting', 'running', 'waitingApproval', 'stopping', 'releasing'].includes(task.status)).length;
        return { snapshot, busyCount };
      };
      if (sharing) {
        const { snapshot, busyCount } = await readStatus();
        sharingProfile = { executable: snapshot.codexExecutable, home: snapshot.codexHome };
        const result = await sharing.stop(sharingProfile, async ({ kind }) => {
          const choice = await dialog.showMessageBox(window, stopSharingDialog(kind, 'ChatGPT', busyCount));
          if (choice.response !== 1 || lifecycle.closing) return false;
          trusted(event);
          if (installingUpdate) throw new Error('正在准备更新，请稍后再结束桌面共享。');
          return true;
        });
        return { platform: 'darwin', ...result };
      }
      const { busyCount } = await readStatus();
      const result = await stopWindowsSharing({
        directory,
        consent: async before => {
          const choice = await dialog.showMessageBox(window, stopSharingDialog(before.stopKind, 'Codex', busyCount));
          if (choice.response !== 1 || lifecycle.closing) return false;
          trusted(event);
          if (installingUpdate) throw new Error('正在准备更新，请稍后再结束桌面共享。');
          return true;
        }
      });
      return formatWindowsSharing(result);
    } finally { switchingDesktop = false; }
  }
  if (!(method === 'start' || method === 'switch' && !sharing) || switchingDesktop || installingUpdate) {
    throw new Error('当前无法切换桌面连接方式。');
  }
  if (threadId != null && (typeof threadId !== 'string' || !/^[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$/i.test(threadId))) {
    throw new Error('无效的 Codex 会话 ID。');
  }
  if (threadId && !sharing) throw new Error('请在重新打开的 Codex 桌面中选择原会话。');
  switchingDesktop = true;
  try {
    const idle = async () => {
      trusted(event);
      if (installingUpdate) throw new Error('正在准备更新，请稍后再切换桌面连接方式。');
      await ensureDaemon(directory, layout);
      const snapshot = await controlRequest(directory, 'status');
      if (snapshot.tasks.some(task => ['starting','running','waitingApproval','stopping','releasing'].includes(task.status))) {
        throw new Error('连接器有任务正在执行，请待任务结束后再切换。');
      }
      return snapshot;
    };
    if (sharing) {
      const snapshot = await idle();
      if (threadId && !snapshot.tasks.some(task => task.id === threadId && task.sharedThread)) {
        throw new Error('这条电脑会话已不在 ClawMate 中，请重新选择。');
      }
      sharingProfile = { executable: snapshot.codexExecutable, home: snapshot.codexHome };
      const result = await sharing.restart(sharingProfile, threadId, async running => {
        const action = running ? '重启 ChatGPT 并启用共享' : '以共享模式打开 ChatGPT';
        const choice = await dialog.showMessageBox(window, { type: 'question', title: '桌面会话共享',
          message: action + '？', detail: running ?
            '请确认 ChatGPT 中正在执行的任务已结束。ClawMate 会等待 ChatGPT 正常退出后再重新打开。' :
            '可以在 ChatGPT 打开目标会话，然后从 ClawMate 的「电脑会话」进入同一条。',
          buttons: ['取消', action], defaultId: 0, cancelId: 0, noLink: true });
        if (choice.response !== 1 || lifecycle.closing) return false;
        await idle();
        return true;
      });
      return { platform: 'darwin', ...result };
    }
    const message = await switchDesktop({ directory, layout,
      openStream: createRequire(import.meta.url)('original-fs').createReadStream,
      consent: async state => (await dialog.showMessageBox(window, {
        type:'question', title:'桌面会话共享', message: state === 'off' ? '以共享方式打开 Codex？' : '重启 Codex 并共享会话？',
        detail:'请先保存草稿并等待桌面任务结束。此次启动将连接本机共享后台，已配对手机可访问已授权项目。下次从原快捷方式打开时使用原启动方式。',
        buttons:['取消', state === 'off' ? '打开共享桌面' : '重启并共享'], defaultId:0, cancelId:0, noLink:true
      })).response === 1,
      idle
    });
    return formatWindowsSharing(await probeSharing(directory), message);
  } finally { switchingDesktop = false; }
});
async function createWindow() {
  window = new BrowserWindow({ width: 1120, height: 800, minWidth: 900, minHeight: 650,
    title: 'ClawMate Codex', backgroundColor: '#f5f6fb', autoHideMenuBar: true,
    webPreferences: { preload: path.join(path.dirname(fileURLToPath(import.meta.url)), 'preload.cjs'),
      sandbox: true, contextIsolation: true, nodeIntegration: false, webSecurity: true, safeDialogs: true } });
  window.webContents.setWindowOpenHandler(() => ({ action: 'deny' }));
  window.webContents.on('will-navigate', event => event.preventDefault());
  window.webContents.session.setPermissionRequestHandler((_contents, _permission, callback) => callback(false));
  window.on('close', event => { if (!quitting) { event.preventDefault(); void lifecycle.requestClose(); } });
  updater = new ReleaseUpdater(directory, { kind: 'desktop', fetcher: (url, options) => net.fetch(url, options) });
  updater.on('change', state => { if (window && !window.isDestroyed()) window.webContents.send('companion:update-state', state); });
  await window.loadFile(entry);
  const check = () => { if (!lifecycle.closing && !installingUpdate && updater.preferences.autoCheck) updater.check().catch(() => {}); };
  const firstCheck = setTimeout(check, 12000); firstCheck.unref();
  const checkTimer = setInterval(check, 6 * 60 * 60000); checkTimer.unref();
  app.once('will-quit', () => { clearTimeout(firstCheck); clearInterval(checkTimer); updater.cancel(); });
  const iconFile = path.join(layout.base, 'icon.png');
  const image = nativeImage.createFromPath(iconFile);
  if (!image.isEmpty()) {
    tray = new Tray(image.resize({ width: 22, height: 22 }));
    tray.setToolTip('ClawMate Codex');
    tray.setContextMenu(Menu.buildFromTemplate([{ label: '打开 ClawMate Codex', click: showWindow },
      { label: '关闭应用', click: () => { void lifecycle.requestClose(false); } }]));
    tray.on('double-click', showWindow);
  }
}
function installTerminal() {
  if (process.platform === 'win32') {
    const folder = path.dirname(layout.launcher).replace(/'/g, "''");
    const script = `$p=[Environment]::GetEnvironmentVariable('Path','User'); $v='${folder}'; if (($p -split ';') -notcontains $v) { [Environment]::SetEnvironmentVariable('Path',($p.TrimEnd(';')+';'+$v),'User') }`;
    execFileSync('powershell.exe', ['-NoProfile', '-NonInteractive', '-Command', script], { windowsHide: true, timeout: 15000 });
    return '终端命令已加入当前用户 PATH，请重新打开终端后运行 clawmate-codex --help。';
  }
  const folder = path.join(os.homedir(), '.local', 'bin'); mkdirSync(folder, { recursive: true });
  const target = path.join(folder, 'clawmate-codex');
  if (existsSync(target)) {
    if (realpathSync(target) !== realpathSync(layout.launcher)) throw new Error('已有同名终端命令，程序没有覆盖它。');
  } else symlinkSync(layout.launcher, target);
  return `已安装 ${target}。若当前 shell 未包含 ~/.local/bin，可直接运行此路径，无需安装 Node.js。`;
}

ipcMain.handle('companion:call', async (event, method, body) => {
  trusted(event);
  if (!allowed.has(method)) throw new Error('不支持的操作。');
  await ensureDaemon(directory, layout);
  if (lifecycle.closing) throw new Error('应用正在关闭，正在停止后台服务。');
  const result = await controlRequest(directory, method, body);
  if (sharing && method === 'status') sharingProfile = { executable: result.codexExecutable, home: result.codexHome };
  if (method === 'pair') pairing = result;
  if (method === 'login') {
    const url = result.authUrl || result.verificationUrl;
    if (url) await shell.openExternal(safeAuthUrl(url));
  }
  return result;
});
ipcMain.handle('companion:choose', async (event, kind) => {
  trusted(event);
  if (!['project', 'cert', 'key'].includes(kind)) throw new Error('不支持的文件选择类型。');
  const selected = await dialog.showOpenDialog(window, { title: kind === 'project' ? '选择允许手机访问的项目文件夹' : '选择证书文件',
    properties: kind === 'project' ? ['openDirectory'] : ['openFile'] });
  return selected.canceled ? '' : selected.filePaths[0];
});
ipcMain.handle('companion:codexRuntime', async (event, action) => {
  trusted(event);
  if (!['choose', 'auto'].includes(action)) throw new Error('不支持的 Codex 选择方式。');

  let filename = '';
  if (action === 'choose') {
    const windows = process.platform === 'win32';
    const mac = process.platform === 'darwin';
    const selection = await dialog.showOpenDialog(window, {
      title: mac ? '选择 ChatGPT.app、Codex.app 或 Codex CLI' : '选择 Codex 可执行文件',
      properties: windows ? ['openFile'] : ['openFile', 'showHiddenFiles'],
      ...(windows ? { filters: [{ name: 'Codex 可执行文件', extensions: ['exe'] }] } : {})
    });
    if (selection.canceled || !selection.filePaths.length) return null;
    filename = selection.filePaths[0];
  }
  await ensureDaemon(directory, layout);
  if (lifecycle.closing) throw new Error('应用正在关闭，正在停止后台服务。');
  return controlRequest(directory, 'selectCodexExecutable', { filename });
});
ipcMain.handle('companion:projects', async event => {
  trusted(event);
  return discoverCodexProjects({ excludeDirectory: directory });
});
ipcMain.handle('companion:export', async event => {
  trusted(event);
  if (!pairing || Date.now() >= pairing.expiresAt) throw new Error('配对信息已过期，请重新生成。');
  const selected = await dialog.showSaveDialog(window, { title: '导出一次性手机配对文件',
    defaultPath: 'phone.clawmate-codex-pair.json', filters: [{ name: 'ClawMate 手机配对', extensions: ['json'] }] });
  if (selected.canceled) return '';
  writePrivate(selected.filePath, pairing.bundle); return selected.filePath;
});
ipcMain.handle('companion:copyPairing', event => {
  trusted(event);
  if (!pairing || Date.now() >= pairing.expiresAt) throw new Error('配对信息已过期。');
  clipboard.writeText(pairing.encoded); return true;
});
ipcMain.handle('companion:installTerminal', event => { trusted(event); return installTerminal(); });
ipcMain.handle('companion:resetPairing', async event => {
  trusted(event);
  const choice = await dialog.showMessageBox(window, { type: 'warning', title: '重置电脑配对',
    message: '所有手机都需要重新配对。项目和任务记录会保留。', buttons: ['取消', '重置配对'], defaultId: 0, cancelId: 0 });
  if (choice.response !== 1) return false;
  await controlRequest(directory, 'resetPairing'); pairing = null; return true;
});
ipcMain.handle('companion:autoStart', (event, enabled) => {
  trusted(event);
  if (typeof enabled !== 'boolean') throw new Error('设置无效。');
  if (process.platform === 'linux') throw new Error('Linux 请在桌面系统的“启动应用”设置中添加 ClawMate Codex。');
  app.setLoginItemSettings({ openAtLogin: enabled }); return enabled;
});
ipcMain.handle('companion:shutdown', async event => {
  trusted(event);
  return lifecycle.requestClose(false);
});

ipcMain.handle('companion:updates', async (event, method, body) => {
  trusted(event);
  if (!updater) throw new Error('更新服务正在准备，请稍后重试');
  if (installingUpdate && method !== 'status') throw new Error('正在准备更新，请稍候');
  switch (method) {
    case 'status': return updater.snapshot();
    case 'check': return updater.check();
    case 'download': return updater.download();
    case 'cancel': updater.cancel(); return updater.snapshot();
    case 'later': return updater.later();
    case 'configure': return updater.configure(body);
    case 'release': await shell.openExternal(updater.releaseUrl()); return updater.snapshot();
    case 'open': {
      const filename = await updater.verifiedFile(); const error = await shell.openPath(filename);
      if (error) throw new Error(error); return updater.snapshot();
    }
    case 'install': {
      if (!updater.state.canInstall) throw new Error('当前版本请打开下载文件后手动安装');
      if (switchingDesktop || sharing?.progress) throw new Error('正在切换桌面共享模式，请稍后再安装更新。');
      installingUpdate = true; let wasRunning = false;
      try {
        const choice = await dialog.showMessageBox(window, { type: 'question', title: '安装连接器更新',
          message: `重启并安装 ${updater.state.latestVersion}？`, detail: '任务完成后才能安装。配对和项目配置会保留，手机连接将在更新后恢复。',
          buttons: ['稍后', '重启并安装'], defaultId: 1, cancelId: 0, noLink: true });
        if (choice.response !== 1) return updater.snapshot();
        const prepared = await updater.prepareJob({ layout, installRoot: process.platform === 'win32' ? path.dirname(process.execPath) : path.dirname(layout.base), dataDir: directory });
        lifecycle.closing = true; updater.change({ phase: 'installing', error: '' });
        ({ wasRunning } = await quiesceForUpdate(directory, layout, controlRequest, quitDaemon));
        await startUpdateJob(prepared, wasRunning);
        quitting = true; app.quit(); return updater.snapshot();
      } catch (error) {
        lifecycle.closing = false; updater.change({ phase: 'ready', error: error.message });
        if (wasRunning) { await ensureDaemon(directory, layout); await controlRequest(directory, 'start'); }
        throw error;
      } finally { installingUpdate = false; }
    }
    default: throw new Error('不支持的更新操作');
  }
});

if (!app.requestSingleInstanceLock()) app.quit();
else {
  app.on('second-instance', showWindow);
  app.whenReady().then(createWindow).catch(error => { dialog.showErrorBox('ClawMate Codex', error.message); quitting = true; app.quit(); });
  app.on('before-quit', event => { if (!quitting) { event.preventDefault(); void lifecycle.requestClose(false); } });
  app.on('activate', showWindow);
  app.on('window-all-closed', () => { if (!tray) app.quit(); });
}

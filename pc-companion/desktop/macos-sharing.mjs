import { execFile } from 'node:child_process';
import { accessSync, constants, lstatSync, readFileSync, realpathSync, unlinkSync } from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { promisify } from 'node:util';
import { DaemonRpc } from '../../bridge/codex/daemon-rpc.mjs';
import { discoverDaemons } from '../../bridge/codex/daemon-discovery.mjs';
import { MAC_CODEX_BUNDLE_ID, macCodexDesktopBundles } from '../host/codex-runtime.mjs';

const run = promisify(execFile);
const quitScript = 'ObjC.import("AppKit"); function run(args) { var app = $.NSRunningApplication.runningApplicationWithProcessIdentifier(Number(args[0])); if (!app.terminate) throw Error("Quit request rejected"); }';
const reply = (state, message, canStart = false, canStop = false, stopKind = '') => ({
  state, message, canStart, canStop, ...(stopKind ? { stopKind } : {})
});
const desktopHome = () => path.resolve(process.env.CODEX_HOME || path.join(os.homedir(), '.codex'));
const controlSocketPath = home => path.join(home, 'app-server-control', 'app-server-control.sock');

function canonical(filename) {
  try { return realpathSync(filename); } catch { return path.resolve(filename); }
}

async function desktopBundles(preferredExecutable, rows) {
  const runningBundles = rows.flatMap(row => {
    const match = row.executable.match(/^(.*\.app)\/Contents\/MacOS\/[^/]+$/i);
    return match && /^(ChatGPT|Codex)$/i.test(path.basename(row.executable)) ? [match[1]] : [];
  });
  const indexedBundles = await run('/usr/bin/mdfind', ['-0', `kMDItemCFBundleIdentifier == "${MAC_CODEX_BUNDLE_ID}"`], { timeout: 1500 })
    .then(({ stdout }) => stdout.split('\0').filter(filename => path.isAbsolute(filename) && /\.app$/i.test(filename)))
    .catch(() => []);
  const result = [];
  for (const candidate of macCodexDesktopBundles(preferredExecutable, runningBundles, indexedBundles)) {
    const plist = path.join(candidate.bundle, 'Contents', 'Info.plist');
    try {
      const read = key => run('/usr/bin/plutil', ['-extract', key, 'raw', '-o', '-', plist], { timeout: 2000 })
        .then(({ stdout }) => stdout.trim());
      const [identifier, executable] = await Promise.all([read('CFBundleIdentifier'), read('CFBundleExecutable')]);
      if (identifier !== MAC_CODEX_BUNDLE_ID || !executable || executable !== path.basename(executable)) continue;
      const main = realpathSync(path.join(candidate.bundle, 'Contents', 'MacOS', executable));
      const contents = canonical(candidate.bundle) + '/Contents/';
      if (!main.startsWith(contents + 'MacOS/') || !candidate.executable.startsWith(contents + 'Resources/') ||
        result.some(bundle => bundle.main === main)) continue;
      result.push({ ...candidate, main });
    } catch { /* An application can move or be replaced while discovering it. */ }
  }
  return result;
}

async function processes() {
  const { stdout } = await run('/bin/ps', ['-ax', '-o', 'pid=,ppid=,uid=,comm='], { timeout: 2500 });
  return stdout.split('\n').flatMap(line => {
    const row = line.match(/^\s*(\d+)\s+(\d+)\s+(\d+)\s+(.+)$/);
    return row && Number(row[3]) === process.getuid() ?
      [{ pid: Number(row[1]), parent: Number(row[2]), executable: row[4].trim() }] : [];
  });
}

function matchesDesktop(row, desktop) {
  return row.executable === desktop.main ||
    (row.executable.endsWith('/' + path.basename(desktop.main)) && canonical(row.executable) === desktop.main);
}

function descendants(rows, parent) {
  const ids = new Set([parent]);
  for (let previous = 0; previous < ids.size;) {
    previous = ids.size;
    for (const row of rows) if (ids.has(row.parent)) ids.add(row.pid);
  }
  return [...ids].filter(id => id !== parent);
}

function socketExists(home) {
  try { lstatSync(controlSocketPath(home)); return true; }
  catch (error) { if (error.code === 'ENOENT') return false; throw error; }
}

function readSharedState(stateFile, home) {
  if (!stateFile) return null;
  try {
    const raw = JSON.parse(readFileSync(stateFile, 'utf8'));
    const validPid = value => Number.isSafeInteger(value) && value >= 1;
    if (!validPid(raw.wrapperPid) && !validPid(raw.backendPid)) return null;
    if (typeof raw.home !== 'string' || !path.isAbsolute(raw.home)) return null;
    if (canonical(raw.home) !== canonical(home)) return null;
    return {
      wrapperPid: validPid(raw.wrapperPid) ? raw.wrapperPid : 0,
      backendPid: validPid(raw.backendPid) ? raw.backendPid : 0,
      executable: typeof raw.executable === 'string' && path.isAbsolute(raw.executable) ? raw.executable : '',
      home: raw.home
    };
  } catch { return null; }
}

function clearSharedState(stateFile) {
  if (!stateFile) return;
  try { unlinkSync(stateFile); }
  catch (error) { if (error.code !== 'ENOENT') throw error; }
}

async function socketUnderDesktop(socket, rows, pid, executable) {
  const children = descendants(rows, pid).filter(id => rows.some(row => row.pid === id && row.executable === executable));
  if (!children.length) return false;
  try {
    const { stdout } = await run('/usr/sbin/lsof', ['-n', '-a', '-U', '-p', children.join(','), '-Fn'], { timeout: 2200 });
    return stdout.split('\n').includes('n' + socket);
  } catch { return false; }
}

async function socketHolderPids(socket, rows) {
  const targets = new Set([socket]);
  try { targets.add(realpathSync(socket)); } catch { /* A dangling symlink still matches by link path. */ }
  let stdout = '';
  try {
    ({ stdout } = await run('/usr/sbin/lsof', ['-n', '-a', '-U', '-u', String(process.getuid()), '-Fpn'], { timeout: 2500 }));
  } catch (error) {
    // lsof exits with status 1 and empty stdout when no open Unix sockets match.
    if (error?.code !== 1 || error?.stderr) return null;
    stdout = error.stdout || '';
  }
  const ownedPids = new Set(rows.map(row => row.pid));
  const holders = new Set();
  let currentPid = 0;
  for (const line of stdout.split('\n')) {
    if (line.startsWith('p')) {
      const parsed = Number(line.slice(1));
      currentPid = Number.isSafeInteger(parsed) && parsed > 0 ? parsed : 0;
    } else if (line.startsWith('n') && targets.has(line.slice(1))) {
      if (!currentPid) return null;
      if (ownedPids.has(currentPid)) holders.add(currentPid);
    }
  }
  return [...holders];
}

async function isDeadSocket(socket) {
  let target;
  try {
    const link = lstatSync(socket);
    if (!link.isSocket() && !link.isSymbolicLink()) return false;
    try { target = realpathSync(socket); }
    catch (error) { return error.code === 'ENOENT' && link.isSymbolicLink(); }
    if (!lstatSync(target).isSocket()) return false;
  } catch (error) {
    return error.code === 'ENOENT';
  }
  return new Promise(resolve => {
    let settled = false;
    const finish = value => { if (!settled) { settled = true; clearTimeout(timer); client.destroy(); resolve(value); } };
    const client = net.connect({ path: target });
    const timer = setTimeout(() => finish(false), 800);
    client.once('connect', () => finish(false));
    client.once('error', error => finish(error.code === 'ECONNREFUSED' || error.code === 'ENOENT'));
  });
}

function removeDeadSocket(socket) {
  let link;
  try { link = lstatSync(socket); }
  catch (error) { if (error.code === 'ENOENT') return; throw error; }
  if (!link.isSocket() && !link.isSymbolicLink()) return;
  if (link.isSymbolicLink()) {
    try {
      const target = realpathSync(socket);
      const targetStat = lstatSync(target);
      if (targetStat.isSocket() && targetStat.uid === process.getuid()) {
        try { unlinkSync(target); } catch (error) { if (error.code !== 'ENOENT') throw error; }
      }
    } catch { /* Dangling symlink: just unlink the symlink itself. */ }
  }
  try { unlinkSync(socket); }
  catch (error) { if (error.code !== 'ENOENT') throw error; }
}

async function commandArgs(pids) {
  const unique = [...new Set(pids.filter(pid => Number.isSafeInteger(pid) && pid > 0))];
  const map = new Map();
  if (!unique.length) return map;
  try {
    const { stdout } = await run('/bin/ps', ['-o', 'pid=,args=', '-p', unique.join(',')], { timeout: 2500 });
    for (const line of stdout.split('\n')) {
      const match = line.match(/^\s*(\d+)\s+(.+)$/);
      if (match) map.set(Number(match[1]), match[2].trim());
    }
  } catch { /* Processes may exit between ps calls. */ }
  return map;
}

async function processCodexHome(pid) {
  try {
    const { stdout } = await run('/bin/ps', ['eww', '-p', String(pid), '-o', 'command='], { timeout: 2500 });
    if (!stdout.trim()) return '';
    const overrides = [...stdout.matchAll(/(?:^|\s)CODEX_HOME=(.*?)(?= [A-Za-z_][A-Za-z0-9_]*=|\n|$)/g)];
    if (overrides.length > 1) return '';
    const current = overrides[0]?.[1] || path.join(os.homedir(), '.codex');
    return path.isAbsolute(current) ? canonical(current) : '';
  } catch { return ''; }
}

async function querySharing(socket, threadId) {
  const rpc = new DaemonRpc(socket, { timeout: 2200 });
  try {
    await rpc.initialize();
    let cursor;
    for (let index = 0; index < 20; index += 1) {
      const page = await rpc.request('thread/loaded/list', { limit: 100, cursor });
      if (!threadId || page.data.includes(threadId)) return true;
      cursor = page.nextCursor;
      if (!cursor) break;
    }
    return false;
  } finally { rpc.close(); }
}

async function checkProfile(pid, home) {
  // ps exposes the desktop's explicit override, including ordinary spaces in its path.
  // No other environment values should be logged, returned, or reused.
  const { stdout } = await run('/bin/ps', ['eww', '-p', String(pid), '-o', 'command='], { timeout: 2500 })
    .catch(() => { throw new Error('无法确认当前 ChatGPT 的 Codex 数据目录，请重新检查桌面状态。'); });
  if (!stdout.trim()) throw new Error('ChatGPT 已退出，请重新检查共享状态。');
  const overrides = [...stdout.matchAll(/(?:^|\s)CODEX_HOME=(.*?)(?= [A-Za-z_][A-Za-z0-9_]*=|\n|$)/g)];
  const current = overrides[0]?.[1] || path.join(os.homedir(), '.codex');
  if (overrides.length > 1 || !path.isAbsolute(current) || canonical(current) !== canonical(home)) {
    throw new Error('ChatGPT 和 ClawMate 使用了不同的 Codex 数据目录。请先用同一数据目录打开两者，再启用共享。');
  }
}

export class MacDesktopSharing {
  constructor(layout, directory = '') {
    this.layout = layout;
    this.adapter = path.join(layout.base, 'bin', 'codex-shared-desktop');
    this.launchScript = path.join(layout.base, 'host', 'macos-shared-launch.mjs');
    this.stateFile = directory ? path.join(directory, 'share', 'macos-active.json') : '';
  }

  async findClawMateResiduals(home, rows, desktop, state, excludeDesktopPid = 0) {
    const targetHome = canonical(home);
    const liveDesktopTree = excludeDesktopPid ? new Set([excludeDesktopPid, ...descendants(rows, excludeDesktopPid)]) : new Set();
    const nodeExec = canonical(this.layout.node);
    const expectedExecs = new Set([desktop?.executable, state?.executable].filter(Boolean).map(canonical));
    const candidates = rows.filter(row => {
      if (liveDesktopTree.has(row.pid)) return false;
      const exec = canonical(row.executable);
      return row.pid === state?.wrapperPid || row.pid === state?.backendPid ||
        exec === nodeExec || /^node$/i.test(path.basename(exec)) ||
        expectedExecs.has(exec) || /^codex$/i.test(path.basename(exec));
    });
    const argsMap = await commandArgs(candidates.map(row => row.pid));
    const wrappers = [];
    for (const row of candidates) {
      const exec = canonical(row.executable);
      if (exec !== nodeExec && !/^node$/i.test(path.basename(exec))) continue;
      const cmdline = argsMap.get(row.pid) || '';
      if (!cmdline.includes(this.launchScript) && !cmdline.includes('host/macos-shared-launch.mjs')) continue;
      if (state?.wrapperPid === row.pid || await processCodexHome(row.pid) === targetHome) {
        wrappers.push(row.pid);
      }
    }
    const wrapperSet = new Set(wrappers);
    const backends = [];
    for (const row of candidates) {
      if (wrapperSet.has(row.pid)) continue;
      const exec = canonical(row.executable);
      if (!expectedExecs.has(exec) && !/^codex$/i.test(path.basename(exec))) continue;
      const cmdline = argsMap.get(row.pid) || '';
      const underWrapper = wrappers.some(wrapperPid => descendants(rows, wrapperPid).includes(row.pid));
      const matchesRecordedBackend = Boolean(
        state?.backendPid === row.pid &&
        (!state.executable || exec === canonical(state.executable)) &&
        /\bapp-server\b/.test(cmdline) && /--listen(?:=|\s+)unix:\/\//.test(cmdline)
      );
      if (underWrapper || matchesRecordedBackend) backends.push(row.pid);
    }
    return { wrappers, backends, all: [...new Set([...wrappers, ...backends])] };
  }

  async terminateResiduals(home, desktop) {
    const signal = (pids, sig) => {
      for (const pid of pids) {
        if (pid === process.pid) continue;
        try { process.kill(pid, sig); } catch (error) { if (error.code !== 'ESRCH') throw error; }
      }
    };
    let rows = await processes();
    let state = readSharedState(this.stateFile, home);
    let owned = await this.findClawMateResiduals(home, rows, desktop, state);
    if (!owned.all.length) return;
    signal(owned.all, 'SIGTERM');
    const softDeadline = Date.now() + 3000;
    while (Date.now() < softDeadline) {
      rows = await processes();
      state = readSharedState(this.stateFile, home);
      owned = await this.findClawMateResiduals(home, rows, desktop, state);
      if (!owned.all.length) return;
      await delay(200);
    }
    // Re-verified PIDs only: force-stop stubborn orphaned ClawMate shared children.
    signal(owned.all, 'SIGKILL');
    const hardDeadline = Date.now() + 2000;
    while (Date.now() < hardDeadline) {
      rows = await processes();
      state = readSharedState(this.stateFile, home);
      owned = await this.findClawMateResiduals(home, rows, desktop, state);
      if (!owned.all.length) return;
      await delay(200);
    }
    throw new Error('残留的 ClawMate 共享进程未能退出（PID ' + owned.all.join(', ') + '），请手动结束后重试。');
  }

  async inspect({ executable: preferredExecutable, home = desktopHome() } = {}, rescan = false) {
    const rows = await processes();
    if (rescan || this.preferredExecutable !== preferredExecutable || !(this.validUntil > Date.now())) {
      this.bundles = await desktopBundles(preferredExecutable, rows);
      this.preferredExecutable = preferredExecutable;
      this.validUntil = Date.now() + 30000;
    }
    const running = this.bundles.flatMap(bundle => rows.filter(row => matchesDesktop(row, bundle))
      .map(row => ({ ...bundle, pid: row.pid })));
    if (running.length > 1) return { status: reply('unavailable', '检测到多个 ChatGPT 桌面实例。请保留要共享的那个实例后再试。') };
    const desktop = running[0] || this.bundles[0];
    if (!desktop) return { status: reply('unavailable', '未找到可用于会话共享的 ChatGPT 桌面版。') };

    const [socket] = await discoverDaemons({ CODEX_HOME: home });
    if (desktop.pid && socket && await socketUnderDesktop(socket, rows, desktop.pid, desktop.executable)) {
      try {
        if (await querySharing(socket)) {
          return {
            desktop, home, socket,
            status: reply('ready', '共享后台已就绪。在 ChatGPT 打开目标会话后，可从手机的「电脑会话」进入同一条。', false, true, 'active')
          };
        }
      } catch { /* A socket alone does not establish a live App Server session. */ }
    }

    const sock = controlSocketPath(home);
    const state = readSharedState(this.stateFile, home);
    if (socketExists(home)) {
      const holders = await socketHolderPids(sock, rows);
      const owned = await this.findClawMateResiduals(home, rows, desktop, state, desktop.pid || 0);
      if (holders !== null && holders.length === 0) {
        if (await isDeadSocket(sock)) {
          return {
            desktop, home, socket: sock, residual: { pids: owned.all, deadSocket: true },
            status: reply(
              'stale',
              owned.all.length ?
                '检测到残留的 ClawMate 共享进程（PID ' + owned.all.join(', ') + '）与失效控制 socket。点击「清理残留共享」可安全结束并清理。' :
                '检测到残留的失效 Codex 控制 socket（无后台运行）。点击「清理残留共享」清除后即可重新启用。',
              false, true, 'stale'
            )
          };
        }
        return { status: reply('unavailable', '检测到已有 Codex 控制 socket，但未能确认其归属进程。为防止误杀，请检查现有后台后再试。') };
      }
      if (holders !== null && holders.length > 0 && holders.every(pid => owned.all.includes(pid))) {
        const pids = [...new Set([...owned.all, ...holders])];
        return {
          desktop, home, socket: sock, residual: { pids, deadSocket: false },
          status: reply('stale', '检测到残留的 ClawMate 共享后台进程（PID ' + pids.join(', ') + '）。点击「清理残留共享」可安全结束并清理。', false, true, 'stale')
        };
      }
      if (holders && holders.length > 0) {
        const external = holders.filter(pid => !owned.all.includes(pid)).map(pid => {
          const row = rows.find(item => item.pid === pid);
          return row ? `PID ${pid} (${path.basename(row.executable)})` : `PID ${pid}`;
        });
        return {
          status: reply('unavailable', `检测到外部进程（${external.join('、')}）正在使用 Codex 控制 socket。为防止误杀，ClawMate 不会自动结束该进程，请确认后手动停止再试。`)
        };
      }
      return { status: reply('unavailable', '检测到已有 Codex 控制 socket，但未能确认当前 ChatGPT 使用这个后台。为防止误杀，请检查现有后台后再试。') };
    }

    if (state) {
      const owned = await this.findClawMateResiduals(home, rows, desktop, state, desktop.pid || 0);
      if (owned.all.length) {
        return {
          desktop, home, residual: { pids: owned.all, deadSocket: false },
          status: reply('stale', '检测到残留的 ClawMate 共享进程（PID ' + owned.all.join(', ') + '）。点击「清理残留共享」可安全结束。', false, true, 'stale')
        };
      }
      if (!desktop.pid) {
        try { clearSharedState(this.stateFile); } catch { /* Best-effort cleanup of expired state. */ }
      }
    }

    try {
      accessSync(this.adapter, constants.X_OK);
      accessSync(this.layout.node, constants.X_OK);
      accessSync(this.launchScript, constants.R_OK);
    }
    catch { return { status: reply('unavailable', '当前 ClawMate 安装缺少 macOS 共享启动组件。') }; }
    return { desktop, home, status: desktop.pid ?
      reply('restart', 'ChatGPT 尚未以共享模式运行。重启后，ClawMate 可以接入已授权项目的电脑会话。', true) :
      reply('start', '从 ClawMate 打开 ChatGPT，可为桌面会话启用共享。', true) };
  }

  async status(profile) {
    if (this.progress) return this.progress;
    try { return (await this.inspect(profile)).status; }
    catch { return reply('unavailable', '暂时无法读取 ChatGPT 的共享状态。'); }
  }

  async stop(profile, confirm) {
    if (this.progress) throw new Error('正在处理 ChatGPT 共享状态，请稍候。');
    this.progress = reply('stopping', '正在检查共享状态…');
    try {
      const inspection = await this.inspect(profile, true);
      const { desktop, home, status, residual } = inspection;
      if (!status.canStop) return { ...status, canceled: true };
      const kind = status.stopKind;
      if (!await confirm({ kind, running: Boolean(desktop?.pid), pids: residual?.pids || [] })) {
        return { ...status, canceled: true };
      }

      const sock = controlSocketPath(home);
      if (kind === 'active' && desktop?.pid) {
        const current = (await processes()).filter(row => matchesDesktop(row, desktop));
        if (current.some(row => row.pid !== desktop.pid)) {
          throw new Error('确认期间 ChatGPT 实例发生变化，请重新检查共享状态。');
        }
        if (current.length) {
          this.progress = reply('stopping', '正在等待 ChatGPT 正常退出。如果它没有自动退出，请在 ChatGPT 按 ⌘Q。');
          await run('/usr/bin/osascript', ['-l', 'JavaScript', '-e', quitScript, String(desktop.pid)], { timeout: 6000 }).catch(() => {});
          const deadline = Date.now() + 45000;
          while ((await processes()).some(row => matchesDesktop(row, desktop))) {
            if (Date.now() >= deadline) throw new Error('ChatGPT 尚未退出。请在 ChatGPT 按 ⌘Q 手动关闭后再试。');
            await delay(500);
          }
        }
        const socketDeadline = Date.now() + 5000;
        while (socketExists(home) && Date.now() < socketDeadline) await delay(250);
      }

      this.progress = reply('stopping', '正在清理残留的共享进程与控制 socket…');
      await this.terminateResiduals(home, desktop);
      if (socketExists(home)) {
        const waitSocket = Date.now() + 2000;
        while (socketExists(home) && Date.now() < waitSocket) await delay(200);
      }
      if (socketExists(home)) {
        const currentRows = await processes();
        const holders = await socketHolderPids(sock, currentRows);
        if (holders !== null && holders.length === 0 && await isDeadSocket(sock)) {
          removeDeadSocket(sock);
        } else {
          throw new Error('Codex 控制 socket 仍被其他进程占用，为防止误杀未强制删除，请手动检查后再试。');
        }
      }
      try { clearSharedState(this.stateFile); } catch { /* Best-effort state cleanup. */ }
      const after = await this.inspect(profile, true);
      if (after.status.state === 'start' || after.status.state === 'restart') {
        return {
          ...after.status,
          message: kind === 'active' ? '已结束 Codex 共享并关闭 ChatGPT。' : '已清理残留的共享进程与控制 socket。'
        };
      }
      return after.status;
    } finally { this.progress = null; }
  }

  async restart(profile, threadId, confirm) {
    if (this.progress) throw new Error('正在切换 ChatGPT 共享模式，请稍候。');
    this.progress = reply('starting', '正在检查共享启动条件…');
    try {
      const { desktop, home, status } = await this.inspect(profile, true);
      if (status.state === 'ready') return status;
      if (!status.canStart) throw new Error(status.message);
      if (desktop.pid) await checkProfile(desktop.pid, home);
      const [help, launchHelp] = await Promise.all([
        run(desktop.executable, ['app-server', '--help'], { timeout: 6000 }).then(({ stdout }) => stdout),
        run('/usr/bin/open', ['--help'], { timeout: 2500 }).catch(error => error)
          .then(({ stdout, stderr }) => (stdout || '') + (stderr || ''))
      ]);
      if (!help.includes('--listen') || !help.includes('unix://')) throw new Error('当前安装的 Codex 不支持 App Server 本地监听。');
      if (!launchHelp.includes('--env')) throw new Error('当前 macOS 的应用启动命令不支持传入共享启动参数。');
      if (!await confirm(Boolean(desktop.pid))) return status;

      const current = (await processes()).filter(row => matchesDesktop(row, desktop));
      if (current.some(row => row.pid !== desktop.pid)) throw new Error('确认期间 ChatGPT 实例发生变化，请重新检查共享状态。');
      if (desktop.pid) {
        this.progress = reply('starting', '正在等待 ChatGPT 正常退出。如果它没有自动退出，请在 ChatGPT 按 ⌘Q。');
        if (current.length) {
          await run('/usr/bin/osascript', ['-l', 'JavaScript', '-e', quitScript, String(desktop.pid)], { timeout: 6000 }).catch(() => {});
        }
        const deadline = Date.now() + 45000;
        while ((await processes()).some(row => matchesDesktop(row, desktop))) {
          if (Date.now() >= deadline) throw new Error('ChatGPT 尚未退出。请在 ChatGPT 按 ⌘Q 后重试。');
          await delay(500);
        }
      }
      const socketDeadline = Date.now() + 5000;
      while (socketExists(home)) {
        if (Date.now() >= socketDeadline) throw new Error('原 Codex 控制 socket 仍然存在，请等后台退出后重试。');
        await delay(250);
      }
      this.progress = reply('starting', '正在启动 ChatGPT 并检查共享后台…');
      const args = ['--env', 'CODEX_CLI_PATH=' + this.adapter, '--env', 'CODEX_HOME=' + home,
        '--env', 'CLAWMATE_DESKTOP_CODEX_EXECUTABLE=' + desktop.executable];
      if (this.stateFile) args.push('--env', 'CLAWMATE_SHARED_STATE_FILE=' + this.stateFile);
      args.push('-a', desktop.bundle);
      if (threadId) args.push('codex://threads/' + threadId);
      await run('/usr/bin/open', args, { timeout: 6000 });
      const deadline = Date.now() + 25000;
      let ready = false;
      do {
        ready = false;
        const rows = await processes();
        const opened = rows.find(row => matchesDesktop(row, desktop));
        const [socket] = await discoverDaemons({ CODEX_HOME: home });
        if (opened && socket && await socketUnderDesktop(socket, rows, opened.pid, desktop.executable)) {
          try {
            const loaded = await querySharing(socket, threadId);
            ready = true;
            if (loaded) {
              return reply('ready', threadId ? '共享后台已加载所选原会话。可从手机进入同一条。' :
                '共享后台已就绪。请在 ChatGPT 打开目标会话，再从手机进入同一条。', false, true, 'active');
            }
          } catch { /* The desktop may still be loading the backend or original chat. */ }
        }
        await delay(600);
      } while (Date.now() < deadline);
      if (ready) return reply('ready', '共享后台已就绪，所选会话尚未加载。请在 ChatGPT 中打开它。', false, true, 'active');
      throw new Error('已请求打开 ChatGPT，但未验证到共享后台。请检查桌面启动状态，或正常打开 ChatGPT 后重试。');
    } finally { this.progress = null; }
  }
}

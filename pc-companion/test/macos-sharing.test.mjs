import test from 'node:test';
import assert from 'node:assert/strict';
import { EventEmitter } from 'node:events';
import { readFileSync } from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';

const thread = '12345678-1234-1234-1234-123456789abc';
const home = '/Users/example/Codex profile';
const bundle = '/Applications/ChatGPT.app';
const executable = bundle + '/Contents/Resources/codex';
const main = bundle + '/Contents/MacOS/ChatGPT';
const socket = home + '/app-server-control/app-server-control.sock';
const nodeExec = '/clawmate/resources/runtime/node';
const launchScript = '/clawmate/resources/host/macos-shared-launch.mjs';
const stateFile = '/clawmate/data/share/macos-active.json';

// Emulate macOS commands and App Server responses while running the actual
// discovery, profile validation, confirmation, restart, stop and residual cleanup sequences.
function fixture() {
  const state = {
    running: true,
    shared: false,
    socketFile: false,
    socketDead: false,
    multiple: false,
    home,
    supported: true,
    threads: [thread],
    quitRefused: false,
    stateJson: null,
    extraProcs: [], // [{ pid, ppid, executable, args, home, holdsSocket }]
    killed: [],
    unlinked: [],
    now: 1000
  };
  const commands = [];
  const hasSocketFile = () => state.shared || state.socketFile;
  const context = vm.createContext({
    Date: { now: () => state.now },
    path: path.posix,
    os: { homedir: () => '/Users/example' },
    process: {
      pid: 9999,
      env: {},
      getuid: () => 501,
      kill(pid, signal) {
        state.killed.push([pid, signal]);
        const target = state.extraProcs.find(proc => proc.pid === pid);
        if (!target) { const err = new Error('ESRCH'); err.code = 'ESRCH'; throw err; }
        if (target.ignoreTerm && signal === 'SIGTERM') return;
        state.extraProcs = state.extraProcs.filter(proc => proc.pid !== pid);
        if (target.removesSocketOnExit) { state.shared = false; state.socketFile = false; }
      }
    },
    promisify: operation => operation,
    realpathSync: filename => filename,
    accessSync() {},
    constants: { X_OK: 1, R_OK: 4 },
    lstatSync(filename) {
      if (filename === socket) {
        if (!hasSocketFile()) throw Object.assign(new Error('missing'), { code: 'ENOENT' });
        return { isSocket: () => true, isSymbolicLink: () => false, uid: 501 };
      }
      throw Object.assign(new Error('missing'), { code: 'ENOENT' });
    },
    readFileSync(filename) {
      if (filename === stateFile && state.stateJson) return JSON.stringify(state.stateJson);
      throw Object.assign(new Error('missing'), { code: 'ENOENT' });
    },
    unlinkSync(filename) {
      state.unlinked.push(filename);
      if (filename === socket) { state.shared = false; state.socketFile = false; return; }
      if (filename === stateFile) { state.stateJson = null; return; }
      throw Object.assign(new Error('missing'), { code: 'ENOENT' });
    },
    net: {
      connect({ path: target }) {
        const client = new EventEmitter();
        client.destroy = () => {};
        setImmediate(() => {
          if (target === socket && state.socketDead) {
            const err = new Error('ECONNREFUSED'); err.code = 'ECONNREFUSED';
            client.emit('error', err);
          } else {
            client.emit('connect');
          }
        });
        return client;
      }
    },
    MAC_CODEX_BUNDLE_ID: 'com.openai.codex',
    macCodexDesktopBundles: () => [{ bundle, executable }],
    discoverDaemons: async profile => {
      assert.equal(profile.CODEX_HOME, home);
      return state.shared ? [socket] : [];
    },
    execFile: async (command, args) => {
      commands.push([command, args]);
      if (command === '/bin/ps' && args[0] === 'eww') {
        const pid = Number(args[2]);
        const extra = state.extraProcs.find(proc => proc.pid === pid);
        if (extra) return { stdout: extra.executable + ' CODEX_HOME=' + (extra.home || state.home) };
        return { stdout: main + ' CODEX_HOME=' + state.home + ' OTHER=value' };
      }
      if (command === '/bin/ps' && args[0] === '-o' && args[1] === 'pid=,args=') {
        const pids = new Set(args[3].split(',').map(Number));
        const lines = [];
        for (const proc of state.extraProcs) {
          if (pids.has(proc.pid)) lines.push(`${proc.pid} ${proc.args || proc.executable}`);
        }
        return { stdout: lines.join('\n') };
      }
      if (command === '/bin/ps') {
        const lines = [];
        if (state.running) {
          lines.push('100 1 501 ' + main);
          lines.push('101 100 501 ' + executable);
          if (state.multiple) lines.push('200 1 501 ' + main);
        }
        for (const proc of state.extraProcs) {
          lines.push(`${proc.pid} ${proc.ppid} 501 ${proc.executable}`);
        }
        return { stdout: lines.join('\n') };
      }
      if (command === '/usr/bin/mdfind') return { stdout: bundle + '\0' };
      if (command === '/usr/bin/plutil') return { stdout: args[1] === 'CFBundleIdentifier' ? 'com.openai.codex' : 'ChatGPT' };
      if (command === executable) return { stdout: state.supported ? '--listen unix://' : 'unsupported' };
      if (command === '/usr/sbin/lsof') {
        if (args.includes('-Fpn')) {
          const lines = [];
          if (state.running && state.shared) lines.push('p101', 'n' + socket);
          for (const proc of state.extraProcs) {
            if (proc.holdsSocket) lines.push('p' + proc.pid, 'n' + socket);
          }
          if (!lines.length) {
            const err = new Error('no matches');
            err.code = 1;
            err.stdout = '';
            throw err;
          }
          return { stdout: lines.join('\n') };
        }
        return { stdout: 'n' + socket };
      }
      if (command === '/usr/bin/osascript') {
        assert.equal(args.at(-1), '100');
        if (!state.quitRefused) {
          state.running = false;
          if (!state.socketFile) state.shared = false;
        }
        return {};
      }
      if (command === '/usr/bin/open' && args[0] === '--help') return { stdout: '--env' };
      if (command === '/usr/bin/open') { state.running = true; state.shared = true; return {}; }
      throw new Error('Unexpected command ' + command);
    },
    DaemonRpc: class {
      constructor(filename) { assert.equal(filename, socket); }
      async initialize() {}
      async request(method) {
        assert.equal(method, 'thread/loaded/list');
        return { data: state.threads };
      }
      close() {}
    },
    delay: async ms => { state.now += ms || 100; },
    setTimeout,
    clearTimeout,
    console
  });
  const source = readFileSync(new URL('../desktop/macos-sharing.mjs', import.meta.url), 'utf8')
    .replace(/^import .+;\r?$/gm, '').replace('export class MacDesktopSharing', 'class MacDesktopSharing');
  vm.runInContext(source + '\nglobalThis.Controller = MacDesktopSharing;', context);
  const controller = new context.Controller({ base: '/clawmate/resources', node: nodeExec }, '/clawmate/data');
  return { controller, state, commands, profile: { executable, home } };
}

test('Mac normally exits the identified app, opens the selected original session and verifies its backend', async () => {
  const { controller, commands, profile } = fixture();
  const status = await controller.status(profile);
  assert.equal(status.state, 'restart');
  assert.equal(status.canStop, false);
  let consented = false;
  const result = await controller.restart(profile, thread, async running => {
    assert.equal(running, true); consented = true; return true;
  });
  assert.equal(consented, true);
  assert.equal(result.state, 'ready');
  assert.equal(result.canStop, true);
  assert.equal(result.stopKind, 'active');
  const quit = commands.findIndex(([command]) => command === '/usr/bin/osascript');
  const opened = commands.findIndex(([command, args]) => command === '/usr/bin/open' && args[0] !== '--help');
  assert.ok(quit >= 0 && opened > quit);
  const args = commands[opened][1];
  assert.ok(args.includes('CODEX_HOME=' + home));
  assert.ok(args.includes('CODEX_CLI_PATH=/clawmate/resources/bin/codex-shared-desktop'));
  assert.ok(args.includes('CLAWMATE_DESKTOP_CODEX_EXECUTABLE=' + executable));
  assert.ok(args.includes('CLAWMATE_SHARED_STATE_FILE=' + stateFile));
  assert.ok(args.includes('codex://threads/' + thread));
  const ready = await controller.status(profile);
  assert.equal(ready.state, 'ready');
  assert.equal(ready.canStop, true);
  assert.equal(controller.progress, null);
});

test('Mac starts a closed desktop and respects cancellation without sending quit or open requests', async () => {
  const { controller, state, commands, profile } = fixture();
  assert.equal((await controller.restart(profile, null, async () => false)).state, 'restart');
  assert.ok(!commands.some(([command, args]) => command === '/usr/bin/osascript' || command === '/usr/bin/open' && args[0] !== '--help'));
  state.running = false;
  assert.equal((await controller.restart(profile, null, async running => { assert.equal(running, false); return true; })).state, 'ready');
  assert.ok(!commands.some(([command]) => command === '/usr/bin/osascript'));
});

test('Mac refuses another profile, multiple desktops, unsupported CLI and an unrelated control socket', async () => {
  for (const scenario of ['profile', 'multiple', 'unsupported', 'socket']) {
    const { controller, state, commands, profile } = fixture();
    if (scenario === 'profile') state.home = '/Users/example/different-profile';
    if (scenario === 'multiple') state.multiple = true;
    if (scenario === 'unsupported') state.supported = false;
    if (scenario === 'socket') {
      state.shared = true;
      state.running = false;
      state.extraProcs.push({ pid: 777, ppid: 1, executable: '/usr/local/bin/codex', args: '/usr/local/bin/codex app-server daemon', holdsSocket: true });
    }
    await assert.rejects(controller.restart(profile, null, async () => true));
    assert.ok(!commands.some(([command, args]) => command === '/usr/bin/osascript' || command === '/usr/bin/open' && args[0] !== '--help'), scenario);
    assert.equal(controller.progress, null);
  }
});

test('Mac stops active shared ChatGPT politely and prompts manual quit if ChatGPT does not exit', async () => {
  const { controller, state, commands, profile } = fixture();
  state.shared = true;
  const before = await controller.status(profile);
  assert.equal(before.state, 'ready');
  assert.equal(before.canStop, true);
  assert.equal(before.stopKind, 'active');

  const canceled = await controller.stop(profile, async () => false);
  assert.equal(canceled.canceled, true);
  assert.equal(state.running, true);

  const stopped = await controller.stop(profile, async ({ kind }) => {
    assert.equal(kind, 'active');
    return true;
  });
  assert.equal(stopped.state, 'start');
  assert.equal(stopped.canStart, true);
  assert.equal(stopped.canStop, false);
  assert.match(stopped.message, /已结束 Codex 共享并关闭 ChatGPT/);
  assert.ok(commands.some(([command]) => command === '/usr/bin/osascript'));

  // When ChatGPT refuses to quit politely, report manual quit instruction without force-killing ChatGPT.
  const stuck = fixture();
  stuck.state.shared = true;
  stuck.state.quitRefused = true;
  await assert.rejects(stuck.controller.stop(stuck.profile, async () => true), /按 ⌘Q 手动关闭/);
  assert.equal(stuck.state.killed.length, 0);
});

test('Mac identifies and cleans ClawMate residual processes and dead socket while refusing external processes', async () => {
  // 1) ClawMate residual wrapper + stubborn backend holding socket
  const residual = fixture();
  residual.state.running = false;
  residual.state.socketFile = true;
  residual.state.stateJson = { wrapperPid: 301, backendPid: 302, socket, home, executable };
  residual.state.extraProcs.push(
    { pid: 301, ppid: 1, executable: nodeExec, args: `${nodeExec} ${launchScript} app-server`, home, holdsSocket: false },
    { pid: 302, ppid: 301, executable, args: `${executable} app-server --listen unix://`, home, holdsSocket: true, ignoreTerm: true, removesSocketOnExit: true }
  );
  const staleStatus = await residual.controller.status(residual.profile);
  assert.equal(staleStatus.state, 'stale');
  assert.equal(staleStatus.canStop, true);
  assert.equal(staleStatus.stopKind, 'stale');
  assert.match(staleStatus.message, /301|302/);

  const cleaned = await residual.controller.stop(residual.profile, async ({ kind, pids }) => {
    assert.equal(kind, 'stale');
    assert.ok(pids.includes(301) && pids.includes(302));
    return true;
  });
  assert.equal(cleaned.state, 'start');
  assert.equal(cleaned.canStart, true);
  assert.equal(cleaned.canStop, false);
  assert.ok(residual.state.killed.some(([pid, sig]) => pid === 302 && sig === 'SIGTERM'));
  assert.ok(residual.state.killed.some(([pid, sig]) => pid === 302 && sig === 'SIGKILL'));
  assert.ok(residual.state.unlinked.includes(stateFile));

  // 2) Dead socket file with no process holding it
  const deadSock = fixture();
  deadSock.state.running = false;
  deadSock.state.socketFile = true;
  deadSock.state.socketDead = true;
  const deadStatus = await deadSock.controller.status(deadSock.profile);
  assert.equal(deadStatus.state, 'stale');
  assert.equal(deadStatus.canStop, true);
  assert.equal(deadStatus.stopKind, 'stale');
  const cleared = await deadSock.controller.stop(deadSock.profile, async () => true);
  assert.equal(cleared.state, 'start');
  assert.ok(deadSock.state.unlinked.includes(socket));

  // 3) External process holding socket (anti-mis-kill!)
  const external = fixture();
  external.state.running = false;
  external.state.socketFile = true;
  external.state.extraProcs.push({
    pid: 888, ppid: 1, executable: '/usr/local/bin/codex',
    args: '/usr/local/bin/codex app-server daemon', home, holdsSocket: true
  });
  const extStatus = await external.controller.status(external.profile);
  assert.equal(extStatus.state, 'unavailable');
  assert.equal(extStatus.canStop, false);
  assert.match(extStatus.message, /PID 888/);
  assert.match(extStatus.message, /防止误杀/);
  const noop = await external.controller.stop(external.profile, async () => true);
  assert.equal(noop.canceled, true);
  assert.equal(external.state.killed.length, 0);
  assert.equal(external.state.unlinked.length, 0);
});

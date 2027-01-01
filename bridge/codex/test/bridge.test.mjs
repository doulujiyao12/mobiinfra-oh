import test from 'node:test';
import assert from 'node:assert/strict';
import { EventEmitter } from 'node:events';
import { mkdtempSync, mkdirSync, readFileSync, writeFileSync, symlinkSync, statSync, rmSync } from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { randomBytes, randomUUID } from 'node:crypto';
import { execFileSync } from 'node:child_process';
import https from 'node:https';
import http from 'node:http';
import { gunzipSync } from 'node:zlib';
import { BridgeCore, MAX_FILE_BYTES } from '../core.mjs';
import { createBridgeServer, initializeConfig } from '../server.mjs';

class FakeRpc extends EventEmitter {
  calls = [];
  sent = [];
  async initialize() {}
  async request(method, params) {
    this.calls.push({ method, params });
    if (method === 'model/list') return { data: [{ id: 'test', model: 'test', displayName: 'Test',
      defaultReasoningEffort: 'medium', supportedReasoningEfforts: [{ reasoningEffort: 'medium' }],
      inputModalities: ['text', 'image'] }], nextCursor: null };
    if (method === 'thread/start') return { thread: { id: randomUUID() } };
    if (method === 'thread/resume') return { thread: { id: params.threadId } };
    if (method === 'turn/start') return { turn: { id: randomUUID(), status: 'inProgress' } };
    return {};
  }
  send(message) { this.sent.push(message); }
  close() {}
}
async function fixture(t) {
  const dir = mkdtempSync(path.join(os.tmpdir(), 'clawmate-bridge-test-'));
  const workspace = path.join(dir, 'project'); mkdirSync(workspace);
  const config = { token: randomBytes(32).toString('base64url'), host: '127.0.0.1',
    stateDir: path.join(dir, 'private-state'), workspaces: [{ id: 'project', name: 'Project', path: workspace }] };
  const rpc = new FakeRpc(); const core = new BridgeCore(config, rpc); await core.initialize();
  t.after(() => { core.close(); rmSync(dir, { recursive: true, force: true }); });
  return { dir, workspace, config, rpc, core };
}
const createBody = { workspaceId: 'project', model: 'test', effort: 'medium', mode: 'workspace-write' };
const turnBody = () => ({ requestId: randomUUID(), text: '修复这个问题', attachments: [], model: 'test', effort: 'medium' });

test('health is authenticated, independent of the executor and advertises bounded delta transport', async t => {
  const { config, core } = await fixture(t); const server = createBridgeServer(config, core);
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve)); t.after(() => new Promise(resolve => server.close(resolve)));
  const base = 'http://127.0.0.1:' + server.address().port;
  const headers = { Authorization: 'Bearer ' + config.token };
  const info = await (await fetch(base + '/v1/info', { headers })).json();
  assert.equal(info.healthSupported, true); assert.equal(info.taskDeltaSupported, true); assert.equal(info.artifactChunkBytes, 262144);
  core.ready = false;
  assert.equal((await fetch(base + '/v1/health')).status, 401);
  assert.equal((await (await fetch(base + '/v1/health', { headers })).json()).ready, false);
  assert.equal((await fetch(base + '/v1/health?token=x', { headers })).status, 400);
});

test('info refreshes the visible catalog and retains the last complete list when refresh fails', async t => {
  const { config, core, rpc } = await fixture(t);
  const server = createBridgeServer(config, core);
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  t.after(() => new Promise(resolve => server.close(resolve)));
  const url = 'http://127.0.0.1:' + server.address().port + '/v1/info';
  const headers = { Authorization: 'Bearer ' + config.token };
  const info = async () => (await fetch(url, { headers })).json();
  const original = (await info()).models[0];
  assert.equal(original.model, 'test');

  const replacement = { ...original, id: 'new-model', model: 'new-model', serviceTiers: [{ id: 'priority', name: 'Fast' }] };
  let fail = false;
  rpc.request = async (method, params) => {
    assert.equal(method, 'model/list'); assert.equal(params.includeHidden, false);
    if (params.cursor === undefined) return { data: [fail ? original : replacement], nextCursor: 'page-2' };
    assert.equal(params.cursor, 'page-2');
    if (fail) throw new Error('Catalog unavailable');
    return { data: [original], nextCursor: null };
  };
  const fresh = await info();
  assert.equal(fresh.modelsStale, false); assert.equal(fresh.serviceTiersSupported, true);
  assert.deepEqual(fresh.models, [replacement, original]);
  fail = true;
  const cached = await info();
  assert.equal(cached.modelsStale, true); assert.deepEqual(cached.models, fresh.models);
});

test('speed overrides are validated per model and forwarded only for the submitted turn', async t => {
  const { core, rpc } = await fixture(t);
  const task = await core.create(createBody);
  await assert.rejects(core.start(task.id, { ...turnBody(), serviceTier: 'priority' }), /不支持此速度档位/);
  assert.equal(rpc.calls.filter(call => call.method === 'turn/start').length, 0);
  core.models[0].serviceTiers = [{ id: 'priority', name: 'Fast' }];
  for (const tier of ['priority', 'default', undefined]) {
    const result = await core.start(task.id, { ...turnBody(), serviceTier: tier });
    const sent = rpc.calls.filter(call => call.method === 'turn/start').at(-1).params;
    assert.equal(sent.serviceTierForTurn, tier);
    assert.equal(sent.serviceTier, undefined, 'do not change the desktop thread setting');
    assert.equal(result.serviceTier, tier);
    core.onMessage({ method: 'turn/completed', params: { threadId: task.id, turn: { id: result.turnId, status: 'completed' } } });
  }
});

test('gzip, delta, unchanged and full fallback responses preserve the same task content', async t => {
  const { config, core } = await fixture(t); const task = await core.create(createBody);
  core.item(task, 'one', 'assistant', 'initial', true); task.items[0].text = 'history '.repeat(1500); core.touch(task);
  const server = createBridgeServer(config, core);
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve)); t.after(() => new Promise(resolve => server.close(resolve)));
  const base = 'http://127.0.0.1:' + server.address().port; const headers = { Authorization: 'Bearer ' + config.token };
  const readRaw = encoding => new Promise((resolve, reject) => {
    http.get(base + '/v1/tasks/' + task.id + '?sync=delta', { headers: { ...headers, 'Accept-Encoding': encoding } }, res => {
      const buffers = []; res.on('data', chunk => buffers.push(chunk));
      res.on('end', () => resolve({ headers: res.headers, bytes: Buffer.concat(buffers) }));
    }).on('error', reject);
  });
  const compressed = await readRaw('gzip'); const plain = await readRaw('identity'); const disabled = await readRaw('gzip;q=0');
  assert.equal(compressed.headers['content-encoding'], 'gzip'); assert.equal(plain.headers['content-encoding'], undefined);
  assert.equal(disabled.headers['content-encoding'], undefined);
  assert.deepEqual(gunzipSync(compressed.bytes), plain.bytes);
  assert.ok(compressed.bytes.length < plain.bytes.length / 4);
  const before = task.revision; task.items[0].text += ' more'; core.touch(task);
  const delta = await (await fetch(base + '/v1/tasks/' + task.id + '?sync=delta&revision=' + before, { headers })).json();
  assert.equal(delta.taskDelta.items[0].text, ' more'); assert.equal(delta.taskDelta.items[0].append, true);
  assert.equal((await (await fetch(base + '/v1/tasks/' + task.id + '?revision=' + before, { headers })).json()).task.items[0].text, task.items[0].text);
  assert.equal((await (await fetch(base + '/v1/tasks/' + task.id + '?sync=delta&revision=999999', { headers })).json()).task.id, task.id);
  assert.equal((await (await fetch(base + '/v1/tasks/' + task.id + '?sync=delta&revision=' + task.revision, { headers })).json()).unchanged, true);
  for (const query of ['sync=bad', 'sync=delta&sync=delta']) assert.equal((await fetch(base + '/v1/tasks/' + task.id + '?' + query, { headers })).status, 400);
});

test('opening a live desktop chat seeds the first delta without overwriting it with paged history', async t => {
  const { config, core } = await fixture(t);
  const task = { ...await core.create(createBody), sharedThread: true, desktopConnected: true };
  core.item(task, 'live', 'assistant', 'Full history '.repeat(500), true); core.touch(task);
  core.history.read = async (_id, cursor) => cursor ? { ...task, items: [] } : task;
  core.snapshot = async () => task;
  const server = createBridgeServer(config, core);
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve)); t.after(() => new Promise(resolve => server.close(resolve)));
  const base = 'http://127.0.0.1:' + server.address().port; const headers = { Authorization: 'Bearer ' + config.token };
  const get = async route => (await fetch(base + route, { headers })).json();
  const selected = await get('/v1/threads/' + task.id);
  assert.equal(selected.task.items[0].text, task.items[0].text);
  await get('/v1/threads/' + task.id + '?cursor=older');
  task.items[0].text += 'delta'; core.touch(task);
  const update = await get('/v1/tasks/' + task.id + '?sync=delta&revision=' + selected.task.revision);
  assert.deepEqual(update.taskDelta.items.map(item => [item.text, item.append]), [['delta', true]]);
});

test('new sessions default to workspace writes and auto-review; idle sessions can change permissions per turn', async t => {
  const { core, rpc } = await fixture(t);
  const task = await core.create({ workspaceId: 'project', model: 'test', effort: 'medium' });
  assert.equal(task.mode, 'workspace-write'); assert.equal(task.approvalMode, 'auto');
  assert.equal(rpc.calls.find(call => call.method === 'thread/start').params.approvalsReviewer, 'auto_review');
  for (const settings of [
    { mode: 'workspace-write', approvalMode: 'auto' }, { mode: 'danger-full-access', approvalMode: 'full' },
    { mode: 'read-only', approvalMode: 'ask' }
  ]) {
    const input = { ...turnBody(), ...settings }; await core.start(task.id, input);
    const params = rpc.calls.filter(call => call.method === 'turn/start').at(-1).params;
    assert.equal(params.approvalPolicy, settings.approvalMode === 'full' ? 'never' : 'on-request');
    assert.equal(params.approvalsReviewer, settings.approvalMode === 'auto' ? 'auto_review' : 'user');
    assert.equal(params.sandboxPolicy.type, settings.mode === 'danger-full-access' ? 'dangerFullAccess' : settings.mode === 'read-only' ? 'readOnly' : 'workspaceWrite');
    assert.equal(task.mode, settings.mode); assert.equal(task.approvalMode, settings.approvalMode);
    await assert.rejects(core.start(task.id, { ...turnBody(), mode: 'read-only', approvalMode: 'ask' }), /already running/);
    await assert.rejects(core.start(task.id, { ...input, approvalMode: 'ask' === input.approvalMode ? 'auto' : 'ask' }), /different input/);
    core.onMessage({ method: 'turn/completed', params: { threadId: task.id, turn: { id: task.turnId, status: 'completed' } } });
  }
});

test('full access requires both explicit selections and unknown approval modes fail before execution', async t => {
  const { core, rpc } = await fixture(t); const task = await core.create(createBody);
  for (const input of [
    { mode: 'danger-full-access' }, { approvalMode: 'full' }, { approvalMode: 'never' }, { approvalMode: null }, { mode: null }
  ]) await assert.rejects(core.start(task.id, { ...turnBody(), ...input }), /approval|sandbox|Full access/);
  assert.equal(rpc.calls.filter(call => call.method === 'turn/start').length, 0);
  assert.equal(task.mode, 'workspace-write'); assert.equal(task.approvalMode, 'auto');
});

test('retry events are nonterminal and immediate, recover on activity and clear at turn completion', async t => {
  const { core } = await fixture(t); const task = await core.create(createBody);
  await core.start(task.id, turnBody());
  const before = task.revision;
  core.onMessage({ method: 'error', params: { threadId: task.id, turnId: task.turnId, willRetry: true, error: { message: 'Reconnecting... 2/5' } } });
  assert.equal(task.status, 'running'); assert.equal(task.error, ''); assert.equal(task.progress.kind, 'reconnecting');
  assert.equal(task.progress.attempt, 2); assert.equal(task.progress.total, 5); assert.ok(task.revision > before);
  const since = task.progress.since;
  core.onMessage({ method: 'error', params: { threadId: task.id, willRetry: true, error: { message: 'Reconnecting... 3/5' } } });
  assert.equal(task.progress.since, since); assert.equal(task.progress.attempt, 3);
  core.onMessage({ method: 'item/agentMessage/delta', params: { threadId: task.id, itemId: 'recovered', delta: 'Back online' } });
  assert.equal(task.progress, undefined);
  core.onMessage({ method: 'item/autoApprovalReview/started', params: { threadId: task.id, reviewId: 'r', review: { status: 'inProgress' } } });
  assert.equal(task.progress.kind, 'reviewing');
  core.onMessage({ method: 'item/autoApprovalReview/completed', params: { threadId: task.id, reviewId: 'r', review: { status: 'denied' } } });
  assert.match(task.progress.message, /未批准/); assert.equal(task.approvals.length, 0);
  core.onMessage({ method: 'error', params: { threadId: task.id, willRetry: false, error: { message: 'Retries exhausted' } } });
  assert.equal(task.error, 'Retries exhausted'); assert.equal(task.progress, undefined);
  core.onMessage({ method: 'turn/completed', params: { threadId: task.id, turn: { id: task.turnId, status: 'failed', error: { message: 'Retries exhausted' } } } });
  assert.equal(task.status, 'failed'); assert.equal(task.progress, undefined);
});

test('task update waits wake on revision, time out, cancel and release all listeners', async t => {
  const { core } = await fixture(t); const task = await core.create(createBody);
  const changed = core.waitForChange(task.id, task.revision, 15000);
  assert.equal(core.waiters.size, 1); core.touch(task); await changed; assert.equal(core.waiters.size, 0);
  const abort = new AbortController(); const cancelled = core.waitForChange(task.id, task.revision, 15000, abort.signal);
  abort.abort(); await cancelled; assert.equal(core.waiters.size, 0);
  await core.waitForChange(task.id, task.revision, 1); assert.equal(core.waiters.size, 0);
  await core.waitForChange(task.id, task.revision - 1, 15000); assert.equal(core.waiters.size, 0);
});

test('authenticated long polling delivers retry state without waiting for timeout and validates query limits', { timeout: 5000 }, async t => {
  const { core, config } = await fixture(t); const task = await core.create(createBody); await core.start(task.id, turnBody());
  const server = createBridgeServer(config, core);
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve)); t.after(() => new Promise(resolve => server.close(resolve)));
  const root = 'http://127.0.0.1:' + server.address().port;
  const headers = { Authorization: 'Bearer ' + config.token };
  for (const query of ['waitMs=15001&revision=0', 'waitMs=10', 'waitMs=-1&revision=0', 'revision=1&revision=2', 'revision=x', 'waitMs=1&token=x']) {
    assert.equal((await fetch(root + '/v1/tasks/' + task.id + '?' + query, { headers })).status, 400);
  }
  const waiting = fetch(root + '/v1/tasks/' + task.id + '?revision=' + task.revision + '&waitMs=15000', { headers });
  const deadline = Date.now() + 2000;
  while (!core.waiters.size && Date.now() < deadline) await new Promise(resolve => setTimeout(resolve, 5));
  assert.equal(core.waiters.size, 1);
  core.onMessage({ method: 'error', params: { threadId: task.id, willRetry: true, error: { message: 'Reconnecting 1/5' } } });
  const result = await (await waiting).json(); assert.equal(result.task.progress.attempt, 1);
  assert.equal(core.waiters.size, 0);
});

test('server binds only loopback without TLS and rejects weak tokens', async t => {
  const { config, core } = await fixture(t);
  assert.throws(() => createBridgeServer({ ...config, host: '0.0.0.0' }, core), /require TLS/);
  assert.throws(() => createBridgeServer({ ...config, token: 'password' }, core), /256 bits/);
});

test('HTTPS listener accepts a trusted matching certificate and enforces bearer auth', async t => {
  const { dir, config, core } = await fixture(t);
  const cert = path.join(dir, 'cert.pem'); const key = path.join(dir, 'key.pem');
  try {
    execFileSync('openssl', ['req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
      '-subj', '/CN=localhost', '-addext', 'subjectAltName=IP:127.0.0.1', '-keyout', key, '-out', cert], { stdio: 'ignore' });
  } catch (e) { if (e.code === 'ENOENT') return t.skip('OpenSSL not installed'); throw e; }
  const server = createBridgeServer({ ...config, tls: { cert, key } }, core);
  await new Promise((resolve, reject) => { server.once('error', reject); server.listen(0, '127.0.0.1', resolve); });
  t.after(() => new Promise(resolve => server.close(resolve)));
  const request = token => new Promise((resolve, reject) => {
    https.get({ hostname: '127.0.0.1', port: server.address().port, path: '/v1/info',
      ca: readFileSync(cert), headers: { Authorization: `Bearer ${token}` } }, response => {
      response.resume(); response.on('end', () => resolve(response.statusCode));
    }).on('error', reject);
  });
  assert.equal(await request(config.token), 200);
  assert.equal(await request('wrong'), 401);
});

test('HTTP auth, origin rejection, curated routes, media type and status snapshot', async t => {
  const { config, core } = await fixture(t);
  const server = createBridgeServer(config, core);
  await new Promise((resolve, reject) => { server.once('error', reject); server.listen(0, '127.0.0.1', resolve); });
  t.after(() => new Promise(resolve => server.close(resolve)));
  const root = `http://127.0.0.1:${server.address().port}`;
  const headers = { Authorization: `Bearer ${config.token}`, 'Content-Type': 'application/json' };
  assert.equal((await fetch(root + '/v1/info')).status, 401);
  assert.equal((await fetch(root + '/v1/info', { headers: { ...headers, Origin: 'https://evil.invalid' } })).status, 403);
  const info = await fetch(root + '/v1/info', { headers });
  assert.equal(info.headers.get('cache-control'), 'no-store');
  assert.equal((await info.json()).protocol, 1);
  assert.equal((await fetch(root + '/v1/rpc', { method: 'POST', headers, body: '{}' })).status, 404);
  assert.equal((await fetch(root + '/v1/tasks', { method: 'POST', headers: { Authorization: headers.Authorization }, body: '{}' })).status, 415);
  const created = await fetch(root + '/v1/tasks', { method: 'POST', headers, body: JSON.stringify(createBody) });
  assert.equal(created.status, 201);
  const { task } = await created.json();
  assert.equal((await (await fetch(root + `/v1/tasks/${task.id}?revision=${task.revision}`, { headers })).json()).unchanged, true);
  assert.equal((await fetch(root + '/v1/info?token=bad', { headers })).status, 400);
  const malformed = await fetch(root + '/v1/tasks', { method: 'POST', headers, body: '{bad' });
  assert.equal(malformed.status, 400);
});

test('workspaces/models/permissions are server controlled', async t => {
  const { core, rpc } = await fixture(t);
  await assert.rejects(core.create({ ...createBody, workspaceId: '../../etc' }), /Unknown workspace/);
  await assert.rejects(core.create({ ...createBody, model: 'arbitrary' }), /catalog/);
  await assert.rejects(core.create({ ...createBody, effort: 'unlimited' }), /Unsupported/);
  await assert.rejects(core.create({ ...createBody, mode: 'danger-full-access' }), /sandbox/);
  const task = await core.create(createBody);
  await core.start(task.id, { ...turnBody(), cwd: '/etc', approvalPolicy: 'never', sandboxPolicy: { type: 'dangerFullAccess' } });
  const call = rpc.calls.find(c => c.method === 'turn/start');
  assert.equal(call.params.cwd, task.cwd);
  assert.equal(call.params.approvalPolicy, 'on-request');
  assert.equal(call.params.sandboxPolicy.networkAccess, false);
  assert.deepEqual(call.params.sandboxPolicy.writableRoots, [task.cwd]);
});

test('upload is bounded, exclusive, detects image bytes and cannot cross workspace', async t => {
  const { core, workspace, config, rpc } = await fixture(t);
  const png = Buffer.from([137,80,78,71,13,10,26,10,0,0,0,0]);
  const upload = await core.upload({ workspaceId: 'project', name: '图.png', base64: png.toString('base64'), image: true });
  const stored = core.uploads.get(upload.id);
  assert.deepEqual(readFileSync(stored.path), png);
  assert.ok(stored.path.startsWith(workspace + path.sep));
  if (process.platform !== 'win32') assert.equal(statSync(stored.path).mode & 0o777, 0o600);
  await assert.rejects(core.upload({ workspaceId: 'project', name: '../attack', base64: 'dGVzdA==' }), /filename/);
  await assert.rejects(core.upload({ workspaceId: 'project', name: 'fake.png', base64: 'dGVzdA==', image: true }), /Images must/);
  await assert.rejects(core.upload({ workspaceId: 'project', name: 'x', base64: 'invalid!!!' }), /base64/);
  await assert.rejects(core.upload({ workspaceId: 'project', name: 'x', base64: Buffer.alloc(MAX_FILE_BYTES + 1).toString('base64') }), /8 MiB/);
  const task = await core.create(createBody);
  await core.start(task.id, { ...turnBody(), attachments: [upload.id] });
  assert.equal(rpc.calls.find(c => c.method === 'turn/start').params.input[1].type, 'localImage');
  core.onMessage({ method: 'turn/completed', params: { threadId: task.id, turn: { status: 'completed' } } });
  core.uploads.set('foreign', { ...stored, workspaceId: 'other' });
  await assert.rejects(core.start(task.id, { ...turnBody(), attachments: ['foreign'] }), /another workspace/);
  assert.throws(() => new BridgeCore({ ...config, stateDir: path.join(workspace, 'secrets') }, new FakeRpc()), /outside/);
});

test('large valid upload does not overflow regex stack', async t => {
  const { core } = await fixture(t);
  const upload = await core.upload({ workspaceId: 'project', name: 'large.bin', base64: Buffer.alloc(MAX_FILE_BYTES).toString('base64') });
  assert.equal(upload.size, MAX_FILE_BYTES);
});

test('image model modality is checked before submitting a turn', async t => {
  const { core } = await fixture(t);
  const upload = await core.upload({ workspaceId: 'project', name: 'x.png', image: true,
    base64: Buffer.from([137,80,78,71,13,10,26,10]).toString('base64') });
  core.models[0].inputModalities = ['text'];
  const task = await core.create(createBody);
  await assert.rejects(core.start(task.id, { ...turnBody(), attachments: [upload.id] }), /cannot accept images/);
});

test('idempotent retry never runs a second turn, rejects changed body and concurrent submit', async t => {
  const { core, rpc } = await fixture(t); const task = await core.create(createBody); const body = turnBody();
  await core.start(task.id, body);
  await core.start(task.id, body);
  assert.equal(rpc.calls.filter(c => c.method === 'turn/start').length, 1);
  await assert.rejects(core.start(task.id, { ...body, text: 'different' }), /different input/);
  await assert.rejects(core.start(task.id, turnBody()), /already running/);
});

test('assistant streaming, tool output, diff and terminal errors survive snapshots', async t => {
  const { core } = await fixture(t); const task = await core.create(createBody);
  for (const delta of ['hello ', 'world']) core.onMessage({ method: 'item/agentMessage/delta', params: { threadId: task.id, itemId: 'a', delta } });
  assert.equal(task.items[0].text, 'hello world');
  core.onMessage({ method: 'item/completed', params: { threadId: task.id, item: { id: 'a', type: 'agentMessage', text: 'authoritative' } } });
  assert.equal(task.items[0].text, 'authoritative');
  core.onMessage({ method: 'turn/diff/updated', params: { threadId: task.id, turnId: 't', diff: '+ changed' } });
  core.onMessage({ method: 'turn/completed', params: { threadId: task.id, turn: { status: 'failed', error: { message: 'limit exceeded' } } } });
  assert.equal(task.status, 'failed'); assert.equal(task.error, 'limit exceeded');
  assert.equal(task.items[1].kind, 'diff');
});

test('approvals require explicit scoped decisions; unknown requests fail closed', async t => {
  const { core, rpc } = await fixture(t); const task = await core.create(createBody);
  core.onMessage({ id: 99, method: 'item/commandExecution/requestApproval', params: { threadId: task.id, command: 'npm install', cwd: task.cwd } });
  assert.equal(task.status, 'waitingApproval');
  const approval = task.approvals[0];
  assert.throws(() => core.answer(task.id, { id: approval.id, decision: 'acceptForSession' }), /Invalid/);
  core.answer(task.id, { id: approval.id, decision: 'decline' });
  assert.deepEqual(rpc.sent.at(-1), { id: 99, result: { decision: 'decline' } });
  assert.throws(() => core.answer(task.id, { id: approval.id, decision: 'accept' }), /expired/);
  core.onMessage({ id: 100, method: 'item/permissions/requestApproval', params: { threadId: task.id } });
  assert.equal(rpc.sent.at(-1).error.code, -32601);
  assert.equal(task.approvals.length, 0);
});

test('question answers use Codex wire shape and require all questions', async t => {
  const { core, rpc } = await fixture(t); const task = await core.create(createBody);
  core.onMessage({ id: 'question', method: 'item/tool/requestUserInput', params: { threadId: task.id,
    questions: [{ id: 'q1', header: 'Scope', question: 'Which scope?' }] } });
  const id = task.approvals[0].id;
  assert.throws(() => core.answer(task.id, { id, decision: 'answer', answers: [] }), /every question/);
  core.answer(task.id, { id, decision: 'answer', answers: [{ id: 'q1', text: 'current project' }] });
  assert.deepEqual(rpc.sent.at(-1).result, { answers: { q1: { answers: ['current project'] } } });
});

test('oversized or constrained approval cannot be accepted on the phone', async t => {
  const { core } = await fixture(t); const task = await core.create(createBody);
  core.onMessage({ id: 11, method: 'item/commandExecution/requestApproval', params: { threadId: task.id,
    command: 'x'.repeat(18000) } });
  const first = task.approvals[0];
  assert.equal(first.canAccept, false);
  assert.throws(() => core.answer(task.id, { id: first.id, decision: 'accept' }), /cannot be safely approved/);
  core.onMessage({ id: 12, method: 'item/commandExecution/requestApproval', params: { threadId: task.id,
    availableDecisions: ['decline', 'cancel'] } });
  assert.equal(task.approvals[1].canAccept, false);
});

test('completion racing before turn/start response stays completed', async t => {
  const { core, rpc } = await fixture(t); const task = await core.create(createBody);
  const original = rpc.request.bind(rpc);
  rpc.request = async (method, params) => {
    if (method === 'turn/start') core.onMessage({ method: 'turn/completed', params: { threadId: task.id, turn: { status: 'completed' } } });
    return original(method, params);
  };
  await core.start(task.id, turnBody()); assert.equal(task.status, 'completed');
});

test('restart restores transcript and attachments, interrupts stale tasks and resumes with sandbox', async t => {
  const { core, config } = await fixture(t); const task = await core.create(createBody);
  await core.start(task.id, turnBody()); core.save();
  const rpc2 = new FakeRpc(); const core2 = new BridgeCore(config, rpc2); await core2.initialize();
  t.after(() => core2.close());
  assert.equal(core2.get(task.id).status, 'interrupted');
  assert.equal(core2.get(task.id).items[0].kind, 'user');
  await core2.start(task.id, turnBody());
  const resume = rpc2.calls.find(c => c.method === 'thread/resume');
  assert.equal(resume.params.sandbox, 'workspace-write');
  assert.equal(resume.params.approvalPolicy, 'on-request');
  core2.close();
});

test('config initialization uses fresh secret and never overwrites existing config', async t => {
  const { dir, workspace } = await fixture(t);
  const filename = path.join(dir, 'config.json');
  const config = initializeConfig(filename, workspace);
  assert.equal(config.token.length, 43);
  if (process.platform !== 'win32') assert.equal(statSync(filename).mode & 0o777, 0o600);
  assert.throws(() => initializeConfig(filename, workspace), /EEXIST/);
});

test('symlink replacement of uploaded file is rejected before submission', async t => {
  const { core, dir } = await fixture(t); const task = await core.create(createBody);
  const upload = await core.upload({ workspaceId: 'project', name: 'data', base64: 'dGVzdA==' });
  const file = core.uploads.get(upload.id).path;
  const outside = path.join(dir, 'outside'); writeFileSync(outside, 'secret');
  rmSync(file);
  try { symlinkSync(outside, file); } catch (error) {
    if (process.platform === 'win32' && error.code === 'EPERM') return t.skip('File symlinks require Windows Developer Mode or elevated privileges');
    throw error;
  }
  await assert.rejects(core.start(task.id, { ...turnBody(), attachments: [upload.id] }), /moved or replaced/);
});

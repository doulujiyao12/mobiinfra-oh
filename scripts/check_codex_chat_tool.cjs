// Production ArkTS state-machine checks with a simulated bridge; no HAP build or device actions.
// node scripts/check_codex_chat_tool.cjs <typescript-module-path>
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const assert = require('node:assert/strict');
const { randomUUID } = require('node:crypto');
const ts = require(process.argv[2] || 'typescript');
const root = path.resolve(__dirname, '..');
const codex = 'entry/src/main/ets/pages/codex/';
const cache = new Map(), disk = new Map(), storage = new Map();
const copy = value => JSON.parse(JSON.stringify(value));
const calls = [];
let handler, accepted = true, imageReads = 0, failDelivery = false;
let dailyDefault = null;
const credentialReads = [];
let inspectDelivery;
const connection = { origin: 'https://pc:8787', token: 'private-token-never-to-model', caCertificate: 'private-ca' };
class MockClient {
  configure() {} close() {} cancelTaskUpdates() {} setArtifactChunkBytes() {}
  async call(route, body) { calls.push({ route, body: body && copy(body) }); return copy(await handler(route, body)); }
}
class MockDataStorage {
  join(...parts) { return parts.join('/'); }
  exists(file) { return disk.has(file); }
  listDir(dir) {
    return [...new Set([...disk.keys()].filter(p => p.startsWith(dir + '/')).map(p => p.slice(dir.length + 1).split('/')[0]))];
  }
  removeTree(dir) { for (const p of disk.keys()) if (p.startsWith(dir + '/')) disk.delete(p); }
  writeText(file, value) { disk.set(file, JSON.parse(value)); }
  sha256Text(value) { return require('node:crypto').createHash('sha256').update(value).digest('hex'); }
  readJson(file, fallback) { return disk.has(file) ? copy(disk.get(file)) : fallback; }
  writeJsonAtomic(file, value) { disk.set(file, copy(value)); }
}
const chatStorage = { sessionExists: () => true, sessionAssetsDir: (dir, id) => `${dir}/chat-sessions/assets/${id}` };
const privacy = { requireAccepted: () => { if (!accepted) throw new Error('Privacy refused'); }, isAccepted: () => accepted };
const mocks = {
  '@kit.ArkTS': { JSON, url: { URL: { parseURL: (value, base) => new URL(value, base) } }, util: { generateRandomUUID: () => randomUUID(), Base64Helper: class {
    encodeToStringSync(bytes) { return Buffer.from(bytes).toString('base64'); }
  } } },
  '@kit.CoreFileKit': { fileIo: { OpenMode: { READ_ONLY: 1 }, open: async () => ({ fd: 1 }), close: async () => {},
    stat: async () => ({ size: 3 }), read: async (_fd, buffer) => { imageReads++; new Uint8Array(buffer).fill(1); return buffer.byteLength; } } }
};
function load(file) {
  file = path.resolve(root, file.endsWith('.ets') ? file : file + '.ets');
  if (cache.has(file)) return cache.get(file);
  const name = path.basename(file);
  const special = {
    'CodexClient.ets': { CodexClient: MockClient },
    'CodexCredentialStore.ets': { CodexCredentialStore: { load: async id => { credentialReads.push(id); return connection; } } },
    'CodexChatTargetPicker.ets': { configuredCodexTarget: () => dailyDefault },
    'PrivacyConsent.ets': { PrivacyConsent: privacy },
    'DataManagerStorage.ets': { DataManagerStorage: MockDataStorage },
    'ChatSessionStorage.ets': { ChatSessionStorage: chatStorage },
    'CloudModelClient.ets': { cloudPlannerApiKey: config => config.plannerApiKey },
    'CodexArtifactStore.ets': { validateCodexArtifact: artifact => { assert.ok(artifact.id && artifact.name && artifact.size > 0); },
      CodexArtifactStore: { create: async () => ({ receive: async (_task, artifact, _client, current) => {
        assert.equal(current(), true); inspectDelivery?.(); if (failDelivery) throw new Error('Download failed');
        return { ...artifact, localPath: '/sandbox/codex/' + artifact.id + '/' + artifact.name };
      } }) } },
    'JsonCompat.ets': { parseJsonCompat: JSON.parse, stringifyJsonCompat: JSON.stringify }
  };
  if (special[name]) return special[name];
  const source = fs.readFileSync(file, 'utf8');
  const result = ts.transpileModule(source, { fileName: file.replace(/\.ets$/, '.ts'), reportDiagnostics: true,
    compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2022, experimentalDecorators: true } });
  assert.deepEqual((result.diagnostics || []).filter(d => d.category === ts.DiagnosticCategory.Error), []);
  const module = { exports: {} }; cache.set(file, module.exports);
  vm.runInNewContext(result.outputText, { module, exports: module.exports,
    require: name => mocks[name] || load(path.resolve(path.dirname(file), name)), console, Observed: type => type,
    setTimeout: fn => { queueMicrotask(fn); return 1; },
    AppStorage: { setOrCreate: (k, v) => storage.set(k, v), get: k => storage.get(k) }
  }, { filename: file });
  return module.exports;
}
const { CodexChatService } = load(codex + 'CodexChatService');
const { CodexChatStore } = load(codex + 'CodexChatStore');
const toolModule = load('entry/src/main/ets/utils/CodexTaskTool');
const { ChatToolRegistry } = load('entry/src/main/ets/utils/ChatToolRegistry');
const tool = toolModule.createCodexTaskTool();
let sequence = 0;
function env() {
  const dir = '/sandbox/test-' + (++sequence);
  const service = CodexChatService.get(dir);
  const store = new CodexChatStore(dir);
  let created;
  const execution = { sessionId: 'chat-a', imagePaths: [], selectTarget: async () => ({ connectionId: 'pc-a', workspaceId: 'work' }),
    onCreated: run => { created = run.id; }, isCancelled: () => false };
  return { dir, service, store, execution, id: () => created };
}
function backend() {
  calls.length = 0;
  const tasks = new Map(); let n = 0;
  const info = { ready: true, name: 'Test PC', workspaces: [{ id: 'work', name: 'Project' }],
    models: [{ id: 'm', model: 'codex-model', isDefault: true, defaultReasoningEffort: 'medium' }],
    permissionSettingsSupported: true, artifactsSupported: true, taskUpdatesSupported: true, taskDeltaSupported: true };
  const file = (turnId, id = 'final') => ({ id, turnId, name: id + '.pptx', size: 10,
    mimeType: 'application/vnd.openxmlformats-officedocument.presentationml.presentation', sha256: 'a'.repeat(64), createdAt: Date.now() });
  const finish = task => {
    task.status = 'completed'; task.revision++;
    task.items.push({ id: task.turnId + ':answer', kind: 'assistant', turnId: task.turnId, text: 'Created final presentation.' });
    task.artifacts.push(file(task.turnId, 'final-' + task.turnId)); return { task };
  };
  const call = async (route, body) => {
    if (route === '/v1/info') return info;
    if (route === '/v1/tasks') {
      const task = { id: 'session-' + (++n), title: 'New', status: 'idle', workspaceId: body.workspaceId,
        model: body.model, effort: body.effort, mode: body.mode, approvalMode: body.approvalMode, turnId: '',
        items: [], approvals: [], artifacts: [file('old', 'old-file')], updatedAt: Date.now(), revision: 1, error: '' };
      tasks.set(task.id, task); return { task };
    }
    if (route === '/v1/uploads') return { attachment: { id: 'upload-1' } };
    const task = tasks.get(route.split('?')[0].split('/')[3]);
    assert.ok(task, route);
    if (route.endsWith('/turns')) {
      task.lastRequestId = body.requestId; task.turnId = 'turn-' + task.revision;
      task.revision++; task.status = 'running'; return { task };
    }
    if (route.endsWith('/interrupt')) { task.status = 'interrupted'; task.approvals = []; task.revision++; return { task }; }
    if (route.endsWith('/approvals')) { task.approvals = []; return finish(task); }
    return task.status === 'running' ? finish(task) : { task };
  };
  handler = call;
  return { tasks, info, finish, call };
}
const request = { task: 'Create a presentation', continueRunId: '' };

async function dailyIssueChecks() {
  const base = 'entry/src/main/ets/', daily = base + 'pages/home/daily/';
  const { DailyIssueDesk } = load(daily + 'DailyIssueDesk');
  const { parseDailyContent, dailyIssuePrompt, dailyReadingLinks } = load(daily + 'DailyIssueContent');
  const { dailyIssueSources } = load(daily + 'DailyIssueSources');
  const { codexTaskWithDeliveryPolicy } = load(base + 'utils/CodexDeliveryPolicy');
  const { MailStore } = load(base + 'utils/mail/MailStore');
  const { CalendarMemoryStore } = load(base + 'utils/calendar/CalendarMemoryStore');
  const { PersonMemoryStore } = load(base + 'datamanager/PersonMemoryStore');
  const io = mocks['@kit.CoreFileKit'].fileIo;
  let handle = 0;
  const handles = new Map();
  Object.assign(io, {
    accessSync: p => disk.has(p), unlinkSync: p => assert.ok(disk.delete(p)),
    renameSync(from, to) { assert.ok(disk.has(from)); disk.set(to, disk.get(from)); disk.delete(from); },
    async open(p) { assert.ok(disk.has(p)); handles.set(++handle, { bytes: disk.get(p), pos: 0 }); return { fd: handle }; },
    async stat(fd) { return { size: handles.get(fd).bytes.length }; },
    lseek(fd, at) { handles.get(fd).pos = at; },
    async read(fd, buffer) {
      const h = handles.get(fd), n = Math.min(buffer.byteLength, h.bytes.length - h.pos, 4096);
      new Uint8Array(buffer).set(h.bytes.subarray(h.pos, h.pos + n)); h.pos += n; return n;
    },
    async close(file) { handles.delete(file.fd); }
  });
  const dir = '/sandbox/daily-fixture';
  let desk = new DailyIssueDesk(); desk.restore(dir);
  const day = desk.today, log = dir + '/logs/' + day + '/';
  let events = [], profileReads = 0;
  const facade = { paths: { filesDir: dir, dailyLogRoot: dir + '/logs' }, storage: new MockDataStorage(),
    hasBuiltIndexes: () => true, queryIndexedEventsBounded: () => ({ events }),
    loadProfileMarkdown() { profileReads++; return '## 生活\n- 取件喜欢用快递柜。\n- 无关的家庭地址。'; } };
  assert.equal((await dailyIssueSources(facade, day)).length, 0);
  assert.equal(profileReads, 0); assert.match(dailyIssuePrompt(day, []), /没有采集记录.*想象/);
  disk.set(log + 'wechat.md', Buffer.from('1. ' + 'x'.repeat(110000) + '\n\n2. 取件约在周五。验证码 654321'));
  disk.set(dir + '/logs/2001-01-01/old.md', Buffer.from('1. PREVIOUS-DAY-ONLY'));
  const event = { event_id: 'captured', source_refs: [day + '/wechat.md#2'], sources: ['聊天'], keywords: ['取件'], summary: '取件单需要确认' };
  events = [event, { ...event, event_id: 'yesterday', source_refs: ['2001-01-01/old.md#1'], summary: 'PREVIOUS-DAY-ONLY' }];
  const people = new PersonMemoryStore(dir);
  people.save('person:self', { notes: '取件优先选周末。与本事无关的私人备注。', phone: 'UNRELATED-PHONE' }, 0);
  people.save('person:mother', { notes: '取件习惯应只用于母亲。', name: '无关人物' }, 0);
  const mail = new MailStore(dir), mailSettings = { ...mail.settings(), enabled: true, aiAllowed: false };
  mail.saveSettings(mailSettings);
  const letter = { id: 'mail:sample', uid: 1, receivedAt: Date.now(), subject: '取件通知', from: 'private',
    body: 'PRIVATE-ORIGINAL-MAIL', bodyError: '', summary: '寄存点改到南门', reason: '', analysisKey: '', completed: false, relevant: true };
  mail.save({ ...mail.snapshot(), day, accountKey: mail.accountKey(), items: [letter, { ...letter, id: 'mail:done', completed: true, summary: 'COMPLETED-LETTER' }] });
  const calendar = new CalendarMemoryStore(dir), timing = { start: Date.now(), end: Date.now() + 60000 };
  calendar.saveSettings({ ...calendar.settings(), enabled: true, profileEnabled: false });
  calendar.save({ ...calendar.snapshot(), available: true, series: [{ key: 'cal', calendarId: 1, title: '日历取件' }],
    occurrences: [{ key: 'now', seriesKey: 'cal', ...timing }, { key: 'done', seriesKey: 'cal', ...timing, title: 'COMPLETED-CALENDAR' }], completedKeys: ['done'] });
  let sources = await dailyIssueSources(facade, day), evidence = JSON.stringify(sources);
  assert.match(evidence, /取件约在周五/); assert.match(evidence, /取件喜欢用快递柜/);
  assert.match(evidence, /取件优先选周末/);
  assert.doesNotMatch(evidence, /寄存点|日历取件|654321|无关的家庭地址|PREVIOUS-DAY-ONLY|xxxxx|私人备注|UNRELATED-PHONE|只用于母亲/);
  mail.saveSettings({ ...mailSettings, aiAllowed: true }); calendar.saveSettings({ ...calendar.settings(), profileEnabled: true });
  evidence = JSON.stringify(await dailyIssueSources(facade, day));
  assert.match(evidence, /寄存点改到南门/); assert.match(evidence, /日历取件/);
  assert.doesNotMatch(evidence, /PRIVATE-ORIGINAL|COMPLETED/);
  disk.set(log + 'com.tencent.wechat__basic-gui-task__家庭.md', Buffer.from(
    '1. 会话类型：群聊\n会话名称：周末出游\n位置：右侧｜发送人：我｜聊天对象：群友｜时间原文：09:00｜时间：2020-05-23 09:00｜时间依据：采集日期兜底｜原文：想选一款能离线转录的录音卡。\n' +
    '位置：左侧｜发送人：小林｜聊天对象：我｜时间原文：·｜时间：2020-05-23 09:01｜时间依据：采集时间兜底｜原文：我已经回复对方了。'));
  disk.set(log + 'yylx.danmaku.bili__basic-gui-task.md', Buffer.from('1. 观看记录：录音卡传输实测，已播放 8 分钟。'));
  const choices = await dailyIssueSources(facade, day);
  const chat = choices.find(s => s.label === '微信 · 周末出游 · 记录 1');
  assert.match(chat.text, /09:00 我→群友：想选一款/);
  assert.match(chat.text, /小林→我：我已经回复/);
  assert.doesNotMatch(chat.text, /时间依据|位置：|2020-05-23/);
  const mailIndex = choices.findIndex(s => s.label === '邮件摘要');
  assert.ok(choices.indexOf(chat) < mailIndex);
  assert.ok(choices.slice(0, mailIndex).some(s => s.label.startsWith('哔哩哔哩')));
  calendar.saveSettings({ ...calendar.settings(), profileEnabled: false });
  const onlyMail = await dailyIssueSources({ ...facade, paths: { ...facade.paths, dailyLogRoot: '/empty' },
    hasBuiltIndexes: () => false }, day);
  assert.deepEqual(copy(onlyMail.filter(s => !s.label.startsWith('个人记忆')).map(s => s.label)), ['邮件摘要']);
  const bundled = JSON.parse(dailyIssuePrompt(day, choices).split('当天记录和按需匹配的个人记忆：\n')[1]);
  assert.ok(bundled['生活线索'].some(s => s.label.startsWith('微信')));
  assert.ok(bundled['备用邮件'].every(s => s.label === '邮件摘要'));
  calendar.saveSettings({ ...calendar.settings(), profileEnabled: true });
  for (const token of ['abcdefgh ', '资料😀、', '"\\ ']) {
    for (let i = 0; i < 14; i++) disk.set(log + 'notes' + i + '.md',
      Buffer.from(Array.from({ length: 5 }, (_, j) => (j + 1) + '. ' + i + '/' + j + token.repeat(800)).join('\n\n')));
    sources = await dailyIssueSources(facade, day);
    const prompt = codexTaskWithDeliveryPolicy(dailyIssuePrompt(day, sources, Array(6).fill('旧事项'.repeat(40))));
    assert.ok(prompt.length <= 20000); assert.ok(Buffer.byteLength(JSON.stringify({ text: prompt })) < 63500);
  }
  const raw = { title: '取件前备好单号', lead: '周五到南门', sections: [{ title: '确认寄存点', text: '查收取件通知。' }], draft: '', sourceIds: ['S1', 'invented'] };
  const fence = String.fromCharCode(96).repeat(3);
  const reply = kind => fence + 'json\n' + JSON.stringify({ ...raw, kind }) + '\n' + fence + '\n[附件](/project/outputs/result.pptx)';
  for (const kind of ['reminder', 'report', 'plan', 'comic']) {
    const parsed = parseDailyContent(reply(kind), sources);
    assert.equal(parsed.kind, kind); assert.deepEqual(copy(parsed.sourceIds), ['S1']);
  }
  const { dailyLinkFile, dailyLinkHost } = load(daily + 'DailyIssueLinks');
  const page = { url: 'https://b.example.org/watch/57', title: '录音卡离线对比', type: 'video',
    description: '对比两款设备的离线转录延迟', imageUrl: 'https://img.example.org/57.jpg', imageFile: 'link-cover-1.jpg' };
  const card = parseDailyContent(JSON.stringify({ ...raw, kind:'discovery', sections:[], links: [
    { ...page, url:'javascript:alert(1)' }, { ...page, url:'https://user:secret@b.example.org/hidden' },
    page, page, { ...page, url:'https://shop.example.org/item/3', imageUrl:'file:///private/file', imageFile:'../x.jpg' }
  ] }), sources);
  assert.equal(card.kind, 'discovery'); assert.equal(card.links.length, 2); assert.equal(dailyLinkHost(card.links[0]), 'b.example.org');
  assert.equal(card.links[1].imageUrl, ''); assert.equal(card.links[1].imageFile, '');
  const file = { name:'link-cover-1.jpg', localPath:'/received/cover.jpg', mimeType:'image/jpeg' };
  assert.equal(dailyLinkFile(card.links[0], [file]), file.localPath);
  assert.equal(dailyLinkFile(card.links[0], [{...file, mimeType:'text/plain'}]), '');
  assert.equal(parseDailyContent(JSON.stringify({...raw, kind:'discovery', links:[page], sourceIds:[]}), sources), null);
  assert.equal(parseDailyContent(JSON.stringify({...raw, kind:'discovery', links:[]}), sources), null);
  const legacy = { ...raw, kind:'report', sections:[{title:'实测', text:'可以先看[测试方法](https://b.example.org/watch/57)。\n产品参数见 https://shop.example.org/item/3。'}] };
  assert.deepEqual(copy(dailyReadingLinks(legacy)).map(link => link.url), [page.url, 'https://shop.example.org/item/3']);
  assert.equal(legacy.links, undefined);
  assert.equal(parseDailyContent('not structured', sources), null);
  assert.equal(parseDailyContent(JSON.stringify({ ...raw, kind: 'report' }) + '\n[文档](/a.docx)', sources).kind, 'report');
  assert.equal(parseDailyContent(reply('plan') + '\n' + fence + '\nextra\n' + fence, sources).kind, 'plan');

  const target = { connectionId: 'daily-pc', workspaceId: 'work', settings: { model: 'codex-model', effort: '' } };
  storage.set('huaweiAccountSessionActive', true);
  const b = backend();
  await assert.rejects(desk.generate(facade), /默认配置/); assert.equal(desk.entries.length, 0); assert.equal(calls.length, 0);
  dailyDefault = target;
  handler = async () => { throw Error('offline'); };
  await Promise.all([desk.generate(facade), desk.generate(facade)]);
  const id = desk.entries[0].id;
  assert.equal(desk.entries.length, 1); assert.equal(desk.find(id).state, 'failed');
  assert.match(desk.find(id).error, /offline/); assert.equal(calls.filter(c => c.body).length, 0);

  let drop = true;
  handler = async (route, body) => {
    if (drop && route.startsWith('/v1/tasks/') && !body) throw Error('network lost');
    if (route.endsWith('/turns')) {
      const receipt = disk.get(dir + '/daily-issues/' + id + '/issue.json');
      assert.ok(receipt.runId); assert.equal(desk.run(receipt).submitted, true);
      assert.equal(desk.run(receipt).requestId, body.requestId); assert.equal(body.model, target.settings.model);
    }
    const envelope = await b.call(route, body);
    if (drop && route.endsWith('/turns')) throw Error('reply lost after acceptance');
    if (envelope.task?.status === 'completed') envelope.task.items.at(-1).text = reply('plan');
    return envelope;
  };
  await desk.generate(facade, id);
  assert.equal(desk.find(id).state, 'pending'); assert.equal(b.tasks.size, 1);
  const posts = () => calls.filter(c => c.body).length, before = posts();
  assert.equal(calls.filter(c => c.route.endsWith('/turns')).length, 1);
  const reopen = () => { const next = new DailyIssueDesk(); next.restore(dir); return next; };
  const waitSync = async () => {
    for (let i = 0; i < 30 && desk.working(id); i++) await new Promise(resolve => setImmediate(resolve));
    assert.equal(desk.working(id), false);
  };
  drop = false; failDelivery = true; dailyDefault = null; desk = reopen();
  inspectDelivery = () => {
    assert.equal(desk.find(id).content.kind, 'plan', 'The final text can be read during a long download');
    assert.equal(desk.find(id).state, 'pending');
  };
  desk.recover(1); await waitSync();
  assert.equal(desk.find(id).state, 'pending'); assert.equal(desk.find(id).content.kind, 'plan');
  assert.equal(desk.run(desk.find(id)).files.length, 0);
  failDelivery = false; dailyDefault = { ...target, connectionId: 'another-pc' }; desk = reopen();
  desk.recover(2); await waitSync();
  const count = calls.length; desk.recover(2); assert.equal(calls.length, count);
  assert.equal(posts(), before); assert.equal(credentialReads.at(-1), 'daily-pc');
  assert.equal(desk.find(id).state, 'ready'); assert.equal(desk.run(desk.find(id)).files.length, 1);
  inspectDelivery = undefined;
  assert.deepEqual(copy(desk.find(id).sources.map(s => s.id)), ['S1']);
  desk.toggleStep(id, 0); desk = reopen(); assert.deepEqual(copy(desk.find(id).checked), [0]);
  desk.archive(id); desk = reopen(); assert.equal(desk.forToday().archived, true);
  await desk.generate(facade); assert.equal(posts(), before);
  desk.remove(id); desk = reopen(); assert.equal(desk.entries.length, 0);
  assert.equal([...disk.keys()].some(p => p.startsWith(dir + '/daily-issues/' + id)), false);
  // Removing a receipt while an asynchronous connect is pending must prevent both dispatch and resurrection.
  let release, started;
  const blocked = new Promise(resolve => { started = resolve; });
  handler = async (route, body) => {
    if (route === '/v1/info') { started(); await new Promise(resolve => { release = resolve; }); }
    return b.call(route, body);
  };
  const generation = desk.generate(facade); await blocked;
  desk.remove(desk.forToday().id); release(); await generation;
  assert.equal(reopen().entries.length, 0); assert.equal(posts(), before);
  const early = randomUUID(), receipt = dir + '/daily-issues/' + early + '/issue.json';
  disk.set(receipt, { id: early, day, state: 'preparing', runId: '', error: '', archived: false, checked: [], sources: [], content: null, cover: '' });
  desk = reopen(); desk.recover(3);
  assert.equal(desk.find(early).state, 'failed'); assert.equal(posts(), before); desk.remove(early);
  // A completed run can also be recovered entirely from disk after a process death during the store's rename.
  const outputDesk = new DailyIssueDesk(); outputDesk.restore('/sandbox/no-captures');
  const emptyFacade = { ...facade, paths: { filesDir: '/sandbox/no-captures', dailyLogRoot: '/sandbox/no-captures/logs' }, hasBuiltIndexes: () => false };
  const imageBridge = backend();
  handler = async (route, body) => {
    const response = await imageBridge.call(route, body);
    if (route.endsWith('/turns')) assert.match(body.text, /本日没有采集记录.*想象/);
    if (response.task?.status === 'completed') {
      response.task.items.at(-1).text = reply('comic');
      Object.assign(response.task.artifacts.at(-1), { name: '小C的一天.png', mimeType: 'image/png' });
    }
    return response;
  };
  await outputDesk.generate(emptyFacade);
  const comic = outputDesk.forToday();
  assert.equal(comic.content.kind, 'comic'); assert.deepEqual(copy(comic.content.sourceIds), []); assert.match(comic.cover, /\.png$/);
  const issueDir = '/sandbox/no-captures/daily-issues/' + comic.id;
  const runFile = issueDir + '/codex/chat-tools/' + comic.runId + '.json';
  disk.set(runFile + '.tmp', disk.get(runFile)); disk.delete(runFile);
  disk.set(issueDir + '/issue.json', { ...copy(comic), state: 'pending', content: null, cover: '' });
  const recovered = new DailyIssueDesk(); recovered.restore('/sandbox/no-captures');
  const beforeLocal = calls.length; recovered.recover(4);
  assert.equal(recovered.forToday().state, 'ready'); assert.equal(recovered.forToday().cover, comic.cover); assert.equal(calls.length, beforeLocal);
  const pickRoot = '/sandbox/links', pickDesk = new DailyIssueDesk(), pickBridge = backend();
  pickDesk.restore(pickRoot);
  handler = async (route, body) => {
    const envelope = await pickBridge.call(route, body);
    if (envelope.task?.status === 'completed') {
      envelope.task.items.at(-1).text = JSON.stringify({ ...raw, kind:'discovery', links:[page] });
      Object.assign(envelope.task.artifacts.at(-1), { name:page.imageFile, mimeType:'image/jpeg' });
    }
    return envelope;
  };
  await pickDesk.generate(facade);
  const localPick = new DailyIssueDesk(); localPick.restore(pickRoot);
  assert.equal(localPick.forToday().content.links[0].url, page.url);
  assert.match(localPick.forToday().cover, /link-cover-1\.jpg$/);
  const { dailyRunStatus, dailyRunIsWriting, dailySubject } = load(codex + 'CodexDailyProgress');
  const { dailyAssignment, dailyReadableReply } = load(daily + 'DailyIssueContent');
  const section = fs.readFileSync(path.join(root, daily + 'DailyIssueSection.ets'), 'utf8');
  const controller = section.slice(section.indexOf('  aboutToAppear()'), section.indexOf('  @Builder private TextAction'));
  const view = vm.runInNewContext(ts.transpileModule('class View {' + controller + '} new View()',
    { compilerOptions: { target: ts.ScriptTarget.ES2022 } }).outputText, { dailyRunStatus, dailyRunIsWriting, dailyAssignment });
  assert.match(section, /@StorageProp\(DAILY_ISSUE_REVISION\) @Watch\('refreshIssues'\)/);
  assert.match(section, /this\.Detail\(item\)[\s\S]*?this\.rowKey\(item\)/);
  const liveDesk = new DailyIssueDesk(); liveDesk.restore('/sandbox/live');
  Object.assign(view, { desk: liveDesk, active: true, sheetOpen: true, rows: [] });
  const liveBridge = backend(), subject = '整理周五取件的材料';
  handler = async (route, body) => {
    if (route === '/v1/info') {
      view.selectedId = liveDesk.forToday().id; view.refreshIssues();
      assert.equal(view.status(view.selected()), '连接 Codex 中');
      assert.equal(view.isWriting(view.selected()), false);
    }
    if (route.includes('?')) {
      view.refreshRun();
      assert.equal(view.assignment(view.selected()), subject);
      assert.equal(view.status(view.selected()), 'Codex 正在办理');
      assert.equal(view.isWriting(view.selected()), true);
      for (const patch of [
        {status:'waitingApproval'}, {status:'receiving'}, {status:'disconnected'}, {status:'completed'},
        {notice:'正在查询原任务'}, {task:{progress:{kind:'desktopApproval'}}},
        {task:{executionTransport:'desktop',desktopConnected:false}}, {task:{progress:{kind:'reconnecting'}}}
      ]) assert.equal(dailyRunIsWriting({...view.live, ...patch}), false);
    }
    const response = await liveBridge.call(route, body);
    if (route.endsWith('/turns')) {
      assert.ok(body.text.includes('今日选题：'));
      response.task.items.push({ id: 'chosen', kind: 'assistant', turnId: response.task.turnId, text: '今日选题：' + subject });
    }
    if (response.task?.status === 'completed') {
      response.task.items.at(-1).text = reply('plan'); response.task.artifacts = [];
    }
    return response;
  };
  await liveDesk.generate(facade);
  const priorKey = view.rowKey(view.selected());
  view.refreshIssues();
  assert.equal(view.sheetOpen, true); assert.notEqual(view.rowKey(view.selected()), priorKey);
  assert.equal(view.selected().content.kind, 'plan'); assert.equal(view.status(view.selected()), '已送达');
  assert.equal(view.featured().content.title, view.selected().content.title);
  assert.equal(dailyReadableReply(reply('plan')), ''); assert.equal(dailyReadableReply('未能查询到营业时间'), '未能查询到营业时间');
  assert.equal(dailySubject({turnId:'new', items:[{kind:'assistant',turnId:'old',text:'今日选题：过期事项'}]}), '');
  assert.equal(dailyRunStatus({...view.live, notice:'连接 Codex 中'}), '连接 Codex 中');
  const historyBridge = backend(), past = '2001-01-01';
  handler = async (route, body) => {
    if (route.endsWith('/turns')) {
      assert.ok(body.text.includes(past) && body.text.includes('PREVIOUS-DAY-ONLY'));
      assert.doesNotMatch(body.text, /取件约在周五/);
    }
    const envelope = await historyBridge.call(route, body);
    if (envelope.task?.status === 'completed') envelope.task.items.at(-1).text = reply('report');
    return envelope;
  };
  await liveDesk.generate(facade, '', past);
  view.pickedDay = past; view.refreshIssues();
  assert.equal(view.featured().day, past); assert.equal(view.featured().content.kind, 'report');
  liveDesk.archive(view.featured().id);
  const countBefore = calls.length;
  await liveDesk.generate(facade, '', past);
  await assert.rejects(liveDesk.generate(facade, '', '2001-02-30'), /有效日期/);
  await assert.rejects(liveDesk.generate(facade, '', '2999-01-01'), /有效日期/);
  assert.equal(calls.length, countBefore);
  view.pickedDay = ''; view.refreshIssues(); assert.equal(view.featured().day, liveDesk.today);
  console.log('Daily issue checks passed: dated evidence and memory, opt-ins, both request limits, lifestyle-first evidence, fallback mail, five templates, rich links, durable receipts, cold-start recovery, partial delivery, archive and deletion.');
}

async function main() {
  // Default creates isolated sessions, fixed permissions, only this turn's final files.
  backend(); let e = env();
  let result = await e.service.execute(request, e.execution);
  assert.equal(result.status, 'completed', result.error); assert.equal(result.received, 1);
  assert.equal(result.files[0].turnId, e.store.load(result.runId).turnId);
  assert.equal(result.files.some(f => f.id === 'old-file'), false);
  assert.equal(e.service.isActive(result.runId), false);
  assert.equal(e.store.load(result.runId).task.items.length, 0, 'intermediate remote transcripts are not persisted');
  let post = calls.find(c => c.route === '/v1/tasks');
  assert.equal(post.body.mode, 'workspace-write'); assert.equal(post.body.approvalMode, 'auto');
  assert.equal(calls.find(c => c.route.endsWith('/turns')).body.approvalMode, 'auto');
  assert.match(calls.find(c=>c.route.endsWith('/turns')).body.text,/Word（\.docx）/);
  assert.match(calls.find(c=>c.route.endsWith('/turns')).body.text,/PowerPoint（\.pptx）/);
  const first = result;
  // Preparation happens after the user's target choice and before creating or
  // submitting a remote task; its selected facts persist in the actual input.
  let prepared=false;
  const enriched=await e.service.execute(request,{...e.execution,prepareTask:async task=>{prepared=true;return task+'\nVERIFIED PROFILE FACT';}});
  assert(prepared);assert.match(e.store.load(enriched.runId).taskText,/VERIFIED PROFILE FACT/);
  assert.match(calls.filter(c=>c.route.endsWith('/turns')).at(-1).body.text,/VERIFIED PROFILE FACT/);
  let cancelledPreparation=false;
  const beforeCancelled=calls.length;
  const cancelled=await e.service.execute(request,{...e.execution,isCancelled:()=>cancelledPreparation,
    prepareTask:async task=>{cancelledPreparation=true;return task;}});
  assert.equal(cancelled.status,'cancelled');assert.equal(calls.length,beforeCancelled);
  let unwantedReads=0;
  await e.service.execute(request,{...e.execution,selectTarget:async()=>null,prepareTask:async task=>{unwantedReads++;return task;}});
  assert.equal(unwantedReads,0,'Rejecting a device must not run the preparation Agent');
  result = await e.service.execute(request, e.execution);
  assert.notEqual(e.store.load(result.runId).taskId, e.store.load(first.runId).taskId);
  const creates = calls.filter(c => c.route === '/v1/tasks').length;
  // Continuation uses original remote session but a NEW local result card.
  result = await e.service.execute({ task: 'Revise slide two', continueRunId: first.runId }, e.execution);
  assert.equal(result.status, 'completed'); assert.notEqual(result.runId, first.runId);
  assert.equal(e.store.load(result.runId).taskId, e.store.load(first.runId).taskId);
  assert.equal(calls.filter(c => c.route === '/v1/tasks').length, creates);
  assert.equal(e.store.load(first.runId).artifacts.length, 1);
  assert.equal(result.files.length, 1, 'prior turn deliveries must not attach to a revision');
  // A failed default may fall back only before the first task creation.
  for (const scenario of ['valid', 'offline', 'removed workspace', 'removed model', 'dismiss']) {
    const bridge = backend();
    const test = env();
    const automatic = { connectionId: 'pc-a', workspaceId: scenario === 'removed workspace' ? 'old' : 'work',
      settings: { model: scenario === 'removed model' ? 'old' : 'codex-model', effort: '' }, fromDefault: true };
    let selections = 0;
    handler = async (route, body) => {
      if (route === '/v1/info' && selections === 1 && ['offline', 'dismiss'].includes(scenario)) throw Error('offline');
      return bridge.call(route, body);
    };
    const outcome = await test.service.execute(request, { ...test.execution, selectTarget: async (_task, _count, reason) => {
      selections++;
      if (!reason) return automatic;
      assert.equal(calls.some(call => call.route === '/v1/tasks'), false);
      return scenario === 'dismiss' ? null : { connectionId: 'pc-b', workspaceId: 'work' };
    } });
    assert.equal(selections, scenario === 'valid' ? 1 : 2);
    assert.equal(outcome.status, scenario === 'dismiss' ? 'cancelled' : 'completed', outcome.error);
    assert.equal(calls.filter(call => call.route === '/v1/tasks').length, scenario === 'dismiss' ? 0 : 1);
    if (outcome.ok) assert.equal(test.store.load(outcome.runId).connectionId, scenario === 'valid' ? 'pc-a' : 'pc-b');
  }
  // Delegation confirms a computer-specific model/effort pair and keeps it for follow-ups.
  const configured = backend(); e = env();
  configured.info.models.push({ id: 'other-id', model: 'other-model', defaultReasoningEffort: 'low',
    supportedReasoningEfforts: [{ reasoningEffort: 'low' }, { reasoningEffort: 'high' }] });
  const choose = (model, effort) => async () => ({ connectionId: 'pc-a', workspaceId: 'work', settings: { model, effort } });
  const chosen = await e.service.execute(request, { ...e.execution, selectTarget: choose('other-model', 'high') });
  assert.equal(chosen.status, 'completed', chosen.error);
  for (const {body} of calls.filter(c => c.route === '/v1/tasks' || c.route.endsWith('/turns'))) {
    assert.equal(body.model, 'other-model'); assert.equal(body.effort, 'high');
  }
  result = await e.service.execute({ task: 'Continue', continueRunId: chosen.runId }, e.execution);
  assert.equal(result.status, 'completed', result.error);
  const continuedTurn = calls.filter(c => c.route.endsWith('/turns')).at(-1);
  assert.equal(continuedTurn.body.model, 'other-model'); assert.equal(continuedTurn.body.effort, 'high');
  const mutationsBefore = calls.filter(c => c.body).length;
  for (const selectTarget of [choose('removed', 'low'), choose('other-model', 'unsupported')]) {
    result = await e.service.execute(request, { ...e.execution, selectTarget });
    assert.equal(result.status, 'failed'); assert.equal(calls.filter(c => c.body).length, mutationsBefore);
  }
  result = await e.service.execute(request, { ...e.execution, selectTarget: choose('other-model', '') });
  assert.equal(result.status, 'completed', result.error);
  assert.equal(e.store.load(result.runId).effort, '');
  // Cross-chat IDs, malformed IDs and rejected user selections never submit.
  const count = calls.length;
  const invalid = await e.service.execute({ ...request, continueRunId: first.runId }, { ...e.execution, sessionId: 'other-chat' });
  assert.equal(invalid.status, 'failed'); assert.equal(calls.length, count);
  const rejected = await e.service.execute(request, { ...e.execution, selectTarget: async () => null });
  assert.equal(rejected.status, 'rejected'); assert.equal(calls.length, count);
  assert.throws(() => toolModule.parseCodexTaskArguments('{"task":"x","continue_run_id":"../../task"}'));
  assert.throws(() => toolModule.parseCodexTaskArguments('{"task":"x","mode":"full"}'));
  // Timeout AFTER a successful turn submission: reconcile, don't re-send.
  let b = backend(); e = env();
  handler = async (route, body) => { const value = await b.call(route, body); if (route.endsWith('/turns')) throw new Error('timeout'); return value; };
  result = await e.service.execute(request, e.execution);
  assert.equal(result.status, 'completed'); assert.equal(calls.filter(c => c.route.endsWith('/turns')).length, 1);
  // Timeout BEFORE acceptance: unknown remains unknown, including manual sync.
  b = backend(); e = env();
  handler = async (route, body) => { if (route.endsWith('/turns')) throw new Error('timeout'); return b.call(route, body); };
  result = await e.service.execute(request, e.execution);
  assert.equal(result.status, 'disconnected');
  await assert.rejects(e.service.synchronize(result.runId));
  assert.equal(calls.filter(c => c.route.endsWith('/turns')).length, 1);
  // Interrupted polling can recover by GET and receive final files, never another POST.
  b = backend(); e = env(); let drop = true;
  handler = async (route, body) => { if (route.includes('?') && drop) throw new Error('network lost'); return b.call(route, body); };
  result = await e.service.execute(request, e.execution); assert.equal(result.status, 'disconnected');
  const mutations = calls.filter(c => c.body).length; drop = false;
  await e.service.synchronize(result.runId);
  assert.equal(e.store.load(result.runId).status, 'completed'); assert.equal(e.store.load(result.runId).files.length, 1);
  assert.equal(calls.filter(c => c.body).length, mutations);
  // Generation success is not delivery success; retry only missing/reusable files.
  backend(); e = env(); failDelivery = true;
  result = await e.service.execute(request, e.execution);
  assert.equal(result.status, 'completed'); assert.equal(result.ok, false); assert.equal(result.received, 0);
  assert.equal(JSON.parse(toolModule.codexTaskToolPayload(result)).files[0].saved_on_phone, false);
  failDelivery = false; await e.service.synchronize(result.runId);
  assert.equal(e.store.load(result.runId).files.length, 1);
  // User stop during submission propagates an interrupt and terminates the tool loop.
  b = backend(); e = env();
  handler = async (route, body) => { const value = await b.call(route, body);
    if (route.endsWith('/turns')) e.service.stopSession('chat-a'); return value; };
  result = await e.service.execute(request, e.execution);
  assert.equal(result.status, 'cancelled'); assert.equal(calls.filter(c => c.route.endsWith('/interrupt')).length, 1);
  assert.match(tool.terminalResultMessage(toolModule.codexTaskToolPayload(result)), /取消/);
  // Waiting approval is surfaced and requires a distinct human answer.
  b = backend(); e = env(); let polled = 0;
  handler = async (route, body) => {
    if (route.includes('?')) {
      const task = [...b.tasks.values()][0];
      if (++polled === 1) { task.status = 'waitingApproval'; task.approvals = [{ id: 'approve-1', kind: 'command', title: 'Confirm', detail: '', questions: [] }]; task.revision++; return { task }; }
      assert.equal(calls.filter(c => c.route.endsWith('/approvals')).length, 0, 'never auto approve');
      await e.service.answer(e.id(), 'approve-1', 'accept', []);
      return { task };
    }
    return b.call(route, body);
  };
  result = await e.service.execute(request, e.execution); assert.equal(result.status, 'completed');
  assert.equal(calls.filter(c => c.route.endsWith('/approvals')).length, 1);
  // Scope uploads to user-adopted current-session images, including file:// URIs.
  backend(); e = env(); imageReads = 0;
  result = await e.service.execute(request, { ...e.execution, imagePaths: ['file://' + e.dir + '/chat-sessions/assets/chat-a/photo.png'] });
  assert.equal(result.status, 'completed'); assert.equal(imageReads, 1);
  assert.equal(calls.find(c => c.route.endsWith('/turns')).body.attachments[0], 'upload-1');
  backend(); e = env();
  result = await e.service.execute(request, { ...e.execution, imagePaths: ['/sandbox/other-chat/private.png'] });
  assert.equal(result.status, 'failed'); assert.equal(calls.filter(c => c.route === '/v1/uploads' || c.route.endsWith('/turns')).length, 0);
  // A classroom owns its own run, sends selected files after confirmation and receives the three documents.
  b = backend(); e = env();
  const lessonId = randomUUID();
  b.info.models.push({ model: 'study-model', supportedReasoningEfforts: [{ reasoningEffort: 'high' }] });
  mocks['@kit.CoreFileKit'].fileIo.accessSync = p => p === e.dir + '/recording-analysis/' + lessonId + '/classroom';
  const materials = {...e.execution,sessionId:'classroom:'+lessonId,selectTarget:choose('study-model','high'),
    uploadMaterials:async upload=>[await upload('classroom.zip','YWJj')]};
  result = await e.service.execute(request,{...materials,selectTarget:async()=>null});
  assert.equal(result.status,'rejected');assert.equal(calls.length,0);
  handler = async (route,body)=>{
    const reply=await b.call(route,body);
    if (reply.task?.status==='completed') {
      const artifact=reply.task.artifacts.at(-1);
      reply.task.artifacts=['课堂笔记','知识要点','模拟试题'].map((name,i)=>({...artifact,id:'word-'+i,name:name+'.docx',
        mimeType:'application/vnd.openxmlformats-officedocument.wordprocessingml.document'}));
    }
    return reply;
  };
  result=await e.service.execute(request,materials);
  assert.equal(result.status,'completed');assert.equal(result.received,3);
  assert.deepEqual(copy(e.store.load(result.runId).files.map(f=>f.name)),['课堂笔记.docx','知识要点.docx','模拟试题.docx']);
  assert.equal(calls.find(c=>c.route==='/v1/uploads').body.image,false);
  assert.deepEqual(calls.find(c=>c.route.endsWith('/turns')).body.attachments,['upload-1']);
  assert.equal(calls.find(c=>c.route==='/v1/tasks').body.model,'study-model');
  assert.equal(calls.find(c=>c.route.endsWith('/turns')).body.effort,'high');
  // Unsupported connectors fail before dispatch; in-app delegation has no second privacy gate.
  b = backend(); e = env(); b.info.permissionSettingsSupported = false;
  result = await e.service.execute(request, e.execution); assert.equal(result.status, 'failed');
  assert.equal(calls.filter(c => c.body).length, 0);
  backend(); e = env(); accepted = false;
  result = await e.service.execute(request, e.execution); accepted = true;
  assert.equal(result.status, 'completed'); assert.ok(calls.length > 0);
  // JSON stays valid under the registry's limit, even with escaped control chars.
  for (const text of ['x'.repeat(50000), '\u0000'.repeat(50000), '中文"\\'.repeat(10000)]) {
    const payload = toolModule.codexTaskToolPayload({ ...first, summary: text, error: text, computer: text });
    assert.ok(payload.length <= 3900); JSON.parse(payload);
    assert.equal(payload.includes(connection.token), false); assert.equal(payload.includes('/sandbox/'), false);
  }
  const registry = new ChatToolRegistry(); registry.registerTool(tool);
  const delegated = await registry.executeToolCall({ id: 'call-1', function: { name: 'run_codex_task', arguments: '{"task":"Build a PPT"}' } },
    { filesDir: e.dir, sessionId: 'chat-a', userMessage: 'Build a PPT', runCodexTask: async () => ({ ...first, status: 'disconnected' }) });
  assert.equal(delegated.terminal, true, 'network ambiguity stops automatic model retries');
  JSON.parse(delegated.content);
  // Actual ReAct plumbing sends Codex output back to the phone Agent for another decision.
  const { ChatReactAgent } = load('entry/src/main/ets/utils/ChatReactAgent');
  let completions = 0, invocations = 0;
  const client = { chatCompletion: async options => {
    completions++;
    if (completions === 1) return { content: '', toolCalls: [{ id: 'delegate', function: {
      name: 'run_codex_task', arguments: '{"task":"Build a PPT"}' } }],
      assistantMessage: { role: 'assistant', content: '' }, finishReason: 'tool_calls' };
    const response = options.messages.find(message => message.role === 'tool');
    assert.equal(JSON.parse(response.content).run_id, first.runId);
    return { content: 'Reviewed the Codex result.', toolCalls: [], finishReason: 'stop' };
  } };
  const react = new ChatReactAgent(client, registry);
  const reviewed = await react.run([{ role: 'user', content: 'Build a PPT' }], { plannerBaseUrl: 'https://model', plannerApiKey: 'test', plannerModel: 'model' },
    { sessionId: 'chat-a', runCodexTask: async req => { invocations++; assert.equal(req.task, 'Build a PPT'); return first; } });
  assert.equal(invocations, 1); assert.equal(completions, 2); assert.equal(reviewed.content, 'Reviewed the Codex result.');
  // Message normalization and update paths must preserve the link to the card.
  for (const file of ['entry/src/main/ets/pages/chat/ChatSessionController.ets', 'entry/src/main/ets/utils/ChatSessionStorage.ets',
    'entry/src/main/ets/pages/chat/ChatMessageUiModel.ets']) assert.match(fs.readFileSync(path.join(root, file), 'utf8'), /codexRunId/);
  await dailyIssueChecks();
  console.log('Codex chat tool checks passed: isolation, scoped continuation, permissions, timeout recovery, stop, approvals, uploads, delivery binding and bounded JSON.');
}
main().catch(error => { console.error(error); process.exitCode = 1; });

// Production readiness and send-entry checks with an in-memory filesystem.
// No model downloads, native inference, device actions or HAP builds.
const fs = require('node:fs'), path = require('node:path'), vm = require('node:vm');
const assert = require('node:assert/strict'), ts = require(process.argv[2] || 'typescript');
const root = path.resolve(__dirname, '..');
const source = fs.readFileSync(path.join(root, 'entry/src/main/ets/pages/Index.ets'), 'utf8').replace(/\bstruct Index\b/, 'class Index');
const tree = ts.createSourceFile('Index.ts', source, ts.ScriptTarget.Latest, true, ts.ScriptKind.TS);
const component = tree.statements.find(item => ts.isClassDeclaration(item) && item.name?.text === 'Index');
const names = ['normalizedLocalNpuExecutionMode','switchLocalNpuExecutionMode','refreshDownloadedModels',
  'modelLoadableStatus','modelManifestLoadableStatus','hasModelWeightFile','isModelWeightFile',
  'ensureLocalChatModelIsAvailable','confirmModelScopeDownloadForLocalChat','ensureLocalModelLoaded',
  'loadSelectedLocalModel','remindLocalModelRecommendation','useRecommendedLocalModel','blockModelFileMutationIfBusy',
  'buildDownloadedModelItem',
  'sendLocalChatMessage','submitLocalAgentTask','openSettingsFromTab','clearSettingsOrigin'];
const methods = names.map(name => {
  const method = component.members.find(item => ts.isMethodDeclaration(item) && item.name.getText(tree) === name);
  assert.ok(method, name); return method.getText(tree).replace(/\bprivate\s+/g, '');
}).join('\n');
const output = ts.transpileModule('export class Probe {\n' + methods + '\n}', {
  compilerOptions: { target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.CommonJS }, reportDiagnostics: true });
assert.equal(output.diagnostics.filter(item => item.category === ts.DiagnosticCategory.Error).length, 0);
const modelConfigExports = {};
vm.runInNewContext(ts.transpileModule(fs.readFileSync(path.join(root,'entry/src/main/ets/config/ModelDownloadConfig.ets'),'utf8'),{
  compilerOptions:{target:ts.ScriptTarget.ES2022,module:ts.ModuleKind.CommonJS}}).outputText,{exports:modelConfigExports});
const defaultRepo = modelConfigExports.DEFAULT_MODELSCOPE_MNN_REPO;
const recommendationExports = {};
const recommendationSource = fs.readFileSync(path.join(root,'entry/src/main/ets/utils/LocalModelRecommendation.ets'),'utf8');
const recommendationOutput = ts.transpileModule(recommendationSource,{
  compilerOptions:{target:ts.ScriptTarget.ES2022,module:ts.ModuleKind.CommonJS},reportDiagnostics:true});
assert.equal(recommendationOutput.diagnostics.filter(item=>item.category===ts.DiagnosticCategory.Error).length,0);
vm.runInNewContext(recommendationOutput.outputText,{exports:recommendationExports,
  require:name=>{assert.equal(name,'../config/ModelDownloadConfig');return modelConfigExports;}});
const {createLocalModelRecommendation,shouldRemindLocalModelRecommendation,normalizeLocalModelRepo}=recommendationExports;
const COMPLETE = 'complete.marker', MANIFEST = 'manifest.json';
const files = new Map(), calls = { dialogs: [], toasts: [], navigations: [], effects: [], loads: 0, reads: 0 };
let dialog = async () => ({ index: 0 });
const filesystem = {
  readTextSync: filename => files.get(filename)?.content || '{}',
  accessSync: filename => files.has(filename),
  statSync(filename) {
    calls.reads++; const value = files.get(filename); if (!value) throw Error('ENOENT');
    return { size: value.size, isFile: () => !value.directory, isDirectory: () => !!value.directory };
  },
  listFileSync(directory) { return [...files.keys()].filter(name => path.posix.dirname(name) === directory).map(name => path.posix.basename(name)); }
};
const pc = {}, deviceInfo = { deviceType: 'phone' };
const pcModule = ts.transpileModule(fs.readFileSync(path.join(root, 'entry/src/main/ets/utils/PcNpu.ets'), 'utf8'), {
  compilerOptions: {target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.CommonJS}
});
vm.runInNewContext(pcModule.outputText, { exports: pc, require: name => ({
  '@kit.BasicServicesKit': { deviceInfo }, '@kit.CoreFileKit': { fileIo: filesystem },
  '@kit.ArkTS': { JSON }, '../config/ModelDownloadConfig': modelConfigExports
})[name] });
const exported = {};
vm.runInNewContext(output.outputText, { exports: exported, fs: filesystem, ...pc, ...modelConfigExports, LEGACY_MODEL_DIRS: ['modelv3'],
  createLocalModelRecommendation,shouldRemindLocalModelRecommendation,normalizeLocalModelRepo,
  MODEL_DOWNLOAD_COMPLETE_FILE: COMPLETE, MODEL_DOWNLOAD_MANIFEST_FILE: MANIFEST,
  normalizeChatImageAttachments: items => items, LOCAL_CHAT_IMAGE_MAX_COUNT: 4,
  chatCanSendMessageWithImages: (text, images) => !!text.trim() || images.length > 0,
  SettingsSectionId: { ModelAgents: 2 }, SettingsScrollTarget: { None: 0, LocalModelDownload: 1 },
  SETTINGS_SECTION_NONE: -1, MainTabIndex: { Chat: 2, Mine: 5 },
  promptAction: { showDialog: options => { calls.dialogs.push(options); return dialog(options); } },
  AppTheme: { dialogText: color => color }, showToastSafely: text => calls.toasts.push(text),
  mnnllm: { loadModel: async (file, mode) => { calls.mode = mode; calls.loads++; return 'ok'; }, chat: () => { throw Error('inference must not start'); } },
  SelfHdcTestRunner: { shared: () => ({ snapshot: () => ({ running: false }) }) },
  AgentExecutionController: { isExecutionActive: () => false }
});
function add(filename, size = 128) {
  files.set(filename, { size });
  let parent = path.posix.dirname(filename);
  while (parent !== '/') { files.set(parent, { directory: true, size: 0 }); parent = path.posix.dirname(parent); }
}
function probe(directory = '/app/modelscope/owner__repo') {
  files.clear(); calls.dialogs.length = calls.toasts.length = calls.navigations.length = calls.effects.length = 0;
  calls.loads = calls.reads = 0; dialog = async () => ({ index: 0 });
  const app = new exported.Probe();
  Object.assign(app, { modelDir: directory, modelLoaded: false, downloading: false, modelScopeDownloading: false,
    localModelLoadPromise:null,downloadedModels:[],selectedModelId:'legacy:model',localModelRecommendationIgnoredRepo:'',
    modelManifest: null, localModelDownloadPromptVisible: false, userInput: '保留这条消息', localPendingChatImageUris: [],
    settingsScrollTarget: 0,
    isThinking: false, localChatImagePreparing: false, localAgentCleaningUp: false, activeAgentRunner: null,
    activePhoneRunSession: null, restoringLocalSession: false,
    ensureAiServiceLogin: () => true, selectedAgentDeviceMode: () => 'phone',
    modelScopeRootDir: () => '/app/modelscope', readModelDownloadManifest: () => app.modelManifest,
    openSettingsFromTab: (section, origin, target) => {
      calls.navigations.push({ section, origin, target });
      exported.Probe.prototype.openSettingsFromTab.call(app, section, origin, target);
    },
    downloadModelScopeModel: async () => { throw Error('a chat prompt must not start a download'); },
    ensureActiveChatSession: () => { calls.effects.push('session'); throw Error('no session before model readiness'); },
    appendActiveChatMessage: () => calls.effects.push('message'),
    ensureDesktopCompanionReminder: async () => { calls.effects.push('desktop'); return true; },
    reportLocalAgentStartupStatus: text => calls.toasts.push(text), reportLocalAgentCleanupStatus: text => calls.toasts.push(text),
    localNpuExecutionMode: 'cpu', prepareCustomOpp: () => true,
    isLocalNativeBusy:()=>false,
    prepareAllCpuRuntimeConfig: file => file, sleep: async () => {}
  }); return app;
}
const cases = [], test = (name, run) => cases.push([name, run]);
test('missing and partial managed downloads never pass from a cached loaded flag', async () => {
  for (const partial of [false, true]) {
    const app = probe(); app.modelLoaded = true;
    if (partial) { add(app.modelDir + '/config.json'); add(app.modelDir + '/vit.mnn'); }
    assert.equal(await app.ensureLocalChatModelIsAvailable(), false);
    assert.equal(app.modelLoaded, false); assert.equal(calls.dialogs.length, 1); assert.equal(calls.loads, 0);
    assert.equal(calls.dialogs[0].title, '请先下载本地模型'); assert.equal(app.userInput, '保留这条消息');
  }
});
test('all local send types stop before messages, sessions, image preparation or native calls', async () => {
  for (const images of [[], ['file:///private/photo.jpg']]) {
    const app = probe(); app.localPendingChatImageUris = images;
    await app.sendLocalChatMessage(); assert.equal(calls.dialogs.length, 1); assert.equal(calls.effects.length, 0);
    assert.equal(calls.loads, 0); assert.equal(app.userInput, '保留这条消息');
    assert.deepEqual(app.localPendingChatImageUris, images);
  }
});
test('local task dispatch checks the download before a task message, PC reminder or device action', async () => {
  for (const mode of ['phone', 'pc']) {
    const app = probe(); app.selectedAgentDeviceMode = () => mode;
    await app.submitLocalAgentTask(); assert.equal(calls.dialogs.length, 1);
    assert.equal(calls.effects.length, 0); assert.equal(app.userInput, '保留这条消息');
  }
});
test('going to model settings never downloads or resends the pending chat automatically', async () => {
  const app = probe(); dialog = async () => ({ index: 1 });
  await app.sendLocalChatMessage(); assert.deepEqual(calls.navigations, [{ section: 2, origin: 2, target: 1 }]);
  assert.equal(app.settingsScrollTarget, 1); assert.equal(app.currentTab, 5);
  assert.equal(calls.effects.length, 0); assert.equal(app.userInput, '保留这条消息');
});
test('a competing operation during readiness cannot create a second local send or task', async () => {
  for (const action of ['sendLocalChatMessage', 'submitLocalAgentTask']) {
    const app = probe(); app.ensureLocalChatModelIsAvailable = async () => { app.isThinking = true; return true; };
    await app[action](); assert.equal(calls.effects.length, 0); assert.equal(calls.loads, 0);
    assert.equal(app.userInput, '保留这条消息');
  }
});
test('the model loader independently rejects missing files even with a stale loaded flag', async () => {
  const app = probe(); app.modelLoaded = true;
  assert.equal(await app.ensureLocalModelLoaded(), false); assert.equal(app.modelLoaded, false);
  assert.equal(calls.loads, 0);
});
test('duplicate taps share one dialog, dismissal releases it, and another send can remind again', async () => {
  const app = probe(); let finish; dialog = () => new Promise(resolve => { finish = resolve; });
  const first = app.ensureLocalChatModelIsAvailable(); await Promise.resolve();
  assert.equal(await app.ensureLocalChatModelIsAvailable(), false); assert.equal(calls.dialogs.length, 1);
  finish({ index: 0 }); assert.equal(await first, false); assert.equal(app.localModelDownloadPromptVisible, false);
  dialog = async () => { throw Error('dialog dismissed'); };
  assert.equal(await app.ensureLocalChatModelIsAvailable(), false); assert.equal(calls.dialogs.length, 2);
  assert.equal(app.localModelDownloadPromptVisible, false);
});
test('both download flags block sending even when files and a loaded flag are present', async () => {
  for (const flag of ['downloading', 'modelScopeDownloading']) {
    const app = probe(); add(app.modelDir + '/config.json'); add(app.modelDir + '/llm.mnn'); add(app.modelDir + '/' + COMPLETE);
    app.modelLoaded = true; app[flag] = true;
    assert.equal(await app.ensureLocalChatModelIsAvailable(), false); assert.equal(calls.dialogs.length, 0);
    assert.ok(calls.toasts[0].includes('正在下载')); assert.equal(await app.ensureLocalModelLoaded(), false);
    assert.equal(calls.loads, 0);
  }
});
test('valid complete manifests work, but corrupt manifests and truncated/missing files cannot fall back to legacy readiness', async () => {
  const app = probe(); add(app.modelDir + '/config.json'); add(app.modelDir + '/llm.mnn', 64); add(app.modelDir + '/' + MANIFEST);
  assert.equal(app.modelLoadableStatus(app.modelDir), '下载记录损坏');
  app.modelManifest = { files: [{ path: 'config.json', size: 128 }, { path: 'llm.mnn', size: 64 }] };
  assert.equal(app.modelLoadableStatus(app.modelDir), '下载完成');
  assert.equal(await app.ensureLocalChatModelIsAvailable(), true); assert.equal(calls.dialogs.length, 0);
  files.set(app.modelDir + '/llm.mnn', { size: 32 });
  assert.equal(app.modelLoadableStatus(app.modelDir), '下载未完成');
  files.delete(app.modelDir + '/llm.mnn'); assert.equal(await app.ensureLocalModelLoaded(), false); assert.equal(calls.loads, 0);
});
test('legacy imported folders and completed downloads remain usable; empty config files do not', async () => {
  for (const directory of ['/app/model', '/app/modelscope/owner__repo']) {
    const app = probe(directory); add(directory + '/config.json'); add(directory + '/llm.mnn');
    if (directory.includes('modelscope')) add(directory + '/' + COMPLETE);
    assert.equal(await app.ensureLocalChatModelIsAvailable(), true);
    assert.equal(await app.ensureLocalModelLoaded(), true); assert.equal(calls.loads, 1);
    app.modelLoaded = true; assert.equal(await app.ensureLocalModelLoaded(), true); assert.equal(calls.loads, 1);
    files.set(directory + '/config.json', { size: 0 });
    assert.equal(await app.ensureLocalChatModelIsAvailable(), false); assert.equal(app.modelLoaded, false);
  }
});

test('PC-NPU diagnostics isolate the latest model session and omit prompts and local paths', () => {
  const summary = pc.pcNpuDiagnostics([
    '[PC-NPU] load runtime=old', '[PC-NPU] probe=old ok', 'irrelevant app message',
    '[PC-NPU] load runtime=x90-resident-v3', 'chat: private', '[PC-NPU] graph_failed=p0a path=/private/p0a/model.omc',
    '[PC-NPU] graph=p0a source=compact device_id=987654 resident=0',
    ...Array(350).fill('[PC-NPU] graph=att1 level=run_ok'),
    '[PC-NPU] retry failed=p0a next_prefill_rows=4', '[PC-NPU] done rows=4 graph_loads=0 cache_hits=8'
  ].join('\n'));
  assert.match(summary, /next_prefill_rows=4/);
  assert.match(summary, /runtime=x90-resident-v3/);
  assert.match(summary, /source=compact device_id=<hidden> resident=0/);
  assert.equal(summary.split('\n').length, 321);
  assert.match(summary, /cache_hits=8/);
  assert.doesNotMatch(summary, /private|old|irrelevant/);
  assert.equal(pc.pcNpuDiagnostics('no pc data'), '');
});
test('PC-NPU v4 reports only measured control outcomes for the current session', () => {
  const start = '[PC-NPU] load runtime=x90-resident-v4\n';
  const summary = start + '[PC-NPU] diagnosis=OH_NNExecutor_Construct failed before embedding on p0a';
  assert.match(pc.pcNpuDiagnostics(summary + ' w4a8=construct_null w4a16=run_ok'), /W4A16 单算子通过/);
  assert.match(pc.pcNpuDiagnostics(summary + ' activation=w4a16 w4a16=run_ok'), /完整模型的首组投影图/);
  assert.match(pc.pcNpuDiagnostics(summary + ' w4a8=run_ok mixed=construct_null'), /切片后创建执行器失败/);
  assert.match(pc.pcNpuDiagnostics(summary + ' w4a8=run_ok mixed=run_ok'), /混合图均通过/);
  assert.doesNotMatch(pc.pcNpuDiagnostics(summary + ' w4a8=mismatch mixed=run_ok'), /均通过/);
  const retry = summary + ' w4a8=construct_null w4a16=run_ok\n' + start + '[PC-NPU] graph=p0a source=native_io';
  assert.doesNotMatch(pc.pcNpuDiagnostics(retry), /W4A16|diagnosis/);
});
test('PC-NPU is PC-only, restores the previous selection and does not change phone modes', () => {
  const app = probe(), repo = modelConfigExports.PC_NPU_REPO;
  let unloads = 0;
  Object.assign(app, { selectedModelId: 'legacy:modelv3', modelScopeMnnRepo: 'owner/saved',
    unloadLocalModelForFileMutation: () => { unloads++; }, syncModelDir: () => {}, legacyModelId: id => 'legacy:' + id,
    buildDownloadedModelItem: (id, label, path) => installedModel('owner/saved', {id, label, path}),
    modelDirectoryExists: () => true, syncProfileModelConfigPath: () => {}, modelScopeRootDir: () => '/missing' });
  app.switchLocalNpuExecutionMode('pc_npu');
  assert.equal(unloads, 0);
  deviceInfo.deviceType = '2in1';
  app.downloading = true;
  app.switchLocalNpuExecutionMode('pc_npu');
  assert.equal(unloads, 0);
  app.downloading = false;
  app.switchLocalNpuExecutionMode('pc_npu');
  assert.equal(app.normalizedLocalNpuExecutionMode(), 'pc_npu');
  assert.equal(app.selectedModelId, 'modelscope:' + repo);
  assert.equal(app.localModelRecommendation.recommendedRepo, repo);
  app.switchLocalNpuExecutionMode('offline');
  assert.equal(app.normalizedLocalNpuExecutionMode(), 'offline_npu2');
  assert.equal(app.modelScopeMnnRepo, 'owner/saved');
  assert.equal(app.selectedModelId, 'legacy:modelv3');
  assert.equal(app.localModelRecommendation.recommendedRepo, defaultRepo);
  assert.equal(unloads, 2);
  deviceInfo.deviceType = 'phone';
  for (const mode of ['online','full_npu','offline_npu2','cpu']) {
    app.switchLocalNpuExecutionMode(mode);
    assert.equal(app.normalizedLocalNpuExecutionMode(), mode);
  }
});
test('PC-NPU accepts OMC, bypasses phone OPP preparation and blocks cross-loading in both directions', async () => {
  const app = probe(), cfg = app.modelDir + '/config.json';
  add(cfg); add(app.modelDir + '/e0/model.omc'); add(app.modelDir + '/' + COMPLETE);
  deviceInfo.deviceType = '2in1';
  app.localNpuExecutionMode = 'pc_npu';
  app.prepareCustomOpp = () => { throw Error('phone OPP not needed'); };
  assert.equal(await app.ensureLocalModelLoaded(), false);
  files.get(cfg).content = JSON.stringify({format: modelConfigExports.PC_NPU_FORMAT});
  assert.equal(await app.ensureLocalModelLoaded(), true);
  assert.equal(calls.mode, 'pc_npu');
  app.modelLoaded = false;
  files.get(cfg).content = JSON.stringify({format: 'kirin_x90_paged_w4a16_v1'});
  assert.equal(await app.ensureLocalModelLoaded(), true);
  assert.equal(calls.mode, 'pc_npu');
  app.modelLoaded = false;
  for (const mode of ['cpu','offline_npu2','online','full_npu']) {
    app.localNpuExecutionMode = mode;
    assert.equal(await app.ensureLocalModelLoaded(), false);
  }
  assert.equal(calls.loads, 2);
  deviceInfo.deviceType = 'phone';
});
function installedModel(repo=defaultRepo, extra={}) {
  return {id:'modelscope:'+repo,label:repo,path:'/app/modelscope/'+repo.replace('/','__'),repo,
    ready:true,statusText:'下载完成',sizeText:'1 GB',...extra};
}
function readyRecommendationProbe() {
  const app=probe();add(app.modelDir+'/config.json');add(app.modelDir+'/llm.mnn');add(app.modelDir+'/'+COMPLETE);
  const current=installedModel('user/custom-model',{path:app.modelDir});app.downloadedModels=[current];app.selectedModelId=current.id;
  return app;
}
test('recommendation compares installed identity, including legacy manifests, instead of the edited download field', async()=>{
  const current=installedModel(),old=installedModel('user/old-model');
  assert.equal(createLocalModelRecommendation(current.id,[current]).visible,false);
  assert.equal(createLocalModelRecommendation(old.id,[old]).visible,true);
  assert.equal(createLocalModelRecommendation(old.id,[{...old,ready:false}]).visible,false);
  assert.equal(createLocalModelRecommendation('legacy:model',[]).visible,false);
  const unknown=installedModel('',{id:'legacy:model',label:'手动模型'});
  const status=createLocalModelRecommendation(unknown.id,[unknown]);assert.equal(status.visible,true);assert.equal(status.currentRepo,'');
  const app=readyRecommendationProbe();app.modelManifest={repo:defaultRepo};
  app.formatSize=()=> '1 GB';app.calcPathSize=()=>128;
  const imported=app.buildDownloadedModelItem('legacy:model','导入模型',app.modelDir,'');
  assert.equal(imported.repo,defaultRepo);assert.equal(createLocalModelRecommendation(imported.id,[imported]).visible,false);
  app.modelManifest=null;app.modelScopeMnnRepo=defaultRepo;
  await app.ensureLocalModelLoaded();assert.equal(calls.dialogs.length,1,'Typing the default URL does not update downloaded files');
  assert.ok(calls.dialogs[0].message.includes('user/custom-model'));assert.ok(calls.dialogs[0].message.includes(defaultRepo));
});
test('both notice buttons continue loading, suppression is scoped to the recommendation and leaves the settings banner visible',async()=>{
  for(const choice of [0,1]) {
    const app=readyRecommendationProbe();dialog=async()=>({index:choice});
    assert.equal(await app.ensureLocalModelLoaded(),true);assert.equal(calls.loads,1);assert.equal(calls.dialogs.length,1);
    assert.equal(app.localModelRecommendationIgnoredRepo,choice===1?defaultRepo:'');
    assert.equal(createLocalModelRecommendation(app.selectedModelId,app.downloadedModels).visible,true);
    app.modelLoaded=false;await app.ensureLocalModelLoaded();assert.equal(calls.dialogs.length,choice===1?1:2);
  }
  const status=createLocalModelRecommendation('modelscope:user/old',[installedModel('user/old')]);
  assert.equal(shouldRemindLocalModelRecommendation(status,defaultRepo),false);
  assert.equal(shouldRemindLocalModelRecommendation({...status,recommendedRepo:'owner/future-model'},defaultRepo),true);
  assert.ok(source.includes("PersistentStorage.persistProp(LOCAL_MODEL_RECOMMENDATION_IGNORED_REPO_KEY, '')"));
  assert.ok(source.includes('@StorageLink(LOCAL_MODEL_RECOMMENDATION_IGNORED_REPO_KEY)'));
});
test('concurrent load attempts share one notice and native load, and model mutations are blocked while waiting',async()=>{
  const app=readyRecommendationProbe();let finish;dialog=()=>new Promise(resolve=>{finish=resolve;});
  const first=app.ensureLocalModelLoaded(),second=app.ensureLocalModelLoaded();
  assert.equal(calls.dialogs.length,1);assert.equal(calls.loads,0);
  assert.equal(app.blockModelFileMutationIfBusy('切换模型'),true);
  finish({index:0});assert.equal(await first,true);assert.equal(await second,true);assert.equal(calls.loads,1);
  assert.equal(app.localModelLoadPromise,null);assert.equal(app.blockModelFileMutationIfBusy('切换模型'),false);
});
test('closing the recommendation does not block loading, while changing configuration during it cannot load stale files',async()=>{
  let app=readyRecommendationProbe();dialog=async()=>{throw Error('dismissed');};
  assert.equal(await app.ensureLocalModelLoaded(),true);assert.equal(calls.loads,1);assert.equal(app.localModelRecommendationIgnoredRepo,'');
  app=readyRecommendationProbe();dialog=async()=>{app.modelDir='/app/changed';return {index:0};};
  assert.equal(await app.ensureLocalModelLoaded(),false);assert.equal(calls.loads,0);assert.equal(app.localModelLoadPromise,null);
});
test('recommended-model action downloads the default explicitly or switches an already downloaded copy without downloading',async()=>{
  for(const recommendedReady of [true,false]) {
    const app=readyRecommendationProbe();let refreshes=0,downloads=0,switched='';
    app.modelScopeMnnRepo='user/personal-url';app.downloadedModels.push(installedModel(defaultRepo,{ready:recommendedReady}));
    app.refreshDownloadedModels=()=>{refreshes++;app.localModelRecommendation=createLocalModelRecommendation(app.selectedModelId,app.downloadedModels);};
    app.switchDownloadedModel=id=>{switched=id;};app.downloadModelScopeModel=async()=>{downloads++;};
    await app.useRecommendedLocalModel();assert.equal(refreshes,1);
    assert.equal(downloads,recommendedReady?0:1);assert.equal(switched,recommendedReady?'modelscope:'+defaultRepo:'');
    assert.equal(app.modelScopeMnnRepo,recommendedReady?'user/personal-url':defaultRepo);
    app.localModelLoadPromise=Promise.resolve(true);await app.useRecommendedLocalModel();assert.equal(refreshes,1,'Do not mutate a loading model');
  }
});

const settingsSource = fs.readFileSync(path.join(root, 'entry/src/main/ets/pages/settings/SettingsCenterPage.ets'), 'utf8')
  .replace(/\bstruct SettingsCenterPage\b/, 'class SettingsCenterPage');
const settingsTree = ts.createSourceFile('SettingsCenterPage.ts', settingsSource, ts.ScriptTarget.Latest, true, ts.ScriptKind.TS);
const settingsClass = settingsTree.statements.find(item => ts.isClassDeclaration(item) && item.name?.text === 'SettingsCenterPage');
const frameClass = settingsTree.statements.find(item => ts.isClassDeclaration(item) && item.name?.text === 'SettingsScrollFrame');
const scrollMethods = ['resetDetailScroll', 'scheduleDetailScroll', 'onScrollTargetChanged', 'onSelectedSectionChanged', 'openSection', 'aboutToDisappear',
  'runPcNpuSelfTest', 'stopPcNpuSelfTest', 'copyPcSelfTestReport',
  'localModelDownloadBusy', 'recommendedModelIsSelected', 'recommendedModelButtonLabel', 'customModelDownloadPaused', 'downloadCustomLocalModel'];
const settingsOutput = ts.transpileModule(frameClass.getText(settingsTree) + '\nexport class SettingsProbe {\n' + scrollMethods.map(name => {
  const method = settingsClass.members.find(item => ts.isMethodDeclaration(item) && item.name.getText(settingsTree) === name);
  assert.ok(method, name); return method.getText(settingsTree).replace(/\bprivate\s+/g, '');
}).join('\n') + '\n}', { compilerOptions: { target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.CommonJS }, reportDiagnostics: true });
assert.equal(settingsOutput.diagnostics.filter(item => item.category === ts.DiagnosticCategory.Error).length, 0);
const scrollExported = {};
const pcNative = {}, pcClipboard = {};
vm.runInNewContext(settingsOutput.outputText, { exports: scrollExported, FrameCallback: class {},
  Error, native: pcNative, pcNpuDiagnostics: pc.pcNpuDiagnostics, pcNpuTraceStatus: pc.pcNpuTraceStatus, pasteboard: pcClipboard,
  SettingsSectionId: { ModelAgents: 2 }, SettingsScrollTarget: { None: 0, LocalModelDownload: 1 },
  normalizeLocalModelRepo, showToastSafely: () => {},
  Edge: { Top: 'top', Bottom: 'bottom' }, isSettingsSectionSelected: id => id >= 0, normalizeSettingsSectionId: id => id });
function scrollProbe(section = 2, target = 0) {
  const page = new scrollExported.SettingsProbe(), frames = [], edges = [];
  Object.assign(page, { selectedSectionId: section, scrollTarget: target, detailScrollRevision: 0,
    closeSensitiveInputs() {}, detailScroller: { scrollEdge: edge => edges.push(edge) },
    getUIContext: () => ({ postFrameCallback: frame => frames.push(frame) }) });
  return { page, frames, edges, flush() { while (frames.length) { const frame = frames.shift(); frame.onFrame(0); frame.onIdle(0); } } };
}
test('PC self-test keeps failure details, excludes private logs and ignores duplicate and phone requests', async () => {
  const { page } = scrollProbe();
  let runs = 0, copied = '';
  page.onPreparePcNpuSelfTest = async () => {};
  pcNative.getPcNpuLogs = () => '[PC-NPU] load_result=ok execution=pending\n[PC-NPU] hiai_version=800\nchat: PRIVATE\n[PC-NPU] graph=h0 device_id=98765';
  pcNative.runPcNpuSelfTest = async () => {
    runs++;
    return 'case=block FAIL\nstatus=FAIL first_failure=block\n';
  };
  pcClipboard.getSystemPasteboard = () => ({ setData: async text => { copied = text; } });
  pcClipboard.createData = (_, text) => text;
  page.localNpuExecutionMode = 'cpu';
  await page.runPcNpuSelfTest();
  assert.equal(runs, 0);
  page.localNpuExecutionMode = 'pc_npu';
  await Promise.all([page.runPcNpuSelfTest(), page.runPcNpuSelfTest()]);
  assert.equal(runs, 1);
  assert.equal(page.pcSelfTesting, false);
  assert.match(page.pcSelfTestStatus, /status=FAIL first_failure=block/);
  await page.copyPcSelfTestReport();
  assert.match(copied, /load_result=ok execution=pending/);
  assert.match(copied, /hiai_version=800\ncase=block FAIL/);
  assert.doesNotMatch(copied, /PRIVATE|device_id|98765/);
});
test('PC operator diagnostics flag the first deviation only when production outputs agree', () => {
  const report = 'trace_first_ref pos=1 layer=0 op=conv l2=0.10\ntrace_first_local pos=1 layer=0 op=conv l2=0.10\n';
  const tail = '\nstatus=FAIL first_failure=block\n';
  const ok = pc.pcNpuTraceStatus(report + 'case=operator_trace FAIL pair=aligned' + tail);
  assert.match(ok, /status=FAIL first_failure=block/);
  assert.match(ok, /参考偏差.*pos=1 layer=0 op=conv/);
  assert.match(ok, /复算偏差.*op=conv/);
  const changed = pc.pcNpuTraceStatus(report + 'case=operator_trace FAIL pair=changed' + tail);
  assert.match(changed, /原图输出不一致/);
  assert.doesNotMatch(changed, /op=conv/);
  assert.equal(pc.pcNpuTraceStatus(report + 'status=CANCELLED\n'), 'status=CANCELLED');
});
test('PC model loading errors retain the graph and failure stage without copying local paths', async () => {
  const { page } = scrollProbe();
  page.localNpuExecutionMode = 'pc_npu';
  const detail = pc.pcNpuLoadError('自动加载模型失败: error: PC-NPU: p0a step=repack_w4a16 path=/private/model.omc device_id=12345 reason=source_mismatch\n路径: /private');
  page.onPreparePcNpuSelfTest = async () => { throw new Error('step=load ' + detail); };
  await page.runPcNpuSelfTest();
  assert.match(page.pcSelfTestStatus, /p0a step=repack_w4a16 .*reason=source_mismatch/);
  assert.match(page.pcSelfTestReport, /status=FAIL first_failure=load/);
  assert.doesNotMatch(page.pcSelfTestReport, /private|12345|路径/);
});
test('leaving PC self-test during model load or generation cancels only this operation', async () => {
  const { page } = scrollProbe();
  page.localNpuExecutionMode = 'pc_npu';
  page.onPreparePcNpuSelfTest = async () => {};
  let stops = 0, runs = 0, finish;
  pcNative.cancelPcNpuSelfTest = () => { stops++; if (finish) finish('status=CANCELLED\n'); };
  pcNative.runPcNpuSelfTest = () => new Promise(resolve => { runs++; finish = resolve; });
  pcNative.getPcNpuLogs = () => '';
  const loading = page.runPcNpuSelfTest();
  page.aboutToDisappear();
  await loading;
  assert.equal(runs, 0);
  const running = page.runPcNpuSelfTest();
  await new Promise(resolve => setImmediate(resolve));
  page.aboutToDisappear();
  page.stopPcNpuSelfTest();
  await running;
  assert.equal(stops, 2);
  assert.equal(runs, 1);
  assert.equal(page.pcSelfTestStatus, 'status=CANCELLED');
  assert.equal(page.pcSelfTesting, false);
});
test('model download navigation scrolls after layout exactly once and supports repeated prompts', () => {
  const view = scrollProbe(2, 1);
  view.page.scheduleDetailScroll(); view.page.onSelectedSectionChanged();
  assert.equal(view.edges.length, 0, 'Do not scroll before the new page has laid out');
  view.flush(); assert.deepEqual(view.edges, ['bottom']); assert.equal(view.page.scrollTarget, 0);
  view.page.onScrollTargetChanged(); assert.equal(view.frames.length, 0, 'Consuming the target must not scroll back up');
  view.page.scrollTarget = 1; view.page.onScrollTargetChanged(); view.flush();
  assert.deepEqual(view.edges, ['bottom', 'bottom']);
});
test('stale top callbacks, navigation away and component disposal cannot override the download destination', () => {
  const view = scrollProbe(); view.page.scheduleDetailScroll();
  view.page.scrollTarget = 1; view.page.onScrollTargetChanged(); view.flush();
  assert.deepEqual(view.edges, ['bottom']);
  view.edges.length = 0; view.page.scrollTarget = 1; view.page.onScrollTargetChanged();
  view.page.selectedSectionId = 7; view.page.onSelectedSectionChanged(); view.flush();
  assert.deepEqual(view.edges, ['top']); assert.equal(view.page.scrollTarget, 0);
  view.edges.length = 0; view.page.scheduleDetailScroll(); view.page.aboutToDisappear(); view.flush();
  assert.equal(view.edges.length, 0);
});
test('normal settings entries still start at the top and clear any old local-model destination', () => {
  const view = scrollProbe(2, 1); view.page.openSection(2); view.page.onSelectedSectionChanged(); view.flush();
  assert.deepEqual(view.edges, ['top']); assert.equal(view.page.scrollTarget, 0);
  const app = probe(); app.settingsScrollTarget = 1; app.openSettingsFromTab(7, 0);
  assert.equal(app.settingsScrollTarget, 0); app.settingsScrollTarget = 1; app.clearSettingsOrigin();
  assert.equal(app.settingsScrollTarget, 0);
  assert.ok(settingsSource.includes('.onAppear((): void => { this.scheduleDetailScroll(); })'), 'New detail content schedules its first layout scroll');
});

test('custom model downloads validate the source, preserve the editor and cannot replace an active download', async () => {
  const page = new scrollExported.SettingsProbe(), downloads = [];
  Object.assign(page, { downloading: false, modelScopeDownloading: false, modelScopePauseRequested: true,
    modelScopeMnnRepo: defaultRepo, customModelScopeMnnRepo: '', closeSensitiveInputs() {},
    onDownloadModelScopeModel: async () => { downloads.push(page.modelScopeMnnRepo); } });
  for (const invalid of ['', 'owner-only', 'owner/repo/extra']) {
    page.customModelScopeMnnRepo = invalid; await page.downloadCustomLocalModel();
    assert.equal(downloads.length, 0); assert.equal(page.modelScopeMnnRepo, defaultRepo);
  }
  page.customModelScopeMnnRepo = ' user/custom-model ';
  assert.equal(page.customModelDownloadPaused(), false, 'The paused recommended source is not the custom source');
  await page.downloadCustomLocalModel();
  assert.deepEqual(downloads, ['user/custom-model']);
  assert.equal(page.customModelScopeMnnRepo, ' user/custom-model ');
  assert.equal(page.customModelDownloadPaused(), true);
  page.downloading = true; page.customModelScopeMnnRepo = 'user/another-model';
  await page.downloadCustomLocalModel(); assert.equal(downloads.length, 1);
  assert.equal(page.modelScopeMnnRepo, 'user/custom-model');
});

test('custom model editor adopts the previous setting once without restoring cleared values or overwriting saved choices', () => {
  const registration = tree.statements.find(item => ts.isExpressionStatement(item) &&
    ts.isCallExpression(item.expression) && item.expression.expression.getText(tree) === 'PersistentStorage.persistProp' &&
    item.expression.arguments[0]?.text === 'customModelScopeMnnRepo');
  assert.ok(registration);
  const code = ts.transpileModule(registration.getText(tree), {
    compilerOptions: { target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.CommonJS } }).outputText;
  for (const [active, existing, expected] of [[defaultRepo, undefined, ''],
    ['user/previous-model', undefined, 'user/previous-model'],
    ['user/previous-model', '', ''], [defaultRepo, 'user/saved-model', 'user/saved-model']]) {
    const values = new Map([['modelScopeMnnRepo', active]]);
    if (existing !== undefined) values.set('customModelScopeMnnRepo', existing);
    vm.runInNewContext(code, { DEFAULT_MODELSCOPE_MNN_REPO: defaultRepo, AppStorage: { get: key => values.get(key) },
      PersistentStorage: { persistProp: (key, fallback) => { if (!values.has(key)) values.set(key, fallback); } } });
    assert.equal(values.get('customModelScopeMnnRepo'), expected);
  }
});
(async () => { for (const [name, run] of cases) { await run(); console.log('PASS ' + name); }
  console.log(cases.length + ' local model readiness checks passed; no downloads or inference');
})().catch(error => { console.error(error.stack); process.exitCode = 1; });

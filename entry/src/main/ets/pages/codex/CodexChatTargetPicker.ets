import { JSON as ArkJSON } from '@kit.ArkTS';
import { UIContext } from '@kit.ArkUI';
import { confirmCodexDelegation } from './CodexDelegationDialog';
import { CodexCredentialStore } from './CodexCredentialStore';
import { CodexClient } from './CodexClient';
import { CodexChatTarget, CodexDelegationSettings } from './CodexChatTypes';
import { CodexEnvelope, CodexSavedConnection, CodexWorkspace } from './CodexTypes';
import { CodexSelectionOption, showCodexSelectionDialog } from './CodexSelectionDialog';

const SECRETARY_COMPUTER = 'secretaryCodexComputer';
const SECRETARY_WORKSPACE = 'secretaryCodexWorkspace';
PersistentStorage.persistProp(SECRETARY_COMPUTER, '');
PersistentStorage.persistProp(SECRETARY_WORKSPACE, '');

interface DefaultTarget extends CodexChatTarget {
  computerName: string;
  workspaceName: string;
  settings: CodexDelegationSettings;
}

const DEFAULT_TARGET = 'codexDelegationDefaultV1';
PersistentStorage.persistProp(DEFAULT_TARGET, '');

function defaultTarget(): DefaultTarget | null {
  const raw = AppStorage.get<string>(DEFAULT_TARGET);
  if (!raw) { return null; }
  try {
    const target = ArkJSON.parse(raw) as DefaultTarget;
    if (target?.connectionId && target.workspaceId && target.settings?.model &&
      typeof target.settings.effort === 'string') { return target; }
  } catch (e) { /* Incomplete preferences fall back to the picker. */ }
  return null;
}

// Strict callers pin this choice. Only the interactive picker opts into a fallback dialog.
export function configuredCodexTarget(): CodexChatTarget | null {
  const target = defaultTarget();
  return target ? { connectionId: target.connectionId, workspaceId: target.workspaceId, settings: target.settings } : null;
}

export function defaultTargetLabel(): string {
  const target = defaultTarget();
  return target ? [target.computerName, target.workspaceName, target.settings.model,
    target.settings.effort || '模型默认强度'].join(' · ') : '';
}

export function clearDefaultTarget(connectionId?: string): void {
  if (connectionId === undefined || defaultTarget()?.connectionId === connectionId) {
    AppStorage.setOrCreate(DEFAULT_TARGET, '');
  }
}

export function setSecretaryTarget(connectionId: string, workspaceId: string): void {
  AppStorage.setOrCreate(SECRETARY_COMPUTER, connectionId);
  AppStorage.setOrCreate(SECRETARY_WORKSPACE, workspaceId);
}

export async function pickCodexChatTarget(uiContext: UIContext, task: string,
  imageCount: number, secretary: boolean = false, classroom: boolean = false,
  fallbackReason: string = ''): Promise<CodexChatTarget | null> {
  if (!fallbackReason) {
    const target = defaultTarget();
    if (target) {
      return { connectionId: target.connectionId, workspaceId: target.workspaceId, settings: target.settings, fromDefault: true };
    }
  }
  return await selectTarget(uiContext, task, imageCount, secretary && !fallbackReason, classroom, fallbackReason, false);
}

export async function configureDefaultTarget(uiContext: UIContext): Promise<void> {
  await selectTarget(uiContext, '', 0, false, false, '', true);
}

async function selectTarget(uiContext: UIContext, task: string, imageCount: number,
  useSecretary: boolean, classroom: boolean, fallbackReason: string, configuring: boolean): Promise<CodexChatTarget | null> {
  const saved = await CodexCredentialStore.list();
  if (saved.length === 0) { throw new Error('请先进入底部 Codex 页面，创建并保存电脑连接，再回到聊天委托任务。'); }
  const preferred = useSecretary ? AppStorage.get<string>(SECRETARY_COMPUTER) || '' : '';
  let selected: number | null = saved.findIndex((item: CodexSavedConnection): boolean => item.id === preferred);
  const computers = saved.map((item: CodexSavedConnection): CodexSelectionOption =>
    ({ id: item.id, title: item.name, subtitle: item.origin.replace('https://', '') }));
  if (useSecretary && !preferred && saved.length === 1) { selected = 0; }
  const client = new CodexClient();
  let closed = false;
  let info: CodexEnvelope = {};
  const loadProjects = async (index: number): Promise<void> => {
    const connection = await CodexCredentialStore.load(saved[index].id);
    if (closed) { return; }
    if (connection === null) { throw new Error('该电脑连接已移除，请重新配对'); }
    client.configure(connection);
    info = await client.call('/v1/info');
    if (!info.ready || !info.workspaces?.length) { throw new Error('电脑连接器尚未就绪或没有工作目录'); }
    if (configuring && (!info.artifactsSupported || !info.permissionSettingsSupported)) {
      throw new Error('请更新电脑端连接器以支持任务委托');
    }
  };
  try {
    if (selected === null || selected < 0) {
      try {
        selected = await showCodexSelectionDialog(uiContext, '选择执行设备',
          fallbackReason ? '默认配置暂不可用，请重新选择。\n' + fallbackReason : '选择执行委托的电脑',
          computers, false, loadProjects);
      } catch (e) { return null; }
    } else {
      await loadProjects(selected);
    }
    if (selected === null) { return null; }
    const computer = saved[selected];
    const workspaces = info.workspaces || [];
    const preferredFolder = preferred === computer.id ? AppStorage.get<string>(SECRETARY_WORKSPACE) || '' : '';
    let index: number | null = workspaces.findIndex((item: CodexWorkspace): boolean => item.id === preferredFolder);
    const folders = workspaces.map((item: CodexWorkspace): CodexSelectionOption =>
      ({ id: item.id, title: item.name, subtitle: '' }));
    if (useSecretary && !preferredFolder && workspaces.length === 1) { index = 0; }
    if (index < 0) {
      try { index = await showCodexSelectionDialog(uiContext, '选择工作文件夹', '任务与交付文件将保存在所选目录中', folders, true); }
      catch (e) { return null; }
    }
    if (index === null) { return null; }
    const workspace = workspaces[index];
    if (workspace === undefined) { return null; }
    const summary = configuring ? computer.name + ' · ' + workspace.name : computer.name + ' · ' + workspace.name + '\n\n' + task +
      '\n\n将新建独立会话，允许工作目录内修改，默认使用「帮我批准」。' +
      (imageCount > 0 ? '\n会发送本条消息附带的 ' + imageCount + ' 张图片。' : '') +
      (classroom ? '\n生成的文件会返回发起委托的课堂或课程页面。' : '\n文本及最终交付文件将返回此聊天，由手机 Agent 继续处理。');
    const settings = await confirmCodexDelegation(uiContext, summary, info.models || [], configuring);
    if (settings === null) { return null; }
    if (configuring) {
      const target: DefaultTarget = { connectionId: computer.id, computerName: computer.name,
        workspaceId: workspace.id, workspaceName: workspace.name, settings: settings };
      AppStorage.setOrCreate(DEFAULT_TARGET, ArkJSON.stringify(target));
    }
    if (useSecretary) { setSecretaryTarget(computer.id, workspace.id); }
    return { connectionId: computer.id, workspaceId: workspace.id, settings: settings };
  } finally { closed = true; client.close(); }
}

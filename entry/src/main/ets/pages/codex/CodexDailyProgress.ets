import { CodexTask } from './CodexTypes';
import { CodexChatRun } from './CodexChatTypes';

export const DAILY_SUBJECT_PREFIX: string = '今日选题：';

// Only surface a short, explicit announcement from the assistant in this turn.
export function dailySubject(task: CodexTask, previous: string = ''): string {
  for (let i = task.items.length - 1; i >= 0; i--) {
    const item = task.items[i];
    if (item.kind !== 'assistant' || !task.turnId || (item.turnId || item.id.split(':')[0]) !== task.turnId) { continue; }
    const line = item.text.trim();
    if (line.startsWith(DAILY_SUBJECT_PREFIX)) {
      const subject = line.slice(DAILY_SUBJECT_PREFIX.length).trim();
      if (subject && subject.length <= 80 && !/[\r\n{}`]/.test(subject)) { return subject; }
    }
  }
  return previous;
}

function reconnecting(run: CodexChatRun): boolean {
  return run.notice === '连接 Codex 中' || run.status === 'disconnected' ||
    (run.task?.executionTransport === 'desktop' && run.task.desktopConnected === false) ||
    run.task?.progress?.kind === 'reconnecting' || run.notice.startsWith('连接不稳定');
}

function needsApproval(run: CodexChatRun): boolean {
  return run.status === 'waitingApproval' || run.task?.progress?.kind === 'desktopApproval';
}

export function dailyRunIsWriting(run: CodexChatRun): boolean {
  return run.status === 'running' && run.submitted && !!run.turnId &&
    run.notice !== '正在查询原任务' && !reconnecting(run) && !needsApproval(run);
}

export function dailyRunStatus(run: CodexChatRun | null): string {
  if (run?.notice === '正在查询原任务') { return run.notice; }
  if (!run || reconnecting(run)) { return '连接 Codex 中'; }
  if (!run.submitted) { return run.workspaceName ? '正在创建委托' : '连接 Codex 中'; }
  if (!run.turnId) { return '等待 Codex 确认接单'; }
  if (needsApproval(run)) { return '需要你确认'; }
  if (run.status === 'receiving') { return run.notice || '正在接收成果'; }
  if (run.status === 'completed') { return '正在整理交付卡片'; }
  if (run.status === 'releasing') { return '正在保存成果'; }
  return run.dailySubject ? 'Codex 正在办理' : 'Codex 已接单';
}

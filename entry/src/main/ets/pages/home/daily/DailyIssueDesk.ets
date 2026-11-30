import { util, JSON as ArkJSON } from '@kit.ArkTS';
import { fileIo } from '@kit.CoreFileKit';
import { DataManagerFacade } from '../../../datamanager/DataManagerFacade';
import { DataManagerStorage } from '../../../datamanager/DataManagerStorage';
import { currentLocalDateKey, formatLocalDateKey } from '../../../utils/DateUtils';
import { AiServiceAccess } from '../../../utils/AiServiceAccess';
import { CodexChatService } from '../../codex/CodexChatService';
import { CodexChatStore } from '../../codex/CodexChatStore';
import { CodexChatRun, CodexChatTarget, validCodexChatRunId } from '../../codex/CodexChatTypes';
import { CodexAnswer } from '../../codex/CodexTypes';
import { configuredCodexTarget } from '../../codex/CodexChatTargetPicker';
import { DailyContent, DailySource, dailyIssuePrompt, parseDailyContent, dailyReadableReply } from './DailyIssueContent';
import { dailyLinkFile } from './DailyIssueLinks';
import { dailyIssueSources } from './DailyIssueSources';

type IssueState = 'preparing' | 'pending' | 'failed' | 'ready';
export interface DailyIssue {
  id: string;
  day: string;
  runId: string;
  state: IssueState;
  error: string;
  archived: boolean;
  checked: number[];
  sources: DailySource[];
  content: DailyContent | null;
  cover: string;
  revision?: number;
}

export const DAILY_ISSUE_REVISION = 'dailyIssueRevision';

function allFilesReceived(run: CodexChatRun): boolean {
  return run.artifacts.every(artifact => run.files.some(file => file.id === artifact.id));
}

@Observed
export class DailyIssueDesk {
  private static instance: DailyIssueDesk | null = null;
  static shared(): DailyIssueDesk {
    if (DailyIssueDesk.instance === null) { DailyIssueDesk.instance = new DailyIssueDesk(); }
    return DailyIssueDesk.instance;
  }
  entries: DailyIssue[] = [];
  today: string = currentLocalDateKey();
  private root: string = '';
  private storage: DataManagerStorage = new DataManagerStorage();
  private active: Map<string, CodexChatService> = new Map();
  private resumeAfterActive: Set<string> = new Set();
  private lastForeground: number = -1;

  restore(filesDir: string): void {
    this.updateDay();
    if (this.root === filesDir + '/daily-issues') { return; }
    this.root = filesDir + '/daily-issues';
    const rows: DailyIssue[] = [];
    for (const id of this.storage.listDir(this.root)) {
      if (!validCodexChatRunId(id)) { continue; }
      if (this.storage.exists(this.dir(id) + '/removed')) { this.storage.removeTree(this.dir(id)); continue; }
      const item = this.readIssue(id);
      if (item) { rows.push(item); }
    }
    this.entries = rows.sort((a: DailyIssue, b: DailyIssue): number => b.day.localeCompare(a.day));
  }

  updateDay(): void {
    const day = currentLocalDateKey();
    if (this.today !== day) { this.today = day; }
  }

  private dir(id: string): string {
    if (!this.root || !validCodexChatRunId(id)) { throw new Error('每日一事尚未就绪'); }
    return this.root + '/' + id;
  }
  private readIssue(id: string): DailyIssue | null {
    const item = this.storage.readJson<DailyIssue | null>(this.dir(id) + '/issue.json', null);
    return item?.id === id && /^\d{4}-\d{2}-\d{2}$/.test(item.day) &&
      (!item.runId || validCodexChatRunId(item.runId)) && Array.isArray(item.sources) && Array.isArray(item.checked) ? item : null;
  }
  find(id: string): DailyIssue | undefined { return this.entries.find(item => item.id === id); }
  forToday(): DailyIssue | undefined { return this.entries.find(item => item.day === this.today); }
  working(id: string): boolean { return this.active.has(id); }
  run(item: DailyIssue): CodexChatRun | null {
    if (!item.runId) { return null; }
    try {
      const run = new CodexChatStore(this.dir(item.id)).load(item.runId);
      return run?.sessionId === 'daily:' + item.id ? run : null;
    } catch (e) { return null; }
  }
  private changed(): void {
    AppStorage.setOrCreate(DAILY_ISSUE_REVISION, (AppStorage.get<number>(DAILY_ISSUE_REVISION) || 0) + 1);
  }
  private put(item: DailyIssue): void {
    const path = this.dir(item.id) + '/issue.json';
    item.revision = (item.revision || 0) + 1;
    this.storage.writeText(path + '.tmp', ArkJSON.stringify(item));
    fileIo.renameSync(path + '.tmp', path);
    this.entries = [item].concat(this.entries.filter(other => other.id !== item.id))
      .sort((a: DailyIssue, b: DailyIssue): number => b.day.localeCompare(a.day));
    this.changed();
  }
  private edit(id: string, action: (item: DailyIssue) => void): void {
    const item = this.readIssue(id);
    if (!item) { return; }
    action(item); this.put(item);
  }

  async generate(facade: DataManagerFacade, retryId: string = '', selectedDay: string = ''): Promise<void> {
    AiServiceAccess.requireAllowed();
    const target = configuredCodexTarget();
    if (!target) { throw new Error('请先在 Codex 页设置默认配置'); }
    this.updateDay();
    const day = selectedDay || this.today;
    if (!/^\d{4}-\d{2}-\d{2}$/.test(day) || day > this.today ||
      formatLocalDateKey(new Date(day + 'T12:00:00')) !== day) { throw new Error('请选择今天或之前的有效日期'); }
    const old = retryId ? this.find(retryId) : this.entries.find(row => row.day === day);
    if (retryId && !old) { return; }
    if (old && (!retryId || old.state !== 'failed' || this.working(old.id))) { return; }
    const item: DailyIssue = { id: old?.id || util.generateRandomUUID(true), day: old?.day || day,
      revision: old?.revision || 0, runId: '', state: 'preparing', error: '', archived: false, checked: [], sources: [], content: null, cover: '' };
    const service = new CodexChatService(this.dir(item.id), (): void => { this.settle(item.id, ''); });
    this.active.set(item.id, service);
    try { this.put(item); }
    catch (e) { this.active.delete(item.id); throw e as Error; }
    try {
      const sources = await dailyIssueSources(facade, item.day);
      if (!this.find(item.id)) { return; }
      AiServiceAccess.requireAllowed();
      const recent = this.entries.filter(row => row.day < item.day && row.content && row.content.kind !== 'comic')
        .slice(0, 6).map(row => {
          const labels = Array.from(new Set<string>(row.sources.filter(s => !s.label.startsWith('个人记忆'))
            .map(s => s.label.split(' · ')[0]))).slice(0, 2);
          return row.day + (row.archived ? ' 已完成 ' : ' 已交付 ') +
            (labels.length ? '（' + labels.join('、').slice(0, 32) + '）' : '') + row.content!.title;
        });
      const result = await service.execute({ task: dailyIssuePrompt(item.day, sources, recent), continueRunId: '' }, {
        sessionId: 'daily:' + item.id, imagePaths: [],
        selectTarget: async (): Promise<CodexChatTarget | null> => target,
        isCancelled: (): boolean => !AiServiceAccess.isAllowed() || !this.find(item.id),
        onCreated: (run: CodexChatRun): void => {
          if (!this.find(item.id)) { throw new Error('这件事已删除'); }
          // Must be durable before the service may create a task or send a turn.
          const row = this.readIssue(item.id);
          if (!row) { throw new Error('委托回执无法保存'); }
          row.runId = run.id; row.sources = sources; row.state = 'pending'; this.put(row);
        }
      });
      this.settle(item.id, result.error);
    } catch (e) {
      this.settle(item.id, (e as Error).message || '无法生成每日一事');
    } finally { this.finish(item.id); }
  }

  private finish(id: string): void {
    this.active.delete(id);
    this.entries = this.entries.slice();
    // A removed receipt revokes all writes. Clean up a late download/final save.
    if (!this.find(id)) { this.storage.removeTree(this.dir(id)); }
    this.changed();
    if (this.resumeAfterActive.delete(id) && this.find(id)?.state === 'pending' && AiServiceAccess.isAllowed()) {
      this.reconcile(id);
    }
  }

  private settle(id: string, error: string): void {
    this.edit(id, (item: DailyIssue): void => {
      const run = this.run(item);
      if (!run) {
        item.state = item.runId ? 'pending' : 'failed';
        item.error = error || (item.runId ? '原委托记录暂不可读，请同步后重试' : '尚未下发，可重新生成');
        return;
      }
      item.error = error || run.error || '';
      // Daily runs only store the final reply. Make it readable while files are being received
      // and keep it on a later connection failure.
      if (run.status === 'completed' || run.status === 'receiving' || run.answer.trim()) {
        item.content = parseDailyContent(run.answer, item.sources) || item.content;
        const links = item.content?.links || [];
        if (item.content?.kind === 'discovery' && links.length) {
          item.cover = dailyLinkFile(links[0], run.files);
        } else {
          const image = run.files.find(file => /^image\/(png|jpe?g|webp|gif)$/i.test(file.mimeType) &&
            !links.some(link => link.imageFile === file.name));
          item.cover = image?.localPath || item.cover;
        }
        if (!item.content && !item.sources.length && item.cover) {
          item.content = { kind: 'comic', title: '小 C 想象中的一天', lead: '', sections: [], draft: '', sourceIds: [] };
        }
        const delivered = allFilesReceived(run) && (run.status === 'completed' ||
          (run.status === 'receiving' && !this.working(id)));
        item.state = delivered ? 'ready' : 'pending';
        if (item.content && delivered) {
          const cited = item.content.sourceIds;
          item.sources = item.sources.filter(source => cited.includes(source.id));
        }
        if (delivered && !item.content && !run.answer.trim() && !run.artifacts.length) {
          item.state = 'failed'; item.error = item.error || '电脑任务已结束，但没有交付正文或文件，可重新生成';
        } else if (delivered && !item.content && !dailyReadableReply(run.answer) && !run.files.length) {
          item.state = 'failed'; item.error = 'Codex 返回的卡片格式不完整，可重新生成';
        } else if (item.error === '已保留 Codex 原始交付') { item.error = ''; }
      } else if (!run.submitted || run.status === 'failed' || run.status === 'cancelled') {
        item.state = 'failed';
        if (!run.submitted) { item.error = '尚未下发到默认 Codex' + (item.error ? ' · ' + item.error : '，可重新生成'); }
        else if (!item.error) { item.error = '电脑已停止执行'; }
      } else {
        item.state = 'pending';
        if (!item.error) { item.error = '等待同步原任务'; }
      }
    });
  }

  // Relaunch never posts a new turn. Even if the user changes their default,
  // reconcile via the original computer, task, request and turn identities.
  recover(foreground: number): void {
    this.updateDay();
    if (!this.root || !AiServiceAccess.isAllowed() || this.lastForeground === foreground) { return; }
    this.lastForeground = foreground;
    for (const item of this.entries) {
      if (!item.archived && (item.state === 'preparing' || item.state === 'pending')) {
        if (this.working(item.id)) { this.resumeAfterActive.add(item.id); }
        else { this.reconcile(item.id); }
      }
    }
  }

  private reconcile(id: string): void {
    this.sync(id).catch((e: Error): void => { this.edit(id, row => { row.error = e.message; }); });
  }

  async sync(id: string): Promise<void> {
    const item = this.find(id);
    if (!item || item.archived || this.working(id)) { return; }
    const run = this.run(item);
    if (!run || !run.submitted || run.status === 'failed' || run.status === 'cancelled' ||
      ((run.status === 'receiving' || run.status === 'completed') && allFilesReceived(run))) {
      this.settle(id, ''); return;
    }
    AiServiceAccess.requireAllowed();
    if (run.answer && !item.content) { this.settle(id, ''); }
    const service = new CodexChatService(this.dir(id), (): void => { this.settle(id, ''); });
    this.active.set(id, service); this.entries = this.entries.slice(); this.changed();
    try { await service.synchronize(run.id); this.settle(id, ''); }
    catch (e) { this.settle(id, (e as Error).message || '电脑暂时无法连接'); }
    finally { this.finish(id); }
  }

  async answer(id: string, approvalId: string, decision: string, answers: CodexAnswer[]): Promise<void> {
    AiServiceAccess.requireAllowed();
    const service = this.active.get(id);
    const item = this.find(id);
    if (!service || !item) { throw new Error('请先同步原任务'); }
    await service.answer(item.runId, approvalId, decision, answers);
  }

  toggleStep(id: string, step: number): void {
    this.edit(id, (item: DailyIssue): void => {
      if (item.archived || item.content?.kind !== 'plan' || step < 0 || step >= item.content.sections.length) { return; }
      item.checked = item.checked.includes(step) ? item.checked.filter(n => n !== step) : item.checked.concat([step]);
    });
  }
  archive(id: string): void {
    this.edit(id, (item: DailyIssue): void => { if (item.state === 'ready') { item.archived = true; } });
  }
  remove(id: string): void {
    if (!this.find(id)) { return; }
    const dir = this.dir(id);
    // A crash after removing the live receipt must still finish purging its private files on next launch.
    fileIo.renameSync(dir + '/issue.json', dir + '/removed');
    this.active.get(id)?.detach();
    this.entries = this.entries.filter(item => item.id !== id);
    if (!this.working(id)) { this.storage.removeTree(dir); }
    this.changed();
  }
}

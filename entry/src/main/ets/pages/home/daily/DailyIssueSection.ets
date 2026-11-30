import { common } from '@kit.AbilityKit';
import { pasteboard } from '@kit.BasicServicesKit';
import { fileUri } from '@kit.CoreFileKit';
import { formatLocalDateKey } from '../../../utils/DateUtils';
import { showToastSafely } from '../../../utils/PromptSafe';
import { AiServiceAccess } from '../../../utils/AiServiceAccess';
import { MarkdownView } from '../../../components/MarkdownView';
import { openCodexArtifact, exportCodexArtifact } from '../../codex/CodexArtifactActions';
import { CodexArtifactCard } from '../../codex/CodexArtifactCard';
import { CodexApprovalCard } from '../../codex/CodexApprovalCard';
import { CodexAnswer, CodexApproval, CodexArtifact, CodexLocalArtifact } from '../../codex/CodexTypes';
import { CodexChatRun } from '../../codex/CodexChatTypes';
import { dailyRunStatus, dailyRunIsWriting } from '../../codex/CodexDailyProgress';
import { CODEX_CHAT_REVISION_KEY } from '../../codex/CodexChatStore';
import { configuredCodexTarget } from '../../codex/CodexChatTargetPicker';
import { DailyContent, DailySection, DailySource, dailyKindTitle, dailyAssignment, dailyReadableReply, dailyReadingLinks } from './DailyIssueContent';
import { DAILY_ISSUE_REVISION, DailyIssue, DailyIssueDesk } from './DailyIssueDesk';
import { DailyComicPanel, DailyIssueCard, issueDate, issueInk, issueTint } from './DailyIssueCard';
import { DailyLink, dailyLinkHost, dailyLinkFile } from './DailyIssueLinks';
import { DailyLinkPreview } from './DailyLinkPreview';
import { DailyWritingPortrait } from './DailyWritingPortrait';

@Component
export struct DailyIssueSection {
  @ObjectLink desk: DailyIssueDesk;
  @Prop @Watch('refreshRun') active: boolean = false;
  onGenerate: (retryId: string, day: string) => Promise<void> = async (): Promise<void> => {};
  onConfigure: () => void = (): void => {};
  @StorageProp(CODEX_CHAT_REVISION_KEY) @Watch('progressChanged') private chatRevision: number = 0;
  @StorageProp(DAILY_ISSUE_REVISION) @Watch('refreshIssues') private dailyRevision: number = 0;
  @State private pickedDay: string = '';
  @State private rows: DailyIssue[] = [];
  @State private sheetOpen: boolean = false;
  @State private selectedId: string = '';
  @State private fromHistory: boolean = false;
  @State private sourcesOpen: boolean = false;
  @State private captionsOpen: boolean = false;
  @State private live: CodexChatRun | null = null;
  private refreshTimer: number = -1;

  aboutToAppear(): void { this.refreshIssues(); }
  private refreshIssues(): void { this.rows = this.desk.entries.slice(); this.refreshRun(); }
  private rowKey(item: DailyIssue): string { return item.id + '/' + (item.revision || 0) + '/' + this.desk.working(item.id); }
  aboutToDisappear(): void { clearTimeout(this.refreshTimer); this.refreshTimer = -1; }
  private day(): string { return this.pickedDay || this.desk.today; }
  private featured(): DailyIssue | undefined { return this.rows.find(item => item.day === this.day()); }
  private pickDate(): void {
    this.getUIContext().showDatePickerDialog({
      selected: new Date(this.day() + 'T12:00:00'), end: new Date(),
      onDateAccept: (date: Date): void => {
        const day = formatLocalDateKey(date);
        this.pickedDay = day === this.desk.today ? '' : day;
        this.refreshRun();
      }
    });
  }
  private selected(): DailyIssue | undefined { return this.rows.find(item => item.id === this.selectedId); }
  private refreshRun(): void {
    const item = this.sheetOpen ? this.selected() : this.featured();
    if (!this.active || !item || (!this.sheetOpen && item.state !== 'pending')) { this.live = null; return; }
    try { this.live = this.desk.run(item); }
    catch (e) { this.live = null; }
  }
  private progressChanged(): void {
    const item = this.sheetOpen ? this.selected() : this.featured();
    if (!this.active || !item || !this.desk.working(item.id) || this.refreshTimer !== -1) { return; }
    this.refreshTimer = setTimeout((): void => { this.refreshTimer = -1; this.refreshRun(); }, 400);
  }
  private openItem(id: string, history: boolean = false): void {
    this.fromHistory = history; this.selectedId = id; this.sourcesOpen = false; this.captionsOpen = false;
    this.sheetOpen = true; this.refreshIssues();
    const item = this.selected();
    if (item && !item.archived && (item.state === 'pending' || item.state === 'preparing') && !this.desk.working(id)) { this.sync(id); }
  }
  private history(): void {
    this.selectedId = ''; this.fromHistory = true; this.sourcesOpen = false; this.sheetOpen = true; this.refreshRun();
  }
  private async generate(id: string = ''): Promise<void> {
    try {
      AiServiceAccess.requireAllowed();
      if (!configuredCodexTarget()) {
        const choice = await this.getUIContext().getPromptAction().showDialog({
          title: '先设置默认 Codex', message: '选好电脑、项目和模型，就可以生成每日一事。',
          buttons: [{ text: '稍后', color: '#747B87' }, { text: '去设置', color: '#6742BD' }] });
        if (choice.index === 1) { this.sheetOpen = false; this.onConfigure(); }
        return;
      }
      const day = (id ? this.desk.find(id)?.day : '') || this.day();
      const sent = this.onGenerate(id, day);
      const item = id ? this.desk.find(id) : this.desk.entries.find(row => row.day === day);
      if (item) { this.openItem(item.id, this.sheetOpen && this.fromHistory); }
      await sent;
    } catch (e) { showToastSafely((e as Error).message || '暂时无法生成'); }
  }
  private async sync(id: string): Promise<void> {
    try { await this.desk.sync(id); }
    catch (e) { showToastSafely((e as Error).message || '暂时无法同步'); }
  }
  private async confirmRemove(item: DailyIssue): Promise<void> {
    try {
      const answer = await this.getUIContext().getPromptAction().showDialog({ title: '删除这件事？',
        message: '将移除手机上的卡片和收到的文件。' + (item.state === 'pending' ? '已下发的电脑任务可能仍在运行。' : ''),
        buttons: [{ text: '取消', color: '#747B87' }, { text: '删除', color: '#B42332' }] });
      if (answer.index !== 1) { return; }
      this.desk.remove(item.id);
      if (this.fromHistory && this.desk.entries.length) { this.history(); }
      else { this.sheetOpen = false; }
    } catch (e) { showToastSafely((e as Error).message || '无法删除'); }
  }
  private archive(item: DailyIssue): void {
    try {
      this.desk.archive(item.id);
      if (this.sheetOpen && !this.fromHistory) { this.sheetOpen = false; }
      showToastSafely('已完成，收进往期');
    } catch (e) { showToastSafely((e as Error).message || '无法归档'); }
  }
  private saved(id: string): CodexLocalArtifact | undefined { return this.live?.files.find(file => file.id === id); }
  private sourceLabel(item: DailyIssue, content: DailyContent): string {
    const names = Array.from(new Set<string>(item.sources.filter(source => content.sourceIds.includes(source.id))
      .map(source => source.label.split(' · ')[0])));
    return names.slice(0, 2).join('、') || String(content.sourceIds.length);
  }
  private isEmbeddedImage(item: DailyIssue, file: CodexArtifact): boolean {
    const saved = this.saved(file.id);
    if (!saved) { return false; }
    if (item.content?.kind === 'comic' && item.cover === saved.localPath) { return true; }
    return (item.content?.links || []).some(link => dailyLinkFile(link, [saved]) === saved.localPath);
  }
  private coverAction(path: string, save: boolean): void {
    const image = this.live?.files.find(file => file.localPath === path);
    if (image) { this.fileAction(image.id, save); }
  }
  private async fileAction(id: string, exportFile: boolean): Promise<void> {
    const saved = this.saved(id);
    if (!saved) { showToastSafely('文件尚未接收'); return; }
    const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
    try {
      if (exportFile) {
        if (await exportCodexArtifact(context, saved)) { showToastSafely('已另存文件'); }
      } else { await openCodexArtifact(context, saved); }
    } catch (e) { showToastSafely((e as Error).message || '无法打开文件'); }
  }
  private async copy(text: string): Promise<void> {
    try {
      await pasteboard.getSystemPasteboard().setData(pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, text));
      showToastSafely('已复制草稿');
    } catch (e) { showToastSafely('复制失败，可长按正文复制'); }
  }
  private async openSourceLink(url: string): Promise<void> {
    if (!/^https?:\/\//i.test(url)) { return; }
    try { await (this.getUIContext().getHostContext() as common.UIAbilityContext).openLink(url); }
    catch (e) { showToastSafely('此链接暂时无法打开'); }
  }
  private status(item: DailyIssue): string {
    if (item.archived) { return '已归档'; }
    if (item.state === 'ready') { return '已送达'; }
    if (item.state === 'failed') { return '任务未完成'; }
    if (!this.desk.working(item.id)) { return item.content ? '附件待接收' : '等待取回结果'; }
    if (item.state === 'preparing') { return '正在整理当天的记录'; }
    const run = this.live?.id === item.runId ? this.live : null;
    return dailyRunStatus(run);
  }
  private assignment(item: DailyIssue): string {
    if (item.content) { return item.content.title; }
    if (item.state === 'ready') { return '查看 Codex 交付'; }
    const subject = this.live?.id === item.runId ? this.live.dailySubject : '';
    return subject || (item.runId ? dailyAssignment(item.sources) : '从当天的记录中选一件值得做的事');
  }
  private isWriting(item: DailyIssue): boolean {
    if (!this.active || !this.sheetOpen || !this.desk.working(item.id)) { return false; }
    if (item.state === 'preparing') { return true; }
    const run = this.live;
    return item.state === 'pending' && !!run && run.id === item.runId && dailyRunIsWriting(run);
  }

  @Builder private TextAction(title: string, action: () => void) {
    Button(title, { type: ButtonType.Normal }).height(44).fontSize(14).fontWeight(FontWeight.Regular)
      .fontColor($r('app.color.ui_text_secondary')).backgroundColor(Color.Transparent)
      .padding({ left: 6, right: 6 }).onClick(action)
  }

  @Builder private DateAction() {
    Button({ type: ButtonType.Normal }) {
      Row({ space: 5 }) {
        Text(this.day() === this.desk.today ? '今天' : this.day()).fontSize(14)
          .fontColor($r('app.color.ui_text_secondary'))
        SymbolGlyph($r('sys.symbol.chevron_down')).fontSize(10).fontWeight(FontWeight.Regular)
          .fontColor([$r('app.color.ui_text_secondary')])
      }
    }.height(44).padding({ left: 6, right: 6 }).backgroundColor(Color.Transparent)
      .accessibilityText('选择日期，当前 ' + this.day()).onClick((): void => { this.pickDate(); })
  }

  @Builder private GenerateRow() {
    Row({ space: 14 }) {
      Text(this.day().slice(8)).fontSize(30).fontWeight(FontWeight.Lighter)
        .fontColor($r('app.color.ui_text_secondary')).accessibilityLevel('no')
      Divider().vertical(true).height(25).strokeWidth(0.5).color($r('app.color.ui_border'))
      Text(this.day() === this.desk.today ? '生成今日一事' : '生成当日一事').fontSize(17)
        .fontColor($r('app.color.ui_text_primary')).layoutWeight(1)
      SymbolGlyph($r('sys.symbol.chevron_right')).fontSize(13).fontWeight(FontWeight.Regular)
        .fontColor([$r('app.color.ui_text_muted')])
    }.width('100%').padding({ left: 18, right: 18, top: 14, bottom: 14 })
      .borderRadius(16).backgroundColor($r('app.color.ui_surface'))
      .accessibilityGroup(true).accessibilityText('生成 ' + this.day() + ' 的每日一事').onClick((): void => { this.generate(); })
  }

  @Builder private StatusRow(item: DailyIssue) {
    Row({ space: 14 }) {
      Column({ space: 5 }) {
        Text(this.status(item)).fontSize(13).fontColor($r('app.color.ui_text_secondary'))
        Text(this.assignment(item)).fontSize(18).lineHeight(26).fontWeight(FontWeight.Regular)
          .fontColor($r('app.color.ui_text_primary')).maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis })
        if (item.error && !this.desk.working(item.id)) {
          Text(item.error).fontSize(14).fontColor($r('app.color.ui_text_secondary')).maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
      }.alignItems(HorizontalAlign.Start).layoutWeight(1)
      Image($r('app.media.collection_secretary')).width(44).height(50).objectFit(ImageFit.Contain)
        .draggable(false).accessibilityLevel('no')
    }.width('100%').padding({ left: 18, right: 16, top: 14, bottom: 14 })
      .borderRadius(16).backgroundColor($r('app.color.ui_surface')).accessibilityGroup(true)
      .onClick((): void => { this.openItem(item.id); })
  }

  @Builder private Cover(item: DailyIssue) {
    if (item.content) {
      DailyIssueCard({ content: item.content, day: item.day, cover: item.cover, checked: item.checked,
        deliveryStatus: item.state === 'pending' ? this.status(item) : '',
        onRead: (): void => { this.openItem(item.id); }, onLink: (url: string): void => { this.openSourceLink(url); },
        onDone: (): void => { if (item.state === 'ready') { this.archive(item); } else { this.openItem(item.id); } } })
    } else { this.StatusRow(item) }
  }

  build() {
    Column({ space: 9 }) {
      Row({ space: 8 }) {
        Text('每日一事').fontSize(20).fontWeight(FontWeight.Medium).layoutWeight(1).fontColor($r('app.color.ui_text_primary'))
        this.DateAction()
        if (this.rows.length) { this.TextAction('往期', (): void => { this.history(); }) }
      }.width('100%').constraintSize({ minHeight: 36 })
      if (this.featured() && !this.featured()!.archived) {
        ForEach(this.rows.filter(item => item.day === this.day()), (item: DailyIssue) => {
          this.Cover(item)
        }, (item: DailyIssue): string => this.rowKey(item))
      }
      else if (this.featured()) {
        Text((this.featured()!.content?.title || '每日一事') + ' · 已归档  ›').fontSize(16).fontColor($r('app.color.ui_text_secondary')).width('100%')
          .padding(16).backgroundColor($r('app.color.ui_surface_soft')).borderRadius(16)
          .onClick((): void => { this.openItem(this.featured()!.id); })
      } else { this.GenerateRow() }
    }.width('92%').constraintSize({ maxWidth: 840 }).alignItems(HorizontalAlign.Start)
      .margin({ top: 6, bottom: 16 })
      .bindSheet(this.sheetOpen, this.Sheet(), { height: SheetSize.LARGE, dragBar: true, showClose: true,
        backgroundColor: $r('app.color.ui_surface'), onDisappear: (): void => {
          this.sheetOpen = false; this.selectedId = ''; this.sourcesOpen = false; this.refreshRun();
        } })
  }

  @Builder private History() {
    Text('往期一事').fontSize(24).fontWeight(FontWeight.Regular).fontColor($r('app.color.ui_text_primary'))
    ForEach(this.rows, (item: DailyIssue) => {
      Row({ space: 14 }) {
        Text(issueDate(item.day)).width(68).fontSize(14).fontColor($r('app.color.ui_text_secondary'))
        Column({ space: 4 }) {
          Text(item.content?.title || '每日一事').fontSize(17).fontWeight(FontWeight.Medium)
            .fontColor($r('app.color.ui_text_primary')).maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis })
          Text((item.content ? dailyKindTitle(item.content.kind) + ' · ' : '') + this.status(item))
            .fontSize(13).fontColor($r('app.color.ui_text_secondary'))
        }.layoutWeight(1).alignItems(HorizontalAlign.Start)
        SymbolGlyph($r('sys.symbol.chevron_right')).fontSize(14).fontColor([$r('app.color.ui_text_muted')])
      }.width('100%').padding({ top: 9, bottom: 9 }).onClick((): void => { this.openItem(item.id, true); })
      Divider().color($r('app.color.ui_border')).strokeWidth(0.5)
    }, (item: DailyIssue): string => item.id + item.state + item.archived + (item.content?.title || ''))
  }

  @Builder private Reading(item: DailyIssue, content: DailyContent) {
    Text(issueDate(item.day) + '  /  ' + dailyKindTitle(content.kind) + (item.archived ? ' · 已归档' : ''))
      .fontSize(14).fontWeight(FontWeight.Medium).fontColor(issueInk(content.kind))
    Text(content.title).fontSize(content.kind === 'report' ? 27 : 24).fontWeight(FontWeight.Regular)
      .fontFamily(content.kind === 'report' ? 'serif' : 'sans-serif').fontColor($r('app.color.ui_text_primary'))
      .copyOption(CopyOptions.LocalDevice)
    if (content.lead) {
      Text(content.lead).fontSize(17).lineHeight(27).fontColor($r('app.color.ui_text_secondary')).copyOption(CopyOptions.LocalDevice)
    }
    ForEach(dailyReadingLinks(content), (link: DailyLink) => {
      Column() {
        DailyLinkPreview({ link: link, localCover: dailyLinkFile(link, this.live?.files || []) })
      }.width('100%').padding(12).borderRadius(14).backgroundColor($r('app.color.ui_surface_soft'))
        .accessibilityGroup(true).accessibilityText('打开' + dailyLinkHost(link) + '，' + link.title + '。' + link.description)
        .onClick((): void => { this.openSourceLink(link.url); })
    }, (link: DailyLink): string => link.url)
    if (content.kind === 'reminder' && content.when) {
      Text(content.when).fontSize(15).fontWeight(FontWeight.Medium).fontColor(issueInk('reminder'))
        .padding({ left: 13, right: 13, top: 8, bottom: 8 }).backgroundColor(issueTint('reminder')).borderRadius(12)
    }
    if (content.kind === 'report') { Divider().color(issueInk('report')) }
    if (content.kind === 'comic' && item.cover) {
      Image(fileUri.getUriFromPath(item.cover)).width('100%').aspectRatio(0.72).objectFit(ImageFit.Contain).borderRadius(15)
        .accessibilityText('打开漫画原图').onClick((): void => { this.coverAction(item.cover, false); })
      Row({ space: 12 }) {
        if (content.sections.length) {
          this.TextAction(this.captionsOpen ? '收起分镜文字' : '读分镜文字', (): void => { this.captionsOpen = !this.captionsOpen; })
        }
        this.TextAction('保存原图', (): void => { this.coverAction(item.cover, true); })
      }
    }
    ForEach(content.kind === 'comic' && item.cover && !this.captionsOpen ? [] : content.sections, (section: DailySection, index: number) => {
      if (content.kind === 'comic' && !item.cover) {
        DailyComicPanel({ index: index, caption: section.title, line: section.text })
      } else if (content.kind === 'plan') {
        Row({ space: 13 }) {
          Text(item.checked.includes(index) ? '✓' : (index + 1).toString()).width(34).height(34).textAlign(TextAlign.Center)
            .fontSize(16).fontWeight(FontWeight.Medium).fontColor(issueInk('plan')).backgroundColor(issueTint('plan')).borderRadius(17)
          Column({ space: 5 }) {
            Text(section.title || '下一步').fontSize(17).fontWeight(FontWeight.Medium).fontColor($r('app.color.ui_text_primary'))
              .decoration({ type: item.checked.includes(index) ? TextDecorationType.LineThrough : TextDecorationType.None })
            Text(section.text).fontSize(15).lineHeight(23).fontColor($r('app.color.ui_text_secondary'))
          }.alignItems(HorizontalAlign.Start).layoutWeight(1)
        }.width('100%').alignItems(VerticalAlign.Top).accessibilityGroup(true)
          .accessibilityText((item.checked.includes(index) ? '已完成，' : '待完成，') + section.title + '，' + section.text)
          .onClick((): void => { if (!item.archived) { this.desk.toggleStep(item.id, index); } })
      } else {
        Column({ space: 8 }) {
          if (section.title) {
            Text(section.title).fontSize(19).fontWeight(FontWeight.Medium).fontColor($r('app.color.ui_text_primary'))
          }
          MarkdownView({ text: section.text, variant: 'chat_assistant', onLinkClick: (url: string): void => { this.openSourceLink(url); } })
        }.width('100%').alignItems(HorizontalAlign.Start)
      }
    }, (section: DailySection, index: number): string => item.id + index + section.title + item.checked.includes(index))
    if (content.draft) {
      Column({ space: 6 }) {
        Row() {
          Text('拟好的草稿').fontSize(15).fontWeight(FontWeight.Medium).layoutWeight(1).fontColor($r('app.color.ui_text_primary'))
          this.TextAction('复制', (): void => { this.copy(content.draft); })
        }.width('100%')
        Text(content.draft).fontSize(16).lineHeight(25).fontColor($r('app.color.ui_text_primary')).copyOption(CopyOptions.LocalDevice)
      }.width('100%').alignItems(HorizontalAlign.Start).padding(16).borderRadius(16).backgroundColor(issueTint(content.kind))
    }
    if (content.sourceIds.length) {
      this.TextAction((this.sourcesOpen ? '收起' : '查看') + '依据 · ' + this.sourceLabel(item, content), (): void => { this.sourcesOpen = !this.sourcesOpen; })
      if (this.sourcesOpen) {
        ForEach(item.sources.filter(source => content.sourceIds.includes(source.id)), (source: DailySource) => {
          Column({ space: 4 }) {
            Text(source.label).fontSize(14).fontWeight(FontWeight.Medium).fontColor(issueInk(content.kind))
            Text(source.text).fontSize(14).lineHeight(21).fontColor($r('app.color.ui_text_secondary')).copyOption(CopyOptions.LocalDevice)
          }.alignItems(HorizontalAlign.Start).width('100%')
        }, (source: DailySource): string => source.id)
      }
    }
  }

  @Builder private WorkScene(item: DailyIssue) {
    Column({ space: 12 }) {
      Text(issueDate(item.day) + '  /  每日一事').fontSize(14).fontColor($r('app.color.ui_text_secondary'))
      Text(this.assignment(item)).fontSize(22).lineHeight(32).fontWeight(FontWeight.Regular)
        .fontColor($r('app.color.ui_text_primary')).copyOption(CopyOptions.LocalDevice)
    }.width('100%').alignItems(HorizontalAlign.Start).padding({ top: 12 })
    Row({ space: 18 }) {
      DailyWritingPortrait({ working: this.isWriting(item) })
      Column({ space: 7 }) {
        Text('小 C' + (this.live?.id === item.runId && this.live.computerName ? '  ·  ' + this.live.computerName : ''))
          .fontSize(13).fontColor($r('app.color.ui_text_muted')).maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis })
        Row({ space: 8 }) {
          if (this.desk.working(item.id) && this.status(item) === '连接 Codex 中') {
            LoadingProgress().width(14).height(14).color($r('app.color.ui_text_secondary')).accessibilityLevel('no')
          }
          Text(this.status(item)).fontSize(17).lineHeight(25).layoutWeight(1).fontColor($r('app.color.ui_text_primary'))
        }.width('100%')
      }.alignItems(HorizontalAlign.Start).layoutWeight(1)
    }.width('100%').padding({ top: 16, bottom: 16 }).accessibilityGroup(true)
    Divider().color($r('app.color.ui_border')).strokeWidth(0.5)
    if (item.sources.length) {
      Row({ space: 8 }) {
        Text('委托资料').fontSize(16).fontColor($r('app.color.ui_text_primary')).layoutWeight(1)
        Text(item.sources.length + ' 条').fontSize(14).fontColor($r('app.color.ui_text_secondary'))
        SymbolGlyph($r('sys.symbol.chevron_down')).fontSize(12).fontWeight(FontWeight.Regular)
          .fontColor([$r('app.color.ui_text_muted')]).rotate({ angle: this.sourcesOpen ? 180 : 0 })
      }.width('100%').constraintSize({ minHeight: 44 }).accessibilityGroup(true)
        .accessibilityText((this.sourcesOpen ? '收起' : '查看') + '委托资料，' + item.sources.length + ' 条')
        .onClick((): void => { this.sourcesOpen = !this.sourcesOpen; })
      if (this.sourcesOpen) {
        ForEach(item.sources, (source: DailySource) => {
          Column({ space: 4 }) {
            Text(source.label).fontSize(14).fontWeight(FontWeight.Medium).fontColor($r('app.color.ui_text_primary'))
            Text(source.text).fontSize(15).lineHeight(22).fontColor($r('app.color.ui_text_secondary'))
          }.width('100%').alignItems(HorizontalAlign.Start)
        }, (source: DailySource): string => source.id)
      }
    }
  }

  @Builder private Detail(item: DailyIssue) {
    if (this.fromHistory) { this.TextAction('‹  往期一事', (): void => { this.history(); }) }
    if (item.content) { this.Reading(item, item.content) }
    else if (item.state === 'preparing' || item.state === 'pending') { this.WorkScene(item) }
    else {
      Text(issueDate(item.day) + ' · 每日一事').fontSize(22).fontWeight(FontWeight.Regular).fontColor($r('app.color.ui_text_primary'))
      if (this.live?.sessionId === 'daily:' + item.id && item.state === 'ready' && dailyReadableReply(this.live.answer)) {
        MarkdownView({ text: dailyReadableReply(this.live.answer), variant: 'chat_assistant', onLinkClick: (url: string): void => { this.openSourceLink(url); } })
      }
    }
    if (item.error || item.state === 'failed' || (item.state !== 'ready' && (item.content || !this.desk.working(item.id)))) {
      Column({ space: 7 }) {
        if (item.state !== 'ready' && (item.content || item.state === 'failed')) {
          Row({ space: 8 }) {
            if (this.desk.working(item.id)) { LoadingProgress().width(18).height(18).color(issueInk('comic')) }
            Text(this.status(item)).fontSize(16).fontColor($r('app.color.ui_text_primary'))
          }
        }
        if (item.error && !this.desk.working(item.id)) {
          Text(item.error).fontSize(14).fontColor($r('app.color.ui_text_secondary')).copyOption(CopyOptions.LocalDevice)
        }
        if (!this.desk.working(item.id) && item.state === 'pending') { this.TextAction('同步原任务', (): void => { this.sync(item.id); }) }
        if (!this.desk.working(item.id) && item.state === 'failed') {
          Row({ space: 16 }) {
            this.TextAction('重新生成', (): void => { this.generate(item.id); })
            this.TextAction('Codex 配置', (): void => { this.sheetOpen = false; this.onConfigure(); })
          }
        }
      }.width('100%').alignItems(HorizontalAlign.Start)
    }
    if (this.live?.sessionId === 'daily:' + item.id) {
      ForEach(this.live.task?.approvals || [], (approval: CodexApproval) => {
        CodexApprovalCard({ approval: approval, busy: !this.desk.working(item.id),
          onAnswer: (id: string, decision: string, answers: CodexAnswer[]): void => {
            this.desk.answer(item.id, id, decision, answers).catch((e: Error): void => { showToastSafely(e.message); });
          } })
      }, (approval: CodexApproval): string => approval.id)
      ForEach(this.live.artifacts.filter(file => !this.isEmbeddedImage(item, file)), (file: CodexArtifact) => {
        CodexArtifactCard({ artifact: file, localPath: this.saved(file.id)?.localPath || '',
          receiving: this.desk.working(item.id), progress: this.live?.notice || '',
          onOpen: (): void => { this.fileAction(file.id, false); }, onExport: (): void => { this.fileAction(file.id, true); },
          onRetry: (): void => { this.sync(item.id); } })
      }, (file: CodexArtifact): string => file.id + (this.saved(file.id)?.localPath || ''))
    }
    Row({ space: 10 }) {
      if (item.state === 'ready' && !item.archived) {
        Button('完成并归档').height(44).layoutWeight(1).fontColor($r('app.color.ui_text_on_fill'))
          .backgroundColor($r('app.color.ui_surface_emphasized')).onClick((): void => { this.archive(item); })
      }
      Button('删除', { type: ButtonType.Normal }).height(44).fontSize(14).fontWeight(FontWeight.Regular)
        .padding({ left: 4, right: 4 }).constraintSize({ minWidth: 44 })
        .fontColor($r('app.color.ui_text_muted')).backgroundColor(Color.Transparent)
        .onClick((): void => { this.confirmRemove(item); })
    }.width('100%').justifyContent(FlexAlign.End)
  }
  @Builder private Sheet() {
    Scroll() {
      Column({ space: 16 }) {
        if (this.selectedId) {
          ForEach(this.rows.filter(item => item.id === this.selectedId), (item: DailyIssue) => {
            this.Detail(item)
          }, (item: DailyIssue): string => this.rowKey(item))
        } else { this.History() }
      }.width('100%').alignItems(HorizontalAlign.Start).padding({ left: 22, right: 22, top: 26, bottom: 36 })
    }.width('100%').height('100%').align(Alignment.Top).scrollBar(BarState.Auto)
  }
}

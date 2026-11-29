import { ComponentContent, UIContext } from '@kit.ArkUI';
import { AppTheme } from '../../utils/AppTheme';
import { showToastSafely } from '../../utils/PromptSafe';

export interface CodexSelectionOption { id: string; title: string; subtitle: string; }

export class CodexDialogActions {
  onFinish: (index: number) => void = (_index: number): void => {};
}

class CodexSelectionParams extends CodexDialogActions {
  title: string = '';
  description: string = '';
  options: CodexSelectionOption[] = [];
  folder: boolean = false;
  loadProjects?: (index: number) => Promise<void>;
}

@Component
struct CodexSelectionContent {
  params: CodexSelectionParams = new CodexSelectionParams();
  @State private selectedIndex: number = -1;

  @State private loading: boolean = false;
  @State private loadError: string = '';
  private dismissed: boolean = false;

  aboutToDisappear(): void { this.dismissed = true; }

  private async continueSelection(): Promise<void> {
    if (this.loading || this.dismissed || this.selectedIndex < 0) { return; }
    const index = this.selectedIndex;
    if (this.params.loadProjects) {
      this.loading = true; this.loadError = '';
      try {
        await this.params.loadProjects(index);
      } catch (e) {
        if (!this.dismissed) {
          this.loadError = (e as Error).message || '连接失败，请重试或选择其他电脑';
          this.loading = false;
        }
        return;
      }
    }
    if (!this.dismissed) { this.params.onFinish(index); this.loading = false; }
  }

  @Builder private OptionRow(option: CodexSelectionOption, index: number) {
    Row({ space: 12 }) {
      Image(this.params.folder ? $r('app.media.codex_folder') : $r('app.media.codex_computer'))
        .width(26).height(26).fillColor(AppTheme.text('#5968FF'))
      Column({ space: 5 }) {
        // Horizontal scrolling preserves the same font size for every option.
        Scroll() {
          Text(option.title).fontSize(16).fontWeight(FontWeight.Medium)
            .fontColor(AppTheme.text('#172033')).maxLines(1)
        }.scrollable(ScrollDirection.Horizontal).scrollBar(BarState.Off)
          .align(Alignment.Start).width('100%')
        if (option.subtitle) {
          Scroll() {
            Text(option.subtitle).fontSize(12).fontColor(AppTheme.text('#747B87')).maxLines(1)
          }.scrollable(ScrollDirection.Horizontal).scrollBar(BarState.Off)
            .align(Alignment.Start).width('100%')
        }
      }.layoutWeight(1).alignItems(HorizontalAlign.Start)
      Radio({ value: option.id, group: 'codex-delegation-target' })
        .checked(this.selectedIndex === index).width(22).height(22).margin(0)
        .radioStyle({ checkedBackgroundColor: AppTheme.filledBackground('#5968FF'),
          uncheckedBorderColor: AppTheme.border('#B7BECC'), indicatorColor: AppTheme.text(Color.White) })
        .accessibilityText(option.title)
        .onChange((checked: boolean): void => { if (checked) { this.selectedIndex = index; } })
    }.width('100%').height(80).padding({ left: 14, right: 14 })
      .backgroundColor(AppTheme.background(this.selectedIndex === index ? '#EEF0FF' : '#F8FAFD'))
      .borderRadius(16).border({ width: this.selectedIndex === index ? 1.5 : 1,
        color: AppTheme.border(this.selectedIndex === index ? '#5968FF' : '#E2E6EE') })
      .onClick((): void => { this.selectedIndex = index; })
  }

  build() {
    Column({ space: 14 }) {
      Column({ space: 7 }) {
        Text(this.params.title).fontSize(22).fontWeight(FontWeight.Bold)
          .fontColor(AppTheme.text('#172033')).width('100%')
        Text(this.params.description).fontSize(13).fontColor(AppTheme.text('#747B87')).width('100%')
      }.width('100%').alignItems(HorizontalAlign.Start)
      List({ space: 10 }) {
        ForEach(this.params.options, (option: CodexSelectionOption, index: number) => {
          ListItem() { this.OptionRow(option, index) }
        }, (option: CodexSelectionOption) => option.id)
      }.width('100%').layoutWeight(1).scrollBar(BarState.Auto).enabled(!this.loading)
      if (this.loading) {
        Row({ space: 8 }) {
          LoadingProgress().width(18).height(18).color(AppTheme.text('#5968FF'))
          Text('正在连接电脑，读取项目…').fontSize(13).fontColor(AppTheme.text('#475467'))
        }.width('100%')
      } else if (this.loadError) {
        Text(this.loadError).fontSize(13).fontColor(AppTheme.text('#B94D4D')).maxLines(2).width('100%')
      } else {
        Text('上下滑动列表 · 左右滑动查看完整名称').fontSize(11).fontColor(AppTheme.text('#747B87')).width('100%')
      }
      Row({ space: 12 }) {
        Button('取消').fontSize(15).height(44).layoutWeight(1)
          .backgroundColor(AppTheme.background('#F0F2F6')).fontColor(AppTheme.text('#475467'))
          .onClick((): void => { this.params.onFinish(-1); })
        Button(this.loading ? '连接中' : this.loadError ? '重试' : '继续').fontSize(15).height(44).layoutWeight(1)
          .enabled(this.selectedIndex >= 0 && !this.loading)
          .backgroundColor(AppTheme.filledBackground(this.selectedIndex >= 0 ? '#5968FF' : '#A0A6B2'))
          .fontColor(AppTheme.text(Color.White))
          .onClick((): void => { this.continueSelection(); })
      }.width('100%')
    }.width('92%').height(this.params.options.length > 3 ? '72%' : this.params.options.length * 90 + 196)
      .constraintSize({ maxWidth: 440, maxHeight: '82%' }).padding(20)
      .alignItems(HorizontalAlign.Start).backgroundColor(AppTheme.background(Color.White)).borderRadius(26)
  }
}

@Builder
function codexSelectionBuilder(params: CodexSelectionParams) {
  CodexSelectionContent({ params: params })
}

export async function showCodexSelectionDialog(uiContext: UIContext, title: string, description: string,
  options: CodexSelectionOption[], folder: boolean = false, loadProjects?: (index: number) => Promise<void>): Promise<number | null> {
  if (options.length === 0) { throw new Error('没有可选项目'); }
  const params = new CodexSelectionParams();
  params.title = title; params.description = description; params.options = options; params.folder = folder; params.loadProjects = loadProjects;
  const content = new ComponentContent(uiContext, wrapBuilder(codexSelectionBuilder), params);
  return await openCodexDialog(uiContext, params, content);
}

export async function openCodexDialog<T extends CodexDialogActions>(uiContext: UIContext, params: T,
  content: ComponentContent<T>): Promise<number | null> {
  let selectedIndex: number = -1;
  let closing: boolean = false;
  let resolveDismissal: (value: number | null) => void = (_value: number | null): void => {};
  const disappeared = new Promise<number | null>((resolve): void => { resolveDismissal = resolve; });
  params.onFinish = (index: number): void => {
    if (closing) { return; }
    selectedIndex = index; closing = true;
    uiContext.getPromptAction().closeCustomDialog(content).catch((): void => {
      closing = false; selectedIndex = -1;
      showToastSafely('弹窗关闭失败，请重试');
    });
  };
  try {
    await uiContext.getPromptAction().openCustomDialog(content, {
      alignment: DialogAlignment.Center, autoCancel: true,
      onDidDisappear: (): void => { resolveDismissal(selectedIndex >= 0 ? selectedIndex : null); }
    });
    return await disappeared;
  } finally { content.dispose(); }
}

import { ComponentContent, UIContext } from '@kit.ArkUI';
import { AppTheme } from '../../utils/AppTheme';
import { CodexDelegationSettings, delegationModelSettings } from './CodexChatTypes';
import { CodexDialogActions, openCodexDialog } from './CodexSelectionDialog';
import { CodexModel } from './CodexTypes';

class DelegationParams extends CodexDialogActions {
  configuring: boolean = false;
  summary: string = '';
  models: CodexModel[] = [];
  settings: CodexDelegationSettings | null = null;
}

@Component
struct DelegationContent {
  params: DelegationParams = new DelegationParams();
  @State private modelIndex: number = 0;
  @State private effort: string = '';

  aboutToAppear(): void {
    this.chooseModel(Math.max(0, this.params.models.findIndex((model: CodexModel): boolean => model.isDefault === true)));
  }

  private chooseModel(index: number): void {
    const model = this.params.models[index];
    if (!model) { return; }
    this.modelIndex = index;
    this.effort = delegationModelSettings(model).effort;
  }

  private effortValues(): string[] {
    return [''].concat((this.params.models[this.modelIndex].supportedReasoningEfforts || []).map(item => item.reasoningEffort)
      .filter((value: string): boolean => value.length > 0));
  }

  @Builder private Setting(label: string, options: string[], index: number, choose: (selected: number) => void) {
    Row({ space: 8 }) {
      Text(label).fontSize(14).fontColor(AppTheme.text('#172033')).width(66)
      Select(options.map((text: string): SelectOption => ({ value: text })))
        .selected(index).value(options[index]).layoutWeight(1).height(44)
        .font({ size: 14 }).fontColor(AppTheme.text('#172033')).backgroundColor(AppTheme.inputBackground())
        .menuBackgroundColor(AppTheme.background('#FFFFFF')).optionFontColor(AppTheme.text('#172033'))
        .selectedOptionFontColor(AppTheme.text('#5968FF')).enabled(options.length > 1)
        .onSelect((selected: number): void => { if (selected >= 0 && selected < options.length) { choose(selected); } })
    }.width('100%')
  }

  build() {
    Column({ space: 14 }) {
      Text(this.params.configuring ? '默认 Codex 配置' : '委托 Codex').fontSize(22).fontWeight(FontWeight.Bold).fontColor(AppTheme.text('#172033')).width('100%')
      if (this.params.configuring) {
        Text(this.params.summary).fontSize(14).fontColor(AppTheme.text('#475467')).maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      } else {
        Scroll() {
          Text(this.params.summary).fontSize(14).lineHeight(21).fontColor(AppTheme.text('#475467')).width('100%')
        }.layoutWeight(1).width('100%').align(Alignment.TopStart).scrollBar(BarState.Auto)
      }
      this.Setting('模型', this.params.models.map((model: CodexModel): string => model.displayName || model.model || model.id),
        this.modelIndex, (index: number): void => { this.chooseModel(index); })
      this.Setting('思考强度', this.effortValues().map((value: string): string => value || '模型默认'),
        this.effortValues().indexOf(this.effort), (index: number): void => { this.effort = this.effortValues()[index]; })
      Row({ space: 12 }) {
        Button('取消').height(44).layoutWeight(1).fontColor(AppTheme.text('#475467')).backgroundColor(AppTheme.background('#F0F2F6'))
          .onClick((): void => { this.params.onFinish(-1); })
        Button(this.params.configuring ? '保存默认配置' : '开始委托').height(44).layoutWeight(1).fontColor(AppTheme.text(Color.White)).backgroundColor(AppTheme.filledBackground('#5968FF'))
          .onClick((): void => {
            const model = this.params.models[this.modelIndex];
            this.params.settings = { model: model.model || model.id, effort: this.effort };
            this.params.onFinish(this.modelIndex);
          })
      }.width('100%')
    }.width('92%').height(this.params.configuring ? 'auto' : '72%').constraintSize({ maxWidth: 440, maxHeight: 560 }).padding(20)
      .alignItems(HorizontalAlign.Start).backgroundColor(AppTheme.background(Color.White)).borderRadius(26)
  }
}

@Builder
function delegationBuilder(params: DelegationParams) {
  DelegationContent({ params: params })
}

export async function confirmCodexDelegation(uiContext: UIContext, summary: string,
  models: CodexModel[], configuring: boolean = false): Promise<CodexDelegationSettings | null> {
  if (!models.length) { throw new Error('电脑端尚未提供可用的 Codex 模型'); }
  const params = new DelegationParams();
  params.configuring = configuring; params.summary = summary; params.models = models;
  const content = new ComponentContent(uiContext, wrapBuilder(delegationBuilder), params);
  const selected = await openCodexDialog(uiContext, params, content);
  return selected === null ? null : params.settings;
}

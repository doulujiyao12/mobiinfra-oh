import { fileUri } from '@kit.CoreFileKit';
import { DailyContent, DailyKind, DailySection, dailyKindTitle } from './DailyIssueContent';
import { DailyLinkPreview } from './DailyLinkPreview';

export function issueTint(kind: DailyKind): Resource {
  if (kind === 'reminder') { return $r('app.color.ui_soft_gold'); }
  if (kind === 'report') { return $r('app.color.ui_soft_green'); }
  if (kind === 'discovery') { return $r('app.color.ui_soft_cyan'); }
  if (kind === 'plan') { return $r('app.color.ui_soft_blue'); }
  return $r('app.color.ui_soft_purple');
}

export function issueInk(kind: DailyKind): Resource {
  if (kind === 'reminder') { return $r('app.color.ui_accent_gold'); }
  if (kind === 'report') { return $r('app.color.ui_accent_green'); }
  if (kind === 'discovery') { return $r('app.color.ui_accent_cyan'); }
  if (kind === 'plan') { return $r('app.color.ui_accent_blue'); }
  return $r('app.color.ui_accent_purple');
}

export function issueDate(day: string): string {
  return Number(day.slice(5, 7)) + '月' + Number(day.slice(8, 10)) + '日';
}

@Component
export struct DailyComicPanel {
  @Prop index: number = 0;
  @Prop caption: string = '';
  @Prop line: string = '';

  private sky(): Resource {
    const colors: Resource[] = [$r('app.color.ui_soft_gold'), $r('app.color.ui_soft_cyan'),
      $r('app.color.ui_soft_pink'), $r('app.color.ui_soft_purple')];
    return colors[this.index % colors.length];
  }
  @Builder private Character() {
    Image(this.index % 2 === 0 ? $r('app.media.collection_secretary') : $r('app.media.clawmate_secretary'))
      .objectFit(ImageFit.Contain).width(90).height(102)
      .rotate({ angle: this.index % 2 === 0 ? -5 : 5 }).draggable(false).accessibilityLevel('no')
  }
  @Builder private Bubble() {
    Column({ space: 5 }) {
      if (this.caption) {
        Text(this.caption).fontSize(16).fontWeight(FontWeight.Medium).fontColor($r('app.color.ui_text_primary'))
          .maxLines(5).textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      Text(this.line).fontSize(15).lineHeight(23).fontColor($r('app.color.ui_text_primary')).copyOption(CopyOptions.LocalDevice)
    }.layoutWeight(1).alignItems(HorizontalAlign.Start).padding(13)
      .backgroundColor($r('app.color.ui_surface')).borderRadius({
        topLeft: 17, topRight: 17, bottomLeft: this.index % 2 === 0 ? 3 : 17, bottomRight: this.index % 2 === 0 ? 17 : 3 })
  }
  build() {
    Row({ space: 10 }) {
      if (this.index % 2 === 0) { this.Character() }
      this.Bubble()
      if (this.index % 2 !== 0) { this.Character() }
    }.width('100%').padding(18).alignItems(VerticalAlign.Bottom)
      .linearGradient({ angle: 115, colors: [[this.sky(), 0], [$r('app.color.ui_soft_purple'), 1]] })
      .borderRadius(18)
  }
}

@Component
export struct DailyIssueCard {
  @Require @Prop content: DailyContent = { kind: 'reminder', title: '', lead: '', sections: [], draft: '', sourceIds: [] };
  @Prop day: string = '';
  @Prop cover: string = '';
  @Prop checked: number[] = [];
  @Prop deliveryStatus: string = '';
  onLink: (url: string) => void = (_url: string): void => {};
  onRead: () => void = (): void => {};
  onDone: () => void = (): void => {};

  @Builder private Label() {
    Row({ space: 8 }) {
      Text(dailyKindTitle(this.content.kind)).fontSize(13).fontColor(issueInk(this.content.kind))
      Text(issueDate(this.day)).fontSize(13).fontColor($r('app.color.ui_text_muted')).layoutWeight(1)
      if (this.content.kind !== 'reminder' || this.deliveryStatus) {
        SymbolGlyph($r('sys.symbol.chevron_right')).fontSize(12).fontWeight(FontWeight.Regular)
          .fontColor([$r('app.color.ui_text_muted')]).accessibilityLevel('no')
      }
    }.width('100%')
  }

  @Builder private Story() {
    Column({ space: 8 }) {
      this.Label()
      Text(this.content.title).fontSize(this.content.kind === 'report' ? 21 : 19).lineHeight(28)
        .fontFamily(this.content.kind === 'report' ? 'serif' : 'sans-serif').fontWeight(FontWeight.Regular)
        .fontColor($r('app.color.ui_text_primary')).maxLines(3).textOverflow({ overflow: TextOverflow.Ellipsis })
      if (this.content.kind === 'reminder' && this.content.when) {
        Text(this.content.when).fontSize(14).fontColor(issueInk('reminder'))
      } else if (this.content.kind === 'report' && this.content.lead) {
        Text(this.content.lead).fontSize(15).lineHeight(23).fontColor($r('app.color.ui_text_secondary'))
          .maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis })
      } else if (this.content.kind === 'plan' && this.content.sections.length) {
        Row({ space: 10 }) {
          Text(this.checked.length + ' / ' + this.content.sections.length)
            .fontSize(14).fontColor(issueInk('plan'))
          Text(this.content.sections.find((_part: DailySection, index: number) => !this.checked.includes(index))?.title || '步骤已完成')
            .fontSize(14).lineHeight(21).fontColor($r('app.color.ui_text_secondary')).layoutWeight(1)
            .maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis })
        }.width('100%')
      } else if (this.content.kind === 'comic') {
        if (this.cover) {
          Image(fileUri.getUriFromPath(this.cover)).width('100%').height(154).objectFit(ImageFit.Cover)
            .borderRadius(8).draggable(false)
        } else {
          Row({ space: 12 }) {
            Image($r('app.media.collection_secretary')).width(46).height(52).objectFit(ImageFit.Contain)
              .draggable(false).accessibilityLevel('no')
            Text(this.content.sections[0]?.title || this.content.lead).fontSize(15).lineHeight(22)
              .fontColor($r('app.color.ui_text_secondary')).layoutWeight(1).maxLines(2)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
          }.width('100%')
        }
      }
      if (this.deliveryStatus) {
        Text(this.deliveryStatus).fontSize(13).fontColor($r('app.color.ui_text_secondary'))
      }
    }.width('100%').alignItems(HorizontalAlign.Start)
  }

  build() {
    Column() {
      if (this.content.kind === 'reminder' && !this.deliveryStatus) {
        Row({ space: 10 }) {
          Column() {
            this.Story()
          }.alignItems(HorizontalAlign.Start).layoutWeight(1).accessibilityGroup(true).onClick(this.onRead)
          Button('完成', { type: ButtonType.Normal }).height(44).constraintSize({ minWidth: 48 })
            .padding({ left: 6, right: 6 }).fontSize(14).fontWeight(FontWeight.Regular)
            .fontColor(issueInk('reminder')).backgroundColor(Color.Transparent)
            .accessibilityText('标记完成并归档').onClick(this.onDone)
        }.width('100%').padding({ left: 18, right: 12, top: 16, bottom: 16 })
      } else {
        Column() {
          this.Story()
        }.width('100%').padding({ left: 18, right: 18, top: 16, bottom: 16 }).accessibilityGroup(true).onClick(this.onRead)
      }
      if (this.content.kind === 'discovery' && this.content.links?.length) {
        Column() {
          DailyLinkPreview({ link: this.content.links[0], localCover: this.cover })
        }.width('100%').padding({ left: 18, right: 18, bottom: 16 }).accessibilityGroup(true)
          .accessibilityText('打开网页，' + this.content.links[0].title)
          .onClick((): void => { const link = this.content.links?.[0]; if (link) { this.onLink(link.url); } })
      }
    }.width('100%').alignItems(HorizontalAlign.Start).backgroundColor($r('app.color.ui_surface'))
      .borderRadius(16).clip(true)
  }
}

import { fileUri } from '@kit.CoreFileKit';
import { DailyLink, dailyLinkHost } from './DailyIssueLinks';

@Component
export struct DailyLinkPreview {
  @Require @Prop link: DailyLink = { url: '', title: '', description: '', type: 'article', imageUrl: '' };
  @Prop localCover: string = '';
  @State private failedLocal: string = '';
  @State private failedImage: string = '';

  private typeLabel(): string {
    if (this.link.type === 'product') { return '商品'; }
    return this.link.type === 'video' ? '视频' : '阅读';
  }

  @Builder private Thumbnail() {
    Stack() {
      SymbolGlyph(this.link.type === 'video' ? $r('sys.symbol.play_square') :
        this.link.type === 'product' ? $r('sys.symbol.bag') : $r('sys.symbol.doc_text'))
        .fontSize(29).fontWeight(FontWeight.Regular).fontColor([$r('app.color.ui_text_secondary')])
      if (this.localCover && this.failedLocal !== this.localCover) {
        Image(fileUri.getUriFromPath(this.localCover)).objectFit(ImageFit.Cover).width('100%').height('100%')
          .draggable(false).onError((): void => { this.failedLocal = this.localCover; })
      } else if (this.link.imageUrl && this.failedImage !== this.link.imageUrl) {
        Image(this.link.imageUrl).objectFit(ImageFit.Cover).width('100%').height('100%').draggable(false)
          .onError((): void => { this.failedImage = this.link.imageUrl; })
      }
    }.width(78).height(88).borderRadius(10).clip(true).accessibilityLevel('no')
      .backgroundColor(this.link.type === 'product' ? $r('app.color.ui_soft_gold') :
        this.link.type === 'video' ? $r('app.color.ui_soft_blue') : $r('app.color.ui_soft_green'))
  }

  build() {
    Row({ space: 12 }) {
      this.Thumbnail()
      Column({ space: 4 }) {
        Row({ space: 4 }) {
          Text(this.typeLabel() + ' · ' + dailyLinkHost(this.link)).fontSize(12).fontColor($r('app.color.ui_text_secondary'))
            .layoutWeight(1).maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          SymbolGlyph($r('sys.symbol.arrow_up_right')).fontSize(11).fontWeight(FontWeight.Regular)
            .fontColor([$r('app.color.ui_text_secondary')]).accessibilityLevel('no')
        }.width('100%')
        Text(this.link.title).fontSize(16).lineHeight(23).fontWeight(FontWeight.Medium)
          .fontColor($r('app.color.ui_text_primary')).maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis })
        if (this.link.description) {
          Text(this.link.description).fontSize(14).lineHeight(20).fontColor($r('app.color.ui_text_secondary'))
            .maxLines(3).textOverflow({ overflow: TextOverflow.Ellipsis })
        }
      }.alignItems(HorizontalAlign.Start).layoutWeight(1)
    }.width('100%')
  }
}

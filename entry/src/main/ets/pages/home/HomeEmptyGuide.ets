export type HomeGuidePlace = 'mail' | 'calendar' | 'recording' | 'review';

@Component
export struct HomeEmptyGuide {
  onOpen: (place: HomeGuidePlace) => void = (): void => {};
  @State private suggestion: number = -1;
  @State private pressed: number = -1;
  private replies: string[] = ['一起看看邮箱吧', '翻翻接下来的安排', '把此刻的声音留下', '去回顾今天吧'];

  private focusIndex(): number { return this.pressed >= 0 ? this.pressed : this.suggestion; }

  @Builder private Link(place: HomeGuidePlace, index: number, title: string, icon: Resource, x: string, y: number) {
    Button({ type: ButtonType.Normal, stateEffect: false }) {
      Column({ space: 5 }) {
        Image(icon).width(21).height(21).fillColor($r('app.color.ui_accent_purple'))
          .rotate({ angle: index % 2 === 0 ? -8 : 6 })
        Text(title).fontSize(14).maxLines(2).textAlign(TextAlign.Center)
          .fontColor(this.focusIndex() === index ? $r('app.color.ui_accent_purple') : $r('app.color.ui_text_primary'))
      }
    }.width(100).height(60).padding(0).backgroundColor(Color.Transparent)
      .position({ x: x, y: y }).markAnchor({ x: 50, y: 30 })
      .translate({ y: this.focusIndex() === index ? -4 : 0 }).animation({ duration: 180 })
      .accessibilityText(title)
      .onTouch((event: TouchEvent): void => {
        if (event.type === TouchType.Down) { this.pressed = index; }
        if (event.type === TouchType.Up || event.type === TouchType.Cancel) { this.pressed = -1; }
      })
      .onClick((): void => { this.onOpen(place); })
  }

  build() {
    Stack({ alignContent: Alignment.Center }) {
      Shape() {
        Path().commands('M 77 57 Q 116 53 143 98 M 191 107 Q 223 68 260 72 M 155 153 Q 127 198 90 202 M 191 145 Q 231 178 261 173')
          .fill(Color.Transparent).stroke($r('app.color.ui_soft_purple')).strokeWidth(1.5).strokeDashArray([2, 6])
      }.viewPort({ x: 0, y: 0, width: 340, height: 250 }).width('100%').height(250)
        .accessibilityLevel('no').hitTestBehavior(HitTestMode.None)
      this.Link('mail', 0, '带我看邮箱', $r('app.media.source_mail'), '21%', 45)
      this.Link('calendar', 1, '带我看日历', $r('app.media.source_calendar'), '79%', 65)
      this.Link('recording', 2, '带我去录音', $r('app.media.source_recording'), '23%', 207)
      this.Link('review', 3, '回顾我的一天', $r('app.media.tab_task'), '78%', 183)
      Column({ space: 2 }) {
        Button({ type: ButtonType.Normal, stateEffect: false }) {
          Image($r('app.media.collection_secretary')).width(48).height(48).objectFit(ImageFit.Contain)
            .rotate({ angle: this.focusIndex() < 0 ? 0 : (this.focusIndex() % 2 === 0 ? -9 : 9) })
            .animation({ duration: 180 })
        }.width(52).height(52).padding(0).backgroundColor(Color.Transparent)
          .accessibilityText('让小 C 推荐一个去处')
          .onClick((): void => { this.suggestion = (this.suggestion + 1) % this.replies.length; })
        Text(this.focusIndex() < 0 ? '点点小 C，去哪儿？' : this.replies[this.focusIndex()])
          .fontSize(12).fontColor($r('app.color.ui_text_secondary')).textAlign(TextAlign.Center)
      }
    }.width('100%').constraintSize({ maxWidth: 440 }).height(250).alignSelf(ItemAlign.Center)
  }
}

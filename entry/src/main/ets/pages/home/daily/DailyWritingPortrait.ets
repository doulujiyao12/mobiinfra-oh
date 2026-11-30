// The pivot sits at the notebook so the pencil dips towards the page.
@Component
export struct DailyWritingPortrait {
  @Prop @Watch('updateMotion') working: boolean = false;
  @State private writing: boolean = false;
  private visible: boolean = false;

  private updateMotion(): void {
    const play = this.working && this.visible;
    if (this.writing === play) { return; }
    this.getUIContext().animateTo({
      duration: play ? 950 : 0, iterations: play ? -1 : 1,
      playMode: PlayMode.Alternate, curve: Curve.EaseInOut
    }, (): void => { this.writing = play; });
  }

  build() {
    Image($r('app.media.collection_secretary')).width(100).height(110).objectFit(ImageFit.Contain)
      .rotate({ angle: this.writing ? -2.2 : 0, centerX: '44%', centerY: '72%' })
      .translate({ y: this.writing ? 1.5 : 0 }).draggable(false).accessibilityLevel('no')
      .onVisibleAreaChange([0], (visible: boolean): void => {
        this.visible = visible;
        this.updateMotion();
      })
  }
}

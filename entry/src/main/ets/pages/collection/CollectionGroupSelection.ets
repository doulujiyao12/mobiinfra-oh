import { CollectionGroupViewModel } from '../../datamanager/DataManagerTypes';

// Only the selected snapshot crosses the page transition. Router parameters stay small and restorable.
export class CollectionGroupSelection {
  private static tabIndex: number = -1;
  private static group: CollectionGroupViewModel | null = null;

  static prepare(tabIndex: number, group: CollectionGroupViewModel): void {
    CollectionGroupSelection.tabIndex = tabIndex;
    CollectionGroupSelection.group = group;
  }

  static take(tabIndex: number, groupId: string): CollectionGroupViewModel | null {
    const group = CollectionGroupSelection.group;
    if (tabIndex !== CollectionGroupSelection.tabIndex || !group || group.id !== groupId) { return null; }
    CollectionGroupSelection.group = null;
    return group;
  }
}

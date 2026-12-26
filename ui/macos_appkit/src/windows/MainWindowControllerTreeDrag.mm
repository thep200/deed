#import "windows/MainWindowControllerPrivate.h"

@implementation MainWindowController (TreeDrag)

// Drag-and-drop: move request/folder into a folder.
- (id<NSPasteboardWriting>)outlineView:(NSOutlineView *)ov pasteboardWriterForItem:(id)item {
    TreeItem *t = item;
    if (t.relPath.length == 0) return nil;
    NSPasteboardItem *pb = [[NSPasteboardItem alloc] init];
    [pb setString:t.relPath forType:kTreeDragType];
    return pb;
}
// Session teardown — fires however the drag ends (dropped, cancelled, released outside the window),
// so the indicator can never be left behind.
- (void)outlineView:(NSOutlineView *)ov draggingSession:(NSDraggingSession *)session
       endedAtPoint:(NSPoint)pt operation:(NSDragOperation)op {
    [(DeedOutlineView *)ov hideDropFeedback];
}

// Collect the relPaths being dragged (used to reject dropping a folder into its own subtree).
- (NSArray<NSString *> *)draggedRelPathsFrom:(id<NSDraggingInfo>)info {
    NSMutableArray<NSString *> *out = [NSMutableArray array];
    for (NSPasteboardItem *pb in [[info draggingPasteboard] pasteboardItems]) {
        NSString *src = [pb stringForType:kTreeDragType];
        if (src.length) [out addObject:src];
    }
    return out;
}
// YES if destFolder is the dragged folder itself or lives inside it.
- (BOOL)dropTarget:(NSString *)destFolder isInsideAnyOf:(NSArray<NSString *> *)sources {
    for (NSString *src in sources) {
        if ([destFolder isEqualToString:src]) return YES;
        if ([destFolder hasPrefix:[src stringByAppendingString:@"/"]]) return YES;
    }
    return NO;
}

// Parent folder item of a relPath (nil = root level), among LOADED items.
- (TreeItem *)parentFolderItemOf:(NSString *)rel {
    NSString *parentRel = [rel stringByDeletingLastPathComponent];
    return parentRel.length ? [self loadedFolderItemForRel:parentRel] : nil;
}

// Share of a folder row's height, at each end, that means "insert here" instead of "drop inside".
static const CGFloat kFolderInsertBand = 0.3;

- (NSDragOperation)outlineView:(NSOutlineView *)ov validateDrop:(id<NSDraggingInfo>)info
                   proposedItem:(id)item proposedChildIndex:(NSInteger)idx {
    DeedOutlineView *dov = (DeedOutlineView *)ov;
    TreeItem *t = item;
    // Empty area below the last row: AppKit proposes the outline view itself, which has no row to draw
    // feedback on. Read it as "append at the root level" so the drop shows a bar like any other.
    if (!t && idx == NSOutlineViewDropOnItemIndex) idx = (NSInteger)_roots.count;
    // AppKit proposes the hovered row as the drop PARENT across most of its height, leaving only a
    // hairline between rows to insert at ("first drag does nothing"). Map the row explicitly: a request
    // holds nothing so it splits at the midline; a folder keeps a middle band meaning "drop inside".
    if (t && idx == NSOutlineViewDropOnItemIndex) {
        CGFloat f = [dov rowFractionAtPoint:[ov convertPoint:[info draggingLocation] fromView:nil]];
        if (f < 0) { [dov hideDropFeedback]; return NSDragOperationNone; }
        CGFloat band = t.isFolder ? kFolderInsertBand : 0.5;   // a request has no middle band to keep
        // An EXPANDED folder gives up its lower band: the slot after it sits below its whole subtree,
        // so the bar would land nowhere near the cursor. Its body still means "drop inside".
        BOOL after = f > 1 - band && (!t.isFolder || ![ov isItemExpanded:t]);
        if (f <= band || after) {
            TreeItem *parent = [self parentFolderItemOf:t.relPath];
            NSArray<TreeItem *> *sibs = parent ? parent.children : _roots;
            NSInteger at = [sibs indexOfObject:t];
            if (at == NSNotFound) { [dov hideDropFeedback]; return NSDragOperationNone; }
            item = parent;
            t = parent;
            idx = at + (after ? 1 : 0);
        }
    }
    NSString *destRel = t ? t.relPath : @"";
    if ([self dropTarget:destRel isInsideAnyOf:[self draggedRelPathsFrom:info]]) {
        [dov hideDropFeedback];   // folder into itself / its own subtree
        return NSDragOperationNone;
    }
    if (idx == NSOutlineViewDropOnItemIndex) {      // hovering the folder body -> drop inside it
        [ov setDropItem:item dropChildIndex:NSOutlineViewDropOnItemIndex];
        [dov showDropOnRow:[ov rowForItem:item]];
        return NSDragOperationMove;
    }
    // Between two rows -> reorder at that exact slot.
    [ov setDropItem:item dropChildIndex:idx];
    NSInteger level = item ? [ov levelForItem:item] + 1 : 0;
    NSInteger slotRow = item ? [ov rowForItem:item] + 1 : 0;   // first child row of `item`
    for (NSInteger i = 0; i < idx; ++i) {                       // skip preceding siblings + subtrees
        if (slotRow >= ov.numberOfRows) break;
        id child = [ov itemAtRow:slotRow];
        slotRow += 1 + (child ? [self visibleDescendantCountOf:child in:ov] : 0);
    }
    [dov showDropInsertAtRow:slotRow level:level];
    return NSDragOperationMove;
}

// Rows occupied by an item's expanded descendants (0 when collapsed / not a folder).
- (NSInteger)visibleDescendantCountOf:(id)item in:(NSOutlineView *)ov {
    TreeItem *t = item;
    if (!t.isFolder || ![ov isItemExpanded:t]) return 0;
    NSInteger n = 0;
    for (TreeItem *c in t.children) n += 1 + [self visibleDescendantCountOf:c in:ov];
    return n;
}
// Direct folder children of a level as currently LOADED ("" = root); empty when the level is closed.
- (NSArray<NSString *> *)folderRelsInLoadedLevel:(NSString *)levelRel {
    NSArray<TreeItem *> *items = _roots;
    if (levelRel.length) {
        TreeItem *f = [self loadedFolderItemForRel:levelRel];
        if (!f || !f.childrenLoaded) return @[];
        items = f.children;
    }
    NSMutableArray<NSString *> *out = [NSMutableArray array];
    for (TreeItem *t in items)
        if (t.isFolder && t.relPath.length) [out addObject:t.relPath];
    return out;
}

// The name after the order-key prefix — the only part of a filename that re-keying leaves alone.
static NSString *TreeRestOfRel(NSString *rel) {
    return N(core::splitOrderPrefix(S([rel lastPathComponent])).rest);
}

// A first drop into a level that had no order keys re-keys every sibling, so folder relPaths change
// under us. Match old to new by that stable part so open folders do not snap shut.
- (void)remapExpandedFolders:(NSArray<NSString *> *)oldRels inLevel:(NSString *)levelRel {
    if (!oldRels.count || !_apiClient) return;
    NSMutableDictionary<NSString *, NSString *> *byRest = [NSMutableDictionary dictionary];
    try {
        for (const auto &n : _apiClient->collection().scanLevel(S(levelRel)))
            if (n.isFolder) byRest[TreeRestOfRel(N(n.relPath))] = N(n.relPath);
    } catch (const std::exception &e) { [self toastWarn:N(e.what())]; return; }
    for (NSString *oldRel in oldRels) {
        NSString *fresh = byRest[TreeRestOfRel(oldRel)];
        if (fresh && ![fresh isEqualToString:oldRel]) [self remapExpandedFoldersFrom:oldRel to:fresh];
    }
}

// Display slot of a relPath inside its level; -1 when it is no longer there.
- (NSInteger)levelIndexOfRel:(NSString *)rel inLevel:(NSString *)levelRel {
    if (!_apiClient) return -1;
    NSInteger i = 0;
    try {
        for (const auto &n : _apiClient->collection().scanLevel(S(levelRel))) {
            if ([N(n.relPath) isEqualToString:rel]) return i;
            ++i;
        }
    } catch (const std::exception &) {}
    return -1;
}

- (BOOL)outlineView:(NSOutlineView *)ov acceptDrop:(id<NSDraggingInfo>)info item:(id)item childIndex:(NSInteger)idx {
    [(DeedOutlineView *)ov hideDropFeedback];
    if (!_apiClient) return NO;
    TreeItem *dest = item;
    std::string destFolder = (dest && dest.isFolder) ? std::string(dest.relPath.UTF8String) : std::string();
    BOOL reordering = (idx != NSOutlineViewDropOnItemIndex);
    BOOL any = NO;
    NSString *lastRel = nil;                                   // reselect the drop result afterwards
    NSInteger slot = idx;                                      // insertion slot, advances per item
    NSMutableSet<NSString *> *affected = [NSMutableSet setWithObject:N(destFolder)];  // destination level
    NSArray<NSString *> *foldersBefore = [self folderRelsInLoadedLevel:N(destFolder)];
    for (NSPasteboardItem *pb in [[info draggingPasteboard] pasteboardItems]) {
        NSString *src = [pb stringForType:kTreeDragType];
        if (!src.length) continue;
        NSString *srcParent = [src stringByDeletingLastPathComponent];
        try {
            // Between rows -> reorder (keeps the slot); onto a folder -> plain move, appended at the end.
            std::string newRel = reordering
                                     ? _apiClient->collection().reorder(src.UTF8String, destFolder, (int)slot)
                                     : _apiClient->collection().move(src.UTF8String, destFolder);
            [self remapExpandedFoldersFrom:src to:N(newRel)];  // folder: keep open (no-op for files)
            [affected addObject:srcParent];                    // source level also changes
            lastRel = N(newRel);
            any = YES;
            // The level just changed, so the incoming slot is stale: put the next dragged item right
            // below this one instead of guessing from the pre-drop layout.
            if (reordering) slot = [self levelIndexOfRel:lastRel inLevel:N(destFolder)] + 1;
        } catch (const std::exception &e) { [self toastWarn:N(e.what())]; }
    }
    if (any) {
        [self remapExpandedFolders:foldersBefore inLevel:N(destFolder)];
        // A first drop into a never-ordered level keys the whole level, so the OPEN request may have
        // been renamed too — re-resolve it by id before anything writes to the old path.
        [self resyncCurrentRelById];
        for (NSString *p in affected) [self refreshTreeLevel:p];  // only the touched levels
        if (lastRel.length) [self reselectTreeByRel:lastRel];     // reloadData drops the selection
    }
    return any;
}

@end

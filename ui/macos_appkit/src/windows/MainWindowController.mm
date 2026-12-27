#import "windows/MainWindowControllerPrivate.h"

@implementation MainWindowController

#pragma mark Build

- (void)showWindow {
    DeedConfig *cfg = [DeedConfig shared];
    // Display font comes from Settings (app-support) — set BEFORE building widgets.
    BOOL cfgUnreadable = NO;   // config.json exists but did not parse: toasted once below, when the window is up
    { core::AppConfigStore a; a.setDefaults([self appDefaultsFromEnv]); core::AppConfig c = a.load();
      [OS9Theme setConfiguredFontName:N(c.fontName) size:c.fontSize];
      cfgUnreadable = a.unreadable(); }
    // Button style: new (btn-new.svg) by default, or classic (button.svg) via .env.
    [OS9Theme setButtonStyleName:[cfg stringFor:@"BUTTON_STYLE" def:@"new"]];
    NSRect frame = NSMakeRect(0, 0, [cfg floatFor:@"WINDOW_WIDTH" def:1134], [cfg floatFor:@"WINDOW_HEIGHT" def:736]);
    // Window corners (SQUARE_CORNERS): 0 = system titled window (OS-rounded), 1 = borderless SQUARE (OS9
    // default), 2 = borderless + PIXEL-rounded corners (retro, non-AA 9-slice mask). 1 and 2 share the
    // borderless OS9Window; 2 additionally applies _cornerMask after the content view is set (below).
    NSInteger corners = [cfg intFor:@"SQUARE_CORNERS" def:1];
    if (corners == 0) {
        _window = [[NSWindow alloc] initWithContentRect:frame
                                              styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                         NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable |
                                                         NSWindowStyleMaskFullSizeContentView)
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
        _window.titlebarAppearsTransparent = YES;
        _window.titleVisibility = NSWindowTitleHidden;
        [_window standardWindowButton:NSWindowCloseButton].hidden = YES;
        [_window standardWindowButton:NSWindowMiniaturizeButton].hidden = YES;
        [_window standardWindowButton:NSWindowZoomButton].hidden = YES;
    } else {
        // + Miniaturizable: allow minimizing into the Dock (genie) while staying borderless.
        _window = [[OS9Window alloc] initWithContentRect:frame
                                               styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskResizable |
                                                          NSWindowStyleMaskMiniaturizable)
                                                 backing:NSBackingStoreBuffered
                                                   defer:NO];
        if (corners == 2) _cornerRadiusPts = [cfg floatFor:@"CORNER_RADIUS_PX" def:6];
    }
    _window.movableByWindowBackground = NO;
    _window.releasedWhenClosed = NO;   // controller owns _window (ARC); don't let close auto-release it
    _window.delegate = self;
    _window.minSize = NSMakeSize([cfg floatFor:@"WINDOW_MIN_WIDTH" def:820], [cfg floatFor:@"WINDOW_MIN_HEIGHT" def:520]);
    // Bright platinum app -> force Aqua so text/fields aren't washed white by system Dark Mode.
    _window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameAqua];

    OS9BackgroundView *content = [[OS9BackgroundView alloc] initWithFrame:frame];
    _window.contentView = content;
    if (_cornerRadiusPts > 0) [self applyPixelCorners];   // SQUARE_CORNERS=2

    _treeW = [cfg floatFor:@"SIDEBAR_WIDTH" def:230];
    _reqW = 0; // computed on first relayout

    [self buildChrome];
    _mainPane = [[OS9BackgroundView alloc] initWithFrame:NSZeroRect];
    [content addSubview:_mainPane];
    _configPane = [[OS9BackgroundView alloc] initWithFrame:NSZeroRect];
    _configPane.hidden = YES;
    [content addSubview:_configPane];

    [self buildTree];
    [self buildEditors];
    [self buildStatusBar];
    [self buildToolbar];
    [self buildDividers];
    [self buildConfigPane];
    [self buildToast];

    [self setRequestType:core::domain::RequestType::Http];
    [self setHasRequest:NO];
    [self relayout];

    [_window center];
    [_window makeKeyAndOrderFront:nil];
    [self updateStatus:@""];
    if (cfgUnreadable) [self toastWarn:StrToastConfigUnreadable];
    [self restoreLastCollection];
}

// App-config defaults read from .env (DeedConfig). Used when config.json lacks a key,
// so users can tweak defaults via .env without editing code.
- (core::AppConfig)appDefaultsFromEnv {
    DeedConfig *dc = [DeedConfig shared];
    core::AppConfig d;
    d.fontName = S([dc stringFor:@"FONT_NAME" def:@""]);
    d.fontSize = (int)[dc intFor:@"FONT_SIZE" def:core::kDefaultFontSize];
    d.ramCacheSizeMb = (int)[dc intFor:@"RAM_CACHE_SIZE" def:core::kDefaultRamCacheSizeMb];
    d.diskCacheSizeMb = (int)[dc intFor:@"DISK_CACHE_SIZE" def:core::kDefaultDiskCacheSizeMb];
    return d;
}

// Reopen the most recent collection folder (saved in app-support). Skipped in test mode.
- (void)restoreLastCollection {
    if (getenv("APICLIENT_OPEN")) return; // test affordance opens its own folder
    core::AppConfigStore appCfg;           // default: ~/Library/Application Support/deed/config.json
    appCfg.setDefaults([self appDefaultsFromEnv]);
    std::string last = appCfg.load().lastCollectionRoot;
    if (last.empty()) return;
    NSString *p = N(last);
    BOOL isDir = NO;
    if ([[NSFileManager defaultManager] fileExistsAtPath:p isDirectory:&isDir] && isDir)
        [self openCollectionRoot:p];
}

- (void)buildChrome {
    _titleBar = [[OS9TitleBar alloc] initWithFrame:NSMakeRect(0, 0, 1040, 21)];
    _titleBar.title = @"";
    _titleBar.closeTarget = self;
    _titleBar.closeAction = @selector(closeWindow:);
    _titleBar.zoomTarget = self;
    _titleBar.zoomAction = @selector(zoomToggle:);
    _titleBar.collapseTarget = self;
    _titleBar.collapseAction = @selector(collapseToggle:);   // windowshade (borderless can't minimize)
    [_window.contentView addSubview:_titleBar];
}

- (void)buildToast { _toasts = [NSMutableArray array]; }

// Disable all macOS auto-input features on an NSTextView (including the field editor).
// Goal: prevent system autofill/spell/completion -> no helper subprocesses spawned.
- (void)disableAutoFeatures:(NSTextView *)tv {
    tv.continuousSpellCheckingEnabled = NO;
    tv.grammarCheckingEnabled = NO;
    tv.automaticSpellingCorrectionEnabled = NO;
    tv.automaticQuoteSubstitutionEnabled = NO;
    tv.automaticDashSubstitutionEnabled = NO;
    tv.automaticTextReplacementEnabled = NO;
    tv.automaticDataDetectionEnabled = NO;
    tv.automaticLinkDetectionEnabled = NO;
    if ([tv respondsToSelector:@selector(setAutomaticTextCompletionEnabled:)])
        tv.automaticTextCompletionEnabled = NO;   // macOS 10.12.2+
}

// NSTextFields use the window's SHARED field editor. Returns a field editor with all
// auto-features disabled -> applies to EVERY text field (URL, env, settings) in the window.
- (id)windowWillReturnFieldEditor:(NSWindow *)sender toObject:(id)client {
    if (!_fieldEditor) {
        _fieldEditor = [[NSTextView alloc] initWithFrame:NSZeroRect];
        _fieldEditor.fieldEditor = YES;
        [self disableAutoFeatures:_fieldEditor];
    }
    return _fieldEditor;
}

- (void)styleScroller:(NSScrollView *)sc {
    // OVERLAY: hidden, shown only on scroll events then auto-hides. OS9Scroller always draws a
    // FULL-WIDTH thumb (not hover-dependent), so it never goes "thin -> swells on hover".
    sc.scrollerStyle = NSScrollerStyleOverlay;
    sc.autohidesScrollers = YES;
    sc.scrollerKnobStyle = NSScrollerKnobStyleDefault;
    sc.hasVerticalScroller = YES;
    sc.verticalScroller = [[OS9Scroller alloc] initWithFrame:NSMakeRect(0, 0, 16, 100)];
    if (sc.hasHorizontalScroller)
        sc.horizontalScroller = [[OS9Scroller alloc] initWithFrame:NSMakeRect(0, 0, 100, 16)];
}

- (void)buildTree {
    _openButton = [[OS9BevelButton alloc] initWithTitle:StrOpenFolder target:self action:@selector(openFolder:)];
    [_mainPane addSubview:_openButton];   // centered path label (default)

    _treeInset = [[OS9SerratedInset alloc] initWithFrame:NSZeroRect];
    [_mainPane addSubview:_treeInset];
    _treeScroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
    _treeScroll.hasVerticalScroller = YES;
    _treeScroll.borderType = NSNoBorder;        // serrated border drawn by OS9SerratedInset
    [self styleScroller:_treeScroll];
    _treeScroll.backgroundColor = [NSColor whiteColor];

    _tree = [[DeedOutlineView alloc] initWithFrame:NSZeroRect];
    NSTableColumn *col = [[NSTableColumn alloc] initWithIdentifier:@"name"];
    col.width = 200;
    [_tree addTableColumn:col];
    _tree.outlineTableColumn = col;
    _tree.headerView = nil;
    _tree.rowHeight = 20;                  // room for 16px icon + row separator line
    _tree.indentationPerLevel = 14;        // one gutter indent per level -> child triangle under parent label
    _tree.allowsMultipleSelection = YES;   // multi-select to delete at once
    // DISABLE default blue highlight -> draw a light GRAY background ourselves (row view below).
    _tree.selectionHighlightStyle = NSTableViewSelectionHighlightStyleNone;
    _tree.dataSource = self;
    _tree.delegate = self;
    _tree.target = self;
    _tree.action = @selector(treeClicked:);          // click folder -> fold/unfold
    _tree.doubleAction = @selector(treeDoubleClicked:); // dbl: empty area -> new HTTP; on a row -> rename
    _expandedFolders = [NSMutableSet set];
    _tree.backgroundColor = [NSColor whiteColor];
    [_tree registerForDraggedTypes:@[ kTreeDragType ]];
    // Platinum feedback is drawn by DeedOutlineView; drop AppKit's blue Aqua insertion line.
    _tree.draggingDestinationFeedbackStyle = NSTableViewDraggingDestinationFeedbackStyleNone; // drag-and-drop move
    __weak MainWindowController *weakSelf = self;
    _tree.contextHandler = ^(NSInteger row, NSPoint pt) { [weakSelf showContextMenuForRow:row atWindowPoint:pt]; };
    _treeScroll.documentView = _tree;
    [_treeInset addSubview:_treeScroll];
    _roots = [NSMutableArray array];
}

- (void)buildEditors {
    // (3) request: editable Scintilla editor. No need to stash on every keystroke:
    // stashActiveReqBuffer runs at EVERY buffer-read point (tab switch / send / mode change),
    // so the current tab's buffer is always up to date before use (avoids O(n) copy per key).
    _reqInset = [[OS9SerratedInset alloc] initWithFrame:NSZeroRect];
    [_mainPane addSubview:_reqInset];
    _reqText = [[SciTextView alloc] initEditable:YES];
    [_reqInset addSubview:_reqText];
    _reqBuffers = [NSMutableArray array];
    _reqTabButtons = [NSMutableArray array];

    // (4) response: read-only Scintilla editor.
    _respInset = [[OS9SerratedInset alloc] initWithFrame:NSZeroRect];
    [_mainPane addSubview:_respInset];
    _respText = [[SciTextView alloc] initEditable:NO];
    [_respInset addSubview:_respText];
    _respBuffers = [NSMutableArray array];
    _respTabButtons = [NSMutableArray array];
    _prettyMode = 0;
}

// Label + body transform per the pretty button's current mode.
- (NSString *)prettyTitle { return @[ StrViewPretty, StrViewRaw, StrViewEncode, StrViewDecode ][_prettyMode]; }
- (NSString *)applyView:(const std::string &)body { return [self applyView:body mode:_prettyMode]; }
// Transform body per an explicit `mode` (reads NO ivars) -> safe to call from a background thread.
- (NSString *)applyView:(const std::string &)body mode:(int)mode {
    switch (mode) {
        case 1: return N(core::serial::formatJson(body, false));
        case 2: return N(core::serial::jsonEncodeString(body));
        case 3: return N(core::serial::jsonDecodeString(body));
        default: return N(core::serial::formatJson(body, true));
    }
}

- (void)buildStatusBar {
    _statusBar = [[OS9SerratedInset alloc] initWithFrame:NSZeroRect];
    [_mainPane addSubview:_statusBar];
    _statusLabel = OS9CenteredLabel(@"");
    _statusLabel.alignment = NSTextAlignmentCenter;   // center horizontally + vertically
    [_mainPane addSubview:_statusLabel];
}

- (void)buildToolbar {
    _settingButton = [[OS9BevelButton alloc] initWithTitle:@"" target:self action:@selector(settingClicked:)];
    _settingButton.icon = OS9GearImage(16);   // classic gear instead of "Setting" text (centered)
    _settingButton.toolTip = StrTipSettings;
    _envButton = [[OS9BevelButton alloc] initWithTitle:@"ENV" target:self action:@selector(envClicked:)];
    _envButton.dropdown = YES;   // show dropdown arrow like method
    _sendButton = [[OS9BevelButton alloc] initWithTitle:@"" target:self action:@selector(sendRequest:)];
    _sendButton.isDefault = YES;
    _sendButton.icon = OS9SendImage(16);   // paper-plane icon instead of "Send" label
    _sendButton.toolTip = StrTipSend;
    _cancelButton = [[OS9BevelButton alloc] initWithTitle:StrCancel target:self action:@selector(cancelClicked:)];

    // gRPC: proto source = dropdown (Reflection | .proto). Only 2 choices.
    _protoPopup = [[OS9PopupButton alloc] initWithItems:@[ StrProtoReflection, StrProtoFile ]
                                                 target:self action:@selector(protoModeChanged:)];
    _protoPopup.toolTip = StrTipProtoSource;

    // gRPC: pick the service/RPC the server provides (placed before the Send button).
    _servicePopup = [[OS9PopupButton alloc] initWithItems:@[ StrNoRpc ]
                                                   target:self action:@selector(serviceMethodChanged:)];
    // On click -> actively check the host for RPCs, then pop the menu (reflection needs network IO).
    __weak MainWindowController *wsForRpc = self;
    _servicePopup.onClick = ^{
        MainWindowController *s = wsForRpc; if (!s) return;
        // First open fetches the full list; afterwards reuse it (no network) until invalidated
        // (request switch / URL or proto change / a send error).
        if (s->_grpcMethodsFetched && !s->_grpcMethods.empty()) [s->_servicePopup openMenu];
        else [s fetchGrpcMethodsThenOpen:YES];
    };

    _methodPopup = [[OS9PopupButton alloc] initWithItems:@[ StrMethodGet, StrMethodPost, StrMethodPut, StrMethodPatch, StrMethodDelete, StrMethodHead, StrMethodOptions ]
                                                  target:self action:@selector(methodChanged:)];

    // Kafka client-kind selector: ONLY visible when type=Kafka, sits right before the URL/brokers field;
    // dynamic label reflects the current side (kafkaModeToggled: flips it).
    _kafkaModeToggle = [[OS9Toggle alloc] initWithLabel:StrKafkaProducer target:self action:@selector(kafkaModeToggled:)];

    // URL field: NO native bezel -> wrapped in OS9SerratedInset (retro serrated corners).
    _urlInset = [[OS9SerratedInset alloc] initWithFrame:NSZeroRect];
    _urlField = [[NSTextField alloc] initWithFrame:NSZeroRect];
    _urlField.font = [OS9Theme monoFont];
    _urlField.placeholderString = StrPhUrl;
    _urlField.target = self;
    _urlField.action = @selector(urlCommitted:);
    _urlField.bezeled = NO;
    _urlField.bordered = NO;
    _urlField.drawsBackground = NO;                  // white background drawn by OS9InsetView
    _urlField.textColor = [NSColor blackColor];      // black text on white
    _urlField.focusRingType = NSFocusRingTypeNone;
    _urlField.usesSingleLineMode = YES;              // no line wrapping
    _urlField.cell.wraps = NO;
    _urlField.cell.scrollable = YES;
    _urlField.lineBreakMode = NSLineBreakByTruncatingTail;
    _urlField.delegate = self;   // controlTextDidChange: -> detect cURL/grpcurl paste
    [_urlInset addSubview:_urlField];

    for (NSView *v in @[ _settingButton, _envButton, _sendButton, _cancelButton, _protoPopup, _servicePopup, _methodPopup, _kafkaModeToggle, _urlInset ])
        [_mainPane addSubview:v];
}

- (void)buildDividers {
    __weak MainWindowController *weakSelf = self;
    _divTree = [[OS9Divider alloc] initWithFrame:NSZeroRect];
    _divTree.onDrag = ^(CGFloat dx) {
        MainWindowController *s = weakSelf; if (!s) return;
        s->_treeW += dx; [s relayout];
    };
    [_mainPane addSubview:_divTree];

    _divResp = [[OS9Divider alloc] initWithFrame:NSZeroRect];
    _divResp.onDrag = ^(CGFloat dx) {
        MainWindowController *s = weakSelf; if (!s) return;
        s->_reqW += dx; [s relayout];
    };
    [_mainPane addSubview:_divResp];
}

- (void)buildConfigPane {
    _backButton = [[OS9BevelButton alloc] initWithTitle:StrBtnBack target:self action:@selector(exitConfig:)];
    [_configPane addSubview:_backButton];   // screen title goes in the title bar (see updateTitle)
    // Settings only: entry point to env editing.
    _manageEnvButton = [[OS9BevelButton alloc] initWithTitle:StrBtnManageEnv target:self
                                                      action:@selector(manageEnvClicked:)];
    [_configPane addSubview:_manageEnvButton];

    _envVC = [[EnvWindowController alloc] initWithEnvRepo:nullptr session:nullptr owner:nullptr]; // repos set on open

    // Settings = JSON -> use SciTextView (Scintilla) like the request editor: JSON syntax coloring,
    // line numbers, Platinum theme, OS9 scrollbar. Scintilla manages its own buffer (no AppleSpell spawn).
    // Wrapped in OS9SerratedInset for the serrated border matching the Environments screen (OS9EnvGrid) + other panes.
    _settingInset = [[OS9SerratedInset alloc] initWithFrame:NSZeroRect];
    [_configPane addSubview:_settingInset];
    _settingEditor = [[SciTextView alloc] initEditable:YES];
    [_settingInset addSubview:_settingEditor];
}

@end

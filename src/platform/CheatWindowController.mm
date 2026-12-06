#import "CheatWindowController.h"
#import "CheatLibraryManager.h"
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

// 用于在原生 Sheet 编辑器中实时监听文本与格式弹窗变化的轻量代理
@interface CheatEditorSheetDelegate : NSObject <NSTextViewDelegate>
@property(nonatomic, copy) void (^onTextChanged)(void);
- (void)handlePopupChange:(id)sender;
@end

@implementation CheatEditorSheetDelegate
- (void)textDidChange:(NSNotification *)notification {
  (void)notification;
  if (self.onTextChanged) {
    self.onTextChanged();
  }
}
- (void)handlePopupChange:(id)sender {
  (void)sender;
  if (self.onTextChanged) {
    self.onTextChanged();
  }
}
@end

@interface CheatWindowController () <NSTableViewDataSource,
                                     NSTableViewDelegate,
                                     NSWindowDelegate,
                                     NSSearchFieldDelegate>
@end

@implementation CheatWindowController {
  // 当前游戏元信息与金手指工作副本
  NSString *_romPath;
  NSString *_romTitle;
  NSString *_romCode;
  uint32_t _romFingerprint;
  BOOL _globalEnabled;
  NSMutableArray<CheatEntryModel *> *_entries;
  NSMutableArray<NSNumber *> *_filteredEntryIndices;

  // 内置金手指库检索与预览缓存
  NSArray<CheatLibraryItem *> *_libraryItems;
  NSArray<CheatEntryModel *> *_previewEntries;
  CheatLibraryItem *_bestMatchItem;

  // 顶部栏与下载进度控件
  NSTextField *_romInfoLabel;
  NSButton *_globalEnableCheck;
  NSTextField *_libraryStatusLabel;
  NSButton *_downloadBtn;
  NSButton *_cancelDownloadBtn;
  NSProgressIndicator *_downloadProgress;
  NSTextField *_downloadProgressLabel;

  // 分页控制器
  NSSegmentedControl *_tabControl;
  NSTabView *_tabView;

  // Tab 0: 当前游戏金手指控件
  NSView *_bannerView;
  NSLayoutConstraint *_bannerHeightConstraint;
  NSTextField *_bannerLabel;
  NSButton *_bannerActionBtn;
  NSTableView *_cheatsTable;
  NSSearchField *_cheatFilterField;
  NSTextField *_summaryLabel;
  NSButton *_addBtn;
  NSButton *_editBtn;
  NSButton *_deleteBtn;
  NSButton *_autoMatchBtn;
  NSButton *_importBtn;
  NSButton *_disableAllBtn;

  // Tab 1: 内置金手指库浏览控件
  NSSearchField *_librarySearchField;
  NSTableView *_libraryTable;
  NSTableView *_previewTable;
  NSTextField *_previewHeaderLabel;
  NSButton *_mergeLibBtn;
  NSButton *_replaceLibBtn;
}

- (instancetype)init {
  NSRect rect = NSMakeRect(0, 0, 820, 560);
  NSUInteger style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                     NSWindowStyleMaskMiniaturizable |
                     NSWindowStyleMaskResizable;
  NSWindow *win = [[NSWindow alloc] initWithContentRect:rect
                                              styleMask:style
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
  win.title = @"金手指管理器 (Cheats)";
  win.minSize = NSMakeSize(700, 480);
  [win center];

  if ((self = [super initWithWindow:win])) {
    win.delegate = self;
    _entries = [NSMutableArray array];
    _filteredEntryIndices = [NSMutableArray array];
    _libraryItems = @[];
    _previewEntries = @[];
    _globalEnabled = [[CheatLibraryManager sharedManager] globalCheatsEnabled];

    [self buildUI];
    [self refreshLibraryData];
    [self refreshCurrentGameUI];
  }
  return self;
}

- (void)buildUI {
  NSView *root = self.window.contentView;

  // --- 1. 顶部栏：当前游戏信息 + 全局开关 + 在线库下载区 ---
  NSView *headerBox = [[NSView alloc] initWithFrame:NSZeroRect];
  headerBox.translatesAutoresizingMaskIntoConstraints = NO;
  headerBox.wantsLayer = YES;
  headerBox.layer.backgroundColor =
      [NSColor colorWithWhite:0.15 alpha:0.06].CGColor;

  _romInfoLabel = [NSTextField labelWithString:@"当前游戏: 未加载 ROM"];
  _romInfoLabel.translatesAutoresizingMaskIntoConstraints = NO;
  _romInfoLabel.font = [NSFont systemFontOfSize:13.5 weight:NSFontWeightSemibold];
  _romInfoLabel.lineBreakMode = NSLineBreakByTruncatingMiddle;

  _globalEnableCheck =
      [NSButton checkboxWithTitle:@"启用金手指总开关 (⇧⌘K)"
                           target:self
                           action:@selector(handleGlobalToggle:)];
  _globalEnableCheck.translatesAutoresizingMaskIntoConstraints = NO;
  _globalEnableCheck.state =
      _globalEnabled ? NSControlStateValueOn : NSControlStateValueOff;

  _libraryStatusLabel = [NSTextField labelWithString:@"内置库: 检查中..."];
  _libraryStatusLabel.translatesAutoresizingMaskIntoConstraints = NO;
  _libraryStatusLabel.font = [NSFont systemFontOfSize:11.5];
  _libraryStatusLabel.textColor = [NSColor secondaryLabelColor];
  _libraryStatusLabel.alignment = NSTextAlignmentRight;

  _downloadBtn = [NSButton buttonWithTitle:@"下载 / 更新内置库"
                                    target:self
                                    action:@selector(handleDownloadClick:)];
  _downloadBtn.translatesAutoresizingMaskIntoConstraints = NO;
  _downloadBtn.bezelStyle = NSBezelStyleRounded;

  _cancelDownloadBtn = [NSButton buttonWithTitle:@"取消"
                                          target:self
                                          action:@selector(handleCancelDownload:)];
  _cancelDownloadBtn.translatesAutoresizingMaskIntoConstraints = NO;
  _cancelDownloadBtn.bezelStyle = NSBezelStyleRounded;
  _cancelDownloadBtn.hidden = YES;

  _downloadProgress = [[NSProgressIndicator alloc] initWithFrame:NSZeroRect];
  _downloadProgress.translatesAutoresizingMaskIntoConstraints = NO;
  _downloadProgress.indeterminate = NO;
  _downloadProgress.minValue = 0.0;
  _downloadProgress.maxValue = 1.0;
  _downloadProgress.hidden = YES;

  _downloadProgressLabel = [NSTextField labelWithString:@""];
  _downloadProgressLabel.translatesAutoresizingMaskIntoConstraints = NO;
  _downloadProgressLabel.font = [NSFont systemFontOfSize:11.0];
  _downloadProgressLabel.textColor = [NSColor secondaryLabelColor];
  _downloadProgressLabel.alignment = NSTextAlignmentRight;
  _downloadProgressLabel.hidden = YES;

  NSView *headerSep = [[NSView alloc] initWithFrame:NSZeroRect];
  headerSep.translatesAutoresizingMaskIntoConstraints = NO;
  headerSep.wantsLayer = YES;
  headerSep.layer.backgroundColor = [NSColor separatorColor].CGColor;

  [headerBox addSubview:_romInfoLabel];
  [headerBox addSubview:_globalEnableCheck];
  [headerBox addSubview:_libraryStatusLabel];
  [headerBox addSubview:_downloadBtn];
  [headerBox addSubview:_cancelDownloadBtn];
  [headerBox addSubview:_downloadProgress];
  [headerBox addSubview:_downloadProgressLabel];
  [headerBox addSubview:headerSep];

  // --- 2. 分页切换器 ---
  _tabControl = [NSSegmentedControl
      segmentedControlWithLabels:@[ @"当前游戏金手指", @"内置金手指库 (全部 GBA 游戏)" ]
                    trackingMode:NSSegmentSwitchTrackingSelectOne
                          target:self
                          action:@selector(handleTabChange:)];
  _tabControl.translatesAutoresizingMaskIntoConstraints = NO;
  _tabControl.selectedSegment = 0;

  _tabView = [[NSTabView alloc] initWithFrame:NSZeroRect];
  _tabView.translatesAutoresizingMaskIntoConstraints = NO;
  _tabView.tabViewType = NSNoTabsNoBorder;

  NSTabViewItem *tabGame =
      [[NSTabViewItem alloc] initWithIdentifier:@"CurrentGame"];
  tabGame.view = [self buildCurrentGameTabView];
  NSTabViewItem *tabLib =
      [[NSTabViewItem alloc] initWithIdentifier:@"LibraryBrowser"];
  tabLib.view = [self buildLibraryBrowserTabView];
  [_tabView addTabViewItem:tabGame];
  [_tabView addTabViewItem:tabLib];

  [root addSubview:headerBox];
  [root addSubview:_tabControl];
  [root addSubview:_tabView];

  [NSLayoutConstraint activateConstraints:@[
    [headerBox.topAnchor constraintEqualToAnchor:root.topAnchor],
    [headerBox.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
    [headerBox.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],

    [_romInfoLabel.topAnchor constraintEqualToAnchor:headerBox.topAnchor
                                            constant:12.0],
    [_romInfoLabel.leadingAnchor constraintEqualToAnchor:headerBox.leadingAnchor
                                                constant:16.0],
    [_romInfoLabel.trailingAnchor
        constraintLessThanOrEqualToAnchor:_downloadBtn.leadingAnchor
                                 constant:-16.0],

    [_globalEnableCheck.topAnchor constraintEqualToAnchor:_romInfoLabel.bottomAnchor
                                                 constant:6.0],
    [_globalEnableCheck.leadingAnchor
        constraintEqualToAnchor:headerBox.leadingAnchor
                       constant:16.0],
    [_globalEnableCheck.bottomAnchor
        constraintEqualToAnchor:headerBox.bottomAnchor
                       constant:-12.0],

    [_downloadBtn.topAnchor constraintEqualToAnchor:headerBox.topAnchor
                                           constant:10.0],
    [_downloadBtn.trailingAnchor constraintEqualToAnchor:headerBox.trailingAnchor
                                                constant:-16.0],

    [_cancelDownloadBtn.centerYAnchor
        constraintEqualToAnchor:_downloadBtn.centerYAnchor],
    [_cancelDownloadBtn.trailingAnchor
        constraintEqualToAnchor:headerBox.trailingAnchor
                       constant:-16.0],

    [_libraryStatusLabel.centerYAnchor
        constraintEqualToAnchor:_downloadBtn.centerYAnchor],
    [_libraryStatusLabel.trailingAnchor
        constraintEqualToAnchor:_downloadBtn.leadingAnchor
                       constant:-10.0],

    [_downloadProgress.topAnchor constraintEqualToAnchor:_downloadBtn.bottomAnchor
                                                constant:6.0],
    [_downloadProgress.trailingAnchor
        constraintEqualToAnchor:headerBox.trailingAnchor
                       constant:-16.0],
    [_downloadProgress.widthAnchor constraintEqualToConstant:160.0],

    [_downloadProgressLabel.centerYAnchor
        constraintEqualToAnchor:_downloadProgress.centerYAnchor],
    [_downloadProgressLabel.trailingAnchor
        constraintEqualToAnchor:_downloadProgress.leadingAnchor
                       constant:-8.0],

    [headerSep.leadingAnchor constraintEqualToAnchor:headerBox.leadingAnchor],
    [headerSep.trailingAnchor constraintEqualToAnchor:headerBox.trailingAnchor],
    [headerSep.bottomAnchor constraintEqualToAnchor:headerBox.bottomAnchor],
    [headerSep.heightAnchor constraintEqualToConstant:1.0],

    [_tabControl.topAnchor constraintEqualToAnchor:headerBox.bottomAnchor
                                          constant:10.0],
    [_tabControl.centerXAnchor constraintEqualToAnchor:root.centerXAnchor],

    [_tabView.topAnchor constraintEqualToAnchor:_tabControl.bottomAnchor
                                       constant:8.0],
    [_tabView.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
    [_tabView.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
    [_tabView.bottomAnchor constraintEqualToAnchor:root.bottomAnchor],
  ]];
}

- (NSView *)buildCurrentGameTabView {
  NSView *container = [[NSView alloc] initWithFrame:NSZeroRect];

  // 智能提示条（未下载内置库 / 找到自动匹配项）
  _bannerView = [[NSView alloc] initWithFrame:NSZeroRect];
  _bannerView.translatesAutoresizingMaskIntoConstraints = NO;
  _bannerView.wantsLayer = YES;
  _bannerView.layer.cornerRadius = 8.0;
  _bannerView.layer.backgroundColor =
      [NSColor colorWithRed:0.15 green:0.42 blue:0.88 alpha:0.12].CGColor;
  _bannerView.layer.borderWidth = 1.0;
  _bannerView.layer.borderColor =
      [NSColor colorWithRed:0.20 green:0.52 blue:0.95 alpha:0.35].CGColor;

  _bannerLabel = [NSTextField labelWithString:@""];
  _bannerLabel.translatesAutoresizingMaskIntoConstraints = NO;
  _bannerLabel.font = [NSFont systemFontOfSize:12.0 weight:NSFontWeightMedium];
  _bannerLabel.lineBreakMode = NSLineBreakByTruncatingTail;

  _bannerActionBtn = [NSButton buttonWithTitle:@"立即执行"
                                        target:self
                                        action:@selector(handleBannerAction:)];
  _bannerActionBtn.translatesAutoresizingMaskIntoConstraints = NO;
  _bannerActionBtn.bezelStyle = NSBezelStyleRounded;

  [_bannerView addSubview:_bannerLabel];
  [_bannerView addSubview:_bannerActionBtn];

  // 操作工具栏
  _addBtn = [NSButton buttonWithTitle:@"+ 添加"
                               target:self
                               action:@selector(handleAddCheat:)];
  _editBtn = [NSButton buttonWithTitle:@"编辑"
                                target:self
                                action:@selector(handleEditCheat:)];
  _deleteBtn = [NSButton buttonWithTitle:@"删除"
                                  target:self
                                  action:@selector(handleDeleteCheat:)];
  _autoMatchBtn = [NSButton buttonWithTitle:@"从库匹配"
                                     target:self
                                     action:@selector(handleAutoMatch:)];
  _importBtn = [NSButton buttonWithTitle:@"导入 .cht"
                                  target:self
                                  action:@selector(handleImportCht:)];
  _disableAllBtn = [NSButton buttonWithTitle:@"全部关闭"
                                      target:self
                                      action:@selector(handleDisableAll:)];
  for (NSButton *b in @[
         _addBtn, _editBtn, _deleteBtn, _autoMatchBtn, _importBtn,
         _disableAllBtn
       ]) {
    b.translatesAutoresizingMaskIntoConstraints = NO;
    b.bezelStyle = NSBezelStyleRounded;
  }

  _cheatFilterField = [[NSSearchField alloc] initWithFrame:NSZeroRect];
  _cheatFilterField.translatesAutoresizingMaskIntoConstraints = NO;
  _cheatFilterField.placeholderString = @"筛选当前金手指...";
  _cheatFilterField.delegate = self;

  // 金手指列表表格
  NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
  scroll.translatesAutoresizingMaskIntoConstraints = NO;
  scroll.hasVerticalScroller = YES;
  scroll.borderType = NSBezelBorder;

  _cheatsTable = [[NSTableView alloc] initWithFrame:NSZeroRect];
  _cheatsTable.dataSource = self;
  _cheatsTable.delegate = self;
  _cheatsTable.usesAlternatingRowBackgroundColors = YES;
  _cheatsTable.allowsMultipleSelection = YES;
  _cheatsTable.rowHeight = 24.0;
  _cheatsTable.doubleAction = @selector(handleTableDoubleClick:);
  _cheatsTable.target = self;

  NSTableColumn *colEnable = [[NSTableColumn alloc] initWithIdentifier:@"enable"];
  colEnable.title = @"启用";
  colEnable.width = 44.0;
  colEnable.minWidth = 40.0;
  colEnable.maxWidth = 54.0;

  NSTableColumn *colName = [[NSTableColumn alloc] initWithIdentifier:@"name"];
  colName.title = @"金手指名称";
  colName.width = 250.0;
  colName.minWidth = 140.0;

  NSTableColumn *colFmt = [[NSTableColumn alloc] initWithIdentifier:@"format"];
  colFmt.title = @"格式";
  colFmt.width = 125.0;
  colFmt.minWidth = 90.0;

  NSTableColumn *colCode = [[NSTableColumn alloc] initWithIdentifier:@"code"];
  colCode.title = @"金手指代码";
  colCode.width = 330.0;
  colCode.minWidth = 160.0;

  [_cheatsTable addTableColumn:colEnable];
  [_cheatsTable addTableColumn:colName];
  [_cheatsTable addTableColumn:colFmt];
  [_cheatsTable addTableColumn:colCode];
  scroll.documentView = _cheatsTable;

  _summaryLabel = [NSTextField labelWithString:@"共 0 条金手指"];
  _summaryLabel.translatesAutoresizingMaskIntoConstraints = NO;
  _summaryLabel.font = [NSFont systemFontOfSize:11.5];
  _summaryLabel.textColor = [NSColor secondaryLabelColor];

  [container addSubview:_bannerView];
  [container addSubview:_addBtn];
  [container addSubview:_editBtn];
  [container addSubview:_deleteBtn];
  [container addSubview:_autoMatchBtn];
  [container addSubview:_importBtn];
  [container addSubview:_disableAllBtn];
  [container addSubview:_cheatFilterField];
  [container addSubview:scroll];
  [container addSubview:_summaryLabel];

  _bannerHeightConstraint =
      [_bannerView.heightAnchor constraintEqualToConstant:0.0];

  [NSLayoutConstraint activateConstraints:@[
    [_bannerView.topAnchor constraintEqualToAnchor:container.topAnchor
                                          constant:2.0],
    [_bannerView.leadingAnchor constraintEqualToAnchor:container.leadingAnchor
                                              constant:16.0],
    [_bannerView.trailingAnchor constraintEqualToAnchor:container.trailingAnchor
                                               constant:-16.0],
    _bannerHeightConstraint,

    [_bannerLabel.centerYAnchor constraintEqualToAnchor:_bannerView.centerYAnchor],
    [_bannerLabel.leadingAnchor constraintEqualToAnchor:_bannerView.leadingAnchor
                                               constant:12.0],
    [_bannerLabel.trailingAnchor
        constraintLessThanOrEqualToAnchor:_bannerActionBtn.leadingAnchor
                                 constant:-10.0],

    [_bannerActionBtn.centerYAnchor
        constraintEqualToAnchor:_bannerView.centerYAnchor],
    [_bannerActionBtn.trailingAnchor
        constraintEqualToAnchor:_bannerView.trailingAnchor
                       constant:-10.0],

    [_addBtn.topAnchor constraintEqualToAnchor:_bannerView.bottomAnchor
                                      constant:8.0],
    [_addBtn.leadingAnchor constraintEqualToAnchor:container.leadingAnchor
                                          constant:16.0],
    [_editBtn.centerYAnchor constraintEqualToAnchor:_addBtn.centerYAnchor],
    [_editBtn.leadingAnchor constraintEqualToAnchor:_addBtn.trailingAnchor
                                           constant:6.0],
    [_deleteBtn.centerYAnchor constraintEqualToAnchor:_addBtn.centerYAnchor],
    [_deleteBtn.leadingAnchor constraintEqualToAnchor:_editBtn.trailingAnchor
                                             constant:6.0],
    [_autoMatchBtn.centerYAnchor constraintEqualToAnchor:_addBtn.centerYAnchor],
    [_autoMatchBtn.leadingAnchor constraintEqualToAnchor:_deleteBtn.trailingAnchor
                                                constant:6.0],
    [_importBtn.centerYAnchor constraintEqualToAnchor:_addBtn.centerYAnchor],
    [_importBtn.leadingAnchor constraintEqualToAnchor:_autoMatchBtn.trailingAnchor
                                             constant:6.0],
    [_disableAllBtn.centerYAnchor constraintEqualToAnchor:_addBtn.centerYAnchor],
    [_disableAllBtn.leadingAnchor constraintEqualToAnchor:_importBtn.trailingAnchor
                                                 constant:6.0],

    [_cheatFilterField.centerYAnchor
        constraintEqualToAnchor:_addBtn.centerYAnchor],
    [_cheatFilterField.trailingAnchor
        constraintEqualToAnchor:container.trailingAnchor
                       constant:-16.0],
    [_cheatFilterField.widthAnchor constraintEqualToConstant:180.0],

    [scroll.topAnchor constraintEqualToAnchor:_addBtn.bottomAnchor constant:8.0],
    [scroll.leadingAnchor constraintEqualToAnchor:container.leadingAnchor
                                         constant:16.0],
    [scroll.trailingAnchor constraintEqualToAnchor:container.trailingAnchor
                                          constant:-16.0],
    [scroll.bottomAnchor constraintEqualToAnchor:_summaryLabel.topAnchor
                                        constant:-8.0],

    [_summaryLabel.leadingAnchor constraintEqualToAnchor:container.leadingAnchor
                                                constant:16.0],
    [_summaryLabel.trailingAnchor
        constraintEqualToAnchor:container.trailingAnchor
                       constant:-16.0],
    [_summaryLabel.bottomAnchor constraintEqualToAnchor:container.bottomAnchor
                                               constant:-12.0],
  ]];

  return container;
}

- (NSView *)buildLibraryBrowserTabView {
  NSView *container = [[NSView alloc] initWithFrame:NSZeroRect];

  _librarySearchField = [[NSSearchField alloc] initWithFrame:NSZeroRect];
  _librarySearchField.translatesAutoresizingMaskIntoConstraints = NO;
  _librarySearchField.placeholderString =
      @"搜索游戏名称（如 Castlevania, Fire Emblem, Golden Sun, Pokemon...）";
  _librarySearchField.delegate = self;

  NSSplitView *split = [[NSSplitView alloc] initWithFrame:NSZeroRect];
  split.translatesAutoresizingMaskIntoConstraints = NO;
  split.vertical = YES;
  split.dividerStyle = NSSplitViewDividerStyleThin;

  // 左面板：游戏文件清单
  NSScrollView *leftScroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
  leftScroll.hasVerticalScroller = YES;
  leftScroll.borderType = NSBezelBorder;

  _libraryTable = [[NSTableView alloc] initWithFrame:NSZeroRect];
  _libraryTable.dataSource = self;
  _libraryTable.delegate = self;
  _libraryTable.usesAlternatingRowBackgroundColors = YES;
  _libraryTable.rowHeight = 22.0;

  NSTableColumn *colGame = [[NSTableColumn alloc] initWithIdentifier:@"game"];
  colGame.title = @"GBA 官方金手指库游戏列表";
  colGame.width = 330.0;
  colGame.minWidth = 200.0;
  [_libraryTable addTableColumn:colGame];
  leftScroll.documentView = _libraryTable;

  // 右面板：选中游戏金手指条目预览 + 导入按钮
  NSView *rightPane = [[NSView alloc] initWithFrame:NSZeroRect];
  _previewHeaderLabel =
      [NSTextField labelWithString:@"在左侧选择一款游戏以预览全部金手指条目"];
  _previewHeaderLabel.translatesAutoresizingMaskIntoConstraints = NO;
  _previewHeaderLabel.font =
      [NSFont systemFontOfSize:12.0 weight:NSFontWeightMedium];
  _previewHeaderLabel.lineBreakMode = NSLineBreakByTruncatingTail;

  NSScrollView *rightScroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
  rightScroll.translatesAutoresizingMaskIntoConstraints = NO;
  rightScroll.hasVerticalScroller = YES;
  rightScroll.borderType = NSBezelBorder;

  _previewTable = [[NSTableView alloc] initWithFrame:NSZeroRect];
  _previewTable.dataSource = self;
  _previewTable.delegate = self;
  _previewTable.usesAlternatingRowBackgroundColors = YES;
  _previewTable.rowHeight = 22.0;

  NSTableColumn *pName = [[NSTableColumn alloc] initWithIdentifier:@"pname"];
  pName.title = @"金手指名称";
  pName.width = 180.0;
  NSTableColumn *pCode = [[NSTableColumn alloc] initWithIdentifier:@"pcode"];
  pCode.title = @"代码预览";
  pCode.width = 220.0;
  [_previewTable addTableColumn:pName];
  [_previewTable addTableColumn:pCode];
  rightScroll.documentView = _previewTable;

  _mergeLibBtn = [NSButton buttonWithTitle:@"合并载入到当前游戏"
                                    target:self
                                    action:@selector(handleMergeSelectedLib:)];
  _mergeLibBtn.translatesAutoresizingMaskIntoConstraints = NO;
  _mergeLibBtn.bezelStyle = NSBezelStyleRounded;

  _replaceLibBtn =
      [NSButton buttonWithTitle:@"替换当前游戏列表"
                         target:self
                         action:@selector(handleReplaceSelectedLib:)];
  _replaceLibBtn.translatesAutoresizingMaskIntoConstraints = NO;
  _replaceLibBtn.bezelStyle = NSBezelStyleRounded;

  [rightPane addSubview:_previewHeaderLabel];
  [rightPane addSubview:rightScroll];
  [rightPane addSubview:_mergeLibBtn];
  [rightPane addSubview:_replaceLibBtn];

  [NSLayoutConstraint activateConstraints:@[
    [_previewHeaderLabel.topAnchor constraintEqualToAnchor:rightPane.topAnchor],
    [_previewHeaderLabel.leadingAnchor
        constraintEqualToAnchor:rightPane.leadingAnchor
                       constant:6.0],
    [_previewHeaderLabel.trailingAnchor
        constraintEqualToAnchor:rightPane.trailingAnchor
                       constant:-4.0],

    [rightScroll.topAnchor constraintEqualToAnchor:_previewHeaderLabel.bottomAnchor
                                          constant:6.0],
    [rightScroll.leadingAnchor constraintEqualToAnchor:rightPane.leadingAnchor
                                              constant:6.0],
    [rightScroll.trailingAnchor constraintEqualToAnchor:rightPane.trailingAnchor],
    [rightScroll.bottomAnchor constraintEqualToAnchor:_mergeLibBtn.topAnchor
                                             constant:-8.0],

    [_replaceLibBtn.trailingAnchor
        constraintEqualToAnchor:rightPane.trailingAnchor],
    [_replaceLibBtn.bottomAnchor constraintEqualToAnchor:rightPane.bottomAnchor],

    [_mergeLibBtn.trailingAnchor
        constraintEqualToAnchor:_replaceLibBtn.leadingAnchor
                       constant:-8.0],
    [_mergeLibBtn.bottomAnchor constraintEqualToAnchor:rightPane.bottomAnchor],
  ]];

  [split addArrangedSubview:leftScroll];
  [split addArrangedSubview:rightPane];
  [split setHoldingPriority:NSLayoutPriorityDefaultLow forSubviewAtIndex:0];
  [split setHoldingPriority:NSLayoutPriorityDefaultLow - 1
          forSubviewAtIndex:1];

  [container addSubview:_librarySearchField];
  [container addSubview:split];

  [NSLayoutConstraint activateConstraints:@[
    [_librarySearchField.topAnchor constraintEqualToAnchor:container.topAnchor
                                                  constant:4.0],
    [_librarySearchField.leadingAnchor
        constraintEqualToAnchor:container.leadingAnchor
                       constant:16.0],
    [_librarySearchField.trailingAnchor
        constraintEqualToAnchor:container.trailingAnchor
                       constant:-16.0],

    [split.topAnchor constraintEqualToAnchor:_librarySearchField.bottomAnchor
                                    constant:8.0],
    [split.leadingAnchor constraintEqualToAnchor:container.leadingAnchor
                                        constant:16.0],
    [split.trailingAnchor constraintEqualToAnchor:container.trailingAnchor
                                         constant:-16.0],
    [split.bottomAnchor constraintEqualToAnchor:container.bottomAnchor
                                       constant:-12.0],
  ]];

  return container;
}

#pragma mark - 公开控制方法

- (void)showWindowAndFocusTab:(NSInteger)tabIndex {
  NSInteger clamped = (tabIndex == 1) ? 1 : 0;
  _tabControl.selectedSegment = clamped;
  [_tabView selectTabViewItemAtIndex:clamped];
  [self showWindow:nil];
  [self.window makeKeyAndOrderFront:nil];
}

- (void)updateCurrentROMPath:(NSString *)romPath
                       title:(NSString *)romTitle
                    gameCode:(NSString *)gameCode
                 fingerprint:(uint32_t)fingerprint
                     entries:(NSArray<CheatEntryModel *> *)entries
               globalEnabled:(BOOL)enabled {
  _romPath = [romPath copy];
  _romTitle = [romTitle copy];
  _romCode = [gameCode copy];
  _romFingerprint = fingerprint;
  _globalEnabled = enabled;
  _globalEnableCheck.state =
      enabled ? NSControlStateValueOn : NSControlStateValueOff;

  [_entries removeAllObjects];
  for (CheatEntryModel *m in entries) {
    [_entries addObject:[m copy]];
  }

  [self refreshLibraryData];
  [self refreshCurrentGameUI];
}

- (void)setGlobalCheatsEnabled:(BOOL)enabled {
  _globalEnabled = enabled;
  _globalEnableCheck.state =
      enabled ? NSControlStateValueOn : NSControlStateValueOff;
  [self refreshSummaryAndButtons];
}

- (void)mergeEntriesFromFile:(NSString *)chtPath {
  NSArray<CheatEntryModel *> *loaded =
      [[CheatLibraryManager sharedManager] loadEntriesFromChtFile:chtPath];
  [self mergeEntries:loaded replaceExisting:NO];
}

- (void)startLibraryDownload {
  [self handleDownloadClick:nil];
}

#pragma mark - 内部状态刷新与持久化联动

- (void)commitChangesToCoreAndDisk {
  NSMutableArray<CheatEntryModel *> *snapshot =
      [NSMutableArray arrayWithCapacity:_entries.count];
  for (CheatEntryModel *m in _entries) {
    [snapshot addObject:[m copy]];
  }
  if (_romPath.length > 0 || _romFingerprint != 0u) {
    [[CheatLibraryManager sharedManager] saveUserCheats:snapshot
                                             forROMPath:_romPath
                                            fingerprint:_romFingerprint];
  }
  [[CheatLibraryManager sharedManager] setGlobalCheatsEnabled:_globalEnabled];
  if (self.onEntriesChanged) {
    self.onEntriesChanged(snapshot, _globalEnabled);
  }
  [self refreshSummaryAndButtons];
}

- (void)refreshCurrentGameUI {
  BOOL hasGame = (_romPath.length > 0 || _romFingerprint != 0u);
  if (hasGame) {
    NSString *disp =
        _romPath.length > 0 ? [_romPath lastPathComponent]
                            : (_romTitle.length > 0 ? _romTitle : @"已加载 ROM");
    if (_romCode.length > 0) {
      _romInfoLabel.stringValue =
          [NSString stringWithFormat:@"当前游戏: %@  [%@]", disp, _romCode];
    } else {
      _romInfoLabel.stringValue =
          [NSString stringWithFormat:@"当前游戏: %@", disp];
    }
  } else {
    _romInfoLabel.stringValue =
        @"当前游戏: 未加载 ROM（可先下载或浏览内置金手指库）";
  }

  [self rebuildFilteredEntries];
  [_cheatsTable reloadData];
  [self refreshSummaryAndButtons];
  [self refreshBannerState];
}

- (void)rebuildFilteredEntries {
  [_filteredEntryIndices removeAllObjects];
  NSString *q = [_cheatFilterField.stringValue
      stringByTrimmingCharactersInSet:
          [NSCharacterSet whitespaceAndNewlineCharacterSet]]
                    .lowercaseString;
  for (NSUInteger i = 0; i < _entries.count; ++i) {
    CheatEntryModel *m = _entries[i];
    if (q.length == 0 ||
        [m.name.lowercaseString containsString:q] ||
        [m.code.lowercaseString containsString:q]) {
      [_filteredEntryIndices addObject:@(i)];
    }
  }
}

- (void)refreshSummaryAndButtons {
  BOOL hasGame = (_romPath.length > 0 || _romFingerprint != 0u);
  NSUInteger enabledCnt = 0;
  for (CheatEntryModel *m in _entries) {
    if (m.enabled)
      ++enabledCnt;
  }

  [_tabControl
      setLabel:[NSString stringWithFormat:@"当前游戏金手指 (%lu)",
                                          (unsigned long)_entries.count]
      forSegment:0];
  [_tabControl
      setLabel:[NSString stringWithFormat:@"内置金手指库 (%lu 款游戏)",
                                          (unsigned long)[[CheatLibraryManager
                                                             sharedManager]
                                              libraryGameCount]]
      forSegment:1];

  _summaryLabel.stringValue =
      [NSString stringWithFormat:@"共 %lu 条金手指，当前已勾选 %lu 条%@",
                                 (unsigned long)_entries.count,
                                 (unsigned long)enabledCnt,
                                 _globalEnabled ? @"（全局总开关：已开启）"
                                                : @"（全局总开关：已暂停）"];

  _addBtn.enabled = hasGame;
  _importBtn.enabled = hasGame;
  _autoMatchBtn.enabled =
      hasGame && ([[CheatLibraryManager sharedManager] libraryGameCount] > 0);
  _disableAllBtn.enabled = (enabledCnt > 0);

  NSInteger selRow = _cheatsTable.selectedRow;
  BOOL hasSel = (selRow >= 0 &&
                 static_cast<NSUInteger>(selRow) < _filteredEntryIndices.count);
  _editBtn.enabled = hasGame && hasSel;
  _deleteBtn.enabled = hasGame && (_cheatsTable.selectedRowIndexes.count > 0);

  BOOL canLoadFromLib = hasGame && (_previewEntries.count > 0);
  _mergeLibBtn.enabled = canLoadFromLib;
  _replaceLibBtn.enabled = canLoadFromLib;
}

- (void)refreshBannerState {
  CheatLibraryManager *mgr = [CheatLibraryManager sharedManager];
  NSUInteger libCount = mgr.libraryGameCount;
  BOOL hasGame = (_romPath.length > 0 || _romFingerprint != 0u);

  if (libCount == 0) {
    _bannerView.hidden = NO;
    _bannerHeightConstraint.constant = 40.0;
    _bannerLabel.stringValue =
        @"尚未下载官方 GBA 金手指库（含 516+ 款热门游戏，约 300KB 秒下即用）";
    _bannerActionBtn.title = @"一键下载内置库";
    _bannerActionBtn.tag = 1;
    return;
  }

  if (hasGame && _entries.count == 0 && _bestMatchItem != nil) {
    _bannerView.hidden = NO;
    _bannerHeightConstraint.constant = 40.0;
    _bannerLabel.stringValue = [NSString
        stringWithFormat:@"在内置库中找到当前游戏匹配：%@",
                         _bestMatchItem.displayName];
    _bannerActionBtn.title = @"一键载入金手指";
    _bannerActionBtn.tag = 2;
    return;
  }

  _bannerView.hidden = YES;
  _bannerHeightConstraint.constant = 0.0;
}

- (void)refreshLibraryData {
  CheatLibraryManager *mgr = [CheatLibraryManager sharedManager];
  NSUInteger count = mgr.libraryGameCount;
  if (count > 0) {
    NSDate *dt = mgr.lastUpdatedDate;
    if (dt) {
      NSDateFormatter *fmt = [[NSDateFormatter alloc] init];
      [fmt setDateFormat:@"yyyy-MM-dd"];
      _libraryStatusLabel.stringValue = [NSString
          stringWithFormat:@"内置库: 已就绪 (%lu 款，%@)",
                           (unsigned long)count, [fmt stringFromDate:dt]];
    } else {
      _libraryStatusLabel.stringValue = [NSString
          stringWithFormat:@"内置库: 已就绪 (%lu 款)", (unsigned long)count];
    }
    _downloadBtn.title = @"更新内置库";
  } else {
    _libraryStatusLabel.stringValue = @"内置库: 未下载";
    _downloadBtn.title = @"下载内置库";
  }

  NSString *romName = [_romPath lastPathComponent];
  _bestMatchItem = [mgr bestMatchForROMFileName:romName
                                 romHeaderTitle:_romTitle];
  _libraryItems = [mgr searchLibraryWithQuery:_librarySearchField.stringValue
                                  romFileName:romName
                               romHeaderTitle:_romTitle];
  [_libraryTable reloadData];

  // 若列表有条目且当前无选中项，自动选中第 0 项方便直接预览
  if (_libraryItems.count > 0 && _libraryTable.selectedRow < 0) {
    [_libraryTable selectRowIndexes:[NSIndexSet indexSetWithIndex:0]
               byExtendingSelection:NO];
    [self updatePreviewForLibraryRow:0];
  } else if (_libraryItems.count == 0) {
    _previewEntries = @[];
    _previewHeaderLabel.stringValue =
        (count == 0) ? @"请先点击右上角「下载内置库」" : @"未搜到匹配的游戏";
    [_previewTable reloadData];
  } else {
    NSInteger row = _libraryTable.selectedRow;
    if (row >= 0 && static_cast<NSUInteger>(row) < _libraryItems.count) {
      [self updatePreviewForLibraryRow:row];
    }
  }

  [self refreshSummaryAndButtons];
  [self refreshBannerState];
}

- (void)updatePreviewForLibraryRow:(NSInteger)row {
  if (row < 0 || static_cast<NSUInteger>(row) >= _libraryItems.count) {
    _previewEntries = @[];
    _previewHeaderLabel.stringValue = @"在左侧选择一款游戏以预览全部金手指条目";
    [_previewTable reloadData];
    [self refreshSummaryAndButtons];
    return;
  }

  CheatLibraryItem *item = _libraryItems[row];
  _previewEntries =
      [[CheatLibraryManager sharedManager] loadEntriesFromChtFile:item.filePath];
  _previewHeaderLabel.stringValue =
      [NSString stringWithFormat:@"%@  (%lu 条)", item.displayName,
                                 (unsigned long)_previewEntries.count];
  [_previewTable reloadData];
  [self refreshSummaryAndButtons];
}

- (void)mergeEntries:(NSArray<CheatEntryModel *> *)incoming
     replaceExisting:(BOOL)replace {
  if (replace) {
    [_entries removeAllObjects];
  }
  NSMutableSet<NSString *> *seen = [NSMutableSet set];
  for (CheatEntryModel *ex in _entries) {
    NSString *key = [NSString
        stringWithFormat:@"%@||%@", ex.name,
                         [ex.code stringByReplacingOccurrencesOfString:@" "
                                                            withString:@""]];
    [seen addObject:key];
  }

  for (CheatEntryModel *item in incoming) {
    CheatEntryModel *copy = [item copy];
    NSString *key = [NSString
        stringWithFormat:@"%@||%@", copy.name,
                         [copy.code stringByReplacingOccurrencesOfString:@" "
                                                            withString:@""]];
    if (![seen containsObject:key]) {
      [seen addObject:key];
      [_entries addObject:copy];
    }
  }

  [self refreshCurrentGameUI];
  [self commitChangesToCoreAndDisk];
}

#pragma mark - UI 事件响应

- (void)handleGlobalToggle:(id)sender {
  (void)sender;
  _globalEnabled = (_globalEnableCheck.state == NSControlStateValueOn);
  [self commitChangesToCoreAndDisk];
}

- (void)handleTabChange:(id)sender {
  (void)sender;
  NSInteger seg = _tabControl.selectedSegment;
  [_tabView selectTabViewItemAtIndex:seg];
}

- (void)handleBannerAction:(id)sender {
  NSInteger tag = ((NSButton *)sender).tag;
  if (tag == 1) {
    [self handleDownloadClick:nil];
  } else if (tag == 2 && _bestMatchItem != nil) {
    NSArray<CheatEntryModel *> *loaded = [[CheatLibraryManager sharedManager]
        loadEntriesFromChtFile:_bestMatchItem.filePath];
    [self mergeEntries:loaded replaceExisting:NO];
  }
}

- (void)handleDownloadClick:(id)sender {
  (void)sender;
  CheatLibraryManager *mgr = [CheatLibraryManager sharedManager];
  if (mgr.isDownloading)
    return;

  _downloadBtn.hidden = YES;
  _libraryStatusLabel.hidden = YES;
  _cancelDownloadBtn.hidden = NO;
  _downloadProgress.hidden = NO;
  _downloadProgress.doubleValue = 0.02;
  _downloadProgressLabel.hidden = NO;
  _downloadProgressLabel.stringValue = @"准备连接...";

  __weak CheatWindowController *weakSelf = self;
  [mgr
      downloadOrUpdateLibraryWithProgress:^(double progress,
                                            NSString *statusText) {
        CheatWindowController *strongSelf = weakSelf;
        if (!strongSelf)
          return;
        strongSelf->_downloadProgress.doubleValue = progress;
        strongSelf->_downloadProgressLabel.stringValue = statusText ?: @"";
      }
      completion:^(BOOL success, NSUInteger gameCount, NSString *errorMsg) {
        CheatWindowController *strongSelf = weakSelf;
        if (!strongSelf)
          return;
        strongSelf->_downloadBtn.hidden = NO;
        strongSelf->_libraryStatusLabel.hidden = NO;
        strongSelf->_cancelDownloadBtn.hidden = YES;
        strongSelf->_downloadProgress.hidden = YES;
        strongSelf->_downloadProgressLabel.hidden = YES;

        [strongSelf refreshLibraryData];

        if (success) {
          if (strongSelf.onLibraryUpdated) {
            strongSelf.onLibraryUpdated(gameCount);
          }
          // 若当前已加载游戏且尚未有任何金手指，尝试自动弹出匹配推荐条供点击，或在当前空列表直接导入
          if ((strongSelf->_romPath.length > 0 ||
               strongSelf->_romFingerprint != 0u) &&
              strongSelf->_entries.count == 0 &&
              strongSelf->_bestMatchItem != nil) {
            NSArray<CheatEntryModel *> *autoLoaded =
                [[CheatLibraryManager sharedManager]
                    loadEntriesFromChtFile:strongSelf->_bestMatchItem.filePath];
            [strongSelf mergeEntries:autoLoaded replaceExisting:NO];
          }
        } else {
          NSAlert *alert = [[NSAlert alloc] init];
          alert.messageText = @"内置金手指库下载未完成";
          alert.informativeText = errorMsg ?: @"网络请求中断，请稍后重试。";
          alert.alertStyle = NSAlertStyleInformational;
          [alert beginSheetModalForWindow:strongSelf.window
                        completionHandler:nil];
        }
      }];
}

- (void)handleCancelDownload:(id)sender {
  (void)sender;
  [[CheatLibraryManager sharedManager] cancelDownload];
}

- (void)handleAddCheat:(id)sender {
  (void)sender;
  [self presentEditorSheetForRow:-1];
}

- (void)handleEditCheat:(id)sender {
  (void)sender;
  NSInteger row = _cheatsTable.selectedRow;
  if (row >= 0 &&
      static_cast<NSUInteger>(row) < _filteredEntryIndices.count) {
    NSInteger realIdx = _filteredEntryIndices[row].integerValue;
    [self presentEditorSheetForRow:realIdx];
  }
}

- (void)handleTableDoubleClick:(id)sender {
  (void)sender;
  NSInteger row = _cheatsTable.clickedRow;
  if (row >= 0 &&
      static_cast<NSUInteger>(row) < _filteredEntryIndices.count) {
    NSInteger realIdx = _filteredEntryIndices[row].integerValue;
    [self presentEditorSheetForRow:realIdx];
  }
}

- (void)handleDeleteCheat:(id)sender {
  (void)sender;
  NSIndexSet *selRows = _cheatsTable.selectedRowIndexes;
  if (selRows.count == 0)
    return;

  NSMutableIndexSet *realIndices = [NSMutableIndexSet indexSet];
  [selRows enumerateIndexesUsingBlock:^(NSUInteger row, BOOL *stop) {
    (void)stop;
    if (row < self->_filteredEntryIndices.count) {
      [realIndices addIndex:self->_filteredEntryIndices[row].unsignedIntegerValue];
    }
  }];
  [_entries removeObjectsAtIndexes:realIndices];
  [self refreshCurrentGameUI];
  [self commitChangesToCoreAndDisk];
}

- (void)handleAutoMatch:(id)sender {
  (void)sender;
  if (_bestMatchItem == nil) {
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = @"未找到自动匹配的游戏金手指";
    alert.informativeText =
        @"已为你切换至「内置金手指库」标签页，可直接输入英文名称搜索并载入。";
    [alert beginSheetModalForWindow:self.window
                  completionHandler:^(NSModalResponse resp) {
                    (void)resp;
                    [self showWindowAndFocusTab:1];
                  }];
    return;
  }
  NSArray<CheatEntryModel *> *loaded = [[CheatLibraryManager sharedManager]
      loadEntriesFromChtFile:_bestMatchItem.filePath];
  [self mergeEntries:loaded replaceExisting:NO];
}

- (void)handleImportCht:(id)sender {
  (void)sender;
  NSOpenPanel *panel = [NSOpenPanel openPanel];
  panel.canChooseFiles = YES;
  panel.canChooseDirectories = NO;
  panel.allowsMultipleSelection = NO;
  panel.message = @"选择要导入的 RetroArch / GBA .cht 金手指文件";
  UTType *chtType = [UTType typeWithFilenameExtension:@"cht"];
  if (chtType) {
    panel.allowedContentTypes = @[ chtType, UTTypePlainText ];
  }
  [panel beginSheetModalForWindow:self.window
                completionHandler:^(NSModalResponse result) {
                  if (result == NSModalResponseOK && panel.URL) {
                    [self mergeEntriesFromFile:[panel.URL path]];
                  }
                }];
}

- (void)handleDisableAll:(id)sender {
  (void)sender;
  for (CheatEntryModel *m in _entries) {
    m.enabled = NO;
  }
  [self refreshCurrentGameUI];
  [self commitChangesToCoreAndDisk];
}

- (void)handleMergeSelectedLib:(id)sender {
  (void)sender;
  if (_previewEntries.count == 0)
    return;
  [self mergeEntries:_previewEntries replaceExisting:NO];
  [self showWindowAndFocusTab:0];
}

- (void)handleReplaceSelectedLib:(id)sender {
  (void)sender;
  if (_previewEntries.count == 0)
    return;
  [self mergeEntries:_previewEntries replaceExisting:YES];
  [self showWindowAndFocusTab:0];
}

- (void)handleRowCheckbox:(NSButton *)sender {
  NSInteger realIdx = sender.tag;
  if (realIdx < 0 || static_cast<NSUInteger>(realIdx) >= _entries.count)
    return;
  _entries[realIdx].enabled = (sender.state == NSControlStateValueOn);
  [self commitChangesToCoreAndDisk];
}

#pragma mark - 添加 / 编辑金手指原生 Sheet

- (void)presentEditorSheetForRow:(NSInteger)realIndex {
  BOOL isNew = (realIndex < 0 ||
                static_cast<NSUInteger>(realIndex) >= _entries.count);
  CheatEntryModel *orig =
      isNew ? [[CheatEntryModel alloc] init] : _entries[realIndex];

  NSRect sheetRect = NSMakeRect(0, 0, 500, 320);
  NSWindow *sheet = [[NSWindow alloc]
      initWithContentRect:sheetRect
                styleMask:NSWindowStyleMaskTitled
                  backing:NSBackingStoreBuffered
                    defer:NO];

  NSView *cv = sheet.contentView;
  NSTextField *titleLabel =
      [NSTextField labelWithString:(isNew ? @"添加新金手指" : @"编辑金手指")];
  titleLabel.translatesAutoresizingMaskIntoConstraints = NO;
  titleLabel.font = [NSFont systemFontOfSize:14.0 weight:NSFontWeightSemibold];

  NSTextField *nameLbl = [NSTextField labelWithString:@"名称:"];
  nameLbl.translatesAutoresizingMaskIntoConstraints = NO;
  NSTextField *nameField = [[NSTextField alloc] initWithFrame:NSZeroRect];
  nameField.translatesAutoresizingMaskIntoConstraints = NO;
  nameField.placeholderString = @"例如：无限生命 / 最大金币";
  nameField.stringValue = orig.name ?: @"";

  NSTextField *fmtLbl = [NSTextField labelWithString:@"格式:"];
  fmtLbl.translatesAutoresizingMaskIntoConstraints = NO;
  NSPopUpButton *fmtPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect
                                                       pullsDown:NO];
  fmtPopup.translatesAutoresizingMaskIntoConstraints = NO;
  [fmtPopup addItemsWithTitles:@[
    @"自动识别 (推荐)",
    @"CodeBreaker (8+4 位)",
    @"Action Replay v3 (8+8 位)",
    @"GameShark v1/v2 (8+8 位)",
    @"Raw (地址:数值)"
  ]];
  for (NSInteger i = 0; i < 5; ++i) {
    [fmtPopup itemAtIndex:i].tag = i;
  }
  [fmtPopup selectItemWithTag:orig.format];

  NSTextField *codeLbl = [NSTextField labelWithString:@"代码:"];
  codeLbl.translatesAutoresizingMaskIntoConstraints = NO;
  NSScrollView *codeScroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
  codeScroll.translatesAutoresizingMaskIntoConstraints = NO;
  codeScroll.hasVerticalScroller = YES;
  codeScroll.borderType = NSBezelBorder;

  NSTextView *codeText = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, 390, 120)];
  codeText.font = [NSFont monospacedSystemFontOfSize:12.0
                                              weight:NSFontWeightRegular];
  codeText.automaticQuoteSubstitutionEnabled = NO;
  codeText.automaticDashSubstitutionEnabled = NO;
  codeText.string = orig.code ?: @"";
  codeScroll.documentView = codeText;

  NSTextField *diagLabel = [NSTextField labelWithString:@""];
  diagLabel.translatesAutoresizingMaskIntoConstraints = NO;
  diagLabel.font = [NSFont systemFontOfSize:11.5];
  diagLabel.lineBreakMode = NSLineBreakByTruncatingTail;

  NSButton *cancelBtn = [NSButton buttonWithTitle:@"取消"
                                           target:nil
                                           action:nil];
  cancelBtn.translatesAutoresizingMaskIntoConstraints = NO;
  cancelBtn.bezelStyle = NSBezelStyleRounded;
  cancelBtn.keyEquivalent = @"\033";

  NSButton *saveBtn = [NSButton buttonWithTitle:@"保存"
                                         target:nil
                                         action:nil];
  saveBtn.translatesAutoresizingMaskIntoConstraints = NO;
  saveBtn.bezelStyle = NSBezelStyleRounded;
  saveBtn.keyEquivalent = @"\r";

  [cv addSubview:titleLabel];
  [cv addSubview:nameLbl];
  [cv addSubview:nameField];
  [cv addSubview:fmtLbl];
  [cv addSubview:fmtPopup];
  [cv addSubview:codeLbl];
  [cv addSubview:codeScroll];
  [cv addSubview:diagLabel];
  [cv addSubview:cancelBtn];
  [cv addSubview:saveBtn];

  [NSLayoutConstraint activateConstraints:@[
    [titleLabel.topAnchor constraintEqualToAnchor:cv.topAnchor constant:16.0],
    [titleLabel.leadingAnchor constraintEqualToAnchor:cv.leadingAnchor
                                             constant:20.0],

    [nameLbl.centerYAnchor constraintEqualToAnchor:nameField.centerYAnchor],
    [nameLbl.leadingAnchor constraintEqualToAnchor:cv.leadingAnchor
                                          constant:20.0],
    [nameLbl.widthAnchor constraintEqualToConstant:44.0],
    [nameField.topAnchor constraintEqualToAnchor:titleLabel.bottomAnchor
                                        constant:14.0],
    [nameField.leadingAnchor constraintEqualToAnchor:nameLbl.trailingAnchor
                                            constant:8.0],
    [nameField.trailingAnchor constraintEqualToAnchor:cv.trailingAnchor
                                             constant:-20.0],

    [fmtLbl.centerYAnchor constraintEqualToAnchor:fmtPopup.centerYAnchor],
    [fmtLbl.leadingAnchor constraintEqualToAnchor:cv.leadingAnchor
                                         constant:20.0],
    [fmtLbl.widthAnchor constraintEqualToConstant:44.0],
    [fmtPopup.topAnchor constraintEqualToAnchor:nameField.bottomAnchor
                                       constant:10.0],
    [fmtPopup.leadingAnchor constraintEqualToAnchor:fmtLbl.trailingAnchor
                                           constant:8.0],
    [fmtPopup.trailingAnchor constraintEqualToAnchor:cv.trailingAnchor
                                            constant:-20.0],

    [codeLbl.topAnchor constraintEqualToAnchor:codeScroll.topAnchor
                                      constant:4.0],
    [codeLbl.leadingAnchor constraintEqualToAnchor:cv.leadingAnchor
                                          constant:20.0],
    [codeLbl.widthAnchor constraintEqualToConstant:44.0],
    [codeScroll.topAnchor constraintEqualToAnchor:fmtPopup.bottomAnchor
                                         constant:10.0],
    [codeScroll.leadingAnchor constraintEqualToAnchor:codeLbl.trailingAnchor
                                             constant:8.0],
    [codeScroll.trailingAnchor constraintEqualToAnchor:cv.trailingAnchor
                                              constant:-20.0],
    [codeScroll.bottomAnchor constraintEqualToAnchor:diagLabel.topAnchor
                                            constant:-8.0],

    [diagLabel.leadingAnchor constraintEqualToAnchor:codeScroll.leadingAnchor],
    [diagLabel.trailingAnchor constraintEqualToAnchor:cv.trailingAnchor
                                             constant:-20.0],
    [diagLabel.bottomAnchor constraintEqualToAnchor:saveBtn.topAnchor
                                           constant:-12.0],

    [saveBtn.trailingAnchor constraintEqualToAnchor:cv.trailingAnchor
                                           constant:-20.0],
    [saveBtn.bottomAnchor constraintEqualToAnchor:cv.bottomAnchor
                                         constant:-16.0],
    [cancelBtn.trailingAnchor constraintEqualToAnchor:saveBtn.leadingAnchor
                                             constant:-10.0],
    [cancelBtn.bottomAnchor constraintEqualToAnchor:cv.bottomAnchor
                                           constant:-16.0],
  ]];

  __block NSInteger lastDetectedFormat = orig.format;
  void (^validateNow)(void) = ^{
    NSString *code = codeText.string ?: @"";
    NSInteger hint = fmtPopup.selectedTag;
    NSInteger det = 0;
    NSUInteger ops = 0;
    NSString *err = nil;
    if (code.length == 0) {
      diagLabel.stringValue = @"请输入十六进制金手指代码（支持多行或 '+' 分隔）";
      diagLabel.textColor = [NSColor secondaryLabelColor];
      saveBtn.enabled = NO;
      return;
    }
    if ([CheatLibraryManager validateCode:code
                               formatHint:hint
                           detectedFormat:&det
                                  opCount:&ops
                             errorMessage:&err]) {
      lastDetectedFormat = (hint == 0) ? det : hint;
      diagLabel.stringValue = [NSString
          stringWithFormat:@"✓ 语法正确：%@（%lu 条操作）",
                           [CheatLibraryManager displayNameForFormat:det],
                           (unsigned long)ops];
      diagLabel.textColor =
          [NSColor colorWithRed:0.18 green:0.72 blue:0.38 alpha:1.0];
      saveBtn.enabled = YES;
    } else {
      diagLabel.stringValue =
          [NSString stringWithFormat:@"✕ %@", err ?: @"代码格式不正确"];
      diagLabel.textColor = [NSColor systemRedColor];
      saveBtn.enabled = NO;
    }
  };

  CheatEditorSheetDelegate *editorDelegate =
      [[CheatEditorSheetDelegate alloc] init];
  editorDelegate.onTextChanged = validateNow;
  codeText.delegate = editorDelegate;
  fmtPopup.target = editorDelegate;
  fmtPopup.action = @selector(handlePopupChange:);

  __weak NSWindow *weakParent = self.window;
  [cancelBtn setTarget:self];
  [cancelBtn setAction:@selector(endSheetCancel:)];
  [saveBtn setTarget:self];
  [saveBtn setAction:@selector(endSheetSave:)];

  validateNow();

  [weakParent
      beginSheet:sheet
      completionHandler:^(NSModalResponse returnCode) {
        codeText.delegate = nil;
        fmtPopup.target = nil;
        (void)editorDelegate;
        if (returnCode == NSModalResponseOK) {
          CheatEntryModel *updated =
              isNew ? [[CheatEntryModel alloc] init] : self->_entries[realIndex];
          NSString *trimmedName = [nameField.stringValue
              stringByTrimmingCharactersInSet:
                  [NSCharacterSet whitespaceAndNewlineCharacterSet]];
          updated.name =
              trimmedName.length > 0 ? trimmedName : @"自定义金手指";
          updated.code = codeText.string ?: @"";
          updated.format = (fmtPopup.selectedTag == 0) ? lastDetectedFormat
                                                       : fmtPopup.selectedTag;
          if (isNew) {
            updated.enabled = YES;
            [self->_entries addObject:updated];
          }
          [self refreshCurrentGameUI];
          [self commitChangesToCoreAndDisk];
        }
      }];
}

- (void)endSheetCancel:(id)sender {
  NSWindow *sheet = ((NSView *)sender).window;
  [self.window endSheet:sheet returnCode:NSModalResponseCancel];
}

- (void)endSheetSave:(id)sender {
  NSWindow *sheet = ((NSView *)sender).window;
  [self.window endSheet:sheet returnCode:NSModalResponseOK];
}

#pragma mark - NSTableViewDataSource / Delegate & SearchField

- (NSInteger)numberOfRowsInTableView:(NSTableView *)tableView {
  if (tableView == _cheatsTable) {
    return static_cast<NSInteger>(_filteredEntryIndices.count);
  }
  if (tableView == _libraryTable) {
    return static_cast<NSInteger>(_libraryItems.count);
  }
  if (tableView == _previewTable) {
    return static_cast<NSInteger>(_previewEntries.count);
  }
  return 0;
}

- (NSView *)tableView:(NSTableView *)tableView
    viewForTableColumn:(NSTableColumn *)tableColumn
                   row:(NSInteger)row {
  NSString *ident = tableColumn.identifier;

  if (tableView == _cheatsTable) {
    if (row < 0 ||
        static_cast<NSUInteger>(row) >= _filteredEntryIndices.count)
      return nil;
    NSInteger realIdx = _filteredEntryIndices[row].integerValue;
    CheatEntryModel *m = _entries[realIdx];

    if ([ident isEqualToString:@"enable"]) {
      NSButton *chk = [NSButton checkboxWithTitle:@""
                                           target:self
                                           action:@selector(handleRowCheckbox:)];
      chk.tag = realIdx;
      chk.state = m.enabled ? NSControlStateValueOn : NSControlStateValueOff;
      return chk;
    }

    NSTableCellView *cell = [tableView makeViewWithIdentifier:ident owner:self];
    if (!cell) {
      cell = [[NSTableCellView alloc] initWithFrame:NSZeroRect];
      cell.identifier = ident;
      NSTextField *tf = [NSTextField labelWithString:@""];
      tf.translatesAutoresizingMaskIntoConstraints = NO;
      tf.lineBreakMode = NSLineBreakByTruncatingTail;
      [cell addSubview:tf];
      cell.textField = tf;
      [NSLayoutConstraint activateConstraints:@[
        [tf.leadingAnchor constraintEqualToAnchor:cell.leadingAnchor
                                         constant:4.0],
        [tf.trailingAnchor constraintEqualToAnchor:cell.trailingAnchor
                                          constant:-4.0],
        [tf.centerYAnchor constraintEqualToAnchor:cell.centerYAnchor],
      ]];
    }
    if ([ident isEqualToString:@"name"]) {
      cell.textField.stringValue = m.name ?: @"";
      cell.textField.font = [NSFont systemFontOfSize:12.0];
    } else if ([ident isEqualToString:@"format"]) {
      cell.textField.stringValue =
          [CheatLibraryManager displayNameForFormat:m.format];
      cell.textField.font = [NSFont systemFontOfSize:11.5];
      cell.textField.textColor = [NSColor secondaryLabelColor];
    } else if ([ident isEqualToString:@"code"]) {
      cell.textField.stringValue = m.code ?: @"";
      cell.textField.font =
          [NSFont monospacedSystemFontOfSize:11.5 weight:NSFontWeightRegular];
      cell.textField.textColor = [NSColor secondaryLabelColor];
    }
    return cell;
  }

  if (tableView == _libraryTable) {
    if (row < 0 || static_cast<NSUInteger>(row) >= _libraryItems.count)
      return nil;
    CheatLibraryItem *item = _libraryItems[row];
    NSTableCellView *cell = [tableView makeViewWithIdentifier:ident owner:self];
    if (!cell) {
      cell = [[NSTableCellView alloc] initWithFrame:NSZeroRect];
      cell.identifier = ident;
      NSTextField *tf = [NSTextField labelWithString:@""];
      tf.translatesAutoresizingMaskIntoConstraints = NO;
      tf.lineBreakMode = NSLineBreakByTruncatingTail;
      tf.font = [NSFont systemFontOfSize:12.0];
      [cell addSubview:tf];
      cell.textField = tf;
      [NSLayoutConstraint activateConstraints:@[
        [tf.leadingAnchor constraintEqualToAnchor:cell.leadingAnchor
                                         constant:4.0],
        [tf.trailingAnchor constraintEqualToAnchor:cell.trailingAnchor
                                          constant:-4.0],
        [tf.centerYAnchor constraintEqualToAnchor:cell.centerYAnchor],
      ]];
    }
    if (item.matchScore >= 500) {
      cell.textField.stringValue =
          [NSString stringWithFormat:@"★ %@", item.displayName];
      cell.textField.font =
          [NSFont systemFontOfSize:12.0 weight:NSFontWeightSemibold];
      cell.textField.textColor = [NSColor systemBlueColor];
    } else {
      cell.textField.stringValue = item.displayName ?: @"";
      cell.textField.font = [NSFont systemFontOfSize:12.0];
      cell.textField.textColor = [NSColor labelColor];
    }
    return cell;
  }

  if (tableView == _previewTable) {
    if (row < 0 || static_cast<NSUInteger>(row) >= _previewEntries.count)
      return nil;
    CheatEntryModel *m = _previewEntries[row];
    NSTableCellView *cell = [tableView makeViewWithIdentifier:ident owner:self];
    if (!cell) {
      cell = [[NSTableCellView alloc] initWithFrame:NSZeroRect];
      cell.identifier = ident;
      NSTextField *tf = [NSTextField labelWithString:@""];
      tf.translatesAutoresizingMaskIntoConstraints = NO;
      tf.lineBreakMode = NSLineBreakByTruncatingTail;
      [cell addSubview:tf];
      cell.textField = tf;
      [NSLayoutConstraint activateConstraints:@[
        [tf.leadingAnchor constraintEqualToAnchor:cell.leadingAnchor
                                         constant:4.0],
        [tf.trailingAnchor constraintEqualToAnchor:cell.trailingAnchor
                                          constant:-4.0],
        [tf.centerYAnchor constraintEqualToAnchor:cell.centerYAnchor],
      ]];
    }
    if ([ident isEqualToString:@"pname"]) {
      cell.textField.stringValue = m.name ?: @"";
      cell.textField.font = [NSFont systemFontOfSize:12.0];
    } else {
      cell.textField.stringValue = m.code ?: @"";
      cell.textField.font =
          [NSFont monospacedSystemFontOfSize:11.0 weight:NSFontWeightRegular];
      cell.textField.textColor = [NSColor secondaryLabelColor];
    }
    return cell;
  }

  return nil;
}

- (void)tableViewSelectionDidChange:(NSNotification *)notification {
  NSTableView *tv = notification.object;
  if (tv == _cheatsTable) {
    [self refreshSummaryAndButtons];
  } else if (tv == _libraryTable) {
    [self updatePreviewForLibraryRow:_libraryTable.selectedRow];
  }
}

- (void)controlTextDidChange:(NSNotification *)notification {
  id obj = notification.object;
  if (obj == _cheatFilterField) {
    [self rebuildFilteredEntries];
    [_cheatsTable reloadData];
    [self refreshSummaryAndButtons];
  } else if (obj == _librarySearchField) {
    [self refreshLibraryData];
  }
}

- (void)windowWillClose:(NSNotification *)notification {
  (void)notification;
  if (self.onWindowWillClose) {
    self.onWindowWillClose();
  }
}

@end

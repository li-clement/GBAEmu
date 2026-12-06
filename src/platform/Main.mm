#import "MetalView.h"
#import "CheatLibraryManager.h"
#import "CheatWindowController.h"
#import <Cocoa/Cocoa.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <chrono>

// 顶部硬件实时性能监视栏（不抢占键盘第一响应者焦点）
@interface PerfHudBarView : NSView
@property(strong, nonatomic) NSTextField *label;
@property(weak, nonatomic) NSView *focusTarget;
- (void)setAttributedStatus:(NSAttributedString *)text;
@end

@implementation PerfHudBarView

- (instancetype)initWithFrame:(NSRect)frame {
  if ((self = [super initWithFrame:frame])) {
    self.wantsLayer = YES;
    self.layer.backgroundColor =
        [NSColor colorWithRed:0.063 green:0.082 blue:0.118 alpha:1.0].CGColor;

    // 底部 1pt 细分割线，清晰区分监控条与游戏画面
    NSView *divider = [[NSView alloc] initWithFrame:NSZeroRect];
    divider.translatesAutoresizingMaskIntoConstraints = NO;
    divider.wantsLayer = YES;
    divider.layer.backgroundColor =
        [NSColor colorWithWhite:1.0 alpha:0.14].CGColor;
    [self addSubview:divider];

    _label = [NSTextField labelWithString:@"正在初始化 CPU / GPU / AMX 性能采样..."];
    _label.translatesAutoresizingMaskIntoConstraints = NO;
    _label.editable = NO;
    _label.selectable = NO;
    _label.bezeled = NO;
    _label.drawsBackground = NO;
    _label.lineBreakMode = NSLineBreakByTruncatingTail;
    _label.maximumNumberOfLines = 1;
    _label.font = [NSFont monospacedSystemFontOfSize:11.0
                                              weight:NSFontWeightMedium];
    _label.textColor = [NSColor colorWithWhite:0.86 alpha:1.0];
    [self addSubview:_label];

    [NSLayoutConstraint activateConstraints:@[
      [divider.leadingAnchor constraintEqualToAnchor:self.leadingAnchor],
      [divider.trailingAnchor constraintEqualToAnchor:self.trailingAnchor],
      [divider.bottomAnchor constraintEqualToAnchor:self.bottomAnchor],
      [divider.heightAnchor constraintEqualToConstant:1.0],

      [_label.leadingAnchor constraintEqualToAnchor:self.leadingAnchor
                                           constant:10.0],
      [_label.trailingAnchor constraintEqualToAnchor:self.trailingAnchor
                                            constant:-10.0],
      [_label.centerYAnchor constraintEqualToAnchor:self.centerYAnchor],
    ]];
  }
  return self;
}

- (BOOL)acceptsFirstResponder {
  return NO;
}

- (void)mouseDown:(NSEvent *)event {
  (void)event;
  if (self.window && self.focusTarget) {
    [self.window makeFirstResponder:self.focusTarget];
  }
}

- (void)setAttributedStatus:(NSAttributedString *)text {
  _label.attributedStringValue = text;
}

@end

// 待机欢迎封面视图：铺设高清默认背景图、底部引导打开 ROM 按钮与文件拖放高亮反馈
@interface IdleWallpaperView : NSView
@property(nonatomic, copy) void (^onOpenROMRequested)(void);
@property(nonatomic, copy) void (^onSelectBiosRequested)(void);
@property(nonatomic, copy) void (^onDroppedROM)(NSString *romPath);
- (void)updateBiosStatusWithLoaded:(BOOL)loaded biosPath:(NSString *)biosPath;
@end

@implementation IdleWallpaperView {
  NSView *_dropHighlightBorder;
  NSTextField *_biosStatusLabel;
}

- (instancetype)initWithFrame:(NSRect)frame {
  if ((self = [super initWithFrame:frame])) {
    self.wantsLayer = YES;
    self.layer.backgroundColor =
        [NSColor colorWithRed:11.0 / 255.0
                        green:13.0 / 255.0
                         blue:31.0 / 255.0
                        alpha:1.0]
            .CGColor;

    NSImage *bgImage = [self loadWallpaperImage];
    if (bgImage) {
      // 以 2x Retina 逻辑尺寸显示 1440x960 原图，并降级约束优先级防止撑大窗口
      bgImage.size = NSMakeSize(720.0, 480.0);
    }
    NSImageView *imageView = [[NSImageView alloc] initWithFrame:NSZeroRect];
    imageView.translatesAutoresizingMaskIntoConstraints = NO;
    imageView.imageScaling = NSImageScaleProportionallyUpOrDown;
    imageView.imageAlignment = NSImageAlignCenter;
    imageView.image = bgImage;
    [imageView
        setContentCompressionResistancePriority:NSLayoutPriorityFittingSizeCompression
                                 forOrientation:
                                     NSLayoutConstraintOrientationHorizontal];
    [imageView
        setContentCompressionResistancePriority:NSLayoutPriorityFittingSizeCompression
                                 forOrientation:
                                     NSLayoutConstraintOrientationVertical];
    [imageView setContentHuggingPriority:1
                          forOrientation:NSLayoutConstraintOrientationHorizontal];
    [imageView setContentHuggingPriority:1
                          forOrientation:NSLayoutConstraintOrientationVertical];
    [self addSubview:imageView];

    // 底部半透明引导操作卡片（严格克制不遮挡画面中央 GBA 主视觉）
    NSView *actionCard = [[NSView alloc] initWithFrame:NSZeroRect];
    actionCard.translatesAutoresizingMaskIntoConstraints = NO;
    actionCard.wantsLayer = YES;
    actionCard.layer.backgroundColor =
        [NSColor colorWithRed:18.0 / 255.0
                        green:22.0 / 255.0
                         blue:52.0 / 255.0
                        alpha:0.84]
            .CGColor;
    actionCard.layer.cornerRadius = 16.0;
    actionCard.layer.borderWidth = 1.0;
    actionCard.layer.borderColor =
        [NSColor colorWithRed:145.0 / 255.0
                        green:156.0 / 255.0
                         blue:255.0 / 255.0
                        alpha:0.26]
            .CGColor;
    [self addSubview:actionCard];

    NSButton *openBtn = [NSButton buttonWithTitle:@"打开游戏 ROM (⌘O)"
                                           target:self
                                           action:@selector(handleOpenClick:)];
    openBtn.translatesAutoresizingMaskIntoConstraints = NO;
    openBtn.bezelStyle = NSBezelStyleRounded;
    openBtn.controlSize = NSControlSizeLarge;
    openBtn.keyEquivalent = @"";
    if (@available(macOS 10.14, *)) {
      openBtn.contentTintColor = [NSColor whiteColor];
    }
    openBtn.font = [NSFont systemFontOfSize:13.0 weight:NSFontWeightSemibold];

    NSButton *biosBtn = [NSButton buttonWithTitle:@"选择 BIOS 目录 (⌘B)"
                                           target:self
                                           action:@selector(handleBiosClick:)];
    biosBtn.translatesAutoresizingMaskIntoConstraints = NO;
    biosBtn.bezelStyle = NSBezelStyleRounded;
    biosBtn.controlSize = NSControlSizeLarge;
    biosBtn.keyEquivalent = @"";
    biosBtn.font = [NSFont systemFontOfSize:13.0 weight:NSFontWeightMedium];

    NSStackView *btnRow =
        [NSStackView stackViewWithViews:@[ openBtn, biosBtn ]];
    btnRow.translatesAutoresizingMaskIntoConstraints = NO;
    btnRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    btnRow.spacing = 12.0;

    NSTextField *hintLabel = [NSTextField
        labelWithString:@"将 .gba 游戏文件直接拖放到此处，或从 Finder 双击启动"];
    hintLabel.translatesAutoresizingMaskIntoConstraints = NO;
    hintLabel.font = [NSFont systemFontOfSize:11.5 weight:NSFontWeightRegular];
    hintLabel.textColor =
        [NSColor colorWithRed:0.74 green:0.79 blue:0.94 alpha:0.90];
    hintLabel.alignment = NSTextAlignmentCenter;

    _biosStatusLabel = [NSTextField labelWithString:@""];
    _biosStatusLabel.translatesAutoresizingMaskIntoConstraints = NO;
    _biosStatusLabel.font =
        [NSFont monospacedSystemFontOfSize:11.0 weight:NSFontWeightMedium];
    _biosStatusLabel.alignment = NSTextAlignmentCenter;
    _biosStatusLabel.lineBreakMode = NSLineBreakByTruncatingMiddle;

    [actionCard addSubview:btnRow];
    [actionCard addSubview:hintLabel];
    [actionCard addSubview:_biosStatusLabel];

    // 拖放悬停时的柔和发光边框提示
    _dropHighlightBorder = [[NSView alloc] initWithFrame:NSZeroRect];
    _dropHighlightBorder.translatesAutoresizingMaskIntoConstraints = NO;
    _dropHighlightBorder.wantsLayer = YES;
    _dropHighlightBorder.layer.backgroundColor = [NSColor clearColor].CGColor;
    _dropHighlightBorder.layer.borderWidth = 3.0;
    _dropHighlightBorder.layer.borderColor =
        [NSColor colorWithRed:0.36 green:0.88 blue:1.0 alpha:0.85].CGColor;
    _dropHighlightBorder.hidden = YES;
    [self addSubview:_dropHighlightBorder];

    [NSLayoutConstraint activateConstraints:@[
      [imageView.topAnchor constraintEqualToAnchor:self.topAnchor],
      [imageView.leadingAnchor constraintEqualToAnchor:self.leadingAnchor],
      [imageView.trailingAnchor constraintEqualToAnchor:self.trailingAnchor],
      [imageView.bottomAnchor constraintEqualToAnchor:self.bottomAnchor],

      [actionCard.centerXAnchor constraintEqualToAnchor:self.centerXAnchor],
      [actionCard.bottomAnchor constraintEqualToAnchor:self.bottomAnchor
                                              constant:-24.0],
      [actionCard.widthAnchor constraintEqualToConstant:430.0],

      [btnRow.topAnchor constraintEqualToAnchor:actionCard.topAnchor
                                       constant:14.0],
      [btnRow.centerXAnchor constraintEqualToAnchor:actionCard.centerXAnchor],

      [hintLabel.topAnchor constraintEqualToAnchor:btnRow.bottomAnchor
                                          constant:8.0],
      [hintLabel.leadingAnchor constraintEqualToAnchor:actionCard.leadingAnchor
                                              constant:16.0],
      [hintLabel.trailingAnchor
          constraintEqualToAnchor:actionCard.trailingAnchor
                         constant:-16.0],

      [_biosStatusLabel.topAnchor constraintEqualToAnchor:hintLabel.bottomAnchor
                                                 constant:4.0],
      [_biosStatusLabel.leadingAnchor
          constraintEqualToAnchor:actionCard.leadingAnchor
                         constant:16.0],
      [_biosStatusLabel.trailingAnchor
          constraintEqualToAnchor:actionCard.trailingAnchor
                         constant:-16.0],
      [_biosStatusLabel.bottomAnchor
          constraintEqualToAnchor:actionCard.bottomAnchor
                         constant:-12.0],

      [_dropHighlightBorder.topAnchor constraintEqualToAnchor:self.topAnchor],
      [_dropHighlightBorder.leadingAnchor
          constraintEqualToAnchor:self.leadingAnchor],
      [_dropHighlightBorder.trailingAnchor
          constraintEqualToAnchor:self.trailingAnchor],
      [_dropHighlightBorder.bottomAnchor
          constraintEqualToAnchor:self.bottomAnchor],
    ]];

    [self registerForDraggedTypes:@[ NSPasteboardTypeFileURL ]];
  }
  return self;
}

- (NSImage *)loadWallpaperImage {
  NSFileManager *fm = [NSFileManager defaultManager];
  NSString *resPath = [[NSBundle mainBundle] pathForResource:@"DefaultWallpaper"
                                                      ofType:@"png"];
  if (resPath && [fm fileExistsAtPath:resPath]) {
    return [[NSImage alloc] initWithContentsOfFile:resPath];
  }
  NSString *execDir = [[[NSProcessInfo processInfo] arguments][0]
      stringByDeletingLastPathComponent];
  NSString *dir = execDir;
  for (int i = 0; i < 4; ++i) {
    NSString *cand =
        [dir stringByAppendingPathComponent:@"assets/DefaultWallpaper.png"];
    if ([fm fileExistsAtPath:cand]) {
      return [[NSImage alloc] initWithContentsOfFile:cand];
    }
    NSString *parent = [dir stringByDeletingLastPathComponent];
    if (!parent || [parent isEqualToString:dir])
      break;
    dir = parent;
  }
  NSString *cwdCand = [[fm currentDirectoryPath]
      stringByAppendingPathComponent:@"assets/DefaultWallpaper.png"];
  if ([fm fileExistsAtPath:cwdCand]) {
    return [[NSImage alloc] initWithContentsOfFile:cwdCand];
  }
  return nil;
}

- (void)handleOpenClick:(id)sender {
  (void)sender;
  if (self.onOpenROMRequested) {
    self.onOpenROMRequested();
  }
}

- (void)handleBiosClick:(id)sender {
  (void)sender;
  if (self.onSelectBiosRequested) {
    self.onSelectBiosRequested();
  }
}

- (void)updateBiosStatusWithLoaded:(BOOL)loaded biosPath:(NSString *)biosPath {
  if (loaded && biosPath.length > 0) {
    _biosStatusLabel.stringValue = [NSString
        stringWithFormat:@"BIOS 已就绪: %@ (已记住位置)",
                         [biosPath lastPathComponent]];
    _biosStatusLabel.textColor =
        [NSColor colorWithRed:0.42 green:0.93 blue:0.65 alpha:0.95];
  } else {
    _biosStatusLabel.stringValue =
        @"BIOS 未配置：请先点击「选择 BIOS 目录」以保证游戏正常启动";
    _biosStatusLabel.textColor =
        [NSColor colorWithRed:1.00 green:0.80 blue:0.38 alpha:0.95];
  }
}

- (NSURL *)validDraggedROMURLFromInfo:(id<NSDraggingInfo>)sender {
  NSPasteboard *pb = [sender draggingPasteboard];
  NSArray<NSURL *> *urls = [pb
      readObjectsForClasses:@[ [NSURL class] ]
                    options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
  for (NSURL *url in urls) {
    NSString *ext = url.pathExtension.lowercaseString;
    if ([ext isEqualToString:@"gba"] || [ext isEqualToString:@"bin"]) {
      return url;
    }
  }
  return nil;
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
  if ([self validDraggedROMURLFromInfo:sender]) {
    _dropHighlightBorder.hidden = NO;
    return NSDragOperationCopy;
  }
  return NSDragOperationNone;
}

- (void)draggingExited:(id<NSDraggingInfo>)sender {
  (void)sender;
  _dropHighlightBorder.hidden = YES;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
  _dropHighlightBorder.hidden = YES;
  NSURL *url = [self validDraggedROMURLFromInfo:sender];
  if (!url)
    return NO;
  if (self.onDroppedROM) {
    self.onDroppedROM([url path]);
  }
  return YES;
}

@end

// AppDelegate 接口
@interface AppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(strong, nonatomic) NSWindow *window;
@property(strong, nonatomic) MetalView *metalView;
@property(strong, nonatomic) IdleWallpaperView *welcomeView;
@property(strong, nonatomic) PerfHudBarView *hudBar;
@property(strong, nonatomic) NSLayoutConstraint *hudHeightConstraint;
@property(strong, nonatomic) NSTimer *perfTimer;
@property(assign, nonatomic) BOOL hudVisible;
@property(assign, nonatomic) BOOL hudDetailBreakdown;
@property(strong, nonatomic) NSArray<NSMenuItem *> *modeMenuItems;
@property(strong, nonatomic) NSArray<NSMenuItem *> *filterMenuItems;
@property(strong, nonatomic) NSMenuItem *lcdMenuItem;
@property(strong, nonatomic) NSMenuItem *hudMenuItem;
@property(strong, nonatomic) NSMenuItem *detailHudMenuItem;
@property(strong, nonatomic) id<NSObject> activityToken;

// 即时存档菜单状态与 HUD 轻提示
@property(assign, nonatomic) NSInteger currentStateSlot;
@property(strong, nonatomic) NSMenuItem *quickSaveMenuItem;
@property(strong, nonatomic) NSMenuItem *quickLoadMenuItem;
@property(strong, nonatomic) NSMenuItem *saveAsStateMenuItem;
@property(strong, nonatomic) NSMenuItem *loadFileStateMenuItem;
@property(strong, nonatomic) NSMenuItem *biosStatusMenuItem;
@property(strong, nonatomic) NSArray<NSMenuItem *> *slotMenuItems;
@property(copy, nonatomic) NSString *hudToastText;
@property(strong, nonatomic) NSColor *hudToastColor;
@property(assign, nonatomic) std::chrono::steady_clock::time_point hudToastExpire;
@property(copy, nonatomic) NSString *pendingRomPath;

// 金手指管理器与菜单状态
@property(strong, nonatomic) CheatWindowController *cheatWindowController;
@property(strong, nonatomic) NSArray<CheatEntryModel *> *currentCheatEntries;
@property(strong, nonatomic) NSMenuItem *cheatsToggleMenuItem;
@property(strong, nonatomic) NSMenuItem *importCheatMenuItem;
@property(strong, nonatomic) NSMenuItem *cheatStatusMenuItem;
@property(assign, nonatomic) BOOL isTerminating;
@end

static NSColor *colorForFps(double fps) {
  if (fps >= 55.0)
    return [NSColor colorWithRed:0.35 green:0.92 blue:0.55 alpha:1.0];
  if (fps >= 40.0)
    return [NSColor colorWithRed:1.00 green:0.76 blue:0.28 alpha:1.0];
  return [NSColor colorWithRed:1.00 green:0.40 blue:0.40 alpha:1.0];
}

static NSColor *colorForLoad(double pct, double warnPct, double highPct,
                             NSColor *normalColor) {
  if (pct >= highPct)
    return [NSColor colorWithRed:1.00 green:0.42 blue:0.42 alpha:1.0];
  if (pct >= warnPct)
    return [NSColor colorWithRed:1.00 green:0.78 blue:0.32 alpha:1.0];
  return normalColor;
}

@implementation AppDelegate

- (void)applicationDidFinishLaunching:(NSNotification *)aNotification {
  (void)aNotification;
  // 让命令行启动的应用显示为前台 GUI 应用
  [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
  [NSApp activateIgnoringOtherApps:YES];

  // 非 .app Bundle 裸二进制启动时从开发/工作目录兜底加载图标到 Dock
  NSString *bundleExt =
      [[[NSBundle mainBundle] bundlePath] pathExtension].lowercaseString;
  if (![bundleExt isEqualToString:@"app"]) {
    NSString *iconPath =
        [[NSBundle mainBundle] pathForResource:@"AppIcon" ofType:@"icns"];
    if (!iconPath) {
      NSString *execDir = [[[NSProcessInfo processInfo] arguments][0]
          stringByDeletingLastPathComponent];
      NSString *rootCand = [[execDir stringByDeletingLastPathComponent]
          stringByAppendingPathComponent:@"assets/AppIcon.png"];
      if ([[NSFileManager defaultManager] fileExistsAtPath:rootCand]) {
        iconPath = rootCand;
      } else {
        NSString *cwdCand = [[[NSFileManager defaultManager] currentDirectoryPath]
            stringByAppendingPathComponent:@"assets/AppIcon.png"];
        if ([[NSFileManager defaultManager] fileExistsAtPath:cwdCand]) {
          iconPath = cwdCand;
        }
      }
    }
    if (iconPath) {
      NSImage *iconImg = [[NSImage alloc] initWithContentsOfFile:iconPath];
      if (iconImg) {
        [NSApp setApplicationIconImage:iconImg];
      }
    }
  }

  static constexpr CGFloat kHudHeight = 28.0;
  // 窗口保持下方 720x480 游戏画面完整 3:2 比例，顶部预留 28pt 硬件监控栏
  NSRect frame = NSMakeRect(0, 0, 240 * 3, 160 * 3 + kHudHeight);
  NSUInteger styleMask = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                         NSWindowStyleMaskMiniaturizable |
                         NSWindowStyleMaskResizable;

  self.window = [[NSWindow alloc] initWithContentRect:frame
                                            styleMask:styleMask
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  [self.window setTitle:@"M1 GBA Emulator"];
  [self.window setMinSize:NSMakeSize(560, 320)];
  [self.window setDelegate:self];

  // 构建顶栏 HUD + 下方 MetalView 容器布局
  NSView *container = [[NSView alloc] initWithFrame:frame];
  self.hudVisible = YES;
  self.hudDetailBreakdown = NO;
  self.currentStateSlot = 1;
  self.hudToastExpire = std::chrono::steady_clock::time_point{};

  self.hudBar = [[PerfHudBarView alloc] initWithFrame:NSZeroRect];
  self.hudBar.translatesAutoresizingMaskIntoConstraints = NO;

  self.metalView = [[MetalView alloc] initWithFrame:NSZeroRect];
  self.metalView.translatesAutoresizingMaskIntoConstraints = NO;
  self.hudBar.focusTarget = self.metalView;

  __weak AppDelegate *weakSelf = self;
  self.metalView.onROMLoaded = ^(NSString *romPath) {
    AppDelegate *strongSelf = weakSelf;
    if (!strongSelf)
      return;
    [strongSelf handleROMLoadedAtPath:romPath];
  };

  self.welcomeView = [[IdleWallpaperView alloc] initWithFrame:NSZeroRect];
  self.welcomeView.translatesAutoresizingMaskIntoConstraints = NO;
  self.welcomeView.onOpenROMRequested = ^{
    AppDelegate *strongSelf = weakSelf;
    if (strongSelf) {
      [strongSelf openDocument:nil];
    }
  };
  self.welcomeView.onSelectBiosRequested = ^{
    AppDelegate *strongSelf = weakSelf;
    if (strongSelf) {
      [strongSelf selectBiosDirectory:nil];
    }
  };
  self.welcomeView.onDroppedROM = ^(NSString *romPath) {
    AppDelegate *strongSelf = weakSelf;
    if (strongSelf) {
      [strongSelf openROMFileAtPath:romPath];
    }
  };

  [container addSubview:self.hudBar];
  [container addSubview:self.metalView];
  [container addSubview:self.welcomeView];

  self.hudHeightConstraint =
      [self.hudBar.heightAnchor constraintEqualToConstant:kHudHeight];

  [NSLayoutConstraint activateConstraints:@[
    [self.hudBar.topAnchor constraintEqualToAnchor:container.topAnchor],
    [self.hudBar.leadingAnchor constraintEqualToAnchor:container.leadingAnchor],
    [self.hudBar.trailingAnchor constraintEqualToAnchor:container.trailingAnchor],
    self.hudHeightConstraint,

    [self.metalView.topAnchor constraintEqualToAnchor:self.hudBar.bottomAnchor],
    [self.metalView.leadingAnchor
        constraintEqualToAnchor:container.leadingAnchor],
    [self.metalView.trailingAnchor
        constraintEqualToAnchor:container.trailingAnchor],
    [self.metalView.bottomAnchor constraintEqualToAnchor:container.bottomAnchor],

    [self.welcomeView.topAnchor
        constraintEqualToAnchor:self.hudBar.bottomAnchor],
    [self.welcomeView.leadingAnchor
        constraintEqualToAnchor:container.leadingAnchor],
    [self.welcomeView.trailingAnchor
        constraintEqualToAnchor:container.trailingAnchor],
    [self.welcomeView.bottomAnchor
        constraintEqualToAnchor:container.bottomAnchor],
  ]];

  [self.window setContentView:container];
  [self.window setContentSize:frame.size];
  [self.window center];
  [self.window makeKeyAndOrderFront:nil];
  [self.window makeFirstResponder:self.metalView];

  [self setupMenu];
  [self syncMenuStates];
  [self refreshPerfHud];
  [self startPerfHudTimer];

  // 若冷启动前由 LaunchServices / 命令行参数暂存了待打开 ROM，则立即加载
  if (self.pendingRomPath.length > 0) {
    NSString *path = [self.pendingRomPath copy];
    self.pendingRomPath = nil;
    [self openROMFileAtPath:path];
  }

  // 阻止 macOS App Nap 对实时 60 FPS 仿真后台线程降频调度
  self.activityToken = [[NSProcessInfo processInfo]
      beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep |
                               NSActivityLatencyCritical
                        reason:@"GBA 60FPS Real-Time Emulation"];
}

- (void)closeAllAuxiliaryWindows {
  [[CheatLibraryManager sharedManager] cancelDownload];

  if (self.cheatWindowController) {
    self.cheatWindowController.onWindowWillClose = nil;
    self.cheatWindowController.onEntriesChanged = nil;
    self.cheatWindowController.onLibraryUpdated = nil;
  }

  for (NSWindow *sheet in [self.window.sheets copy]) {
    [self.window endSheet:sheet returnCode:NSModalResponseCancel];
    [sheet orderOut:nil];
  }

  // 主窗口关闭或应用退出时同步关闭全部辅助子窗口（金手指、控制台、关于窗口及各类面板）
  for (NSWindow *win in [[NSApp windows] copy]) {
    if (win == self.window)
      continue;
    for (NSWindow *sheet in [win.sheets copy]) {
      [win endSheet:sheet returnCode:NSModalResponseCancel];
      [sheet orderOut:nil];
    }
    [win orderOut:nil];
    [win close];
  }
  self.cheatWindowController = nil;
}

- (void)windowDidBecomeKey:(NSNotification *)notification {
  (void)notification;
  if (self.window && self.metalView) {
    [self.window makeFirstResponder:self.metalView];
  }
}

- (void)windowWillClose:(NSNotification *)notification {
  if (notification.object == self.window && !self.isTerminating) {
    self.isTerminating = YES;
    [self closeAllAuxiliaryWindows];
    [NSApp terminate:nil];
  }
}

- (void)applicationWillTerminate:(NSNotification *)notification {
  (void)notification;
  self.isTerminating = YES;
  [self closeAllAuxiliaryWindows];
  if (self.perfTimer) {
    [self.perfTimer invalidate];
    self.perfTimer = nil;
  }
  if (self.activityToken) {
    [[NSProcessInfo processInfo] endActivity:self.activityToken];
    self.activityToken = nil;
  }
  // 退出前优雅停机后台仿真与音频队列并保存存档
  [self.metalView shutdown];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:
    (NSApplication *)sender {
  (void)sender;
  return YES;
}

- (void)startPerfHudTimer {
  __weak AppDelegate *weakSelf = self;
  self.perfTimer = [NSTimer
      timerWithTimeInterval:0.25
                    repeats:YES
                      block:^(NSTimer *timer) {
                        (void)timer;
                        AppDelegate *strongSelf = weakSelf;
                        if (strongSelf) {
                          [strongSelf refreshPerfHud];
                        }
                      }];
  [[NSRunLoop mainRunLoop] addTimer:self.perfTimer
                            forMode:NSRunLoopCommonModes];
}

- (void)showHudToast:(NSString *)message isError:(BOOL)isError {
  self.hudToastText = message;
  self.hudToastColor =
      isError ? [NSColor colorWithRed:1.00 green:0.42 blue:0.42 alpha:1.0]
              : [NSColor colorWithRed:0.35 green:0.95 blue:0.65 alpha:1.0];
  self.hudToastExpire =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  NSLog(@"State: %@", message);
  [self refreshPerfHud];
}

- (void)refreshPerfHud {
  if (!self.hudVisible || !self.metalView || !self.hudBar)
    return;

  if (self.hudToastText.length > 0 &&
      std::chrono::steady_clock::now() < self.hudToastExpire) {
    NSFont *boldMonoFont =
        [NSFont monospacedSystemFontOfSize:11.0 weight:NSFontWeightBold];
    NSAttributedString *toastStr = [[NSAttributedString alloc]
        initWithString:[NSString stringWithFormat:@"★ %@", self.hudToastText]
            attributes:@{
              NSForegroundColorAttributeName : self.hudToastColor,
              NSFontAttributeName : boldMonoFont,
            }];
    [self.hudBar setAttributedStatus:toastStr];
    return;
  }
  self.hudToastText = nil;

  const EmulatorPerfSnapshot snap = [self.metalView samplePerformanceSnapshot];
  NSFont *monoFont =
      [NSFont monospacedSystemFontOfSize:11.0 weight:NSFontWeightMedium];
  NSFont *boldMonoFont =
      [NSFont monospacedSystemFontOfSize:11.0 weight:NSFontWeightBold];

  NSColor *dimColor = [NSColor colorWithWhite:0.55 alpha:1.0];
  NSColor *labelColor = [NSColor colorWithWhite:0.78 alpha:1.0];
  NSColor *cpuBaseColor =
      [NSColor colorWithRed:0.65 green:0.86 blue:1.00 alpha:1.0];
  NSColor *gpuBaseColor =
      [NSColor colorWithRed:0.66 green:0.95 blue:0.76 alpha:1.0];
  NSColor *amxBaseColor =
      [NSColor colorWithRed:0.32 green:0.92 blue:0.98 alpha:1.0];
  NSColor *neonBaseColor =
      [NSColor colorWithRed:0.78 green:0.74 blue:1.00 alpha:1.0];
  NSColor *memColor =
      [NSColor colorWithRed:0.92 green:0.88 blue:0.64 alpha:1.0];

  NSMutableAttributedString *str = [[NSMutableAttributedString alloc] init];
  auto appendPart = ^(NSString *text, NSColor *color, NSFont *font) {
    NSAttributedString *part = [[NSAttributedString alloc]
        initWithString:text
            attributes:@{
              NSForegroundColorAttributeName : color,
              NSFontAttributeName : font,
            }];
    [str appendAttributedString:part];
  };

  NSString *modeTag = @"AMX+NEON 3x";
  switch (snap.mode) {
  case RenderPipelineModeAMXAuto:
    modeTag = @"AMX+NEON 3x";
    break;
  case RenderPipelineModeAccelerate:
    modeTag = @"Accelerate 3x";
    break;
  case RenderPipelineModeAMXDirect:
    modeTag = @"AMXDirect 3x";
    break;
  case RenderPipelineModeNEON:
    modeTag = @"NEON 3x";
    break;
  case RenderPipelineModeMetalGPU:
    modeTag = @"MetalGPU";
    break;
  }
  NSString *filterTag = @"";
  if (snap.mode != RenderPipelineModeMetalGPU) {
    switch (snap.filterMode) {
    case UpscaleFilterModePixelSharp:
      filterTag = @"·Sharp";
      break;
    case UpscaleFilterModeLCDGrid:
      filterTag = @"·Grid";
      break;
    case UpscaleFilterModeLanczos3:
      filterTag = @"·Lanczos";
      break;
    }
  }
  NSString *lcdTag = snap.lcdColorEnabled ? @"+LCD" : @"";

  // 待机未加载游戏时展示简洁的欢迎提示，避免误显示 0.0 FPS
  if (![self.metalView isGameLoaded]) {
    appendPart(@"● ", amxBaseColor, boldMonoFont);
    appendPart(@"待机中", gpuBaseColor, boldMonoFont);
    appendPart(@" │ ", dimColor, monoFont);
    appendPart(@"按 ⌘O 打开或拖放 .gba 游戏 ROM", labelColor, monoFont);
    appendPart(@" │ ", dimColor, monoFont);
    appendPart([NSString stringWithFormat:@"管线 %@%@%@", modeTag, filterTag,
                                          lcdTag],
               amxBaseColor, boldMonoFont);
    [self.hudBar setAttributedStatus:str];
    return;
  }

  // FPS
  appendPart(@"● ", colorForFps(snap.fps), boldMonoFont);
  appendPart([NSString stringWithFormat:@"%5.1f FPS", snap.fps],
             colorForFps(snap.fps), boldMonoFont);
  appendPart(@" │ ", dimColor, monoFont);

  if (self.hudDetailBreakdown) {
    // 详细帧耗时分布视图：直观对比 Core / Post / GPU / AMX / NEON 毫秒耗时
    appendPart(@"Core ", labelColor, monoFont);
    appendPart([NSString stringWithFormat:@"%4.2fms", snap.coreFrameMs],
               cpuBaseColor, boldMonoFont);
    appendPart(@" │ ", dimColor, monoFont);

    appendPart(@"Post ", labelColor, monoFont);
    appendPart([NSString stringWithFormat:@"%4.2fms", snap.postFrameMs],
               amxBaseColor, boldMonoFont);
    appendPart(@" │ ", dimColor, monoFont);

    appendPart(@"GPU ", labelColor, monoFont);
    appendPart([NSString stringWithFormat:@"%4.2fms", snap.gpuFrameMs],
               gpuBaseColor, boldMonoFont);
    appendPart(@" │ ", dimColor, monoFont);

    appendPart(@"AMX ", labelColor, monoFont);
    if (snap.mode == RenderPipelineModeMetalGPU ||
        snap.mode == RenderPipelineModeNEON ||
        (snap.amxDutyPct < 0.05 && snap.amxFrameMs < 0.005)) {
      appendPart(@"IDLE", dimColor, monoFont);
    } else {
      appendPart([NSString stringWithFormat:@"%4.2fms", snap.amxFrameMs],
                 amxBaseColor, boldMonoFont);
    }
    appendPart(@" │ ", dimColor, monoFont);

    appendPart(@"NEON ", labelColor, monoFont);
    appendPart([NSString stringWithFormat:@"%4.2fms", snap.neonFrameMs],
               neonBaseColor, monoFont);
    appendPart(@" │ ", dimColor, monoFont);

    appendPart([NSString stringWithFormat:@"CPU %4.1f%%", snap.cpuProcessPct],
               colorForLoad(snap.cpuProcessPct, 80.0, 140.0, cpuBaseColor),
               monoFont);
    appendPart(@" │ ", dimColor, monoFont);
  } else {
    // 默认紧凑硬件监控视图
    appendPart(@"CPU ", labelColor, monoFont);
    appendPart([NSString stringWithFormat:@"%4.1f%% (%.2fms)",
                                          snap.cpuProcessPct, snap.emuFrameMs],
               colorForLoad(snap.cpuProcessPct, 80.0, 140.0, cpuBaseColor),
               boldMonoFont);
    appendPart(@" │ ", dimColor, monoFont);

    appendPart(@"GPU ", labelColor, monoFont);
    appendPart([NSString stringWithFormat:@"%4.1f%% (%.2fms)", snap.gpuDutyPct,
                                          snap.gpuFrameMs],
               colorForLoad(snap.gpuDutyPct, 45.0, 80.0, gpuBaseColor),
               boldMonoFont);
    appendPart(@" │ ", dimColor, monoFont);

    appendPart(@"AMX ", labelColor, monoFont);
    if (snap.mode == RenderPipelineModeMetalGPU ||
        snap.mode == RenderPipelineModeNEON ||
        (snap.amxDutyPct < 0.05 && snap.amxFrameMs < 0.005)) {
      appendPart(@"IDLE", dimColor, monoFont);
    } else {
      appendPart([NSString stringWithFormat:@"%4.1f%% (%.2fms)", snap.amxDutyPct,
                                            snap.amxFrameMs],
                 colorForLoad(snap.amxDutyPct, 35.0, 70.0, amxBaseColor),
                 boldMonoFont);
    }
    appendPart(@" │ ", dimColor, monoFont);

    appendPart(@"NEON ", labelColor, monoFont);
    appendPart([NSString stringWithFormat:@"%4.1f%%", snap.neonDutyPct],
               colorForLoad(snap.neonDutyPct, 40.0, 75.0, neonBaseColor),
               monoFont);
    appendPart(@" │ ", dimColor, monoFont);

    appendPart([NSString stringWithFormat:@"%.0fMB", snap.memoryMB], memColor,
               monoFont);
    appendPart(@" │ ", dimColor, monoFont);
  }

  appendPart([NSString stringWithFormat:@"%@%@%@", modeTag, filterTag, lcdTag],
             amxBaseColor, boldMonoFont);

  if (snap.cheatsEnabled && snap.activeCheatCount > 0) {
    appendPart(@" │ ", dimColor, monoFont);
    NSColor *cheatColor =
        [NSColor colorWithRed:1.00 green:0.84 blue:0.35 alpha:1.0];
    appendPart([NSString stringWithFormat:@"CHT:%u", snap.activeCheatCount],
               cheatColor, boldMonoFont);
  }

  [self.hudBar setAttributedStatus:str];
}

- (void)setupMenu {
  NSMenu *mainMenu = [[NSMenu alloc] init];
  NSApplication.sharedApplication.mainMenu = mainMenu;

  NSMenuItem *appMenuItem = [[NSMenuItem alloc] init];
  [mainMenu addItem:appMenuItem];

  NSMenu *appMenu = [[NSMenu alloc] init];
  [appMenuItem setSubmenu:appMenu];

  [appMenu addItem:[[NSMenuItem alloc]
                       initWithTitle:@"关于 GBAEmu"
                              action:@selector(orderFrontStandardAboutPanel:)
                       keyEquivalent:@""]];
  [appMenu addItem:[NSMenuItem separatorItem]];
  [appMenu addItem:[[NSMenuItem alloc] initWithTitle:@"退出 GBAEmu"
                                              action:@selector(terminate:)
                                       keyEquivalent:@"q"]];

  // File Menu
  NSMenuItem *fileMenuItem = [[NSMenuItem alloc] init];
  [mainMenu addItem:fileMenuItem];
  NSMenu *fileMenu = [[NSMenu alloc] initWithTitle:@"File"];
  [fileMenu setAutoenablesItems:NO];
  [fileMenuItem setSubmenu:fileMenu];
  [fileMenu addItem:[[NSMenuItem alloc] initWithTitle:@"Open ROM..."
                                               action:@selector(openDocument:)
                                        keyEquivalent:@"o"]];
  [fileMenu addItem:[[NSMenuItem alloc]
                        initWithTitle:@"选择 BIOS 目录..."
                               action:@selector(selectBiosDirectory:)
                        keyEquivalent:@"b"]];
  [fileMenu addItem:[NSMenuItem separatorItem]];
  self.biosStatusMenuItem =
      [[NSMenuItem alloc] initWithTitle:@"BIOS: 未配置"
                                 action:nil
                          keyEquivalent:@""];
  self.biosStatusMenuItem.enabled = NO;
  [fileMenu addItem:self.biosStatusMenuItem];

  // State Menu（即时存档与读档，含快速槽位 1~5 与文件另存/读取）
  NSMenuItem *stateMenuItem = [[NSMenuItem alloc] init];
  [mainMenu addItem:stateMenuItem];
  NSMenu *stateMenu = [[NSMenu alloc] initWithTitle:@"State"];
  [stateMenu setAutoenablesItems:NO];
  [stateMenuItem setSubmenu:stateMenu];

  self.quickSaveMenuItem = [[NSMenuItem alloc]
      initWithTitle:@"快速即时存档 (槽位 1)"
             action:@selector(quickSaveState:)
      keyEquivalent:@"s"];
  self.quickLoadMenuItem = [[NSMenuItem alloc]
      initWithTitle:@"快速即时读档 (槽位 1)"
             action:@selector(quickLoadState:)
      keyEquivalent:@"r"];

  [stateMenu addItem:self.quickSaveMenuItem];
  [stateMenu addItem:self.quickLoadMenuItem];
  [stateMenu addItem:[NSMenuItem separatorItem]];

  NSMenuItem *slotSubmenuItem = [[NSMenuItem alloc]
      initWithTitle:@"存档槽位"
             action:nil
      keyEquivalent:@""];
  NSMenu *slotSubmenu = [[NSMenu alloc] initWithTitle:@"存档槽位"];
  [slotSubmenuItem setSubmenu:slotSubmenu];

  NSMutableArray<NSMenuItem *> *slots = [NSMutableArray arrayWithCapacity:5];
  for (NSInteger s = 1; s <= 5; ++s) {
    NSMenuItem *slotItem = [[NSMenuItem alloc]
        initWithTitle:[NSString stringWithFormat:@"槽位 %ld", (long)s]
               action:@selector(selectStateSlot:)
        keyEquivalent:@""];
    slotItem.tag = s;
    [slotSubmenu addItem:slotItem];
    [slots addObject:slotItem];
  }
  self.slotMenuItems = [slots copy];
  [stateMenu addItem:slotSubmenuItem];
  [stateMenu addItem:[NSMenuItem separatorItem]];

  NSMenuItem *saveAsItem = [[NSMenuItem alloc]
      initWithTitle:@"另存即时存档到文件..."
             action:@selector(saveStateAs:)
      keyEquivalent:@"S"];
  saveAsItem.keyEquivalentModifierMask =
      NSEventModifierFlagCommand | NSEventModifierFlagShift;

  NSMenuItem *loadFileItem = [[NSMenuItem alloc]
      initWithTitle:@"从文件读取即时存档..."
             action:@selector(loadStateFromFile:)
      keyEquivalent:@"R"];
  loadFileItem.keyEquivalentModifierMask =
      NSEventModifierFlagCommand | NSEventModifierFlagShift;

  self.saveAsStateMenuItem = saveAsItem;
  self.loadFileStateMenuItem = loadFileItem;
  [stateMenu addItem:saveAsItem];
  [stateMenu addItem:loadFileItem];

  // Cheats Menu（金手指管理、内置库下载与本地 .cht 导入）
  NSMenuItem *cheatsMenuItem = [[NSMenuItem alloc] init];
  [mainMenu addItem:cheatsMenuItem];
  NSMenu *cheatsMenu = [[NSMenu alloc] initWithTitle:@"Cheats"];
  [cheatsMenu setAutoenablesItems:NO];
  [cheatsMenuItem setSubmenu:cheatsMenu];

  [cheatsMenu addItem:[[NSMenuItem alloc]
                          initWithTitle:@"金手指管理器..."
                                 action:@selector(openCheatManager:)
                          keyEquivalent:@"k"]];
  self.cheatsToggleMenuItem = [[NSMenuItem alloc]
      initWithTitle:@"启用金手指"
             action:@selector(toggleCheatsGlobal:)
      keyEquivalent:@"K"];
  self.cheatsToggleMenuItem.keyEquivalentModifierMask =
      NSEventModifierFlagCommand | NSEventModifierFlagShift;
  [cheatsMenu addItem:self.cheatsToggleMenuItem];
  [cheatsMenu addItem:[NSMenuItem separatorItem]];
  [cheatsMenu addItem:[[NSMenuItem alloc]
                          initWithTitle:@"下载 / 更新内置金手指库..."
                                 action:@selector(downloadCheatLibrary:)
                          keyEquivalent:@""]];
  self.importCheatMenuItem = [[NSMenuItem alloc]
      initWithTitle:@"导入本地 .cht 文件..."
             action:@selector(importCheatFile:)
      keyEquivalent:@""];
  [cheatsMenu addItem:self.importCheatMenuItem];
  [cheatsMenu addItem:[NSMenuItem separatorItem]];
  self.cheatStatusMenuItem =
      [[NSMenuItem alloc] initWithTitle:@"金手指: 0 条启用"
                                 action:nil
                          keyEquivalent:@""];
  self.cheatStatusMenuItem.enabled = NO;
  [cheatsMenu addItem:self.cheatStatusMenuItem];

  // Engine Menu（支持热切换渲染后端、LCD 色彩校正与顶部监视栏）
  NSMenuItem *engineMenuItem = [[NSMenuItem alloc] init];
  [mainMenu addItem:engineMenuItem];
  NSMenu *engineMenu = [[NSMenu alloc] initWithTitle:@"Engine"];
  [engineMenuItem setSubmenu:engineMenu];

  NSMenuItem *mAuto = [[NSMenuItem alloc]
      initWithTitle:@"AMX + NEON 智能混合 3x (Auto)"
             action:@selector(selectRenderMode:)
      keyEquivalent:@"1"];
  mAuto.tag = RenderPipelineModeAMXAuto;

  NSMenuItem *mAccel = [[NSMenuItem alloc]
      initWithTitle:@"纯 Accelerate AMX 3x (Accelerate)"
             action:@selector(selectRenderMode:)
      keyEquivalent:@"2"];
  mAccel.tag = RenderPipelineModeAccelerate;

  NSMenuItem *mDirect = [[NSMenuItem alloc]
      initWithTitle:@"直接 AMX v2 3x (AMXDirect)"
             action:@selector(selectRenderMode:)
      keyEquivalent:@"3"];
  mDirect.tag = RenderPipelineModeAMXDirect;

  NSMenuItem *mNeon = [[NSMenuItem alloc]
      initWithTitle:@"纯 NEON 3x (NEON)"
             action:@selector(selectRenderMode:)
      keyEquivalent:@"4"];
  mNeon.tag = RenderPipelineModeNEON;

  NSMenuItem *mMetal = [[NSMenuItem alloc]
      initWithTitle:@"纯 Metal GPU (OAM裁剪+HBlank+CAS)"
             action:@selector(selectRenderMode:)
      keyEquivalent:@"5"];
  mMetal.tag = RenderPipelineModeMetalGPU;

  [engineMenu addItem:mAuto];
  [engineMenu addItem:mAccel];
  [engineMenu addItem:mDirect];
  [engineMenu addItem:mNeon];
  [engineMenu addItem:mMetal];
  [engineMenu addItem:[NSMenuItem separatorItem]];

  NSMenuItem *fSharp = [[NSMenuItem alloc]
      initWithTitle:@"画质: 锐利像素 3x (PixelSharp)"
             action:@selector(selectUpscaleFilter:)
      keyEquivalent:@"6"];
  fSharp.tag = UpscaleFilterModePixelSharp;

  NSMenuItem *fGrid = [[NSMenuItem alloc]
      initWithTitle:@"画质: GBA 点阵微格 3x (LCDGrid)"
             action:@selector(selectUpscaleFilter:)
      keyEquivalent:@"7"];
  fGrid.tag = UpscaleFilterModeLCDGrid;

  NSMenuItem *fLanczos = [[NSMenuItem alloc]
      initWithTitle:@"画质: 柔和抗锯齿 3x (Lanczos3)"
             action:@selector(selectUpscaleFilter:)
      keyEquivalent:@"8"];
  fLanczos.tag = UpscaleFilterModeLanczos3;

  [engineMenu addItem:fSharp];
  [engineMenu addItem:fGrid];
  [engineMenu addItem:fLanczos];
  [engineMenu addItem:[NSMenuItem separatorItem]];

  self.lcdMenuItem = [[NSMenuItem alloc]
      initWithTitle:@"GBA LCD 色彩校准"
             action:@selector(toggleLcdColor:)
      keyEquivalent:@"l"];
  [engineMenu addItem:self.lcdMenuItem];

  self.hudMenuItem = [[NSMenuItem alloc]
      initWithTitle:@"显示顶部性能监视栏"
             action:@selector(togglePerfHud:)
      keyEquivalent:@"i"];
  [engineMenu addItem:self.hudMenuItem];

  self.detailHudMenuItem = [[NSMenuItem alloc]
      initWithTitle:@"显示详细帧耗时分布"
             action:@selector(toggleHudDetail:)
      keyEquivalent:@"d"];
  [engineMenu addItem:self.detailHudMenuItem];

  self.modeMenuItems = @[ mAuto, mAccel, mDirect, mNeon, mMetal ];
  self.filterMenuItems = @[ fSharp, fGrid, fLanczos ];
}

- (void)syncMenuStates {
  const RenderPipelineMode mode = [self.metalView renderPipelineMode];
  for (NSMenuItem *item in self.modeMenuItems) {
    item.state = (item.tag == mode) ? NSControlStateValueOn
                                    : NSControlStateValueOff;
  }
  const UpscaleFilterMode filter = [self.metalView upscaleFilterMode];
  const BOOL filterActive = (mode != RenderPipelineModeMetalGPU);
  for (NSMenuItem *item in self.filterMenuItems) {
    item.enabled = filterActive;
    item.state = (item.tag == filter) ? NSControlStateValueOn
                                      : NSControlStateValueOff;
  }
  self.lcdMenuItem.enabled = YES;
  self.lcdMenuItem.state = [self.metalView lcdColorCorrectionEnabled]
                               ? NSControlStateValueOn
                               : NSControlStateValueOff;
  self.hudMenuItem.state =
      self.hudVisible ? NSControlStateValueOn : NSControlStateValueOff;
  self.detailHudMenuItem.enabled = self.hudVisible;
  self.detailHudMenuItem.state =
      self.hudDetailBreakdown ? NSControlStateValueOn : NSControlStateValueOff;

  const BOOL biosLoaded = [self.metalView hasLoadedBIOS];
  NSString *biosPath = [self.metalView loadedBiosPath];
  [self.welcomeView updateBiosStatusWithLoaded:biosLoaded biosPath:biosPath];
  if (biosLoaded && biosPath.length > 0) {
    self.biosStatusMenuItem.title = [NSString
        stringWithFormat:@"当前 BIOS: %@", [biosPath lastPathComponent]];
  } else {
    self.biosStatusMenuItem.title = @"当前 BIOS: 未配置 (内置 HLE)";
  }

  const BOOL gameLoaded = [self.metalView isGameLoaded];
  self.quickSaveMenuItem.title = [NSString
      stringWithFormat:@"快速即时存档 (槽位 %ld)", (long)self.currentStateSlot];
  self.quickSaveMenuItem.enabled = gameLoaded;
  self.quickLoadMenuItem.title = [NSString
      stringWithFormat:@"快速即时读档 (槽位 %ld)", (long)self.currentStateSlot];
  self.quickLoadMenuItem.enabled =
      gameLoaded && [self.metalView hasStateInSlot:self.currentStateSlot];
  self.saveAsStateMenuItem.enabled = gameLoaded;
  self.loadFileStateMenuItem.enabled = gameLoaded;

  for (NSMenuItem *item in self.slotMenuItems) {
    item.title = [self.metalView slotStatusTitle:item.tag];
    item.state = (item.tag == self.currentStateSlot) ? NSControlStateValueOn
                                                     : NSControlStateValueOff;
  }

  const BOOL cheatsOn = [self.metalView cheatsEnabled];
  const NSUInteger enCheats = [self.metalView enabledCheatCount];
  const NSUInteger totCheats = [self.metalView totalCheatCount];
  const NSUInteger libGames =
      [[CheatLibraryManager sharedManager] libraryGameCount];
  self.cheatsToggleMenuItem.state =
      cheatsOn ? NSControlStateValueOn : NSControlStateValueOff;
  self.importCheatMenuItem.enabled = gameLoaded;
  self.cheatStatusMenuItem.title = [NSString
      stringWithFormat:@"当前: %lu/%lu 启用 │ 内置库: %lu 款游戏",
                       (unsigned long)enCheats, (unsigned long)totCheats,
                       (unsigned long)libGames];
}

- (void)quickSaveState:(id)sender {
  (void)sender;
  NSString *err = nil;
  if ([self.metalView saveStateToSlot:self.currentStateSlot errorMessage:&err]) {
    [self syncMenuStates];
    [self showHudToast:[NSString stringWithFormat:@"已即时存档到槽位 %ld",
                                                  (long)self.currentStateSlot]
               isError:NO];
  } else {
    [self showHudToast:(err ?: @"即时存档失败") isError:YES];
  }
  [self.window makeFirstResponder:self.metalView];
}

- (void)quickLoadState:(id)sender {
  (void)sender;
  NSString *err = nil;
  if ([self.metalView loadStateFromSlot:self.currentStateSlot
                           errorMessage:&err]) {
    [self showHudToast:[NSString stringWithFormat:@"已从槽位 %ld 读取即时存档",
                                                  (long)self.currentStateSlot]
               isError:NO];
  } else {
    [self showHudToast:(err ?: @"读取即时存档失败") isError:YES];
  }
  [self.window makeFirstResponder:self.metalView];
}

- (void)selectStateSlot:(NSMenuItem *)sender {
  self.currentStateSlot = sender.tag;
  [self syncMenuStates];
  [self showHudToast:[NSString stringWithFormat:@"已切换至即时存档槽位 %ld",
                                                (long)self.currentStateSlot]
             isError:NO];
  [self.window makeFirstResponder:self.metalView];
}

- (void)saveStateAs:(id)sender {
  (void)sender;
  NSSavePanel *panel = [NSSavePanel savePanel];
  panel.nameFieldStringValue = @"quicksave.gbastate";
  [panel beginSheetModalForWindow:self.window
                completionHandler:^(NSModalResponse result) {
                  if (result == NSModalResponseOK && panel.URL) {
                    NSString *err = nil;
                    if ([self.metalView saveStateToPath:[panel.URL path]
                                           errorMessage:&err]) {
                      [self showHudToast:
                                [NSString
                                    stringWithFormat:@"已保存即时存档: %@",
                                                     panel.URL
                                                         .lastPathComponent]
                                 isError:NO];
                    } else {
                      [self showHudToast:(err ?: @"保存即时存档失败")
                                 isError:YES];
                    }
                  }
                  [self.window makeFirstResponder:self.metalView];
                }];
}

- (void)loadStateFromFile:(id)sender {
  (void)sender;
  NSOpenPanel *panel = [NSOpenPanel openPanel];
  panel.canChooseFiles = YES;
  panel.canChooseDirectories = NO;
  panel.allowsMultipleSelection = NO;
  [panel beginSheetModalForWindow:self.window
                completionHandler:^(NSModalResponse result) {
                  if (result == NSModalResponseOK && panel.URL) {
                    NSString *err = nil;
                    if ([self.metalView loadStateFromPath:[panel.URL path]
                                             errorMessage:&err]) {
                      [self showHudToast:
                                [NSString
                                    stringWithFormat:@"已读取即时存档: %@",
                                                     panel.URL
                                                         .lastPathComponent]
                                 isError:NO];
                    } else {
                      [self showHudToast:(err ?: @"读取即时存档失败")
                                 isError:YES];
                    }
                  }
                  [self.window makeFirstResponder:self.metalView];
                }];
}

- (void)selectRenderMode:(NSMenuItem *)sender {
  [self.metalView
      setRenderPipelineMode:static_cast<RenderPipelineMode>(sender.tag)];
  [self syncMenuStates];
  [self refreshPerfHud];
}

- (void)selectUpscaleFilter:(NSMenuItem *)sender {
  [self.metalView
      setUpscaleFilterMode:static_cast<UpscaleFilterMode>(sender.tag)];
  [self syncMenuStates];
  [self refreshPerfHud];
}

- (void)toggleLcdColor:(id)sender {
  (void)sender;
  BOOL next = ![self.metalView lcdColorCorrectionEnabled];
  [self.metalView setLcdColorCorrectionEnabled:next];
  [self syncMenuStates];
  [self refreshPerfHud];
}

- (void)togglePerfHud:(id)sender {
  (void)sender;
  self.hudVisible = !self.hudVisible;
  self.hudBar.hidden = !self.hudVisible;
  self.hudHeightConstraint.constant = self.hudVisible ? 28.0 : 0.0;
  [self syncMenuStates];
  if (self.hudVisible) {
    [self refreshPerfHud];
  }
  [self.window makeFirstResponder:self.metalView];
}

- (void)toggleHudDetail:(id)sender {
  (void)sender;
  self.hudDetailBreakdown = !self.hudDetailBreakdown;
  [self syncMenuStates];
  [self refreshPerfHud];
  [self.window makeFirstResponder:self.metalView];
}

- (CheatWindowController *)ensureCheatWindowController {
  if (!self.cheatWindowController) {
    self.cheatWindowController = [[CheatWindowController alloc] init];
    __weak AppDelegate *weakSelf = self;
    self.cheatWindowController.onEntriesChanged =
        ^(NSArray<CheatEntryModel *> *entries, BOOL globalEnabled) {
          AppDelegate *strongSelf = weakSelf;
          if (!strongSelf)
            return;
          strongSelf.currentCheatEntries = entries;
          [strongSelf.metalView applyCheatEntries:entries
                                          enabled:globalEnabled];
          [strongSelf syncMenuStates];
          [strongSelf refreshPerfHud];
        };
    self.cheatWindowController.onLibraryUpdated = ^(NSUInteger gameCount) {
      AppDelegate *strongSelf = weakSelf;
      if (!strongSelf)
        return;
      [strongSelf syncMenuStates];
      [strongSelf
          showHudToast:[NSString stringWithFormat:@"已更新内置 GBA 金手指库 (%lu 款游戏)",
                                                  (unsigned long)gameCount]
               isError:NO];
    };
    self.cheatWindowController.onWindowWillClose = ^{
      AppDelegate *strongSelf = weakSelf;
      if (strongSelf && [strongSelf.metalView isGameLoaded]) {
        [strongSelf.window makeFirstResponder:strongSelf.metalView];
      }
    };
  }
  return self.cheatWindowController;
}

- (void)openCheatManager:(id)sender {
  (void)sender;
  CheatWindowController *ctrl = [self ensureCheatWindowController];
  [ctrl updateCurrentROMPath:[self.metalView currentROMPath]
                       title:[self.metalView currentROMTitle]
                    gameCode:[self.metalView currentROMGameCode]
                 fingerprint:[self.metalView currentROMFingerprint]
                     entries:(self.currentCheatEntries ?: @[])
               globalEnabled:[self.metalView cheatsEnabled]];
  [ctrl showWindowAndFocusTab:0];
}

- (void)toggleCheatsGlobal:(id)sender {
  (void)sender;
  BOOL next = ![self.metalView cheatsEnabled];
  [[CheatLibraryManager sharedManager] setGlobalCheatsEnabled:next];
  [self.metalView setCheatsEnabled:next];
  if (self.cheatWindowController) {
    [self.cheatWindowController setGlobalCheatsEnabled:next];
  }
  [self syncMenuStates];
  [self refreshPerfHud];
  [self showHudToast:(next ? @"已启用金手指" : @"已暂停金手指") isError:NO];
  if ([self.metalView isGameLoaded]) {
    [self.window makeFirstResponder:self.metalView];
  }
}

- (void)downloadCheatLibrary:(id)sender {
  (void)sender;
  CheatWindowController *ctrl = [self ensureCheatWindowController];
  [ctrl updateCurrentROMPath:[self.metalView currentROMPath]
                       title:[self.metalView currentROMTitle]
                    gameCode:[self.metalView currentROMGameCode]
                 fingerprint:[self.metalView currentROMFingerprint]
                     entries:(self.currentCheatEntries ?: @[])
               globalEnabled:[self.metalView cheatsEnabled]];
  [ctrl showWindowAndFocusTab:1];
  [ctrl startLibraryDownload];
}

- (void)importCheatFile:(id)sender {
  (void)sender;
  if (![self.metalView isGameLoaded])
    return;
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
                    CheatWindowController *ctrl =
                        [self ensureCheatWindowController];
                    [ctrl
                        updateCurrentROMPath:[self.metalView currentROMPath]
                                       title:[self.metalView currentROMTitle]
                                    gameCode:[self.metalView currentROMGameCode]
                                 fingerprint:[self.metalView
                                                 currentROMFingerprint]
                                     entries:(self.currentCheatEntries ?: @[])
                               globalEnabled:[self.metalView cheatsEnabled]];
                    [ctrl mergeEntriesFromFile:[panel.URL path]];
                    [ctrl showWindowAndFocusTab:0];
                  }
                }];
}

- (void)handleROMLoadedAtPath:(NSString *)path {
  self.welcomeView.hidden = YES;
  [self.window
      setTitle:[NSString stringWithFormat:@"M1 GBA Emulator - %@",
                                          [path lastPathComponent]]];

  CheatLibraryManager *mgr = [CheatLibraryManager sharedManager];
  NSString *romTitle = [self.metalView currentROMTitle];
  NSString *romCode = [self.metalView currentROMGameCode];
  uint32_t fp = [self.metalView currentROMFingerprint];

  NSArray<CheatEntryModel *> *entries =
      [mgr loadUserCheatsForROMPath:path fingerprint:fp];
  BOOL autoMatchedFromLib = NO;
  if (entries == nil) {
    CheatLibraryItem *best =
        [mgr bestMatchForROMFileName:[path lastPathComponent]
                      romHeaderTitle:romTitle];
    if (best && best.matchScore >= 500) {
      entries = [mgr loadEntriesFromChtFile:best.filePath];
      autoMatchedFromLib = (entries.count > 0);
    } else {
      entries = @[];
    }
  }

  self.currentCheatEntries = entries;
  const BOOL globalOn = [mgr globalCheatsEnabled];
  [self.metalView applyCheatEntries:entries enabled:globalOn];
  if (self.cheatWindowController) {
    [self.cheatWindowController updateCurrentROMPath:path
                                               title:romTitle
                                            gameCode:romCode
                                         fingerprint:fp
                                             entries:entries
                                       globalEnabled:globalOn];
  }

  [self syncMenuStates];
  [self refreshPerfHud];
  [self.window makeFirstResponder:self.metalView];

  if (autoMatchedFromLib) {
    [self showHudToast:[NSString
                           stringWithFormat:@"已加载 ROM: %@ (自动匹配 %lu 条金手指)",
                                            [path lastPathComponent],
                                            (unsigned long)entries.count]
               isError:NO];
  } else {
    [self showHudToast:[NSString stringWithFormat:@"已加载 ROM: %@",
                                                  [path lastPathComponent]]
               isError:NO];
  }
}

- (BOOL)openROMFileAtPath:(NSString *)path {
  if (path.length == 0)
    return NO;
  NSData *data = [NSData dataWithContentsOfFile:path];
  if (!data || data.length == 0) {
    [self showHudToast:@"无法读取 ROM 文件" isError:YES];
    NSLog(@"Failed to load ROM from path: %@", path);
    return NO;
  }
  [self.metalView loadROM:data fromPath:path];
  [self handleROMLoadedAtPath:path];
  return YES;
}

- (BOOL)application:(NSApplication *)sender openFile:(NSString *)filename {
  (void)sender;
  if (!self.metalView) {
    self.pendingRomPath = filename;
    return YES;
  }
  return [self openROMFileAtPath:filename];
}

- (void)application:(NSApplication *)application
           openURLs:(NSArray<NSURL *> *)urls {
  (void)application;
  for (NSURL *url in urls) {
    if (url.isFileURL) {
      NSString *path = [url path];
      if (!self.metalView) {
        self.pendingRomPath = path;
      } else {
        [self openROMFileAtPath:path];
      }
      break;
    }
  }
}

- (void)selectBiosDirectory:(id)sender {
  (void)sender;
  NSOpenPanel *panel = [NSOpenPanel openPanel];
  panel.canChooseDirectories = YES;
  panel.canChooseFiles = NO;
  panel.allowsMultipleSelection = NO;
  panel.prompt = @"选择目录";
  panel.message = @"请选择包含 16KB GBA BIOS (.bin) 文件的目录";

  NSString *savedDir = [self.metalView savedBiosDirectory];
  if (savedDir.length > 0 &&
      [[NSFileManager defaultManager] fileExistsAtPath:savedDir]) {
    panel.directoryURL = [NSURL fileURLWithPath:savedDir];
  }

  [panel beginWithCompletionHandler:^(NSInteger result) {
    if (result == NSModalResponseOK && panel.URL) {
      NSString *err = nil;
      if ([self.metalView selectBiosDirectory:[panel.URL path]
                                 errorMessage:&err]) {
        [self syncMenuStates];
        [self refreshPerfHud];
        NSString *name = [[self.metalView loadedBiosPath] lastPathComponent];
        [self showHudToast:
                  [NSString
                      stringWithFormat:@"已加载并记住 BIOS: %@",
                                       name ?: @"gba_bios.bin"]
                   isError:NO];
      } else {
        [self showHudToast:(err ?: @"未找到有效的 16KB BIOS 文件")
                   isError:YES];
      }
    }
    if ([self.metalView isGameLoaded]) {
      [self.window makeFirstResponder:self.metalView];
    }
  }];
}

- (void)openDocument:(id)sender {
  (void)sender;
  NSOpenPanel *panel = [NSOpenPanel openPanel];
  [panel setAllowedFileTypes:@[ @"gba", @"bin" ]];
  [panel beginWithCompletionHandler:^(NSInteger result) {
    if (result == NSModalResponseOK && panel.URL) {
      [self openROMFileAtPath:[panel.URL path]];
    }
  }];
}

@end

// Main entry point
int main(int argc, const char *argv[]) {
  setvbuf(stdout, NULL, _IONBF, 0);
  @autoreleasepool {
    NSApplication *app = [NSApplication sharedApplication];
    AppDelegate *delegate = [[AppDelegate alloc] init];
    [app setDelegate:delegate];

    // 过滤 LaunchServices 系统参数（如 -psn_0_...），提取首个真实 ROM 路径
    for (int i = 1; i < argc; ++i) {
      if (argv[i] && argv[i][0] != '-') {
        delegate.pendingRomPath = [NSString stringWithUTF8String:argv[i]];
        break;
      }
    }

    [app run];
  }
  return 0;
}

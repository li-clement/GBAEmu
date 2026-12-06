#import "MetalView.h"
#import <Cocoa/Cocoa.h>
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

// AppDelegate 接口
@interface AppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(strong, nonatomic) NSWindow *window;
@property(strong, nonatomic) MetalView *metalView;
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
@property(strong, nonatomic) NSArray<NSMenuItem *> *slotMenuItems;
@property(copy, nonatomic) NSString *hudToastText;
@property(strong, nonatomic) NSColor *hudToastColor;
@property(assign, nonatomic) std::chrono::steady_clock::time_point hudToastExpire;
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

  [container addSubview:self.hudBar];
  [container addSubview:self.metalView];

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
  ]];

  [self.window setContentView:container];
  [self.window center];
  [self.window makeKeyAndOrderFront:nil];
  [self.window makeFirstResponder:self.metalView];

  [self setupMenu];
  [self syncMenuStates];
  [self startPerfHudTimer];

  // 阻止 macOS App Nap 对实时 60 FPS 仿真后台线程降频调度
  self.activityToken = [[NSProcessInfo processInfo]
      beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep |
                               NSActivityLatencyCritical
                        reason:@"GBA 60FPS Real-Time Emulation"];
}

- (void)windowDidBecomeKey:(NSNotification *)notification {
  (void)notification;
  if (self.window && self.metalView) {
    [self.window makeFirstResponder:self.metalView];
  }
}

- (void)applicationWillTerminate:(NSNotification *)notification {
  (void)notification;
  if (self.perfTimer) {
    [self.perfTimer invalidate];
    self.perfTimer = nil;
  }
  if (self.activityToken) {
    [[NSProcessInfo processInfo] endActivity:self.activityToken];
    self.activityToken = nil;
  }
  // 应用退出前保存存档
  [self.metalView saveSave];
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
  NSString *lcdTag =
      (snap.mode != RenderPipelineModeMetalGPU && snap.lcdColorEnabled)
          ? @"+LCD"
          : @"";
  appendPart([NSString stringWithFormat:@"%@%@%@", modeTag, filterTag, lcdTag],
             amxBaseColor, boldMonoFont);

  [self.hudBar setAttributedStatus:str];
}

- (void)setupMenu {
  NSMenu *mainMenu = [[NSMenu alloc] init];
  NSApplication.sharedApplication.mainMenu = mainMenu;

  NSMenuItem *appMenuItem = [[NSMenuItem alloc] init];
  [mainMenu addItem:appMenuItem];

  NSMenu *appMenu = [[NSMenu alloc] init];
  [appMenuItem setSubmenu:appMenu];

  [appMenu addItem:[[NSMenuItem alloc] initWithTitle:@"Quit"
                                              action:@selector(terminate:)
                                       keyEquivalent:@"q"]];

  // File Menu
  NSMenuItem *fileMenuItem = [[NSMenuItem alloc] init];
  [mainMenu addItem:fileMenuItem];
  NSMenu *fileMenu = [[NSMenu alloc] initWithTitle:@"File"];
  [fileMenuItem setSubmenu:fileMenu];
  [fileMenu addItem:[[NSMenuItem alloc] initWithTitle:@"Open ROM..."
                                               action:@selector(openDocument:)
                                        keyEquivalent:@"o"]];

  // State Menu（即时存档与读档，含快速槽位 1~5 与文件另存/读取）
  NSMenuItem *stateMenuItem = [[NSMenuItem alloc] init];
  [mainMenu addItem:stateMenuItem];
  NSMenu *stateMenu = [[NSMenu alloc] initWithTitle:@"State"];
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

  [stateMenu addItem:saveAsItem];
  [stateMenu addItem:loadFileItem];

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
  self.lcdMenuItem.enabled = filterActive;
  self.lcdMenuItem.state = [self.metalView lcdColorCorrectionEnabled]
                               ? NSControlStateValueOn
                               : NSControlStateValueOff;
  self.hudMenuItem.state =
      self.hudVisible ? NSControlStateValueOn : NSControlStateValueOff;
  self.detailHudMenuItem.enabled = self.hudVisible;
  self.detailHudMenuItem.state =
      self.hudDetailBreakdown ? NSControlStateValueOn : NSControlStateValueOff;

  self.quickSaveMenuItem.title = [NSString
      stringWithFormat:@"快速即时存档 (槽位 %ld)", (long)self.currentStateSlot];
  self.quickLoadMenuItem.title = [NSString
      stringWithFormat:@"快速即时读档 (槽位 %ld)", (long)self.currentStateSlot];
  self.quickLoadMenuItem.enabled =
      [self.metalView hasStateInSlot:self.currentStateSlot];

  for (NSMenuItem *item in self.slotMenuItems) {
    item.title = [self.metalView slotStatusTitle:item.tag];
    item.state = (item.tag == self.currentStateSlot) ? NSControlStateValueOn
                                                     : NSControlStateValueOff;
  }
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

- (void)openDocument:(id)sender {
  (void)sender;
  NSOpenPanel *panel = [NSOpenPanel openPanel];
  [panel setAllowedFileTypes:@[ @"gba", @"bin" ]];
  [panel beginWithCompletionHandler:^(NSInteger result) {
    if (result == NSModalResponseOK) {
      NSURL *url = [panel URL];
      NSData *data = [NSData dataWithContentsOfURL:url];
      if (data) {
        [self.metalView loadROM:data fromPath:[url path]];
        [self.window
            setTitle:[NSString stringWithFormat:@"M1 GBA Emulator - %@",
                                                [url lastPathComponent]]];
        [self syncMenuStates];
        [self.window makeFirstResponder:self.metalView];
      }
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

    if (argc > 1) {
      NSString *path = [NSString stringWithUTF8String:argv[1]];
      dispatch_async(dispatch_get_main_queue(), ^{
        NSData *data = [NSData dataWithContentsOfFile:path];
        if (data) {
          [delegate.metalView loadROM:data fromPath:path];
          [delegate.window
              setTitle:[NSString stringWithFormat:@"M1 GBA Emulator - %@",
                                                  [path lastPathComponent]]];
          [delegate syncMenuStates];
          [delegate.window makeFirstResponder:delegate.metalView];
          NSLog(@"Loaded ROM from command line: %@", path);
        } else {
          NSLog(@"Failed to load ROM from command line: %@", path);
        }
      });
    }

    [app run];
  }
  return 0;
}

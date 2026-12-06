#import <Cocoa/Cocoa.h>

@class CheatEntryModel;

NS_ASSUME_NONNULL_BEGIN

// 原生 macOS GBA 金手指管理器与内置官方金手指库浏览窗口控制器
@interface CheatWindowController : NSWindowController

@property(nonatomic, copy, nullable) void (^onEntriesChanged)
    (NSArray<CheatEntryModel *> *entries, BOOL globalEnabled);
@property(nonatomic, copy, nullable) void (^onLibraryUpdated)
    (NSUInteger gameCount);
@property(nonatomic, copy, nullable) void (^onWindowWillClose)(void);

- (void)showWindowAndFocusTab:(NSInteger)tabIndex;
- (void)updateCurrentROMPath:(nullable NSString *)romPath
                       title:(nullable NSString *)romTitle
                    gameCode:(nullable NSString *)gameCode
                 fingerprint:(uint32_t)fingerprint
                     entries:(NSArray<CheatEntryModel *> *)entries
               globalEnabled:(BOOL)enabled;
- (void)setGlobalCheatsEnabled:(BOOL)enabled;
- (void)mergeEntriesFromFile:(NSString *)chtPath;
- (void)startLibraryDownload;

@end

NS_ASSUME_NONNULL_END

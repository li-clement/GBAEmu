#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

// 单个金手指条目的 Objective-C 数据模型（与 Core::CheatEntry 一一对应）
@interface CheatEntryModel : NSObject <NSCopying>
@property(copy, nonatomic) NSString *name;
@property(copy, nonatomic) NSString *code;
@property(assign, nonatomic) NSInteger format; // 对应 Core::CheatFormat (0=Auto..4=Raw)
@property(assign, nonatomic) BOOL enabled;
@end

// 内置官方金手指库中的单款游戏索引条目
@interface CheatLibraryItem : NSObject
@property(copy, nonatomic) NSString *fileName;
@property(copy, nonatomic) NSString *filePath;
@property(copy, nonatomic) NSString *displayName;
@property(assign, nonatomic) NSInteger matchScore;
@end

// 内置在线 GBA 金手指库高速下载、智能匹配与单游戏持久化管理器
@interface CheatLibraryManager : NSObject

+ (instancetype)sharedManager;

@property(readonly, nonatomic) NSString *libraryDirectory;
@property(readonly, nonatomic) NSString *userCheatsDirectory;
@property(readonly, nonatomic) NSUInteger libraryGameCount;
@property(readonly, nullable, nonatomic) NSDate *lastUpdatedDate;
@property(readonly, nonatomic) BOOL isDownloading;

// 全局金手指总开关持久化
- (BOOL)globalCheatsEnabled;
- (void)setGlobalCheatsEnabled:(BOOL)enabled;

// 异步高速下载 / 更新内置 libretro GBA 金手指库（支持进度与取消）
- (void)downloadOrUpdateLibraryWithProgress:
            (nullable void (^)(double progress, NSString *statusText))progressBlock
                                 completion:(void (^)(BOOL success,
                                                      NSUInteger gameCount,
                                                      NSString *_Nullable errorMsg))
                                                completionBlock;
- (void)cancelDownload;
- (void)reloadLibraryIndex;

// 库检索与自动游戏匹配
- (NSArray<CheatLibraryItem *> *)searchLibraryWithQuery:(nullable NSString *)query
                                            romFileName:(nullable NSString *)romFileName
                                         romHeaderTitle:(nullable NSString *)romTitle;
- (nullable CheatLibraryItem *)bestMatchForROMFileName:(nullable NSString *)romFileName
                                        romHeaderTitle:(nullable NSString *)romTitle;

// .cht 文件读写与单游戏用户金手指持久化
- (NSArray<CheatEntryModel *> *)loadEntriesFromChtFile:(NSString *)filePath;
- (nullable NSArray<CheatEntryModel *> *)loadUserCheatsForROMPath:
                                             (nullable NSString *)romPath
                                                      fingerprint:(uint32_t)fingerprint;
- (BOOL)saveUserCheats:(NSArray<CheatEntryModel *> *)entries
            forROMPath:(nullable NSString *)romPath
           fingerprint:(uint32_t)fingerprint;

// 静态校验与格式展示工具（直接桥接 Core::CheatEngine）
+ (BOOL)validateCode:(NSString *)code
          formatHint:(NSInteger)formatHint
      detectedFormat:(nullable NSInteger *)outFormat
             opCount:(nullable NSUInteger *)outOpCount
        errorMessage:(NSString *_Nullable *_Nullable)outError;
+ (NSString *)displayNameForFormat:(NSInteger)format;

@end

NS_ASSUME_NONNULL_END

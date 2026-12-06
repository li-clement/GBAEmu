#import "CheatLibraryManager.h"
#include "../core/CheatEngine.h"
#include <algorithm>
#include <cstring>
#include <vector>
#include <zlib.h>

static NSString *const kCheatSourceZipURL =
    @"https://buildbot.libretro.com/assets/frontend/cheats.zip";
static NSString *const kGlobalCheatsEnabledKey = @"GBAEmu.CheatsGlobalEnabled";
static NSString *const kGbaChtPrefix = @"Nintendo - Game Boy Advance/";

@implementation CheatEntryModel

- (instancetype)init {
  if ((self = [super init])) {
    _name = @"";
    _code = @"";
    _format = 0;
    _enabled = NO;
  }
  return self;
}

- (id)copyWithZone:(NSZone *)zone {
  CheatEntryModel *copy = [[[self class] allocWithZone:zone] init];
  copy.name = [self.name copy];
  copy.code = [self.code copy];
  copy.format = self.format;
  copy.enabled = self.enabled;
  return copy;
}

@end

@implementation CheatLibraryItem
@end

namespace {

inline uint16_t readLE16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t readLE32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

struct ZipChtEntry {
  std::string fullName;
  std::string baseFileName;
  uint16_t method = 0;
  uint32_t compSize = 0;
  uint32_t uncompSize = 0;
  uint32_t lfhOffset = 0;
  uint32_t fnameLen = 0;
};

struct ByteRange {
  uint64_t start = 0;
  uint64_t end = 0; // exclusive
};

bool inflateRawDeflate(const uint8_t *src, size_t srcLen, size_t expectedSize,
                       std::vector<uint8_t> &out) {
  constexpr size_t kMaxUncompressed = 4u * 1024u * 1024u;
  if (expectedSize > kMaxUncompressed)
    return false;

  z_stream zs{};
  if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
    return false;
  }
  zs.next_in = const_cast<Bytef *>(reinterpret_cast<const Bytef *>(src));
  zs.avail_in = static_cast<uInt>(srcLen);

  out.clear();
  out.reserve(std::max<size_t>(expectedSize, 1024u));
  uint8_t chunk[16384];
  int ret = Z_OK;
  do {
    zs.next_out = chunk;
    zs.avail_out = sizeof(chunk);
    ret = inflate(&zs, Z_NO_FLUSH);
    if (ret != Z_OK && ret != Z_STREAM_END) {
      inflateEnd(&zs);
      return false;
    }
    const size_t have = sizeof(chunk) - zs.avail_out;
    if (out.size() + have > kMaxUncompressed) {
      inflateEnd(&zs);
      return false;
    }
    out.insert(out.end(), chunk, chunk + have);
  } while (ret != Z_STREAM_END && zs.avail_out == 0);

  inflateEnd(&zs);
  return ret == Z_STREAM_END;
}

bool parseCentralDirectoryForGbaCht(const uint8_t *cd, size_t cdLen,
                                   std::vector<ZipChtEntry> &out) {
  out.clear();
  size_t pos = 0;
  const char *prefix = [kGbaChtPrefix UTF8String];
  const size_t prefixLen = std::strlen(prefix);

  while (pos + 46u <= cdLen) {
    if (cd[pos] != 'P' || cd[pos + 1] != 'K' || cd[pos + 2] != 1 ||
        cd[pos + 3] != 2) {
      return false;
    }
    const uint16_t method = readLE16(cd + pos + 10);
    const uint32_t compSize = readLE32(cd + pos + 20);
    const uint32_t uncompSize = readLE32(cd + pos + 24);
    const uint16_t fnameLen = readLE16(cd + pos + 28);
    const uint16_t extraLen = readLE16(cd + pos + 30);
    const uint16_t commentLen = readLE16(cd + pos + 32);
    const uint32_t lfhOffset = readLE32(cd + pos + 42);

    const size_t recEnd = pos + 46u + fnameLen + extraLen + commentLen;
    if (recEnd > cdLen)
      return false;

    std::string fname(reinterpret_cast<const char *>(cd + pos + 46u), fnameLen);
    if (fname.size() > prefixLen + 4u &&
        fname.compare(0, prefixLen, prefix) == 0 &&
        fname.compare(fname.size() - 4u, 4u, ".cht") == 0) {
      std::string base = fname.substr(prefixLen);
      // 严防路径穿越或嵌套恶意目录
      if (base.find('/') == std::string::npos &&
          base.find('\\') == std::string::npos &&
          base.find("..") == std::string::npos &&
          compSize <= 2u * 1024u * 1024u &&
          uncompSize <= 4u * 1024u * 1024u) {
        ZipChtEntry e;
        e.fullName = std::move(fname);
        e.baseFileName = std::move(base);
        e.method = method;
        e.compSize = compSize;
        e.uncompSize = uncompSize;
        e.lfhOffset = lfhOffset;
        e.fnameLen = fnameLen;
        out.push_back(std::move(e));
      }
    }
    pos = recEnd;
  }
  return true;
}

bool findEocdInTail(const uint8_t *tail, size_t tailLen, uint64_t tailStartOff,
                    uint32_t &outCdSize, uint32_t &outCdOffset) {
  if (tailLen < 22u)
    return false;
  for (size_t i = tailLen - 22u;; --i) {
    if (tail[i] == 'P' && tail[i + 1] == 'K' && tail[i + 2] == 5 &&
        tail[i + 3] == 6) {
      const uint16_t commentLen = readLE16(tail + i + 20);
      if (i + 22u + commentLen == tailLen) {
        const uint16_t disk = readLE16(tail + i + 4);
        const uint16_t cdDisk = readLE16(tail + i + 6);
        const uint32_t cdSize = readLE32(tail + i + 12);
        const uint32_t cdOffset = readLE32(tail + i + 16);
        (void)tailStartOff;
        if (disk == 0 && cdDisk == 0 && cdSize != 0xFFFFFFFFu &&
            cdOffset != 0xFFFFFFFFu) {
          outCdSize = cdSize;
          outCdOffset = cdOffset;
          return true;
        }
        return false;
      }
    }
    if (i == 0)
      break;
  }
  return false;
}

} // namespace

@implementation CheatLibraryManager {
  NSString *_rootDir;
  NSString *_libraryDir;
  NSString *_userDir;
  NSString *_metaPath;

  NSLock *_stateLock;
  NSArray<CheatLibraryItem *> *_cachedItems;
  NSDate *_lastUpdatedDate;
  NSURLSession *_session;
  NSURLSessionTask *_activeTask;
  BOOL _isDownloading;
  BOOL _cancelRequested;
}

+ (instancetype)sharedManager {
  static CheatLibraryManager *instance = nil;
  static dispatch_once_t onceToken;
  dispatch_once(&onceToken, ^{
    instance = [[CheatLibraryManager alloc] init];
  });
  return instance;
}

- (instancetype)init {
  if ((self = [super init])) {
    _stateLock = [[NSLock alloc] init];

    NSString *appSupport = NSSearchPathForDirectoriesInDomains(
                               NSApplicationSupportDirectory, NSUserDomainMask,
                               YES)
                               .firstObject;
    if (appSupport.length == 0) {
      appSupport =
          [@"~/Library/Application Support" stringByExpandingTildeInPath];
    }
    _rootDir = [appSupport stringByAppendingPathComponent:@"GBAEmu/cheats"];
    _libraryDir = [_rootDir stringByAppendingPathComponent:@"library"];
    _userDir = [_rootDir stringByAppendingPathComponent:@"user"];
    _metaPath = [_rootDir stringByAppendingPathComponent:@"library_meta.json"];

    NSFileManager *fm = [NSFileManager defaultManager];
    [fm createDirectoryAtPath:_libraryDir
        withIntermediateDirectories:YES
                         attributes:nil
                              error:nil];
    [fm createDirectoryAtPath:_userDir
        withIntermediateDirectories:YES
                         attributes:nil
                              error:nil];

    NSURLSessionConfiguration *cfg =
        [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = 20.0;
    cfg.timeoutIntervalForResource = 120.0;
    cfg.HTTPAdditionalHeaders = @{@"User-Agent" : @"GBAEmu/1.0"};
    _session = [NSURLSession sessionWithConfiguration:cfg];

    [self reloadLibraryIndex];
  }
  return self;
}

- (NSString *)libraryDirectory {
  return _libraryDir;
}

- (NSString *)userCheatsDirectory {
  return _userDir;
}

- (NSUInteger)libraryGameCount {
  [_stateLock lock];
  NSUInteger count = _cachedItems.count;
  [_stateLock unlock];
  return count;
}

- (NSDate *)lastUpdatedDate {
  [_stateLock lock];
  NSDate *dt = _lastUpdatedDate;
  [_stateLock unlock];
  return dt;
}

- (BOOL)isDownloading {
  [_stateLock lock];
  BOOL d = _isDownloading;
  [_stateLock unlock];
  return d;
}

- (BOOL)globalCheatsEnabled {
  NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
  if ([defaults objectForKey:kGlobalCheatsEnabledKey] == nil) {
    return YES;
  }
  return [defaults boolForKey:kGlobalCheatsEnabledKey];
}

- (void)setGlobalCheatsEnabled:(BOOL)enabled {
  NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
  [defaults setBool:enabled forKey:kGlobalCheatsEnabledKey];
  [defaults synchronize];
}

- (void)reloadLibraryIndex {
  NSFileManager *fm = [NSFileManager defaultManager];
  NSArray<NSString *> *files =
      [[fm contentsOfDirectoryAtPath:_libraryDir error:nil]
          sortedArrayUsingSelector:@selector(localizedStandardCompare:)];

  NSMutableArray<CheatLibraryItem *> *items = [NSMutableArray array];
  for (NSString *fname in files) {
    if (![fname.lowercaseString hasSuffix:@".cht"])
      continue;
    CheatLibraryItem *item = [[CheatLibraryItem alloc] init];
    item.fileName = fname;
    item.filePath = [_libraryDir stringByAppendingPathComponent:fname];
    item.displayName = [fname stringByDeletingPathExtension];
    item.matchScore = 0;
    [items addObject:item];
  }

  NSDate *updated = nil;
  NSData *metaData = [NSData dataWithContentsOfFile:_metaPath];
  if (metaData.length > 0) {
    id json = [NSJSONSerialization JSONObjectWithData:metaData
                                              options:0
                                                error:nil];
    if ([json isKindOfClass:[NSDictionary class]]) {
      NSNumber *ts = json[@"updatedAt"];
      if ([ts isKindOfClass:[NSNumber class]] && ts.doubleValue > 0.0) {
        updated = [NSDate dateWithTimeIntervalSince1970:ts.doubleValue];
      }
    }
  }
  if (!updated && items.count > 0) {
    NSDictionary *attrs = [fm attributesOfItemAtPath:_libraryDir error:nil];
    updated = attrs[NSFileModificationDate];
  }

  [_stateLock lock];
  _cachedItems = [items copy];
  _lastUpdatedDate = updated;
  [_stateLock unlock];
}

- (void)cancelDownload {
  [_stateLock lock];
  _cancelRequested = YES;
  NSURLSessionTask *task = _activeTask;
  [_stateLock unlock];
  if (task) {
    [task cancel];
  }
}

- (BOOL)isCancelled {
  [_stateLock lock];
  BOOL c = _cancelRequested;
  [_stateLock unlock];
  return c;
}

- (nullable NSData *)syncRequestURL:(NSURL *)url
                             method:(NSString *)method
                         rangeStart:(int64_t)rangeStart
                           rangeEnd:(int64_t)rangeEnd
                        outResponse:(NSHTTPURLResponse *_Nullable *_Nullable)outResp
                           outError:(NSError *_Nullable *_Nullable)outErr {
  if ([self isCancelled]) {
    if (outErr) {
      *outErr = [NSError errorWithDomain:@"GBAEmuCheat"
                                    code:NSUserCancelledError
                                userInfo:@{
                                  NSLocalizedDescriptionKey : @"已取消下载"
                                }];
    }
    return nil;
  }

  NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
  req.HTTPMethod = method;
  if (rangeStart >= 0 && rangeEnd >= rangeStart) {
    [req setValue:[NSString stringWithFormat:@"bytes=%lld-%lld", rangeStart,
                                             rangeEnd]
        forHTTPHeaderField:@"Range"];
  }

  dispatch_semaphore_t sem = dispatch_semaphore_create(0);
  __block NSData *respData = nil;
  __block NSURLResponse *respObj = nil;
  __block NSError *respErr = nil;

  NSURLSessionDataTask *task = [_session
      dataTaskWithRequest:req
        completionHandler:^(NSData *data, NSURLResponse *response,
                            NSError *error) {
          respData = data;
          respObj = response;
          respErr = error;
          dispatch_semaphore_signal(sem);
        }];

  [_stateLock lock];
  _activeTask = task;
  [_stateLock unlock];

  [task resume];
  dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);

  [_stateLock lock];
  if (_activeTask == task) {
    _activeTask = nil;
  }
  [_stateLock unlock];

  if (outResp && [respObj isKindOfClass:[NSHTTPURLResponse class]]) {
    *outResp = static_cast<NSHTTPURLResponse *>(respObj);
  }
  if (outErr) {
    *outErr = respErr;
  }
  return respData;
}

- (nullable NSURL *)syncDownloadFullZip:(NSURL *)url
                               outError:(NSError *_Nullable *_Nullable)outErr {
  if ([self isCancelled]) {
    return nil;
  }
  dispatch_semaphore_t sem = dispatch_semaphore_create(0);
  __block NSURL *tempLocation = nil;
  __block NSError *dlErr = nil;
  __block NSInteger statusCode = 0;

  NSURLSessionDownloadTask *task = [_session
      downloadTaskWithURL:url
        completionHandler:^(NSURL *location, NSURLResponse *response,
                            NSError *error) {
          if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
            statusCode = ((NSHTTPURLResponse *)response).statusCode;
          }
          if (!error && location && statusCode >= 200 && statusCode < 300) {
            NSString *tmpZip = [NSTemporaryDirectory()
                stringByAppendingPathComponent:
                    [NSString stringWithFormat:@"gbaemu_cheats_%@.zip",
                                               [[NSUUID UUID] UUIDString]]];
            NSURL *dst = [NSURL fileURLWithPath:tmpZip];
            [[NSFileManager defaultManager] removeItemAtURL:dst error:nil];
            if ([[NSFileManager defaultManager] moveItemAtURL:location
                                                        toURL:dst
                                                        error:&error]) {
              tempLocation = dst;
            }
          }
          dlErr = error;
          dispatch_semaphore_signal(sem);
        }];

  [_stateLock lock];
  _activeTask = task;
  [_stateLock unlock];

  [task resume];
  dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);

  [_stateLock lock];
  if (_activeTask == task) {
    _activeTask = nil;
  }
  [_stateLock unlock];

  if (!tempLocation && !dlErr && statusCode != 0) {
    dlErr = [NSError
        errorWithDomain:@"GBAEmuCheat"
                   code:statusCode
               userInfo:@{
                 NSLocalizedDescriptionKey : [NSString
                     stringWithFormat:@"服务器返回 HTTP %ld", (long)statusCode]
               }];
  }
  if (outErr) {
    *outErr = dlErr;
  }
  return tempLocation;
}

- (BOOL)extractEntries:(const std::vector<ZipChtEntry> &)entries
            fromZipBlob:(const uint8_t *)blob
             blobLength:(size_t)blobLength
        blobBaseOffset:(uint64_t)blobBaseOffset
          toStagingDir:(NSString *)stagingDir
          writtenCount:(NSUInteger *)writtenCountOut {
  NSUInteger written = 0;
  std::vector<uint8_t> uncompBuf;

  for (const auto &e : entries) {
    if ([self isCancelled])
      return NO;
    if (e.lfhOffset < blobBaseOffset)
      continue;
    const uint64_t rel64 = e.lfhOffset - blobBaseOffset;
    if (rel64 + 30u > blobLength)
      continue;
    const size_t rel = static_cast<size_t>(rel64);
    const uint8_t *lfh = blob + rel;
    if (lfh[0] != 'P' || lfh[1] != 'K' || lfh[2] != 3 || lfh[3] != 4)
      continue;
    const uint16_t lfhFnameLen = readLE16(lfh + 26);
    const uint16_t lfhExtraLen = readLE16(lfh + 28);
    const size_t dataOff = rel + 30u + lfhFnameLen + lfhExtraLen;
    if (dataOff + e.compSize > blobLength)
      continue;

    const uint8_t *compPtr = blob + dataOff;
    NSData *fileData = nil;
    if (e.method == 0u) {
      fileData = [NSData dataWithBytes:compPtr length:e.compSize];
    } else if (e.method == 8u) {
      if (inflateRawDeflate(compPtr, e.compSize, e.uncompSize, uncompBuf)) {
        fileData = [NSData dataWithBytes:uncompBuf.data()
                                  length:uncompBuf.size()];
      }
    }
    if (!fileData)
      continue;

    NSString *baseName =
        [NSString stringWithUTF8String:e.baseFileName.c_str()];
    if (baseName.length == 0)
      continue;
    NSString *dstPath = [stagingDir stringByAppendingPathComponent:baseName];
    if ([fileData writeToFile:dstPath atomically:NO]) {
      ++written;
    }
  }

  if (writtenCountOut) {
    *writtenCountOut += written;
  }
  return YES;
}

- (void)downloadOrUpdateLibraryWithProgress:
            (void (^)(double progress, NSString *statusText))progressBlock
                                 completion:(void (^)(BOOL success,
                                                      NSUInteger gameCount,
                                                      NSString *_Nullable errorMsg))
                                                completionBlock {
  [_stateLock lock];
  if (_isDownloading) {
    [_stateLock unlock];
    if (completionBlock) {
      dispatch_async(dispatch_get_main_queue(), ^{
        completionBlock(NO, self.libraryGameCount, @"正在下载金手指库，请稍候");
      });
    }
    return;
  }
  _isDownloading = YES;
  _cancelRequested = NO;
  [_stateLock unlock];

  auto reportProgress = ^(double progress, NSString *status) {
    if (!progressBlock)
      return;
    dispatch_async(dispatch_get_main_queue(), ^{
      progressBlock(progress, status);
    });
  };

  auto finish = ^(BOOL ok, NSUInteger count, NSString *errMsg) {
    [self->_stateLock lock];
    self->_isDownloading = NO;
    self->_activeTask = nil;
    [self->_stateLock unlock];
    if (completionBlock) {
      dispatch_async(dispatch_get_main_queue(), ^{
        completionBlock(ok, count, errMsg);
      });
    }
  };

  dispatch_async(
      dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
          NSURL *url = [NSURL URLWithString:kCheatSourceZipURL];
          NSFileManager *fm = [NSFileManager defaultManager];
          NSString *stagingDir =
              [self->_rootDir stringByAppendingPathComponent:@"library_staging"];
          [fm removeItemAtPath:stagingDir error:nil];
          [fm createDirectoryAtPath:stagingDir
              withIntermediateDirectories:YES
                               attributes:nil
                                    error:nil];

          reportProgress(0.03, @"正在连接官方 GBA 金手指库...");

          NSHTTPURLResponse *headResp = nil;
          NSError *err = nil;
          [self syncRequestURL:url
                        method:@"HEAD"
                    rangeStart:-1
                      rangeEnd:-1
                   outResponse:&headResp
                      outError:&err];

          if ([self isCancelled]) {
            [fm removeItemAtPath:stagingDir error:nil];
            finish(NO, self.libraryGameCount, @"已取消下载");
            return;
          }

          uint64_t totalSize = 0;
          BOOL supportsRange = NO;
          NSString *etag = @"";
          if (headResp && headResp.statusCode >= 200 &&
              headResp.statusCode < 300) {
            if (headResp.expectedContentLength > 0) {
              totalSize = static_cast<uint64_t>(headResp.expectedContentLength);
            }
            NSString *lenStr = headResp.allHeaderFields[@"Content-Length"];
            if (totalSize == 0 && lenStr.length > 0) {
              totalSize = static_cast<uint64_t>(lenStr.longLongValue);
            }
            NSString *acceptRanges = headResp.allHeaderFields[@"Accept-Ranges"];
            if (acceptRanges &&
                [acceptRanges.lowercaseString containsString:@"bytes"]) {
              supportsRange = YES;
            }
            NSString *hdrEtag = headResp.allHeaderFields[@"ETag"];
            if (hdrEtag.length > 0) {
              etag = hdrEtag;
            }
          }

          NSUInteger extractedCount = 0;
          BOOL rangeSuccess = NO;

          if (supportsRange && totalSize >= 256u &&
              totalSize <= 256ull * 1024ull * 1024ull) {
            reportProgress(0.08, @"正在定位 ZIP 目录索引...");
            const uint64_t tailSize = std::min<uint64_t>(65536ull, totalSize);
            const uint64_t tailStart = totalSize - tailSize;
            NSHTTPURLResponse *tailResp = nil;
            NSData *tailData = [self syncRequestURL:url
                                             method:@"GET"
                                         rangeStart:static_cast<int64_t>(tailStart)
                                           rangeEnd:static_cast<int64_t>(totalSize - 1ull)
                                        outResponse:&tailResp
                                           outError:&err];
            uint32_t cdSize = 0, cdOffset = 0;
            if (tailData.length == tailSize && tailResp.statusCode == 206 &&
                findEocdInTail(static_cast<const uint8_t *>(tailData.bytes),
                               tailData.length, tailStart, cdSize, cdOffset) &&
                cdSize > 0u && cdSize <= 32u * 1024u * 1024u &&
                static_cast<uint64_t>(cdOffset) + cdSize <= totalSize) {
              reportProgress(0.18, @"正在下载 GBA 金手指文件列表...");
              NSHTTPURLResponse *cdResp = nil;
              NSData *cdData =
                  [self syncRequestURL:url
                                method:@"GET"
                            rangeStart:static_cast<int64_t>(cdOffset)
                              rangeEnd:static_cast<int64_t>(cdOffset + cdSize - 1u)
                           outResponse:&cdResp
                              outError:&err];
              std::vector<ZipChtEntry> gbaEntries;
              if (cdData.length == cdSize && cdResp.statusCode == 206 &&
                  parseCentralDirectoryForGbaCht(
                      static_cast<const uint8_t *>(cdData.bytes), cdData.length,
                      gbaEntries) &&
                  !gbaEntries.empty()) {
                std::sort(gbaEntries.begin(), gbaEntries.end(),
                          [](const ZipChtEntry &a, const ZipChtEntry &b) {
                            return a.lfhOffset < b.lfhOffset;
                          });

                // 合并相邻 64KB 内的 Range 区块（大幅减少 HTTP 往返次数）
                std::vector<ByteRange> ranges;
                for (const auto &e : gbaEntries) {
                  const uint64_t s = e.lfhOffset;
                  const uint64_t end = std::min<uint64_t>(
                      totalSize, s + 30ull + e.fnameLen + 512ull + e.compSize);
                  if (!ranges.empty() && s <= ranges.back().end + 65536ull) {
                    ranges.back().end = std::max(ranges.back().end, end);
                  } else {
                    ranges.push_back({s, end});
                  }
                }

                BOOL allChunksOk = YES;
                for (size_t ri = 0; ri < ranges.size(); ++ri) {
                  if ([self isCancelled]) {
                    allChunksOk = NO;
                    break;
                  }
                  const double frac =
                      0.35 + 0.50 * (static_cast<double>(ri) / ranges.size());
                  reportProgress(
                      frac,
                      [NSString stringWithFormat:@"正在高速拉取 %zu 款 GBA 游戏金手指...",
                                                 gbaEntries.size()]);
                  const auto &rg = ranges[ri];
                  NSHTTPURLResponse *chunkResp = nil;
                  NSData *chunkData = [self
                      syncRequestURL:url
                              method:@"GET"
                          rangeStart:static_cast<int64_t>(rg.start)
                            rangeEnd:static_cast<int64_t>(rg.end - 1ull)
                         outResponse:&chunkResp
                            outError:&err];
                  if (!chunkData || chunkResp.statusCode != 206) {
                    allChunksOk = NO;
                    break;
                  }

                  std::vector<ZipChtEntry> subset;
                  for (const auto &e : gbaEntries) {
                    if (e.lfhOffset >= rg.start && e.lfhOffset < rg.end) {
                      subset.push_back(e);
                    }
                  }
                  if (![self extractEntries:subset
                                 fromZipBlob:static_cast<const uint8_t *>(
                                                 chunkData.bytes)
                                  blobLength:chunkData.length
                              blobBaseOffset:rg.start
                                toStagingDir:stagingDir
                                writtenCount:&extractedCount]) {
                    allChunksOk = NO;
                    break;
                  }
                }
                if (allChunksOk && extractedCount > 0) {
                  rangeSuccess = YES;
                }
              }
            }
          }

          // 若 CDN 拒绝 Range 或遭遇特殊 ZIP 结构，则自动回退整包下载
          if (!rangeSuccess && ![self isCancelled]) {
            [fm removeItemAtPath:stagingDir error:nil];
            [fm createDirectoryAtPath:stagingDir
                withIntermediateDirectories:YES
                                 attributes:nil
                                      error:nil];
            extractedCount = 0;
            reportProgress(0.20, @"正在下载完整金手指压缩包（兜底模式）...");
            NSError *dlErr = nil;
            NSURL *zipURL = [self syncDownloadFullZip:url outError:&dlErr];
            if (!zipURL) {
              [fm removeItemAtPath:stagingDir error:nil];
              NSString *msg =
                  [self isCancelled]
                      ? @"已取消下载"
                      : (dlErr.localizedDescription ?: @"网络连接失败");
              finish(NO, self.libraryGameCount, msg);
              return;
            }

            reportProgress(0.80, @"正在提取 GBA 金手指文件...");
            NSData *mapped =
                [NSData dataWithContentsOfURL:zipURL
                                      options:NSDataReadingMappedIfSafe
                                        error:&dlErr];
            if (mapped.length >= 22u) {
              const uint8_t *bytes = static_cast<const uint8_t *>(mapped.bytes);
              const size_t len = mapped.length;
              const size_t tailLen = std::min<size_t>(65536u, len);
              uint32_t cdSize = 0, cdOffset = 0;
              std::vector<ZipChtEntry> gbaEntries;
              if (findEocdInTail(bytes + (len - tailLen), tailLen,
                                 len - tailLen, cdSize, cdOffset) &&
                  static_cast<uint64_t>(cdOffset) + cdSize <= len &&
                  parseCentralDirectoryForGbaCht(bytes + cdOffset, cdSize,
                                                 gbaEntries)) {
                [self extractEntries:gbaEntries
                         fromZipBlob:bytes
                          blobLength:len
                      blobBaseOffset:0
                        toStagingDir:stagingDir
                        writtenCount:&extractedCount];
              }
            }
            [fm removeItemAtURL:zipURL error:nil];
          }

          if ([self isCancelled]) {
            [fm removeItemAtPath:stagingDir error:nil];
            finish(NO, self.libraryGameCount, @"已取消下载");
            return;
          }

          if (extractedCount == 0) {
            [fm removeItemAtPath:stagingDir error:nil];
            NSString *msg =
                err.localizedDescription
                    ?: @"未能从在线仓库解析到 GBA 金手指文件";
            finish(NO, self.libraryGameCount, msg);
            return;
          }

          reportProgress(0.94, @"正在安装金手指库并重建索引...");
          NSString *backupDir =
              [self->_rootDir stringByAppendingPathComponent:@"library_old"];
          [fm removeItemAtPath:backupDir error:nil];
          if ([fm fileExistsAtPath:self->_libraryDir]) {
            [fm moveItemAtPath:self->_libraryDir toPath:backupDir error:nil];
          }
          NSError *moveErr = nil;
          if (![fm moveItemAtPath:stagingDir
                           toPath:self->_libraryDir
                            error:&moveErr]) {
            if ([fm fileExistsAtPath:backupDir]) {
              [fm moveItemAtPath:backupDir toPath:self->_libraryDir error:nil];
            }
            [fm removeItemAtPath:stagingDir error:nil];
            finish(NO, self.libraryGameCount,
                   moveErr.localizedDescription ?: @"写入本地库目录失败");
            return;
          }
          [fm removeItemAtPath:backupDir error:nil];

          NSDictionary *meta = @{
            @"source" : kCheatSourceZipURL,
            @"updatedAt" : @([[NSDate date] timeIntervalSince1970]),
            @"fileCount" : @(extractedCount),
            @"etag" : etag ?: @"",
          };
          NSData *metaData =
              [NSJSONSerialization dataWithJSONObject:meta
                                              options:NSJSONWritingPrettyPrinted
                                                error:nil];
          if (metaData) {
            [metaData writeToFile:self->_metaPath atomically:YES];
          }

          [self reloadLibraryIndex];
          reportProgress(1.0, [NSString stringWithFormat:@"已完成 (%lu 款游戏)",
                                                         (unsigned long)
                                                             extractedCount]);
          finish(YES, self.libraryGameCount, nil);
        }
      });
}

- (NSArray<CheatLibraryItem *> *)searchLibraryWithQuery:(NSString *)query
                                            romFileName:(NSString *)romFileName
                                         romHeaderTitle:(NSString *)romTitle {
  [_stateLock lock];
  NSArray<CheatLibraryItem *> *snapshot = _cachedItems;
  [_stateLock unlock];

  if (!snapshot || snapshot.count == 0)
    return @[];

  NSString *trimmedQuery =
      [query stringByTrimmingCharactersInSet:
                 [NSCharacterSet whitespaceAndNewlineCharacterSet]];
  NSArray<NSString *> *queryWords =
      trimmedQuery.length > 0
          ? [trimmedQuery.lowercaseString
                componentsSeparatedByCharactersInSet:
                    [NSCharacterSet whitespaceCharacterSet]]
          : nil;

  const std::string romFileUtf8 =
      romFileName.length > 0 ? [romFileName UTF8String] : "";
  const std::string romTitleUtf8 =
      romTitle.length > 0 ? [romTitle UTF8String] : "";

  NSMutableArray<CheatLibraryItem *> *result =
      [NSMutableArray arrayWithCapacity:snapshot.count];

  for (CheatLibraryItem *raw in snapshot) {
    if (queryWords.count > 0) {
      NSString *lowerName = raw.displayName.lowercaseString;
      BOOL matched = YES;
      for (NSString *w in queryWords) {
        if (w.length == 0)
          continue;
        if (![lowerName containsString:w]) {
          matched = NO;
          break;
        }
      }
      if (!matched)
        continue;
    }

    CheatLibraryItem *item = [[CheatLibraryItem alloc] init];
    item.fileName = raw.fileName;
    item.filePath = raw.filePath;
    item.displayName = raw.displayName;
    if (!romFileUtf8.empty() || !romTitleUtf8.empty()) {
      item.matchScore = Core::CheatEngine::scoreGameMatch(
          romFileUtf8, romTitleUtf8, [raw.fileName UTF8String]);
    } else {
      item.matchScore = 0;
    }
    [result addObject:item];
  }

  [result sortUsingComparator:^NSComparisonResult(CheatLibraryItem *a,
                                                  CheatLibraryItem *b) {
    if (a.matchScore != b.matchScore) {
      return (a.matchScore > b.matchScore) ? NSOrderedAscending
                                           : NSOrderedDescending;
    }
    return [a.displayName localizedStandardCompare:b.displayName];
  }];

  return result;
}

- (CheatLibraryItem *)bestMatchForROMFileName:(NSString *)romFileName
                               romHeaderTitle:(NSString *)romTitle {
  NSArray<CheatLibraryItem *> *all = [self searchLibraryWithQuery:nil
                                                      romFileName:romFileName
                                                   romHeaderTitle:romTitle];
  CheatLibraryItem *first = all.firstObject;
  if (first && first.matchScore >= 350) {
    return first;
  }
  return nil;
}

- (NSArray<CheatEntryModel *> *)loadEntriesFromChtFile:(NSString *)filePath {
  if (filePath.length == 0)
    return @[];
  NSError *err = nil;
  NSString *text = [NSString stringWithContentsOfFile:filePath
                                             encoding:NSUTF8StringEncoding
                                                error:&err];
  if (!text) {
    text = [NSString stringWithContentsOfFile:filePath
                                     encoding:NSISOLatin1StringEncoding
                                        error:&err];
  }
  if (!text)
    return @[];

  const std::vector<Core::CheatEntry> parsed =
      Core::CheatEngine::parseChtText([text UTF8String]);
  NSMutableArray<CheatEntryModel *> *models =
      [NSMutableArray arrayWithCapacity:parsed.size()];
  for (const auto &e : parsed) {
    CheatEntryModel *m = [[CheatEntryModel alloc] init];
    m.name = [NSString stringWithUTF8String:e.name.c_str()] ?: @"未命名金手指";
    m.code = [NSString stringWithUTF8String:e.code.c_str()] ?: @"";
    m.format = static_cast<NSInteger>(e.format);
    m.enabled = e.enabled ? YES : NO;
    [models addObject:m];
  }
  return models;
}

- (NSString *)userCheatFilePathForROMPath:(NSString *)romPath
                              fingerprint:(uint32_t)fingerprint {
  NSString *base = [[romPath lastPathComponent] stringByDeletingPathExtension];
  if (base.length == 0) {
    base = @"ROM";
  }
  NSMutableString *safe = [NSMutableString string];
  for (NSUInteger i = 0; i < base.length && safe.length < 48; ++i) {
    unichar ch = [base characterAtIndex:i];
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
        (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == ' ') {
      [safe appendFormat:@"%C", ch];
    } else {
      [safe appendString:@"_"];
    }
  }
  NSString *trimmedSafe =
      [safe stringByTrimmingCharactersInSet:[NSCharacterSet
                                                whitespaceCharacterSet]];
  if (trimmedSafe.length == 0)
    trimmedSafe = @"ROM";

  NSString *fileName =
      [NSString stringWithFormat:@"%@_%08X.cht", trimmedSafe, fingerprint];
  return [_userDir stringByAppendingPathComponent:fileName];
}

- (NSArray<CheatEntryModel *> *)loadUserCheatsForROMPath:(NSString *)romPath
                                             fingerprint:(uint32_t)fingerprint {
  if (romPath.length == 0 && fingerprint == 0u)
    return nil;
  NSString *path = [self userCheatFilePathForROMPath:romPath
                                         fingerprint:fingerprint];
  if (![[NSFileManager defaultManager] fileExistsAtPath:path]) {
    return nil;
  }
  return [self loadEntriesFromChtFile:path];
}

- (BOOL)saveUserCheats:(NSArray<CheatEntryModel *> *)entries
            forROMPath:(NSString *)romPath
           fingerprint:(uint32_t)fingerprint {
  if (romPath.length == 0 && fingerprint == 0u)
    return NO;
  std::vector<Core::CheatEntry> vec;
  vec.reserve(entries.count);
  for (CheatEntryModel *m in entries) {
    Core::CheatEntry ce;
    ce.name = m.name.length > 0 ? [m.name UTF8String] : "";
    ce.code = m.code.length > 0 ? [m.code UTF8String] : "";
    ce.format = static_cast<Core::CheatFormat>(m.format);
    ce.enabled = (m.enabled == YES);
    vec.push_back(std::move(ce));
  }
  const std::string text = Core::CheatEngine::serializeChtText(vec);
  NSString *nsText = [NSString stringWithUTF8String:text.c_str()];
  if (!nsText)
    return NO;
  NSString *path = [self userCheatFilePathForROMPath:romPath
                                         fingerprint:fingerprint];
  return [nsText writeToFile:path
                  atomically:YES
                    encoding:NSUTF8StringEncoding
                       error:nil];
}

+ (BOOL)validateCode:(NSString *)code
          formatHint:(NSInteger)formatHint
      detectedFormat:(NSInteger *)outFormat
             opCount:(NSUInteger *)outOpCount
        errorMessage:(NSString **)outError {
  const std::string utf8 = code.length > 0 ? [code UTF8String] : "";
  const Core::CheatParseResult res = Core::CheatEngine::validateAndAnalyze(
      utf8, static_cast<Core::CheatFormat>(formatHint));
  if (outFormat) {
    *outFormat = static_cast<NSInteger>(res.detectedFormat);
  }
  if (outOpCount) {
    *outOpCount = static_cast<NSUInteger>(res.opCount);
  }
  if (outError) {
    *outError =
        res.errorMessage.empty()
            ? nil
            : [NSString stringWithUTF8String:res.errorMessage.c_str()];
  }
  return res.ok ? YES : NO;
}

+ (NSString *)displayNameForFormat:(NSInteger)format {
  const std::string s = Core::CheatEngine::formatDisplayName(
      static_cast<Core::CheatFormat>(format));
  return [NSString stringWithUTF8String:s.c_str()] ?: @"自动识别";
}

@end

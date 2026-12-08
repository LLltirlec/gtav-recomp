// gtav launcher - iPhone storage query for the game data install (install.cpp CheckSpace).
//
// statvfs counts only the blocks that are free right now. iOS keeps much of a phone's storage in
// purgeable caches (offloaded app data, iCloud Photos originals, streamed media) that it frees on
// demand, so statvfs can report a few GB on a phone that Settings shows with hundreds free. The
// resource key NSURLVolumeAvailableCapacityForImportantUsageKey is what Apple says an app should
// compare against before saving data the user asked for: it includes that purgeable storage, which
// the system frees as the app writes. Built only into the iPhone app (gtav/CMakeLists.txt, GTAV_IOS).

#include "install.h"

#if defined(__APPLE__) && TARGET_OS_IPHONE

#import <Foundation/Foundation.h>

#include "sources.h"

#include <cstring>

#if !__has_feature(objc_arc)
#error "ios_volume_space.mm is built with -fobjc-arc"
#endif

namespace loader {

bool QueryIosVolumeSpace(const std::filesystem::path& path, IosVolumeSpace* out, std::wstring* error) {
  @autoreleasepool {
    NSString* p = [[NSFileManager defaultManager] stringWithFileSystemRepresentation:path.c_str()
                                                                              length:std::strlen(path.c_str())];
    if (p.length == 0) {
      *error = L"the path is not valid UTF-8";
      return false;
    }
    NSURL* url = [NSURL fileURLWithPath:p isDirectory:YES];
    NSArray<NSURLResourceKey>* keys = @[
      NSURLVolumeAvailableCapacityForImportantUsageKey, NSURLVolumeAvailableCapacityForOpportunisticUsageKey,
      NSURLVolumeAvailableCapacityKey, NSURLVolumeTotalCapacityKey
    ];
    NSError* err = nil;
    NSDictionary<NSURLResourceKey, id>* values = [url resourceValuesForKeys:keys error:&err];
    if (!values) {
      *error = Widen(err ? std::string(err.localizedDescription.UTF8String ?: "unknown error")
                         : std::string("no resource values"));
      return false;
    }
    // The capacity keys are NSNumbers (int64 for the two usage keys, int for the others); a key the
    // volume does not report is absent.
    auto bytes = [&](NSURLResourceKey key, uint64_t* dst) {
      id v = values[key];
      if (![v isKindOfClass:[NSNumber class]]) return false;
      long long n = [(NSNumber*)v longLongValue];
      *dst = n > 0 ? uint64_t(n) : 0;
      return true;
    };
    *out = IosVolumeSpace{};
    bytes(NSURLVolumeAvailableCapacityForOpportunisticUsageKey, &out->opportunistic);
    bytes(NSURLVolumeAvailableCapacityKey, &out->available);
    bytes(NSURLVolumeTotalCapacityKey, &out->total);
    if (!bytes(NSURLVolumeAvailableCapacityForImportantUsageKey, &out->important)) {
      *error = L"the volume did not report its capacity for important usage";
      return false;
    }
    return true;
  }
}

}  // namespace loader

#endif  // TARGET_OS_IPHONE

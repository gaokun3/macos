// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunAirCache.h"
#include <cassert>

int main() {
    @autoreleasepool {
        NSFileManager *fm = [NSFileManager defaultManager];
        NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
        assert(mkdir(dir.fileSystemRepresentation, 0700) == 0);
        NSString *tmp = [dir stringByAppendingPathComponent:@"tmp"];
        assert(mkdir(tmp.fileSystemRepresentation, 0700) == 0);
        NSString *name = @"NativeAdrenoMetalV2-air-cache";
        NSString *plain = [dir stringByAppendingPathComponent:name];
        BOOL metal = YES;
        assert([gk_air_pick(@[dir], @[tmp], @"test.app", name, &metal) isEqual:plain] && !metal);
        NSString *shard = [plain stringByAppendingPathComponent:@"00/00"];
        assert([fm contentsOfDirectoryAtPath:shard error:nullptr].count == 0);
        // Force ordinary layout failure. No writes through links, even when owned.
        assert([fm removeItemAtPath:plain error:nullptr]);
        assert(symlink(tmp.fileSystemRepresentation, plain.fileSystemRepresentation) == 0);
        NSString *expected = [dir stringByAppendingPathComponent:@"test.app/com.apple.metal"];
        expected = [expected stringByAppendingPathComponent:name];
        assert([gk_air_pick(@[dir], @[tmp], @"test.app", name, &metal) isEqual:expected] && metal);
        assert([gk_air_pick(@[dir], @[tmp], @"test.app", name, &metal) isEqual:expected] && metal);
        assert([fm contentsOfDirectoryAtPath:expected error:nullptr].count == 0);
        assert([fm contentsOfDirectoryAtPath:tmp error:nullptr].count == 0);
        assert([gk_air_pick(@[@"relative"], @[tmp], @"../bad", name, &metal)
            isEqual:[tmp stringByAppendingPathComponent:name]] && !metal);
        assert(!gk_air_pick(@[plain], @[], nil, name, &metal) && !metal);
        assert(chmod(tmp.fileSystemRepresentation, 0777) == 0);
        assert(!gk_air_pick(@[], @[tmp], nil, name, &metal) && !metal);
        assert([fm removeItemAtPath:dir error:nullptr]);
    }
}

// The app embeds these shaders as strings, so a successful C++ build can
// still ship invalid Metal. Run this on a Metal device after regeneration.
// clang++ -std=c++17 -fobjc-arc tools/metal/check_framegen.mm -framework Metal -framework Foundation -o build/check_framegen
// build/check_framegen
#import <Metal/Metal.h>
#include <cstdio>

#include "../../gtav/src/native/shaders/fsr2/framegen.inc"
#include "../../gtav/src/native/shaders/fsr2/framegen_prepare.inc"

// A vertical edge moves right by 12 display pixels. The game reports only
// four render pixels at half resolution. Only the textured tile should move.
static bool CheckMotion(id<MTLDevice> device, id<MTLComputePipelineState> pipeline, int x) {
  auto texture = [&](MTLPixelFormat format, int size) {
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:size height:size mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    return [device newTextureWithDescriptor:desc];
  };
  auto edge = [&](int x) {
    auto t = texture(MTLPixelFormatRGBA8Unorm, 64);
    uint32_t pixels[64][64];
    for (auto& row : pixels)
      for (int i = 0; i < 64; ++i) row[i] = i < x ? 0xff000000 : 0xffffffff;
    [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:pixels bytesPerRow:sizeof(pixels[0])];
    return t;
  };
  auto motion = texture(MTLPixelFormatRG32Float, 32);
  float velocity[32][32][2] = {};
  for (auto& row : velocity)
    for (auto& v : row) v[0] = -4;
  [motion replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:velocity bytesPerRow:sizeof(velocity[0])];
  auto correction = texture(MTLPixelFormatRGBA16Float, 8);
  auto queue = [device newCommandQueue];
  auto cmd = [queue commandBuffer];
  auto enc = [cmd computeCommandEncoder];
  int renderSize[] = {32, 32};
  [enc setComputePipelineState:pipeline];
  [enc setBytes:renderSize length:sizeof(renderSize) atIndex:20];
  [enc setTexture:edge(x) atIndex:0];
  [enc setTexture:edge(x - 12) atIndex:1];
  [enc setTexture:motion atIndex:2];
  [enc setTexture:correction atIndex:3];
  [enc dispatchThreads:MTLSizeMake(8,8,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
  [enc endEncoding];
  [cmd commit];
  [cmd waitUntilCompleted];
  if (cmd.status != MTLCommandBufferStatusCompleted) return false;
  __fp16 row[8][4] = {};
  [correction getBytes:row bytesPerRow:sizeof(row) fromRegion:MTLRegionMake2D(0,4,8,1) mipmapLevel:0];
  // An edge between sample points is ambiguous to within one pixel.
  std::printf("Edge at %d: correction %.2f %.2f, flat %.2f %.2f\n",
              x, row[4][2], row[4][3], row[6][2], row[6][3]);
  return row[4][0] == -8 && row[4][2] >= -5 && row[4][2] <= -3 && row[4][3] == 0 &&
         row[6][2] == 0 && row[6][3] == 0;
}

int main() {
  @autoreleasepool {
    auto device = MTLCreateSystemDefaultDevice();
    if (!device) {
      std::fprintf(stderr, "No Metal device available\n");
      return 2;
    }
    auto check = [&](const char* name, const char* source) {
      NSError* error = nil;
      auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source] options:nil error:&error];
      auto function = [library newFunctionWithName:@"CS"];
      auto pipeline = function ? [device newComputePipelineStateWithFunction:function error:&error] : nil;
      if (!pipeline) {
        std::fprintf(stderr, "%s: %s\n", name, error.localizedDescription.UTF8String ?: "missing CS");
        return false;
      }
      if (source == refineMotion && (!CheckMotion(device, pipeline, 37) || !CheckMotion(device, pipeline, 36))) {
        std::fprintf(stderr, "Incorrect motion correction for a moving edge\n");
        return false;
      }
      return true;
    };
#define CHECK(pass) if (!check(#pass, pass)) return 1
    CHECK(reconstruct_and_dilate);
    CHECK(reconstruct_previous_depth);
    CHECK(game_motion_vector_field);
    CHECK(compute_game_vector_field_inpainting_pyramid);
    CHECK(optical_flow_vector_field);
    CHECK(disocclusion_mask);
    CHECK(interpolate);
    CHECK(compute_inpainting_pyramid);
    CHECK(inpainting);
    CHECK(compute_optical_flow_advanced);
    CHECK(filter_optical_flow);
    CHECK(scale_optical_flow_advanced);
    CHECK(debug_view);
    CHECK(prepareLuma);
    CHECK(refineMotion);
#undef CHECK
    std::puts("FSR frame generation shaders compiled successfully.");
  }
}

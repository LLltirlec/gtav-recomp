#pragma once
#import <Metal/Metal.h>
#include <atomic>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <vector>
#include <rex/logging.h>

namespace gtav::native::metalfx {
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000 && TARGET_OS_OSX
#define GTAV_METAL4_FX 1

// Plume records game draws into MTLCommandBuffer. Metal 4 effects run on
// their own queue. Insert both GPU dependencies at the exact point the
// effect belongs in the game command stream, without waiting on the CPU.
struct API_AVAILABLE(macos(26.0)) Metal4 {
  id<MTL4CommandQueue> queue;
  id<MTL4Compiler> compiler;

  explicit Metal4(id<MTLDevice> device) {
    if (std::getenv("GTAV_LEGACY_METALFX") || ![device supportsFamily:MTLGPUFamilyMetal4]) return;
    queue = [device newMTL4CommandQueue];
    if (!queue) return;
    NSError* error = nil;
    compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
    if (!compiler) REXLOG_WARN("[metal] Metal 4 compiler failed: {}", error.localizedDescription.UTF8String);
  }

  static Metal4& Get(id<MTLDevice> device) {
    static Metal4 state(device);
    return state;
  }

  // A slot is reusable only after the enclosing Plume submission has
  // completed its wait. The render thread never blocks on a busy allocator.
  struct Slot {
    id<MTL4CommandBuffer> work;
    id<MTL4CommandAllocator> allocator;
    id<MTLResidencySet> resident;
    id<MTLEvent> event;
    uint64_t value = 0;
    std::atomic<bool> busy{false};
  };

  static std::shared_ptr<Slot> Acquire(id<MTLDevice> device) {
    static thread_local std::vector<std::shared_ptr<Slot>> slots;
    for (const auto& slot : slots) {
      if (slot->busy.load(std::memory_order_acquire)) continue;
      [slot->allocator reset];
      [slot->resident removeAllAllocations];
      return slot;
    }
    auto slot = std::make_shared<Slot>();
    slot->work = [device newCommandBuffer];
    slot->allocator = [device newCommandAllocatorWithDescriptor:[MTL4CommandAllocatorDescriptor new] error:nil];
    slot->resident = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];
    slot->event = [device newEvent];
    if (!slot->work || !slot->allocator || !slot->resident || !slot->event) return {};
    if (slots.size() < 12) slots.push_back(slot);
    return slot;
  }

  template<class Effect>
  static bool Encode(id<MTLCommandBuffer> game, Effect effect, std::initializer_list<id<MTLTexture>> inputs) {
    return Submit(game, inputs, [effect](id<MTL4CommandBuffer> work) {
      [effect encodeToCommandBuffer:work];
      return true;
    });
  }

  template<class EncodePass>
  static bool Submit(id<MTLCommandBuffer> game, std::initializer_list<id<MTLTexture>> inputs, EncodePass encode) {
    auto queue = Get(game.device).queue;
    auto slot = Acquire(game.device);
    if (!slot || !queue) return false;
    auto work = slot->work;
    for (id<MTLTexture> texture : inputs) {
      if (texture) [slot->resident addAllocation:texture];
    }
    [slot->resident commit];
    [work beginCommandBufferWithAllocator:slot->allocator];
    [work useResidencySet:slot->resident];
    const bool encoded = encode(work);
    [work endCommandBuffer];
    if (!encoded) return false;
    MTL4CommitOptions* options = [MTL4CommitOptions new];
    [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
      if (feedback.error) REXLOG_WARN("[metal] Metal 4 effect: {}", feedback.error.localizedDescription.UTF8String);
    }];
    slot->busy.store(true, std::memory_order_release);
    auto ready = slot->event;
    const uint64_t start = ++slot->value, done = ++slot->value;
    [game encodeSignalEvent:ready value:start];
    [queue waitForEvent:ready value:start];
    [queue commit:&work count:1 options:options];
    [queue signalEvent:ready value:done];
    [game encodeWaitForEvent:ready value:done];
    [game addCompletedHandler:^(id<MTLCommandBuffer>) {
      slot->busy.store(false, std::memory_order_release);
    }];
    return true;
  }
};
#endif
}  // namespace gtav::native::metalfx

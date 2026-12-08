// gtav - the game's script command table.
//
// The game registers each script command with sub_835253D0 into a hash table of nodes laid out as
// [next][7 handlers][count][7 hashes] (big-endian words; old-gen hash = joaat of the lower-case
// name). Rather than hook the registration (a new hook changes the game library's interface and
// would need every player to run setup again), the nodes are found by scanning guest memory once,
// after the game has registered everything: a node is a count of 1-7 whose handlers all lie in the
// code range and whose hashes are non-zero, with a next pointer that is null or in guest memory.

#include "natives.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <rex/logging.h>

#include "../native/safe_read.h"

namespace gtav::script {
namespace {

constexpr uint32_t kCodeBegin = 0x82210000, kCodeEnd = 0x83F50000;
constexpr uint32_t kNodeSize = 0x40, kCountOffset = 0x20, kHashesOffset = 0x24;

std::atomic<ScanState> g_state{ScanState::kNotStarted};
std::mutex g_mutex;
std::unordered_map<uint32_t, uint32_t> g_handlers;  // hash -> guest address

bool InCode(uint32_t a) { return a >= kCodeBegin && a < kCodeEnd && (a & 3) == 0; }

struct Node {
  uint32_t next;
  uint32_t count;
  uint32_t handlers[7], hashes[7];
};

// Candidate nodes in one chunk of guest memory (at guest address `at`), by address.
void ScanChunk(const uint8_t* chunk, size_t size, uint64_t at, std::unordered_map<uint32_t, Node>& out) {
  auto word = [&](size_t o) {
    return uint32_t(chunk[o]) << 24 | uint32_t(chunk[o + 1]) << 16 | uint32_t(chunk[o + 2]) << 8 | chunk[o + 3];
  };
  for (size_t o = 0; o + kNodeSize <= size; o += 4) {
    const uint32_t count = word(o + kCountOffset);
    if (count == 0 || count > 7) continue;
    const uint32_t next = word(o);
    if (next != 0 && (next < 0x40000000u || (next & 3))) continue;
    bool ok = true;
    for (uint32_t i = 0; i < count && ok; i++)
      ok = InCode(word(o + 4 + 4 * i)) && word(o + kHashesOffset + 4 * i) != 0;
    if (!ok) continue;
    Node n{next, count, {}, {}};
    for (uint32_t i = 0; i < count; i++) n.handlers[i] = word(o + 4 + 4 * i), n.hashes[i] = word(o + kHashesOffset + 4 * i);
    out.emplace(uint32_t(at + o), n);
  }
}

void Scan(uint8_t* base) {
  const auto t0 = std::chrono::steady_clock::now();
  std::unordered_map<uint32_t, Node> candidates;
  constexpr size_t kChunk = 1u << 20;
  std::vector<uint8_t> chunk(kChunk + kNodeSize);
  for (uint64_t a = 0x40000000; a < 0x100000000ull; a += kChunk) {
    if (a >= 0x80000000ull && a < 0x82000000ull) continue;  // not mapped as data
    // Read a node's worth past the chunk too, so nodes across the boundary are seen whole.
    if (!gtav::native::SafeReadMemory(chunk.data(), base + a, kChunk)) continue;
    size_t size = kChunk;
    if (a + kChunk + kNodeSize <= 0x100000000ull &&
        gtav::native::SafeReadMemory(chunk.data() + kChunk, base + a + kChunk, kNodeSize))
      size += kNodeSize;
    ScanChunk(chunk.data(), size, a, candidates);
  }
  // Random data can look like one node, almost never like a chain: keep nodes whose next link is
  // null or another node (the buckets end in null).
  std::unordered_map<uint32_t, uint32_t> found;
  size_t dropped = 0;
  for (const auto& [address, n] : candidates) {
    if (n.next != 0 && !candidates.count(n.next)) {
      dropped++;
      continue;
    }
    for (uint32_t i = 0; i < n.count; i++) found.emplace(n.hashes[i], n.handlers[i]);
  }
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  // Sanity: PLAYER_PED_ID is hooked in pc_controls.cpp at sub_82CE9CA8.
  const auto it = found.find(Joaat("PLAYER_PED_ID"));
  const bool sane = it != found.end() && it->second == 0x82CE9CA8;
  {
    std::lock_guard lock(g_mutex);
    g_handlers = std::move(found);
  }
  REXLOG_INFO("[script] script command table: {} commands in {:.0f} ms (PLAYER_PED_ID {}; {} lookalikes dropped)",
              NativeCount(), ms, sane ? "found" : "NOT where expected", dropped);
  g_state = sane ? ScanState::kReady : ScanState::kFailed;
}

}  // namespace

void StartNativeScan(uint8_t* base) {
  ScanState expected = ScanState::kNotStarted;
  if (!g_state.compare_exchange_strong(expected, ScanState::kRunning)) return;
  std::thread([base] { Scan(base); }).detach();
}

ScanState NativeScanState() { return g_state; }

size_t NativeCount() {
  std::lock_guard lock(g_mutex);
  return g_handlers.size();
}

uint32_t HandlerAddress(uint32_t hash) {
  std::lock_guard lock(g_mutex);
  const auto it = g_handlers.find(hash);
  return it == g_handlers.end() ? 0 : it->second;
}

Handler HandlerAt(uint8_t* base, uint32_t address) {
  // After the image, 8 bytes per 4-byte instruction (as REX_LOOKUP_FUNC in gtav_pch.h).
  constexpr uint64_t kTable = 0x82000000ull + 0x1F50000ull, kCodeBase = 0x82210000ull;
  return *reinterpret_cast<Handler*>(base + kTable + (uint64_t(address) - kCodeBase) * 2);
}

}  // namespace gtav::script

#include "text_store.hpp"

#include <cstring>

#include "game_memory.hpp"

namespace sr {

bool TextObjectScan::begin(GameMemory& m, const TextStoreAddrs& a, uint32_t hash) {
  running_ = false;
  found_.clear();
  uint64_t bitmap = 0;
  if (!m.read(a.count, &count_, 4) || !m.read(a.bitmap, &bitmap, 8) || !m.read(a.pool, &pool_, 8) ||
      !m.read(a.stride, &stride_, 4) || !count_ || count_ >= 0x400000 || !bitmap || !pool_ || !stride_ || stride_ >= 0x1000)
    return false;
  bits_.assign((count_ + 7) / 8, 0);
  if (!m.read(bitmap, bits_.data(), bits_.size())) return false;
  hash_ = hash, next_ = 0, running_ = true;
  return true;
}

bool TextObjectScan::step(GameMemory& m, unsigned maxStores) {
  if (!running_) return true;
  const uint8_t h7 = hash_ & 0x7F;
  for (unsigned seen = 0; next_ < count_ && seen < maxStores; ++next_) {
    const uint32_t idx = next_;
    if (!(bits_[idx >> 3] >> (idx & 7) & 1)) continue;
    ++seen;
    uint64_t store = 0, table = 0, groups = 0;
    uint32_t gcount = 0;
    if (!m.read(pool_ + uint64_t(idx) * stride_, &store, 8) || !store || !m.read(store, &table, 8) || !table ||
        !m.read(table, &gcount, 4) || !gcount || gcount > 0x10000 || (gcount & (gcount - 1)) ||
        !m.read(table + 8, &groups, 8) || !groups)
      continue;
    uint32_t g = (hash_ >> 7) & (gcount - 1);
    for (uint32_t probe = 0; probe < gcount; ++probe, g = (g + 1) & (gcount - 1)) {
      uint8_t grp[0x110];
      if (!m.read(groups + uint64_t(g) * 0x110, grp, sizeof grp)) break;
      bool empty = false, hit = false;
      for (int i = 0; i < 16; ++i) {
        if (grp[i] & 0x80) empty = true;
        uint32_t key;
        std::memcpy(&key, grp + 0x10 + i * 16, 4);
        if (grp[i] != h7 || key != hash_) continue;
        uint64_t obj = 0;
        std::memcpy(&obj, grp + 0x10 + i * 16 + 8, 8);
        if (obj) found_.push_back(obj);
        hit = true;
      }
      if (hit || empty) break;
    }
  }
  if (next_ >= count_) running_ = false;
  return !running_;
}

std::vector<uint64_t> findTextObjects(GameMemory& m, const TextStoreAddrs& a, uint32_t hash) {
  TextObjectScan s;
  if (!s.begin(m, a, hash)) return {};
  while (!s.step(m, ~0u)) {
  }
  return s.found();
}

}  // namespace sr

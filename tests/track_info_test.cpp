// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#undef NDEBUG
#include <cassert>
#include <cstdint>
#include <map>

#include "game/track_info.hpp"

namespace {

class FakeMemory : public sr::GameMemory {
 public:
  bool attach() override { return true; }
  bool attached() const override { return true; }
  bool read(uint64_t addr, void* dst, size_t n) override {
    auto* out = static_cast<uint8_t*>(dst);
    for (size_t i = 0; i < n; ++i) {
      const auto it = bytes.find(addr + i);
      if (it == bytes.end()) return false;
      out[i] = it->second;
    }
    return true;
  }
  bool write(uint64_t, const void*, size_t) override {
    assert(false && "trackinfo must be read-only");
    return false;
  }
  template <class T>
  void put(uint64_t addr, const T& value) {
    const auto* src = reinterpret_cast<const uint8_t*>(&value);
    for (size_t i = 0; i < sizeof value; ++i) bytes[addr + i] = src[i];
  }

  std::map<uint64_t, uint8_t> bytes;
};

}  // namespace

int main() {
  using Status = sr::TrackInfo::Status;
  using Clock = sr::TrackInfo::Clock;
  sr::TrackInfoAddrs a;
  a.audioEngine = 0x1000;
  a.vtable = 0x2000;
  a.clockFn = 0x3000;
  a.handleBanks = 0x4000;
  a.soundStride = 0x5000;
  a.streamCount = 0x14;
  a.streams = 0x18;
  a.kind = 0x90;
  a.state = 0x54;
  a.readySlot = 0x50;
  a.readyFlag = 0x62;
  a.readyEntries = 0x1B80;
  a.tick = 0x1548;
  a.clockSlot = 0x90;
  a.markerCount = 0xBC;
  a.markers = 0xC0;
  a.clockStart = 0x80;
  a.clockStation = 0x78;
  a.clockStride = 0x468;
  a.clockActive = 0x4A08;
  a.clockTime = 0x45A8;
  a.clockOffset = 0x88;
  a.handleRef = 0x344;
  a.handleId = 0x340;
  a.soundFlags = 0xFC;
  a.soundTime = 0x170;
  a.bankStride = 0x8AD0;
  a.bankKeys = 0x6208;
  a.bankOtherKeys = 0x7608;
  a.bankSounds = 0x8AB8;

  constexpr uint64_t station = 0x6000, streamList = 0x7000, stream = 0x8000, other = 0x9000;
  constexpr uint64_t engine = 0x10000, markers = 0x20000, banks = 0x30000, sounds = 0x50000;
  constexpr uint16_t sid = 52, slot = 7;
  const uint64_t clock = engine + sid * a.clockStride;
  const uint64_t ready = engine + a.readyEntries + slot * 8;
  FakeMemory m;
  m.put(station + 8, sid);
  m.put<uint32_t>(station + a.streamCount, 2);
  m.put(station + a.streams, streamList);
  const uint64_t streams[] = {stream, other};
  m.put(streamList, streams);
  m.put<uint32_t>(other + a.kind, 3);  // a later non-music stream must not win
  m.put<uint32_t>(stream + a.kind, 0x21);
  m.put<uint32_t>(stream + a.state, 4);
  m.put(stream + a.readySlot, slot);
  m.put<uint8_t>(stream + a.readyFlag, 0);
  m.put(a.audioEngine, engine);
  const uint32_t entry[] = {120, 0};
  m.put(ready, entry);
  m.put<uint32_t>(engine + a.tick, 119);
  assert(sr::readTrackInfo(m, a, station).status == Status::NoStream);
  m.put<uint32_t>(engine + a.tick, 120);

  m.put(stream, a.vtable);
  m.put(a.vtable + a.clockSlot, a.clockFn);
  m.put(stream + a.clockStation, station);
  m.put(stream + a.clockStart, 3.0);
  m.put(stream + a.clockOffset, 0.5);
  m.put<uint8_t>(clock + a.clockActive, 1);
  const uint32_t rows[][2] = {{1000, 5042}, {2000, 0}, {3000, 5068}, {3000, 1409}, {4000, 1}};
  m.put(markers, rows);
  m.put<uint32_t>(stream + a.markerCount, 5);
  m.put(stream + a.markers, markers);
  m.put(clock + a.clockTime, 3.0);
  auto result = sr::readTrackInfo(m, a, station);
  assert(result.status == Status::NoSong && result.stream == stream && result.millis == 500);
  m.put(clock + a.clockTime, 3.5);
  result = sr::readTrackInfo(m, a, station);
  assert(result.status == Status::Song && result.clock == Clock::Station && result.millis == 1000);
  assert(result.marker == 5042 && result.title == 0x1882E3B3 && result.artist == 0xAF9191D2);
  m.put(clock + a.clockTime, 4.5);
  assert(sr::readTrackInfo(m, a, station).status == Status::NoSong);
  m.put(clock + a.clockTime, 5.5);
  result = sr::readTrackInfo(m, a, station);
  assert(result.marker == 1409 && result.title == 0x337D6D4E && result.artist == 0xC5691133);
  m.put(clock + a.clockTime, 6.5);
  assert(sr::readTrackInfo(m, a, station).status == Status::NoSong);

  // When the station clock is inactive, a valid tracked sound supplies the position.
  m.put<uint8_t>(clock + a.clockActive, 0);
  m.put<uint32_t>(stream + a.handleId, 33);
  m.put<uint16_t>(stream + a.handleRef, 0x8802);  // secondary key array, bank 1, slot 2
  m.put(a.handleBanks, banks);
  m.put<uint32_t>(a.soundStride, 0x200);
  const uint64_t bank = banks + a.bankStride;
  const uint64_t key = bank + a.bankOtherKeys + 2 * 4;
  m.put<uint32_t>(key, 33);
  m.put(bank + a.bankSounds, sounds);
  m.put<uint16_t>(sounds + 0x400 + a.soundFlags, 0x400);
  m.put(sounds + 0x400 + a.soundTime, 1.5009);
  result = sr::readTrackInfo(m, a, station);
  assert(result.clock == Clock::Sound && result.marker == 5042 && result.millis == 1500);
  m.put<uint32_t>(key, 34);  // stale handle: fall back to the stream offset
  result = sr::readTrackInfo(m, a, station);
  assert(result.clock == Clock::Offset && result.status == Status::NoSong && result.millis == 500);

  // State 2 can pass via its flag. Check the third observed hash pair.
  m.put<uint32_t>(stream + a.state, 2);
  m.put<uint8_t>(stream + a.readyFlag, 1);
  m.put(stream + a.clockOffset, 3.0);
  m.put<uint32_t>(stream + a.markerCount, 3);
  result = sr::readTrackInfo(m, a, station);
  assert(result.marker == 5068 && result.title == 0xCEB4879E && result.artist == 0x9578152A);

  m.put<uint64_t>(a.vtable + a.clockSlot, 0xDEAD);
  assert(sr::readTrackInfo(m, a, station).status == Status::UnknownClock);
  m.put(a.vtable + a.clockSlot, a.clockFn);
  m.bytes.erase(markers);
  assert(sr::readTrackInfo(m, a, station).status == Status::ReadFailed);
}

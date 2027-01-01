// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Read/write another process's memory (the game). The PS5 implementation uses the
// payload SDK's debugger copyin/copyout; tests use a fake.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace sr {

class GameMemory {
 public:
  struct Identity {
    int pid = -1;
    uint64_t base = 0;
    std::string titleId;
    bool attached() const { return pid > 0 && base != 0; }
  };

  virtual ~GameMemory() = default;
  // (Re)locate the game process. Returns true if attached.
  virtual bool attach() = 0;
  virtual bool attached() const = 0;
  virtual bool read(uint64_t va, void* dst, size_t n) = 0;
  virtual bool write(uint64_t va, const void* src, size_t n) = 0;
  // Probe a read of game code (execute-only on some consoles). The default is read(); PS5 uses
  // mdbg only, never the physical pipe fallback, and a failed probe keeps the attachment.
  virtual bool probeCode(uint64_t va, void* dst, size_t n) { return read(va, dst, n); }
  // The attached process (PS5 pid); -1 if none / not applicable.
  virtual int pid() const { return -1; }

  // The game's eboot image base (0 if unknown). Usual PS5 base; plausibility check for attach().
  static constexpr uint64_t kUsualImageBase = 0x400000;
  static constexpr bool isPlausibleImageBase(uint64_t b) {
    return b != 0 && (b & 0x3FFFull) == 0 && b < 0x800000000000ull;
  }
  virtual uint64_t imageBase() const { return kUsualImageBase; }
  // The matched game's title id (empty if unknown / not applicable).
  virtual std::string titleId() const { return {}; }
  // A snapshot of the attached process identity (pid, base, title id).
  virtual Identity identity() const { return {pid(), imageBase(), titleId()}; }
};

inline constexpr const char* kGta6TitleId = "PPSA38500";  // GTA VI (the signatures are for v01.002.001)
inline constexpr const char* kGta6TitleIds[] = {"PPSA38500", "PPSA01547"};

// A PS5 title id: 4 uppercase letters followed by 5 digits (e.g. PPSA38500).
inline bool isValidTitleIdFormat(const std::string& id) {
  if (id.size() != 9) return false;
  for (size_t i = 0; i < 4; i++)
    if (id[i] < 'A' || id[i] > 'Z') return false;
  for (size_t i = 4; i < 9; i++)
    if (id[i] < '0' || id[i] > '9') return false;
  return true;
}

inline bool isKnownGta6TitleId(const std::string& id) {
  for (const char* known : kGta6TitleIds)
    if (id == known) return true;
  return false;
}

// PS5: finds the eboot.bin process whose title id is one of titleIds. nullptr off-console.
std::unique_ptr<GameMemory> makePs5GameMemory(const std::string& titleId);
std::unique_ptr<GameMemory> makePs5GameMemory(std::vector<std::string> titleIds);

}  // namespace sr

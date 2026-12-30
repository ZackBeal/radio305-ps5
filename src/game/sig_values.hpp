// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Game addresses resolved from signatures on the PC (sigscan EBOOT export -> name=0x.. lines),
// loaded on the console. The game's code is execute-only, so signatures are resolved against
// the decrypted eboot; the payload checks the results against live data before using them.
//
// A table also carries check.<va>=<value> lines: rebased pointers (vtable slots) the export read
// from the eboot. verify() reads them in the running game; a table whose checks don't match
// belongs to another game version and must not be used.
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace sr {

class GameMemory;

class SigValues {
 public:
  // A table with fewer live checks than this is never trusted (M1): a partial export with a
  // single matching slot could otherwise pass on the wrong game build.
  static constexpr int kMinVerifyChecks = 8;

  bool load(const std::string& path);   // false if the file is missing or empty
  bool parse(const std::string& text);  // the same, from a string (tests)
  bool get(const std::string& name, uint64_t& out) const;
  // Metadata lines "meta.<key>=<value>" (e.g. meta.title_id=PPSA01547, meta.complete=1,
  // meta.notrack_dual=1). Values are arbitrary strings and are not counted in size().
  std::string meta(const std::string& key) const;
  size_t size() const { return v_.size(); }  // values, without the checks or metadata
  size_t checks() const { return checks_.size(); }
  const std::vector<std::pair<uint64_t, uint64_t>>& checkEntries() const { return checks_; }

  struct Verdict {
    enum class Kind { Match, Mismatch, Unreadable, NoChecks } kind = Kind::NoChecks;
    int total = 0, matched = 0;
  };
  // Reads every check at base + va; a match is base + value. Match needs at least minChecks
  // checks (kMinVerifyChecks by default) and >= 3/4 of them (a mod may have hooked a slot or
  // two); another game version matches next to none. Unreadable: the game's memory couldn't be
  // read at all (try again later).
  Verdict verify(GameMemory& mem, uint64_t base, int minChecks = kMinVerifyChecks) const;

 private:
  std::map<std::string, uint64_t> v_;
  std::vector<std::pair<uint64_t, uint64_t>> checks_;  // va, expected (module-relative)
  std::map<std::string, std::string> meta_;
};

// Built-in signature tables compiled into the payload (src/game/sigs/). The list is ordered:
// the first table whose live checks match the running game is used.
struct BuiltinSigTable {
  const char* name;     // e.g. "PPSA38500 01.002.001"
  const char* titleId;  // e.g. "PPSA38500" (empty = any title)
  const char* text;     // the table itself (sigscan export format)
  bool audited;         // audited against a live game session
};
const std::vector<BuiltinSigTable>& builtinSigTables();
const char* builtinSigsText();  // the primary (first) table's text
const char* builtinSigsName();  // comma-separated list of all built-in names

}  // namespace sr

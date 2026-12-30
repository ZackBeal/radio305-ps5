// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Byte-pattern (AOB) signatures, so game addresses are found instead of pinned.
//
//   "48 8B 05 ?? ?? ?? ?? 48 85 C0"   ?? (or ?) = any byte
//
// A signature must match exactly once in the segment it names, or it resolves to
// nothing: a pattern that starts matching twice after a game update is a failure to
// report, not a guess to take. RIP-relative operands are followed to the address
// they reference, which is how code signatures find data (globals, vtables).
//
// On the PS5 the game's code is execute-only, so the code segment can't be read back
// from a payload; it is scanned in the decrypted executable on the PC (ImageView
// from an ELF file) and the results are checked live against readable data.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace sr {

class GameMemory;

struct Pattern {
  std::vector<uint8_t> bytes, mask;  // mask 0xFF = must match, 0 = any
  size_t size() const { return bytes.size(); }
};
// false on a malformed pattern (odd hex, empty).
bool parsePattern(const std::string& text, Pattern& out);

// Offsets of every match in [data, data+n), at most `limit`. An invalid Pattern
// (mismatched bytes/mask lengths, or all wildcards) has no matches.
std::vector<size_t> findAll(const uint8_t* data, size_t n, const Pattern& p, size_t limit = 16);

// A loaded program image: segments at their virtual addresses (relative to the
// module base, like the ELF's p_vaddr).
struct Segment {
  uint64_t va = 0;
  std::vector<uint8_t> bytes;
  bool exec = false, write = false;
};
// ELF program header metadata (fromElfFile only), for diag (PT_LOAD / PT_GNU_RELRO layout).
struct ElfSegInfo {
  uint32_t type = 0;
  uint32_t flags = 0;
  uint64_t va = 0;
  uint64_t filesz = 0;
  uint64_t memsz = 0;
};
class ImageView {
 public:
  // PT_LOAD segments of an ELF file (host side: the decrypted eboot). Its
  // R_X86_64_RELATIVE relocations are applied with base 0, so pointer tables
  // (vtables, function tables) read as module-relative addresses.
  static bool fromElfFile(const std::string& path, ImageView& out, std::string& err);
  // Live: copies [va, va+size) ranges of the module at `base` out of the game.
  static bool fromMemory(GameMemory& mem, uint64_t base, const std::vector<std::pair<uint64_t, uint64_t>>& ranges,
                         ImageView& out);
  void add(Segment s) { segs_.push_back(std::move(s)); }
  const std::vector<Segment>& segments() const { return segs_; }
  const Segment* segmentAt(uint64_t va) const;
  bool read(uint64_t va, void* dst, size_t n) const;
  bool write(uint64_t va, const void* src, size_t n);
  size_t relocationsApplied() const { return relocs_; }
  // ELF files only: whether an R_X86_64_RELATIVE relocation writes the 8 bytes at va (a pointer
  // the loader rebases, e.g. a vtable slot), as opposed to a plain number.
  bool relocated(uint64_t va) const { return std::binary_search(relocSites_.begin(), relocSites_.end(), va); }
  // ELF files only: end of the last writable PT_LOAD (va + memsz: the bss end), and the PLT
  // imports (symbol name, on the PS5 a NID such as "vSMAm3cxYTY#B#C" -> its GOT entry).
  uint64_t writableEnd() const { return rwEnd_; }
  const std::map<std::string, uint64_t>& imports() const { return imports_; }
  const std::vector<ElfSegInfo>& elfSegments() const { return elfSegs_; }

 private:
  std::vector<Segment> segs_;
  size_t relocs_ = 0;
  std::vector<uint64_t> relocSites_;  // sorted
  uint64_t rwEnd_ = 0;
  std::map<std::string, uint64_t> imports_;
  std::vector<ElfSegInfo> elfSegs_;
};

struct Signature {
  enum class Kind {
    Match,  // the address of the match (+ addend)
    Rip,    // follow a RIP-relative disp32 inside the match
    Imm32,  // an int32 inside the match (a struct field offset, + addend)
    Imm8,   // a signed byte inside the match (a short field offset, + addend)
  };
  std::string name;
  std::string pattern;
  Kind kind = Kind::Match;
  int dispOffset = 0;  // Rip: where the disp32 sits in the match
  int insnEnd = 0;     // Rip: offset of the next instruction (disp is relative to it)
  int64_t addend = 0;  // added to the result (e.g. a field offset)
  bool inCode = true;  // scan executable segments (else data)
  // Accept several copies of the pattern when every copy extracts the same value (inlined code).
  // Ignored for Kind::Match, which always requires exactly one match.
  bool allowAgree = false;
};

struct Resolved {
  uint64_t va = 0;      // module-relative
  size_t matches = 0;   // 1 when ok
  bool conflict = false;  // alternatives disagreed (or allowAgree extracts disagreed/failed)
  // Alternatives that resolved uniquely and agreed on va (1 for a single resolved signature).
  size_t altMatched = 0;
  // Recorded matches as {matchRva, extractedVal} (for allowAgree all hits, else up to 2).
  std::vector<std::pair<uint64_t, uint64_t>> hits;
  bool ok() const { return matches == 1 && !conflict; }
};

// Resolves each signature; names that don't match exactly once come back !ok().
// Several signatures may share a name (alternatives for one address): the name
// resolves if at least one is unique and every unique one agrees.
std::map<std::string, Resolved> resolveAll(const ImageView& img, const std::vector<Signature>& sigs);

// Instructions in executable segments whose RIP-relative disp32 lands on `target`
// (heuristic: any 4 bytes that would). For writing signatures for a known address.
struct XRef {
  uint64_t dispVa;  // where the disp32 is
  uint64_t nextVa;  // assumed next instruction (disp + 4, or + 5 with an imm8)
};
std::vector<XRef> findRipRefs(const ImageView& img, uint64_t target, size_t limit = 64);

}  // namespace sr

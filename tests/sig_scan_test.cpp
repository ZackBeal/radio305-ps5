// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Signature scanner: pattern parsing, wildcard matching, uniqueness, RIP-relative
// resolution and cross-reference search on a synthetic image.
#include <cstdio>
#include <cstring>

#include "game/sig_scan.hpp"

using namespace sr;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

int main() {
  Pattern p;
  CHECK(parsePattern("48 8B 05 ?? ?? ?? ?? 48 85 C0", p) && p.size() == 10 && p.mask[3] == 0 && p.bytes[0] == 0x48);
  CHECK(parsePattern("E8 ? ? ? ?", p) && p.size() == 5);
  CHECK(!parsePattern("?? ??", p));  // all wildcards
  CHECK(!parsePattern("4", p));
  CHECK(!parsePattern("ZZ", p));
  CHECK(!parsePattern("", p));

  // code at 0x1000: filler, then mov rax,[rip+disp] ; test rax,rax at 0x1100 referencing 0x5000+0x10
  Segment code;
  code.va = 0x1000;
  code.exec = true;
  code.bytes.assign(0x400, 0xCC);
  const uint8_t insn[] = {0x48, 0x8B, 0x05, 0, 0, 0, 0, 0x48, 0x85, 0xC0};
  std::memcpy(&code.bytes[0x100], insn, sizeof insn);
  const int32_t disp = int32_t(0x5010 - (0x1100 + 7));
  std::memcpy(&code.bytes[0x103], &disp, 4);
  // a second, similar site that differs after the wildcard part
  const uint8_t insn2[] = {0x48, 0x8B, 0x05, 1, 2, 3, 4, 0x48, 0x85, 0xD2};
  std::memcpy(&code.bytes[0x200], insn2, sizeof insn2);
  Segment data;
  data.va = 0x5000;
  data.bytes.assign(0x100, 0);
  data.write = true;
  ImageView img;
  img.add(code);
  img.add(data);

  CHECK(parsePattern("48 8B 05 ?? ?? ?? ?? 48 85", p));
  CHECK(findAll(code.bytes.data(), code.bytes.size(), p).size() == 2);
  CHECK(findAll(code.bytes.data(), code.bytes.size(), p, 1).size() == 1);

  // Directly built (not parsed) Patterns must not read past the pattern or the data:
  // all wildcards would match everywhere, so they match nowhere.
  Pattern wild;
  wild.bytes.assign(4, 0);
  wild.mask.assign(4, 0);
  CHECK(findAll(code.bytes.data(), code.bytes.size(), wild).empty());
  CHECK(findAll(code.bytes.data(), 4, wild).empty());
  // mismatched bytes/mask lengths are invalid, not a scan
  Pattern bad;
  bad.bytes = {0x48, 0x8B};
  bad.mask = {0xFF};
  CHECK(findAll(code.bytes.data(), code.bytes.size(), bad).empty());
  bad.bytes = {0x48};
  bad.mask = {0xFF, 0xFF};
  CHECK(findAll(code.bytes.data(), code.bytes.size(), bad).empty());
  // the empty pattern stays empty too
  CHECK(findAll(code.bytes.data(), code.bytes.size(), Pattern{}).empty());

  std::vector<Signature> sigs;
  Signature s;
  s.name = "global";
  s.pattern = "48 8B 05 ?? ?? ?? ?? 48 85 C0";
  s.kind = Signature::Kind::Rip;
  s.dispOffset = 3;
  s.insnEnd = 7;
  sigs.push_back(s);
  s.name = "global_field";
  s.addend = 0x8;
  sigs.push_back(s);
  s = {};
  s.name = "ambiguous";
  s.pattern = "48 8B 05 ?? ?? ?? ?? 48 85";
  sigs.push_back(s);
  s.name = "missing";
  s.pattern = "0F 0B 0F 0B";
  sigs.push_back(s);
  s.name = "site";
  s.pattern = "?? 8B 05 01 02";
  sigs.push_back(s);
  auto r = resolveAll(img, sigs);
  CHECK(r["global"].ok() && r["global"].va == 0x5010);
  CHECK(r["global_field"].ok() && r["global_field"].va == 0x5018);
  CHECK(!r["ambiguous"].ok() && r["ambiguous"].matches == 2);
  CHECK(!r["missing"].ok() && r["missing"].matches == 0);
  CHECK(r["site"].ok() && r["site"].va == 0x1200);

  // alternatives: one unique + one missing = ok; two unique that disagree = conflict
  std::vector<Signature> alt = {
      {"g", "48 8B 05 ?? ?? ?? ?? 48 85 C0", Signature::Kind::Rip, 3, 7, 0, true},
      {"g", "0F 0B 0F 0B", Signature::Kind::Match, 0, 0, 0, true},
      {"x", "48 8B 05 ?? ?? ?? ?? 48 85 C0", Signature::Kind::Rip, 3, 7, 0, true},
      {"x", "?? 8B 05 01 02", Signature::Kind::Match, 0, 0, 0, true},
      {"imm", "?? 8B 05 01 02 03 04", Signature::Kind::Imm32, 3, 0, 0, true},
  };
  auto ra = resolveAll(img, alt);
  CHECK(ra["g"].ok() && ra["g"].va == 0x5010);
  CHECK(!ra["x"].ok() && ra["x"].conflict);
  CHECK(ra["imm"].ok() && ra["imm"].va == 0x04030201);

  const auto refs = findRipRefs(img, 0x5010);
  bool found = false;
  for (const auto& x : refs) found |= x.dispVa == 0x1103 && x.nextVa == 0x1107;
  CHECK(found);
  uint8_t b = 0;
  CHECK(img.read(0x5000, &b, 1) && !img.read(0x50FF, &b, 2) && !img.read(0x9000, &b, 1));

  if (g_fail) return std::fprintf(stderr, "%d check(s) failed\n", g_fail), 1;
  std::puts("sig_scan: all checks passed");
  return 0;
}

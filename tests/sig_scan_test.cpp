// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Signature scanner: pattern parsing, wildcard matching, uniqueness, RIP-relative
// resolution and cross-reference search on a synthetic image.
#include <cstdio>
#include <cstring>

#include "game/gta6_signatures.hpp"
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
  CHECK(r["global"].hits.size() == 1 && r["global"].hits[0].first == 0x1100 &&
        r["global"].hits[0].second == 0x5010);
  CHECK(r["global_field"].ok() && r["global_field"].va == 0x5018);
  CHECK(!r["ambiguous"].ok() && r["ambiguous"].matches == 2 && r["ambiguous"].hits.size() == 2);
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
  CHECK(ra["g"].ok() && ra["g"].va == 0x5010 && ra["g"].altMatched == 1);
  CHECK(!ra["x"].ok() && ra["x"].conflict);
  CHECK(ra["imm"].ok() && ra["imm"].va == 0x04030201);

  const auto refs = findRipRefs(img, 0x5010);
  bool found = false;
  for (const auto& x : refs) found |= x.dispVa == 0x1103 && x.nextVa == 0x1107;
  CHECK(found);
  uint8_t b = 0;
  CHECK(img.read(0x5000, &b, 1) && !img.read(0x50FF, &b, 2) && !img.read(0x9000, &b, 1));

  // --- allowAgree: several copies of one pattern are accepted when they extract the same value.
  {
    Segment c;
    c.va = 0x10000;
    c.exec = true;
    c.bytes.assign(0x400, 0xCC);
    const uint8_t ripPat[] = {0x48, 0x8B, 0x05, 0, 0, 0, 0, 0x48, 0x85, 0xC0};
    auto putRip = [&](size_t off, uint64_t target) {
      std::memcpy(&c.bytes[off], ripPat, sizeof ripPat);
      const int32_t d = int32_t(int64_t(target) - int64_t(c.va + off + 7));
      std::memcpy(&c.bytes[off + 3], &d, 4);
    };
    putRip(0x100, 0x20000);
    putRip(0x200, 0x20000);
    ImageView im;
    im.add(c);
    Signature s;
    s.name = "agree";
    s.pattern = "48 8B 05 ?? ?? ?? ?? 48 85 C0";
    s.kind = Signature::Kind::Rip;
    s.dispOffset = 3;
    s.insnEnd = 7;
    s.allowAgree = true;
    auto ra2 = resolveAll(im, {s});
    CHECK(ra2["agree"].ok() && ra2["agree"].va == 0x20000 && !ra2["agree"].conflict);
    CHECK(ra2["agree"].hits.size() == 2 && ra2["agree"].hits[0].first == 0x10100 &&
          ra2["agree"].hits[0].second == 0x20000 && ra2["agree"].hits[1].second == 0x20000);
    CHECK(ra2["agree"].altMatched == 1);

    // disagreeing copies conflict
    c.bytes.assign(0x400, 0xCC);
    putRip(0x100, 0x20000);
    putRip(0x200, 0x20010);
    ImageView imd;
    imd.add(c);
    auto rd = resolveAll(imd, {s});
    CHECK(!rd["agree"].ok() && rd["agree"].conflict && rd["agree"].va == 0 && rd["agree"].matches == 2);

    // Imm8: two agreeing copies resolve; disagreeing ones conflict
    Segment c8;
    c8.va = 0x30000;
    c8.exec = true;
    c8.bytes.assign(0x100, 0xCC);
    const uint8_t p8[] = {0x83, 0xC0, 0x10, 0xC3};
    std::memcpy(&c8.bytes[0x10], p8, sizeof p8);
    std::memcpy(&c8.bytes[0x40], p8, sizeof p8);
    Signature s8{"imm8", "83 C0 ?? C3", Signature::Kind::Imm8, 2, 0, 0, true, true};
    ImageView i8;
    i8.add(c8);
    auto r8 = resolveAll(i8, {s8});
    CHECK(r8["imm8"].ok() && r8["imm8"].va == 0x10 && r8["imm8"].hits.size() == 2);
    c8.bytes[0x42] = 0x20;
    ImageView i8b;
    i8b.add(c8);
    auto r8b = resolveAll(i8b, {s8});
    CHECK(!r8b["imm8"].ok() && r8b["imm8"].conflict && r8b["imm8"].va == 0 && r8b["imm8"].matches == 2);

    // Imm32: two agreeing copies resolve; disagreeing ones conflict
    Segment c32;
    c32.va = 0x40000;
    c32.exec = true;
    c32.bytes.assign(0x100, 0xCC);
    auto put32 = [&](size_t off, uint32_t v) {
      const uint8_t p32[] = {0xB8, 0, 0, 0, 0, 0xC3};
      std::memcpy(&c32.bytes[off], p32, sizeof p32);
      std::memcpy(&c32.bytes[off + 1], &v, 4);
    };
    put32(0x10, 0x12345678u);
    put32(0x40, 0x12345678u);
    Signature s32{"imm32", "B8 ?? ?? ?? ?? C3", Signature::Kind::Imm32, 1, 0, 0, true, true};
    ImageView i32;
    i32.add(c32);
    auto r32 = resolveAll(i32, {s32});
    CHECK(r32["imm32"].ok() && r32["imm32"].va == 0x12345678 && r32["imm32"].hits.size() == 2);
    put32(0x40, 0x12345679u);
    ImageView i32b;
    i32b.add(c32);
    auto r32b = resolveAll(i32b, {s32});
    CHECK(!r32b["imm32"].ok() && r32b["imm32"].conflict && r32b["imm32"].va == 0);

    // 8+ hits are ambiguous even if they would agree
    Segment many;
    many.va = 0x50000;
    many.exec = true;
    many.bytes.assign(0x100, 0xCC);
    for (int i = 0; i < 9; ++i) {
      many.bytes[0x10 + size_t(i) * 2] = 0x0F;
      many.bytes[0x11 + size_t(i) * 2] = 0x0B;
    }
    ImageView imany;
    imany.add(many);
    Signature smany{"many", "0F 0B", Signature::Kind::Imm8, 0, 0, 0, true, true};
    auto rmany = resolveAll(imany, {smany});
    CHECK(!rmany["many"].ok() && rmany["many"].matches == 8 && rmany["many"].va == 0);
    CHECK(rmany["many"].hits.size() == 8);

    // allowAgree is rejected for Kind::Match: still strict 1-match
    Segment cm;
    cm.va = 0x60000;
    cm.exec = true;
    cm.bytes.assign(0x100, 0xCC);
    cm.bytes[0x10] = 0x0F;
    cm.bytes[0x11] = 0x0B;
    cm.bytes[0x40] = 0x0F;
    cm.bytes[0x41] = 0x0B;
    ImageView imatch;
    imatch.add(cm);
    Signature smatch{"match", "0F 0B", Signature::Kind::Match, 0, 0, 0, true, true};
    auto rmatch = resolveAll(imatch, {smatch});
    CHECK(!rmatch["match"].ok() && rmatch["match"].matches == 2 && rmatch["match"].va == 0);
    CHECK(rmatch["match"].hits.size() == 2 && !rmatch["match"].conflict);
  }

  // Alternatives: agreeing unique ones count in altMatched; a later unique alternative overrides
  // an earlier ambiguous one cleanly.
  {
    std::vector<Signature> dup = {
        {"dup", "48 8B 05 ?? ?? ?? ?? 48 85 C0", Signature::Kind::Rip, 3, 7, 0, true},
        {"dup", "48 8B 05 ?? ?? ?? ?? 48 85 C0", Signature::Kind::Rip, 3, 7, 0, true},
        {"override", "48 8B 05 ?? ?? ?? ?? 48 85", Signature::Kind::Match, 0, 0, 0, true},
        {"override", "?? 8B 05 01 02", Signature::Kind::Match, 0, 0, 0, true},
    };
    auto rdup = resolveAll(img, dup);
    CHECK(rdup["dup"].ok() && rdup["dup"].altMatched == 2);
    CHECK(rdup["override"].ok() && rdup["override"].va == 0x1200 && rdup["override"].altMatched == 1 &&
          !rdup["override"].conflict && rdup["override"].hits.size() == 1);
  }

  // A conflict from an earlier allowAgree alternative (disagreeing extracted values) must be
  // preserved even when a later unique alternative resolves for the same signature name.
  {
    Segment cx;
    cx.va = 0x70000;
    cx.exec = true;
    cx.bytes.assign(0x400, 0xCC);
    auto putRipAt = [&cx](size_t off, uint64_t target) {
      const uint8_t ripPat[] = {0x48, 0x8B, 0x05, 0, 0, 0, 0, 0x48, 0x85, 0xC0};
      std::memcpy(&cx.bytes[off], ripPat, sizeof ripPat);
      const int32_t d = int32_t(int64_t(target) - int64_t(cx.va + off + 7));
      std::memcpy(&cx.bytes[off + 3], &d, 4);
    };
    putRipAt(0x100, 0x80000);
    putRipAt(0x200, 0x80010);  // disagrees with the first copy
    const uint8_t uniq[] = {0x0F, 0x0B};
    std::memcpy(&cx.bytes[0x300], uniq, sizeof uniq);  // unique later alternative
    ImageView cim;
    cim.add(cx);
    std::vector<Signature> sconf = {
        {"conf", "48 8B 05 ?? ?? ?? ?? 48 85 C0", Signature::Kind::Rip, 3, 7, 0, true, true},
        {"conf", "0F 0B", Signature::Kind::Match, 0, 0, 0, true},
    };
    auto rconf = resolveAll(cim, sconf);
    CHECK(rconf["conf"].conflict && !rconf["conf"].ok() && rconf["conf"].matches == 2);
  }

  // --- gta6 table: displacement-free audio_engine alternatives and the two-copy songMarker.
  {
    const auto table = gta6::signatures();
    auto patternOf = [&table](const char* name) {
      for (const auto& sg : table)
        if (sg.name == name) return sg.pattern;
      return std::string();
    };
    Pattern pr, pc, pm;
    CHECK(parsePattern(patternOf("track_info.ready_slot"), pr));
    CHECK(parsePattern(patternOf("track_info.clock_fn"), pc));
    CHECK(parsePattern(patternOf("track_info.clock_slot"), pm));

    // streamReady + streamClock, each once: both RIP references reach the same audio engine
    // global, and streamReady's +0x32 imm32 is the audio_engine.tick offset.
    Segment c;
    c.va = 0x100000;
    c.exec = true;
    c.bytes.assign(0x1000, 0xCC);
    auto putPat = [&c](size_t off, const Pattern& pat) {
      for (size_t i = 0; i < pat.size(); ++i) c.bytes[off + i] = pat.mask[i] ? pat.bytes[i] : 0;
    };
    putPat(0x100, pr);
    putPat(0x400, pc);
    const uint64_t engine = 0x300000;
    const int32_t dr = int32_t(int64_t(engine) - int64_t(c.va + 0x100 + 0x13));
    const int32_t dc = int32_t(int64_t(engine) - int64_t(c.va + 0x400 + 0x33));
    std::memcpy(&c.bytes[0x100 + 0x0F], &dr, 4);
    std::memcpy(&c.bytes[0x400 + 0x2F], &dc, 4);
    const int32_t tick = 0x1548;
    std::memcpy(&c.bytes[0x100 + 0x32], &tick, 4);
    ImageView ci;
    ci.add(c);
    auto ri = resolveAll(ci, table);
    CHECK(ri["audio_engine"].ok() && ri["audio_engine"].va == engine && !ri["audio_engine"].conflict);
    CHECK(ri["audio_engine"].altMatched == 2);
    CHECK(ri["audio_engine.tick"].ok() && ri["audio_engine.tick"].va == 0x1548 &&
          !ri["audio_engine.tick"].conflict && ri["audio_engine.tick"].altMatched == 1);

    // Two songMarker copies with different RIP bytes (where A0 21 used to be pinned) and the
    // same Imm32 struct offsets 0x90 / 0xBC / 0xC0 -> all three names resolve cleanly.
    Segment cm;
    cm.va = 0x200000;
    cm.exec = true;
    cm.bytes.assign(0x1000, 0xCC);
    auto putMarker = [&](size_t off, uint8_t r0, uint8_t r1) {
      for (size_t i = 0; i < pm.size(); ++i) cm.bytes[off + i] = pm.mask[i] ? pm.bytes[i] : 0;
      cm.bytes[off + 28] = r0;
      cm.bytes[off + 29] = r1;
      int32_t v = 0x90;
      std::memcpy(&cm.bytes[off + 0x8], &v, 4);
      v = 0xBC;
      std::memcpy(&cm.bytes[off + 0xF], &v, 4);
      v = 0xC0;
      std::memcpy(&cm.bytes[off + 0x23], &v, 4);
    };
    putMarker(0x100, 0x11, 0x22);
    putMarker(0x300, 0x7E, 0x99);
    ImageView cmi;
    cmi.add(cm);
    auto rsm = resolveAll(cmi, table);
    CHECK(rsm["track_info.clock_slot"].ok() && rsm["track_info.clock_slot"].va == 0x90 &&
          rsm["track_info.clock_slot"].hits.size() == 2 && !rsm["track_info.clock_slot"].conflict);
    CHECK(rsm["track_info.marker_count"].ok() && rsm["track_info.marker_count"].va == 0xBC &&
          !rsm["track_info.marker_count"].conflict);
    CHECK(rsm["track_info.markers"].ok() && rsm["track_info.markers"].va == 0xC0 &&
          !rsm["track_info.markers"].conflict);
  }

  if (g_fail) return std::fprintf(stderr, "%d check(s) failed\n", g_fail), 1;
  std::puts("sig_scan: all checks passed");
  return 0;
}

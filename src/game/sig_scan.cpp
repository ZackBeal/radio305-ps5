// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "sig_scan.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "game_memory.hpp"

namespace sr {

bool parsePattern(const std::string& text, Pattern& out) {
  out = {};
  size_t i = 0;
  auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  while (i < text.size()) {
    if (text[i] == ' ') {
      ++i;
      continue;
    }
    if (text[i] == '?') {
      out.bytes.push_back(0);
      out.mask.push_back(0);
      i += (i + 1 < text.size() && text[i + 1] == '?') ? 2 : 1;
      continue;
    }
    if (i + 1 >= text.size()) return false;
    const int a = hex(text[i]), b = hex(text[i + 1]);
    if (a < 0 || b < 0) return false;
    out.bytes.push_back(uint8_t(a << 4 | b));
    out.mask.push_back(0xFF);
    i += 2;
  }
  if (out.bytes.empty()) return false;
  // a pattern that is all wildcards matches everywhere: refuse it
  for (uint8_t m : out.mask)
    if (m) return true;
  return false;
}

std::vector<size_t> findAll(const uint8_t* data, size_t n, const Pattern& p, size_t limit) {
  std::vector<size_t> hits;
  const size_t m = p.size();
  // An invalid Pattern (mask/bytes lengths disagree, or nothing to compare) has no
  // matches: parsePattern refuses these, but callers may build a Pattern directly.
  if (!m || p.bytes.size() != p.mask.size() || n < m) return hits;
  // Anchor on the first fully specified byte (memchr), then compare the rest.
  size_t anchor = 0;
  while (anchor < m && !p.mask[anchor]) ++anchor;
  // All wildcards would match at every offset: refuse rather than read past the mask.
  if (anchor == m) return hits;
  const uint8_t a = p.bytes[anchor];
  const uint8_t* cur = data + anchor;
  const uint8_t* const last = data + (n - m) + anchor;
  while (cur <= last) {
    const void* f = std::memchr(cur, a, size_t(last - cur) + 1);
    if (!f) break;
    const uint8_t* s = static_cast<const uint8_t*>(f) - anchor;
    bool ok = true;
    for (size_t k = 0; k < m && ok; ++k) ok = !p.mask[k] || s[k] == p.bytes[k];
    if (ok) {
      hits.push_back(size_t(s - data));
      if (hits.size() >= limit) break;
    }
    cur = static_cast<const uint8_t*>(f) + 1;
  }
  return hits;
}

// ---- images ----
bool ImageView::fromElfFile(const std::string& path, ImageView& out, std::string& err) {
  out = {};
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) {
    err = "cannot open " + path;
    return false;
  }
  uint8_t eh[64];
  bool ok = std::fread(eh, 1, 64, f) == 64 && !std::memcmp(eh, "\x7f" "ELF", 4) && eh[4] == 2;
  uint64_t phoff = 0, dynVa = 0, dynSz = 0;
  uint16_t phnum = 0, phentsize = 0;
  if (ok) {
    std::memcpy(&phoff, eh + 0x20, 8);
    std::memcpy(&phentsize, eh + 0x36, 2);
    std::memcpy(&phnum, eh + 0x38, 2);
    ok = phentsize >= 56 && phnum < 64;
  }
  for (uint16_t i = 0; ok && i < phnum; ++i) {
    uint8_t ph[56];
    if (std::fseek(f, long(phoff + uint64_t(i) * phentsize), SEEK_SET) || std::fread(ph, 1, 56, f) != 56) {
      ok = false;
      break;
    }
    uint32_t type, flags;
    uint64_t off, va, filesz, memsz;
    std::memcpy(&type, ph, 4);
    std::memcpy(&flags, ph + 4, 4);
    std::memcpy(&off, ph + 8, 8);
    std::memcpy(&va, ph + 16, 8);
    std::memcpy(&filesz, ph + 32, 8);
    std::memcpy(&memsz, ph + 40, 8);
    out.elfSegs_.push_back({type, flags, va, filesz, memsz});
    if (type == 2) dynVa = va, dynSz = filesz;  // PT_DYNAMIC (inside a PT_LOAD)
    if (type == 1 && (flags & 2)) out.rwEnd_ = std::max(out.rwEnd_, va + memsz);  // bss end
    if (type != 1 || !filesz || filesz > (1ull << 31)) continue;  // PT_LOAD with contents
    Segment s;
    s.va = va;
    s.exec = flags & 1;
    s.write = flags & 2;
    s.bytes.resize(size_t(filesz));
    if (std::fseek(f, long(off), SEEK_SET) || std::fread(s.bytes.data(), 1, s.bytes.size(), f) != s.bytes.size()) {
      ok = false;
      break;
    }
    out.add(std::move(s));
  }
  std::fclose(f);
  if (!ok) {
    err = "not a readable 64-bit ELF: " + path;
    return false;
  }
  // DT_RELA / DT_RELASZ: apply R_X86_64_RELATIVE (8) with base 0
  uint64_t rela = 0, relasz = 0, jmprel = 0, pltsz = 0, symtab = 0, strtab = 0;
  for (uint64_t o = 0; dynVa && o + 16 <= dynSz; o += 16) {
    int64_t tag = 0;
    uint64_t val = 0;
    if (!out.read(dynVa + o, &tag, 8) || !out.read(dynVa + o + 8, &val, 8) || tag == 0) break;
    if (tag == 7) rela = val;
    if (tag == 8) relasz = val;
    if (tag == 23 && !jmprel) jmprel = val;  // DT_JMPREL
    if (tag == 2 && !pltsz) pltsz = val;     // DT_PLTRELSZ
    if (tag == 6 && !symtab) symtab = val;   // DT_SYMTAB
    if (tag == 5 && !strtab) strtab = val;   // DT_STRTAB
  }
  // PLT imports: symbol name (a NID like "vSMAm3cxYTY#B#C" on the PS5) -> its GOT entry
  for (uint64_t o = 0; jmprel && symtab && strtab && o + 24 <= pltsz && o < (1u << 24); o += 24) {
    uint64_t off = 0, info = 0;
    uint32_t nameOff = 0;
    if (!out.read(jmprel + o, &off, 8) || !out.read(jmprel + o + 8, &info, 8) ||
        !out.read(symtab + (info >> 32) * 24, &nameOff, 4))
      break;
    std::string name;
    char c = 0;
    for (uint64_t k = strtab + nameOff; name.size() < 256 && out.read(k, &c, 1) && c; ++k) name += c;
    if (!name.empty()) out.imports_[name] = off;
  }
  const Segment* rs = rela ? out.segmentAt(rela) : nullptr;
  if (rs && rela - rs->va + relasz <= rs->bytes.size()) {
    std::vector<uint8_t> table(rs->bytes.begin() + long(rela - rs->va), rs->bytes.begin() + long(rela - rs->va + relasz));
    for (size_t o = 0; o + 24 <= table.size(); o += 24) {
      uint64_t off, info;
      int64_t add;
      std::memcpy(&off, &table[o], 8);
      std::memcpy(&info, &table[o + 8], 8);
      std::memcpy(&add, &table[o + 16], 8);
      if ((info & 0xffffffff) == 8 && out.write(off, &add, 8)) ++out.relocs_, out.relocSites_.push_back(off);
    }
    std::sort(out.relocSites_.begin(), out.relocSites_.end());
  }
  return true;
}

bool ImageView::fromMemory(GameMemory& mem, uint64_t base, const std::vector<std::pair<uint64_t, uint64_t>>& ranges,
                           ImageView& out) {
  out = {};
  for (const auto& r : ranges) {
    Segment s;
    s.va = r.first;
    s.bytes.resize(size_t(r.second));
    for (size_t o = 0; o < s.bytes.size(); o += 1 << 16) {  // in chunks: big copies can fail as a whole
      const size_t k = std::min<size_t>(1 << 16, s.bytes.size() - o);
      if (!mem.read(base + r.first + o, s.bytes.data() + o, k)) return false;
    }
    out.add(std::move(s));
  }
  return true;
}

const Segment* ImageView::segmentAt(uint64_t va) const {
  for (const auto& s : segs_)
    if (va >= s.va && va - s.va < s.bytes.size()) return &s;
  return nullptr;
}

bool ImageView::read(uint64_t va, void* dst, size_t n) const {
  const Segment* s = segmentAt(va);
  if (!s || va - s->va + n > s->bytes.size()) return false;
  std::memcpy(dst, s->bytes.data() + (va - s->va), n);
  return true;
}

bool ImageView::write(uint64_t va, const void* src, size_t n) {
  for (auto& s : segs_)
    if (va >= s.va && va - s.va + n <= s.bytes.size()) {
      std::memcpy(s.bytes.data() + (va - s.va), src, n);
      return true;
    }
  return false;
}

// ---- resolution ----
namespace {

// allowAgree stops collecting at this many hits (at or past it the pattern is ambiguous).
constexpr size_t kAgreeLimit = 8;

// Extracts the signature's value from the match at `at` (module-relative).
bool extractAt(const ImageView& img, const Signature& sig, uint64_t at, uint64_t& out) {
  using K = Signature::Kind;
  if (sig.kind == K::Imm8) {
    int8_t v = 0;
    if (!img.read(at + uint64_t(sig.dispOffset), &v, 1)) return false;
    out = uint64_t(int64_t(v) + sig.addend);
    return true;
  }
  if (sig.kind == K::Rip || sig.kind == K::Imm32) {
    int32_t v = 0;
    if (!img.read(at + uint64_t(sig.dispOffset), &v, 4)) return false;
    if (sig.kind == K::Rip) out = uint64_t(int64_t(at + uint64_t(sig.insnEnd)) + v + sig.addend);
    else out = uint64_t(int64_t(v) + sig.addend);
    return true;
  }
  out = uint64_t(int64_t(at) + sig.addend);
  return true;
}

}  // namespace

std::map<std::string, Resolved> resolveAll(const ImageView& img, const std::vector<Signature>& sigs) {
  std::map<std::string, Resolved> out;
  for (const auto& sig : sigs) {
    Resolved r;
    Pattern p;
    if (!parsePattern(sig.pattern, p)) {
      out[sig.name] = r;
      continue;
    }
    // Kind::Match always stays strict (one match); allowAgree only applies to extracted values.
    const bool agree = sig.allowAgree && sig.kind != Signature::Kind::Match;
    const size_t limit = agree ? kAgreeLimit : 2;
    std::vector<uint64_t> hitVas;
    for (const auto& s : img.segments()) {
      if (s.exec != sig.inCode) continue;
      if (hitVas.size() >= limit) break;
      const auto hits = findAll(s.bytes.data(), s.bytes.size(), p, limit - hitVas.size());
      for (size_t o : hits) hitVas.push_back(s.va + o);
    }
    for (uint64_t h : hitVas) {
      uint64_t val = 0;
      extractAt(img, sig, h, val);
      r.hits.emplace_back(h, val);
    }
    if (agree) {
      if (hitVas.size() >= kAgreeLimit) {
        r.matches = hitVas.size();  // ambiguous
      } else if (!hitVas.empty()) {
        uint64_t val = 0;
        bool allOk = true;
        for (size_t i = 0; i < hitVas.size() && allOk; ++i) {
          uint64_t v = 0;
          if (!extractAt(img, sig, hitVas[i], v)) allOk = false;
          else if (i == 0) val = v;
          else if (v != val) allOk = false;
        }
        if (allOk) {
          r.matches = 1;
          r.va = val;
        } else {
          r.matches = hitVas.size();
          r.conflict = true;
        }
      }
    } else {
      r.matches = hitVas.size();
      if (r.matches == 1) {
        uint64_t val = 0;
        if (extractAt(img, sig, hitVas[0], val)) r.va = val;
        else r.matches = 0;
      }
    }
    auto it = out.find(sig.name);
    if (it == out.end()) {
      if (r.ok()) r.altMatched = 1;
      out[sig.name] = std::move(r);
    } else if (r.ok()) {  // an alternative that resolved uniquely
      Resolved& prev = it->second;
      if (prev.conflict) {
        // An earlier alternative already disagreed (e.g. allowAgree extracted different
        // values): never let a later unique alternative clear that conflict. Export fails closed.
      } else if (prev.matches != 1) {
        // An earlier alternative was missing/ambiguous: replace it (clean diagnostics).
        r.altMatched = 1;
        prev = std::move(r);
      } else if (prev.va != r.va) {
        prev.conflict = true;
      } else {
        ++prev.altMatched;
      }
    }
  }
  return out;
}

std::vector<XRef> findRipRefs(const ImageView& img, uint64_t target, size_t limit) {
  std::vector<XRef> out;
  for (const auto& s : img.segments()) {
    if (!s.exec || s.bytes.size() < 4) continue;
    const uint8_t* b = s.bytes.data();
    for (size_t i = 0; i + 4 <= s.bytes.size() && out.size() < limit; ++i) {
      int32_t d;
      std::memcpy(&d, b + i, 4);
      const int64_t next4 = int64_t(s.va + i + 4), next5 = next4 + 1;  // no imm / imm8 after the disp
      if (next4 + d == int64_t(target)) out.push_back({s.va + i, uint64_t(next4)});
      else if (next5 + d == int64_t(target)) out.push_back({s.va + i, uint64_t(next5)});
    }
  }
  return out;
}

}  // namespace sr

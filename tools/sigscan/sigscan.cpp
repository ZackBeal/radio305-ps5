// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Host tool for writing and checking game signatures against the decrypted eboot.
//   sigscan EBOOT find "48 8B 05 ?? ?? ?? ??"   every match (module-relative VAs)
//   sigscan EBOOT xref 0xDCEC6C0 [N]           code that references an address (RIP-relative),
//                                              with the bytes around it, to cut a signature from
//   sigscan EBOOT resolve                      the project's signature table, each must be unique
//   sigscan EBOOT q VA [N]                     N u64s at VA (relocations applied)
//   sigscan EBOOT calls VA                     direct calls (E8 rel32) and jumps (E9) to VA
//   sigscan EBOOT rank CANDS BASE NEAR [WIN]   rank candidate addresses (hex offsets from BASE, one per
//                                              line, e.g. radio-probe's wheel-cand.txt) by how many of
//                                              their code references lie within WIN bytes of a
//                                              reference to NEAR (e.g. the radio manager)
//   sigscan EBOOT export [--title ID]          name=0x.. lines for the console (radio-probe reads
//                                              them); fail-closed: prints nothing unless every
//                                              signature resolves and enough checks exist
//   sigscan EBOOT diag                         pasteable diagnostic report (status, hits, BSS
//                                              tail, imports, ELF segments, icon index layout)
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <climits>
#include <cstdarg>
#include <cstring>
#include <unordered_map>
#include <vector>
#include <string>

#include "game/game_memory.hpp"
#include "game/gta6_signatures.hpp"
#include "game/sig_scan.hpp"

using namespace sr;

static void appendf(std::string& s, const char* fmt, ...) {
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  const int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  if (n > 0) s.append(buf, std::min<size_t>(size_t(n), sizeof buf - 1));
}

// The rebased vtable slots exported as check.<va>=<value> lines. Returns how many were
// collected; appends the lines to `out` when non-null.
static int appendVtableChecks(const ImageView& img, const std::string& name, const Resolved& r, std::string* out) {
  const char* const kVtableSuffix = "_vtable";
  if (!r.ok() || name.size() < std::strlen(kVtableSuffix) ||
      name.compare(name.size() - std::strlen(kVtableSuffix), std::strlen(kVtableSuffix), kVtableSuffix) != 0)
    return 0;
  int taken = 0;
  for (int slot = name == "wave_player_vtable" ? 1 : 0; slot < 16 && taken < 4; ++slot) {
    const uint64_t va = r.va + uint64_t(slot) * 8;
    uint64_t v = 0;
    if (!img.relocated(va) || !img.read(va, &v, 8) || !v) continue;
    if (out) appendf(*out, "check.%#llx=%#llx\n", (unsigned long long)va, (unsigned long long)v);
    ++taken;
  }
  return taken;
}

static std::string hexBytes(const ImageView& img, uint64_t va, size_t n) {
  std::string s;
  char buf[8];
  for (size_t i = 0; i < n; ++i) {
    uint8_t b = 0;
    if (!s.empty()) s += ' ';
    if (!img.read(va + i, &b, 1)) {
      s += "--";
      continue;
    }
    std::snprintf(buf, sizeof buf, "%02X", unsigned(b));
    s += buf;
  }
  return s;
}

static void dump(const ImageView& img, uint64_t va, int before, int after) {
  for (int i = -before; i < after; ++i) {
    uint8_t b = 0;
    const bool ok = img.read(va + uint64_t(int64_t(i)), &b, 1);  // read before printing
    if (i == 0) std::printf("| ");
    if (ok) std::printf("%02X ", b);
    else std::printf("-- ");
  }
  std::printf("\n");
}

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: sigscan EBOOT find PATTERN | xref VA [N] | calls VA | resolve | export [--title ID] | diag | q VA [N] | rank CANDS BASE NEAR [WIN]\n");
    return 2;
  }
  ImageView img;
  std::string err;
  if (!ImageView::fromElfFile(argv[1], img, err)) {
    std::fprintf(stderr, "%s\n", err.c_str());
    return 1;
  }
  const std::string cmd = argv[2];
  if (cmd == "find" && argc > 3) {
    Pattern p;
    if (!parsePattern(argv[3], p)) return std::fprintf(stderr, "bad pattern\n"), 2;
    size_t total = 0;
    for (const auto& s : img.segments())
      for (size_t o : findAll(s.bytes.data(), s.bytes.size(), p, 32)) {
        std::printf("%#llx (%s)\n", (unsigned long long)(s.va + o), s.exec ? "code" : "data");
        ++total;
      }
    std::printf("%zu match(es)\n", total);
  } else if (cmd == "xref" && argc > 3) {
    const uint64_t t = std::strtoull(argv[3], nullptr, 0);
    const auto refs = findRipRefs(img, t, argc > 4 ? size_t(std::atoi(argv[4])) : 64);
    for (const auto& r : refs) {
      std::printf("disp at %#llx: ", (unsigned long long)r.dispVa);
      dump(img, r.dispVa, 12, 16);
    }
    std::printf("%zu reference(s)\n", refs.size());
  } else if (cmd == "q" && argc > 3) {
    const uint64_t va = std::strtoull(argv[3], nullptr, 0);
    const int n = argc > 4 ? std::atoi(argv[4]) : 8;
    for (int i = 0; i < n; ++i) {
      uint64_t v = 0;
      if (!img.read(va + 8u * unsigned(i), &v, 8)) break;
      std::printf("%#llx: %#llx\n", (unsigned long long)(va + 8u * unsigned(i)), (unsigned long long)v);
    }
  } else if (cmd == "calls" && argc > 3) {
    const uint64_t t = std::strtoull(argv[3], nullptr, 0);
    size_t n = 0;
    for (const auto& sg : img.segments()) {
      if (!sg.exec) continue;
      for (size_t i = 0; i + 5 <= sg.bytes.size() && n < 64; ++i) {
        if (sg.bytes[i] != 0xE8 && sg.bytes[i] != 0xE9) continue;
        int32_t rel;
        std::memcpy(&rel, &sg.bytes[i + 1], 4);
        if (int64_t(sg.va + i + 5) + rel != int64_t(t)) continue;
        std::printf("%s at %#llx: ", sg.bytes[i] == 0xE8 ? "call" : "jmp ", (unsigned long long)(sg.va + i));
        dump(img, sg.va + i, 16, 8);
        ++n;
      }
    }
    std::printf("%zu site(s)\n", n);
  } else if (cmd == "rank" && argc > 5) {
    const uint64_t base = std::strtoull(argv[4], nullptr, 0), nearT = std::strtoull(argv[5], nullptr, 0);
    const uint64_t win = argc > 6 ? std::strtoull(argv[6], nullptr, 0) : 0x600;
    std::unordered_map<uint64_t, std::vector<uint64_t>> sites;  // candidate -> code sites
    if (FILE* f = std::fopen(argv[3], "r")) {
      unsigned long long o;
      while (std::fscanf(f, "%llx", &o) == 1) sites[base + o];
      std::fclose(f);
    }
    std::vector<uint64_t> nearSites;
    for (const auto& sg : img.segments()) {
      if (!sg.exec) continue;
      const uint8_t* b = sg.bytes.data();
      for (size_t i = 0; i + 4 <= sg.bytes.size(); ++i) {
        int32_t d;
        std::memcpy(&d, b + i, 4);
        for (int extra = 0; extra <= 4; extra += 1) {  // disp followed by no / imm8 / ... / imm32
          if (extra == 2 || extra == 3) continue;
          const uint64_t t = uint64_t(int64_t(sg.va + i + 4 + extra) + d);
          if (t == nearT) nearSites.push_back(sg.va + i);
          auto it = sites.find(t);
          if (it != sites.end()) it->second.push_back(sg.va + i);
        }
      }
    }
    std::sort(nearSites.begin(), nearSites.end());
    struct Row {
      uint64_t va;
      size_t refs, near;
      int64_t closest;
    };
    std::vector<Row> rows;
    for (const auto& [va, v] : sites) {
      Row r{va, v.size(), 0, INT64_MAX};
      for (uint64_t x : v) {
        auto lo = std::lower_bound(nearSites.begin(), nearSites.end(), x > win ? x - win : 0);
        for (; lo != nearSites.end() && *lo <= x + win; ++lo) {
          ++r.near;
          r.closest = std::min<int64_t>(r.closest, std::llabs(int64_t(*lo) - int64_t(x)));
        }
      }
      rows.push_back(r);
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
      return a.near != b.near ? a.near > b.near : a.closest < b.closest;
    });
    std::printf("%zu candidates, %zu references to %#llx\n", rows.size(), nearSites.size(), (unsigned long long)nearT);
    for (size_t i = 0; i < rows.size() && i < 40; ++i)
      std::printf("%#llx (+%#llx)  refs %zu  near %zu  closest %lld\n", (unsigned long long)rows[i].va,
                  (unsigned long long)(rows[i].va - base), rows[i].refs, rows[i].near,
                  rows[i].closest == INT64_MAX ? -1LL : (long long)rows[i].closest);
  } else if (cmd == "export") {
    std::string title;
    if (argc > 3) {
      if (std::string(argv[3]) == "--title" && argc > 4) title = argv[4];
      else return std::fprintf(stderr, "usage: sigscan EBOOT export [--title ID]\n"), 2;
      if (!sr::isValidTitleIdFormat(title)) {
        std::fprintf(stderr, "invalid title id \"%s\": expected 4 uppercase letters + 5 digits (e.g. PPSA38500)\n",
                     title.c_str());
        return 2;
      }
    }
    const auto res = resolveAll(img, gta6::signatures());
    int bad = 0;
    std::string out;  // fail-closed: buffered until success, stdout stays empty on any error
    for (const auto& [name, r] : res) {
      if (!r.ok()) {
        if (r.conflict) std::fprintf(stderr, "conflict: %s (%zu matches)\n", name.c_str(), r.matches);
        else std::fprintf(stderr, "unresolved: %s (%zu matches)\n", name.c_str(), r.matches);
        ++bad;
        continue;
      }
      appendf(out, "%s=%#llx\n", name.c_str(), (unsigned long long)r.va);
    }
    // derived: the original GenerateFrame (vtable slot 0, relocations applied)
    auto vt = res.find("wave_player_vtable");
    uint64_t gen = 0;
    if (vt != res.end() && vt->second.ok()) {
      if (img.read(vt->second.va, &gen, 8) && gen) {
        appendf(out, "wave_player_generate=%#llx\n", (unsigned long long)gen);
      } else {
        std::fprintf(stderr, "unresolved: wave_player_generate (wave_player_vtable slot 0 unreadable or 0)\n");
        ++bad;
      }
    }
    // From the ELF itself: the bss end (where the native bootstrap and block go) and the GOT
    // entries of two libkernel imports the payload cross-checks its lookup against.
    if (img.writableEnd()) appendf(out, "image.bss_end=%#llx\n", (unsigned long long)img.writableEnd());
    else std::fprintf(stderr, "unresolved: image.bss_end\n"), ++bad;
    const struct {
      const char* name;
      const char* nid;  // first 8 bytes of SHA-1(name + SDK NID suffix), base64
    } imports[] = {{"sceKernelMprotect", "vSMAm3cxYTY"}, {"__error", "9BcDykPmo1I"}};
    for (const auto& im : imports) {
      uint64_t got = 0;
      int n = 0;
      for (const auto& [sym, va] : img.imports())
        if (sym.rfind(std::string(im.nid) + "#", 0) == 0) got = va, ++n;
      if (n == 1) appendf(out, "import.%s=%#llx\n", im.name, (unsigned long long)got);
      else std::fprintf(stderr, "unresolved: import.%s (%d PLT entries)\n", im.name, n), ++bad;
    }
    // Live fingerprint of this game build: rebased pointers in the vtables we know, as
    // check.<va>=<module-relative value>. The payload reads them in the running game before it
    // trusts the table, so a table never drives writes into another game version.
    // (Slot 0 of the wave player vtable is skipped: mods hook it, ours included.)
    // Four immutable slots (+0x00..+0x18) are exported per known vtable.
    int checks = 0;
    for (const auto& [name, r] : res) checks += appendVtableChecks(img, name, r, &out);
    if (checks < 8) std::fprintf(stderr, "only %d live checks (want 8+)\n", checks), ++bad;
    if (bad) return 1;
    appendf(out, "meta.complete=1\n");
    if (!title.empty()) appendf(out, "meta.title_id=%s\n", title.c_str());
    auto nt = res.find("station_current_track");
    if (nt != res.end() && nt->second.ok() && nt->second.altMatched >= 2 && !nt->second.conflict)
      appendf(out, "meta.notrack_dual=1\n");
    std::fwrite(out.data(), 1, out.size(), stdout);
    return 0;
  } else if (cmd == "diag") {
    const auto res = resolveAll(img, gta6::signatures());
    auto rva = [&res](const char* n, uint64_t& out) {
      auto it = res.find(n);
      if (it == res.end() || !it->second.ok()) return false;
      out = it->second.va;
      return true;
    };
    std::printf("== signatures (%zu) ==\n", res.size());
    for (const auto& [name, r] : res) {
      const char* st = r.ok() ? "ok" : (r.conflict ? "CONFLICT" : "BAD");
      std::printf("%-24s %-8s value=%#llx matches=%zu alts=%zu\n", name.c_str(), st,
                  (unsigned long long)r.va, r.matches, r.altMatched);
      if (!r.ok())
        for (const auto& [mva, val] : r.hits)
          std::printf("    hit %#llx -> %#llx\n", (unsigned long long)mva, (unsigned long long)val);
    }
    std::printf("== derived ==\n");
    uint64_t gen = 0;
    auto vt = res.find("wave_player_vtable");
    if (vt != res.end() && vt->second.ok()) {
      std::printf("wave_player_vtable=%#llx\n", (unsigned long long)vt->second.va);
      if (img.read(vt->second.va, &gen, 8) && gen)
        std::printf("wave_player_generate=%#llx (slot 0)\n", (unsigned long long)gen);
      else
        std::printf("wave_player_generate=unresolved\n");
    } else {
      std::printf("wave_player_generate=unresolved (no wave_player_vtable)\n");
    }
    const uint64_t bss = img.writableEnd();
    if (bss) {
      const uint64_t a16 = (bss + 0x3FFFull) & ~uint64_t(0x3FFFull);
      const uint64_t a256 = (bss + 0xFFull) & ~uint64_t(0xFFull);
      const uint64_t h16 = a16 - bss, h256 = a16 - a256;
      std::printf("image.bss_end=%#llx\n", (unsigned long long)bss);
      std::printf("bss.headroom_16k=%#llx (align16k(bss)-bss)\n", (unsigned long long)h16);
      std::printf("bss.headroom_post_256=%#llx (align16k(bss)-align256(bss)) ge_0x400=%s\n",
                  (unsigned long long)h256, h256 >= 0x400 ? "yes" : "no");
    } else {
      std::printf("image.bss_end=unresolved\n");
    }
    const struct {
      const char* name;
      const char* nid;
    } imports[] = {{"sceKernelMprotect", "vSMAm3cxYTY"}, {"__error", "9BcDykPmo1I"}};
    for (const auto& im : imports) {
      uint64_t got = 0;
      int n = 0;
      for (const auto& [sym, va] : img.imports())
        if (sym.rfind(std::string(im.nid) + "#", 0) == 0) got = va, ++n;
      if (n == 1) std::printf("import.%s=%#llx\n", im.name, (unsigned long long)got);
      else std::printf("import.%s=unresolved (%d PLT entries)\n", im.name, n);
    }
    std::printf("== elf segments ==\n");
    for (const auto& e : img.elfSegments()) {
      const char* kind = e.type == 1 ? "PT_LOAD" : (e.type == 0x6474e552u ? "PT_GNU_RELRO" : nullptr);
      if (!kind) continue;
      std::printf("%s type=%#x flags=%#x va=%#llx filesz=%#llx memsz=%#llx\n", kind, e.type, e.flags,
                  (unsigned long long)e.va, (unsigned long long)e.filesz, (unsigned long long)e.memsz);
    }
    std::printf("== first 16 bytes ==\n");
    const char* const kBytesNames[] = {"station_current_track", "settings.text_lookup", "settings.tab_populate"};
    for (const char* n : kBytesNames) {
      uint64_t va = 0;
      if (rva(n, va)) std::printf("%s @%#llx: %s\n", n, (unsigned long long)va, hexBytes(img, va, 16).c_str());
      else std::printf("%s: unresolved\n", n);
    }
    if (gen)
      std::printf("wave_player_generate @%#llx: %s\n", (unsigned long long)gen, hexBytes(img, gen, 16).c_str());
    else
      std::printf("wave_player_generate: unresolved\n");
    std::printf("== checks ==\n");
    int checksTotal = 0, checksVeh = 0, checksPort = 0;
    for (const auto& [name, r] : res) {
      const int n = appendVtableChecks(img, name, r, nullptr);
      if (!n) continue;
      checksTotal += n;
      if (name == "emitter.veh_vtable") checksVeh = n;
      if (name == "emitter.port_vtable") checksPort = n;
    }
    std::printf("check.entries=%d emitter.veh_vtable=%d emitter.port_vtable=%d\n", checksTotal, checksVeh,
                checksPort);
    std::printf("== icon_index ==\n");
    uint64_t counts = 0, buckets = 0, pages = 0;
    const bool hc = rva("icon_index.counts", counts), hb = rva("icon_index.buckets", buckets),
               hp = rva("icon_index.pages", pages);
    std::printf("icon_index.counts=%s buckets=%s pages=%s\n",
                hc ? std::to_string((unsigned long long)counts).c_str() : "unresolved",
                hb ? std::to_string((unsigned long long)buckets).c_str() : "unresolved",
                hp ? std::to_string((unsigned long long)pages).c_str() : "unresolved");
    if (hc && hp)
      std::printf("icon_index.counts-pages=%#llx\n",
                  (unsigned long long)(uint64_t(int64_t(counts) - int64_t(pages))));
    if (hb && hc)
      std::printf("icon_index.buckets-counts=%#llx\n",
                  (unsigned long long)(uint64_t(int64_t(buckets) - int64_t(counts))));
    return 0;
  } else if (cmd == "resolve") {
    int bad = 0;
    for (const auto& [name, r] : resolveAll(img, gta6::signatures())) {
      std::printf("%-22s %s %#llx (%zu match%s)\n", name.c_str(), r.ok() ? "ok " : "BAD", (unsigned long long)r.va,
                  r.matches, r.matches == 1 ? "" : "es");
      bad += !r.ok();
    }
    return bad ? 1 : 0;
  } else {
    return std::fprintf(stderr, "unknown command\n"), 2;
  }
  return 0;
}

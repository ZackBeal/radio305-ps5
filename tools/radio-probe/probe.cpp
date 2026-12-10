// radio-probe.elf: READ-ONLY check of the GTA VI signature table against the running
// game (phase 2 of docs/native-radio-plan.md). Writes nothing to the game.
//
// Input:  /data/sr/gta6-sigs.txt  (sigscan EBOOT export, on the PC)
// Output: /data/sr/radio-probe.log
// Stages (on-screen toasts say what to do):
//   1. checks: base, vtable slot 0, radio manager, station list, hidden station, mixer tick
//   2. buttons: hold R2, L2, L3, D-pad right/left one at a time (all four pads read);
//      then 15 s of scrolling stations (tuned station, radio on)
//   3. wheel test: closed / radio wheel / closed / weapon wheel / radio wheel snapshots of
//      the game's globals; dwords that follow only the radio wheel are kept, saved to
//      /data/sr/wheel-cand.txt, and the next run starts from them
// Touch /data/sr/probe-quit to stop early.
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <machine/reg.h>
#include <signal.h>
#include <ps5/kernel.h>
#include <unistd.h>

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <vector>

#include "art/bc7.hpp"
#include "game/mixer/mixer_bin.h"
#include "game/boot/boot_bin.h"
#include <cmath>
#include <cctype>
#include "game/game_memory.hpp"
#include "game/no_track.hpp"

extern "C" {
typedef struct {
  char unused[45];
  char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t*, size_t, int);
}

namespace {

constexpr uint64_t kBase = 0x400000;  // the eboot's load address (checked below)
constexpr const char* kDir = "/data/sr";
FILE* g_log = nullptr;

void L(const char* fmt, ...) {
  char b[1024];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(b, sizeof b, fmt, ap);
  va_end(ap);
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  std::printf("[radio-probe] %s\n", b);
  if (g_log) std::fprintf(g_log, "[%ld.%03ld] %s\n", long(ts.tv_sec), ts.tv_nsec / 1000000, b), std::fflush(g_log);
}
void toast(const char* msg) {
  notify_request_t r{};
  std::snprintf(r.message, sizeof r.message, "%s", msg);
  sceKernelSendNotificationRequest(0, &r, sizeof r, 0);
  L("toast: %s", msg);
}
bool quit() { return access("/data/sr/probe-quit", F_OK) == 0; }
double now() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return double(ts.tv_sec) + double(ts.tv_nsec) / 1e9;
}
void sleepS(double s) {
  const double end = now() + s;
  while (now() < end && !quit()) usleep(50000);
}

std::map<std::string, uint64_t> g_sig;
bool loadSigs() {
  FILE* f = std::fopen("/data/sr/gta6-sigs.txt", "r");
  if (!f) return false;
  char line[256];
  while (std::fgets(line, sizeof line, f)) {
    char* eq = std::strchr(line, '=');
    if (!eq) continue;
    *eq = 0;
    g_sig[line] = std::strtoull(eq + 1, nullptr, 0);
  }
  std::fclose(f);
  return true;
}
bool need(const char* n, uint64_t& v) {
  auto it = g_sig.find(n);
  if (it == g_sig.end()) {
    L("MISSING signature %s in gta6-sigs.txt", n);
    return false;
  }
  v = it->second;
  return true;
}

template <class T>
bool rd(sr::GameMemory& m, uint64_t va, T& v) {
  return m.read(va, &v, sizeof v);
}

int g_pass = 0, g_fail = 0;
void check(bool ok, const char* what, const char* fmt = "", ...) {
  char b[512] = "";
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(b, sizeof b, fmt, ap);
  va_end(ap);
  L("%s %s %s", ok ? "PASS" : "FAIL", what, b);
  ++(ok ? g_pass : g_fail);
}

// ---- stage 1 ----
void checks(sr::GameMemory& m) {
  uint64_t vt = 0, gen = 0, mgrG = 0, oCount = 0, oList = 0, oWheel = 0, oVeh = 0, oAsset = 0, ae = 0, oTick = 0;
  if (!need("wave_player_vtable", vt) || !need("wave_player_generate", gen) || !need("radio_mgr", mgrG) ||
      !need("radio_mgr.count", oCount) || !need("radio_mgr.list", oList) || !need("radio_mgr.wheel", oWheel) ||
      !need("radio_mgr.vehicle", oVeh) || !need("station.asset", oAsset) || !need("audio_engine", ae) ||
      !need("audio_engine.tick", oTick)) {
    ++g_fail;
    return;
  }
  // The vtable is data (readable). Its slot 0 must be GenerateFrame at the same base:
  // this checks the base, the relocations, and that this is the game version we scanned.
  uint64_t slot0 = 0;
  rd(m, kBase + vt, slot0);
  if (slot0 == kBase + gen) {
    check(true, "wave player vtable slot 0 == GenerateFrame", "(%#llx)", (unsigned long long)slot0);
  } else {
    // Another mod (VI-Patch's radio) may already hook this slot: then it points outside
    // the game's code, into that mod's own block.
    const bool hooked = slot0 >= kBase + 0x8F692DC && slot0 < kBase + 0x10000000;
    check(hooked, "wave player vtable slot 0", "(%#llx: %s; GenerateFrame is %#llx)", (unsigned long long)slot0,
          hooked ? "already hooked by another mod (VI-Patch radio?)" : "unexpected", (unsigned long long)(kBase + gen));
  }
  uint64_t tvt = 0, tslot = 0;
  if (need("ui_texture_vtable", tvt))
    check(rd(m, kBase + tvt, tslot) && tslot >= kBase && tslot < kBase + 0x8F692DC, "UI texture vtable slot 0 is code",
          "(%#llx)", (unsigned long long)tslot);

  uint64_t mgr = 0;
  check(rd(m, kBase + mgrG, mgr) && mgr, "radio manager pointer", "(%#llx)", (unsigned long long)mgr);
  if (!mgr) return;
  uint32_t count = 0, wheel = 0;
  rd(m, mgr + oCount, count);
  rd(m, mgr + oWheel, wheel);
  check(count > 20 && count <= 256, "station count", "(%u; 141 expected)", count);
  check(wheel > 1 && wheel <= count, "wheel count", "(%u; 22, or 23 with a station unlocked)", wheel);
  if (count == 0 || count > 256) return;
  std::vector<uint64_t> list(count);
  if (!m.read(mgr + oList, list.data(), 8 * size_t(count))) {
    check(false, "station list readable");
    return;
  }
  int hidden = -1, okEntries = 0;
  for (uint32_t i = 0; i < count; ++i) {
    uint64_t asset = 0;
    uint32_t hash = 0, order = 0;
    uint16_t sid = 0xFFFF;
    if (!list[i] || !rd(m, list[i] + oAsset, asset) || !asset || !rd(m, asset + 8, hash)) continue;
    rd(m, asset + 0xC, order);
    rd(m, list[i] + 8, sid);
    ++okEntries;
    if (i < 30 || hash == 0xFD094486u)
      L("  station %3u %s ptr %#llx sound id %u hash %08x order %u", i, i < wheel ? "wheel " : "hidden",
        (unsigned long long)list[i], sid, hash, order);
    if (hash == 0xFD094486u) hidden = int(i);
  }
  check(okEntries == int(count), "every station has an asset with a hash", "(%d of %u)", okEntries, count);
  check(hidden >= 0, "hidden station 0xFD094486 in the list", "(index %d, %s)", hidden,
        hidden < 0 ? "-" : (uint32_t(hidden) < wheel ? "on the wheel" : "hidden"));

  uint64_t veh = 0;
  rd(m, mgr + oVeh, veh);
  L("  current vehicle %#llx (0 = on foot)", (unsigned long long)veh);

  uint64_t eng = 0;
  uint32_t t0 = 0, t1 = 0;
  const bool a = rd(m, kBase + ae, eng) && eng && rd(m, eng + oTick, t0);
  sleepS(2.0);
  const bool b = a && rd(m, eng + oTick, t1);
  const double rate = double(t1 - t0) / 2.0;
  check(b && rate > 150 && rate < 200, "mixer tick advances ~187.5/s (48000/256)", "(%.1f/s; 0 if paused)", rate);
}

// ---- stage 2 ----
// One button per step, each held for a few seconds, every pad read: gives the active
// pad and each button's bit without needing precise timing.
void padTest(sr::GameMemory& m) {
  uint64_t pad0 = 0, pad1 = 0, oHeld = 0;
  if (!need("pad0", pad0) || !need("pad1", pad1) || !need("pad.held", oHeld)) return;
  const uint64_t stride = pad1 - pad0;
  const char* steps[] = {"R2", "L2", "L3 (press the left stick in)", "D-pad RIGHT", "D-pad LEFT", "nothing (let go)"};
  for (const char* st : steps) {
    char msg[160];
    std::snprintf(msg, sizeof msg, "Radio probe: HOLD %s now (5 s)", st);
    toast(msg);
    sleepS(2.5);  // time to read the toast and press
    uint32_t orAll[4] = {}, n = 0;
    const double end = now() + 2.5;
    while (now() < end && !quit()) {
      for (int p = 0; p < 4; ++p) {
        uint32_t h = 0;
        rd(m, kBase + pad0 + stride * uint64_t(p) + oHeld, h);
        orAll[p] |= h;
      }
      ++n;
      usleep(50000);
    }
    L("  hold %-28s pad0 %08x pad1 %08x pad2 %08x pad3 %08x (%u reads)", st, orAll[0], orAll[1], orAll[2], orAll[3], n);
  }
}
void watch(sr::GameMemory& m) {
  uint64_t mgrG = 0, oVeh = 0;
  if (!need("radio_mgr", mgrG) || !need("radio_mgr.vehicle", oVeh)) return;
  toast("Radio probe: open the radio wheel and scroll to a couple of stations (15 s)");
  uint64_t lastSt = ~0ull, lastVeh = ~0ull;
  uint8_t lastOn = 0xFF;
  const double end = now() + 15;
  while (now() < end && !quit()) {
    uint64_t mgr = 0, veh = 0, st = 0;
    uint8_t on = 0;
    uint16_t sid = 0xFFFF;
    if (rd(m, kBase + mgrG, mgr) && mgr) {
      rd(m, mgr + oVeh, veh);
      rd(m, mgr + 0xF68, st);  // tuned station (live diag 2026-12-08; no signature yet)
      rd(m, mgr + 0x1008, on);
      if (st) rd(m, st + 8, sid);
    }
    if (veh != lastVeh) L("  vehicle %#llx", (unsigned long long)veh), lastVeh = veh;
    if (st != lastSt || on != lastOn) L("  tuned station %#llx sound id %u, radio on %u", (unsigned long long)st, sid, on);
    lastSt = st, lastOn = on;
    usleep(50000);
  }
}

// ---- stage 3 ----
struct Region {
  const char* name;
  uint64_t va, size;
};
// Reads `r` in 64 KiB chunks and hands each chunk (as dwords) to fn(firstIndex, words, count).
template <class F>
void chunks(sr::GameMemory& m, const Region& r, F&& fn) {
  std::vector<uint32_t> buf(1 << 14);
  for (uint64_t o = 0; o < r.size; o += 1 << 16) {
    const size_t k = size_t(std::min<uint64_t>(1 << 16, r.size - o));
    if (!m.read(r.va + o, buf.data(), k)) std::fill(buf.begin(), buf.end(), 0xEEEEEEEEu);  // unreadable
    fn(size_t(o / 4), buf.data(), k / 4);
  }
}
struct Cand {
  uint32_t idx, closed, open;
};
// Radio wheel open = the wheel script's station callback is registered on the radio
// manager (callbacks container + 0x10: {u32 capacity, u32 count, u64 entries}). Log the
// list while the wheels open and close.
void wheelTest(sr::GameMemory& m) {
  uint64_t mgrG = 0, oCb = 0, mgr = 0;
  if (!need("radio_mgr", mgrG) || !need("radio_mgr.callbacks", oCb) || !rd(m, kBase + mgrG, mgr) || !mgr) return;
  auto sample = [&](const char* label) {
    struct {
      uint32_t cap, count;
      uint64_t arr;
    } l{};
    uint8_t tf[2] = {};
    rd(m, mgr + oCb + 0x10, l);
    m.read(kBase + 0xADB71AC, tf, 2);  // time flags (bit 0x04 = slow time), no signature yet
    char line[600];
    int k = std::snprintf(line, sizeof line, "  %-18s callbacks cap %u count %u | timeflags %02x %02x |", label, l.cap,
                          l.count, tf[0], tf[1]);
    if (l.count && l.count <= 16 && l.arr) {
      uint64_t ent[16] = {};
      m.read(l.arr, ent, 8 * size_t(l.count));
      for (uint32_t i = 0; i < l.count && k < 500; ++i) {
        struct {
          uint64_t vt;
          int32_t kind;
          uint32_t thread, fn, id;
        } e{};
        if (ent[i]) rd(m, ent[i], e);
        k += std::snprintf(line + k, sizeof line - size_t(k), " [vt %#llx kind %d thread %u fn %08x id %u]",
                           (unsigned long long)(e.vt ? e.vt - kBase : 0), e.kind, e.thread, e.fn, e.id);
      }
    }
    L("%s", line);
  };
  struct Step {
    const char* toast;
    const char* label;
  } steps[] = {
      {"Radio probe: CLOSE every wheel (5 s)", "closed"},
      {"Radio probe: OPEN the RADIO wheel and hold it (5 s)", "radio wheel open"},
      {"Radio probe: CLOSE it (5 s)", "closed"},
      {"Radio probe: OPEN the WEAPON wheel and hold it (5 s)", "weapon wheel open"},
      {"Radio probe: CLOSE it (5 s)", "closed"},
      {"Radio probe: OPEN the RADIO wheel and hold it (5 s)", "radio wheel open"},
      {"Radio probe: CLOSE it, then GET OUT of the car and open the RADIO wheel on foot (8 s)", "on foot, wheel?"},
  };
  for (const auto& st : steps) {
    if (quit()) return;
    toast(st.toast);
    sleepS(3);
    for (int i = 0; i < 3 && !quit(); ++i) {
      sample(st.label);
      sleepS(0.8);
    }
  }
  toast("Radio probe: done, thanks!");
}

// ---- text dump (mode "text") ----
void hexdump(sr::GameMemory& m, const char* what, uint64_t va, size_t n) {
  std::vector<uint64_t> q(n / 8);
  if (!m.read(va, q.data(), n)) {
    L("  %s %#llx: unreadable", what, (unsigned long long)va);
    return;
  }
  for (size_t i = 0; i < q.size(); i += 4) {
    char line[200];
    int k = std::snprintf(line, sizeof line, "  %s+%03zx:", what, i * 8);
    for (size_t j = i; j < q.size() && j < i + 4; ++j) k += std::snprintf(line + k, sizeof line - size_t(k), " %016llx", (unsigned long long)q[j]);
    L("%s", line);
  }
}
// A printable C string at va (UTF-8 allowed), or "" if it doesn't look like one.
std::string cstr(sr::GameMemory& m, uint64_t va) {
  char b[96] = {};
  if (va < 0x100000 || !m.read(va, b, sizeof b - 1)) return "";
  size_t n = 0;
  while (n < sizeof b - 1 && b[n]) {
    const unsigned char c = (unsigned char)b[n];
    if (c < 0x20 && c != 0) return "";
    ++n;
  }
  return n >= 2 ? std::string(b, n) : "";
}
void dumpObject(sr::GameMemory& m, const char* what, uint64_t obj) {
  if (!obj) return;
  uint64_t f[12] = {};
  if (!m.read(obj, f, sizeof f)) {
    L("  %s %#llx unreadable", what, (unsigned long long)obj);
    return;
  }
  L("  %s %#llx (vtable %#llx)", what, (unsigned long long)obj, (unsigned long long)(f[0] >= kBase ? f[0] - kBase : f[0]));
  for (int i = 0; i < 12; ++i) {
    const std::string sv = cstr(m, f[i]);
    L("    +%02x %016llx%s%s%s", i * 8, (unsigned long long)f[i], sv.empty() ? "" : "  -> \"", sv.c_str(), sv.empty() ? "" : "\"");
  }
  const std::string inl = cstr(m, obj);
  if (!inl.empty()) L("    inline string: \"%s\"", inl.c_str());
}
void textDump(sr::GameMemory& m) {
  uint64_t gc = 0, gg = 0, gm = 0;
  if (!need("text_map.group_count", gc) || !need("text_map.groups", gg) || !need("text_map.mask", gm)) return;
  uint32_t groups = 0, mask = 0;
  uint64_t base = 0;
  rd(m, kBase + gc, groups);
  rd(m, kBase + gg, base);
  rd(m, kBase + gm, mask);
  L("text map: %u groups at %#llx, mask %08x", groups, (unsigned long long)base, mask);
  hexdump(m, "textsys", kBase + 0xE76B200, 0x180);  // the lookup's globals (chunk index 0x318, tables 0x2F8, bits 0x208)
  const struct {
    uint32_t hash;
    const char* what;
  } keys[] = {{0xFD094486u, "hidden station (Custom)"},
              {0xF3992334u, "station 0 (normal)"},
              {0x914C61B6u, "icon donor station"},
              {0xF60CF1EAu, "joaat vip_radio_custom"}};
  for (const auto& k : keys) {
    if (!groups || (groups & (groups - 1)) || !base) break;
    const uint8_t h7 = k.hash & 0x7F;
    uint32_t g = (k.hash >> 7) & (groups - 1);
    bool found = false;
    for (uint32_t probe = 0; probe < groups && !found; ++probe, g = (g + 1) & (groups - 1)) {
      uint8_t grp[0x190];
      if (!m.read(base + uint64_t(g) * 0x190, grp, sizeof grp)) break;
      bool empty = false;
      for (int i = 0; i < 16 && !found; ++i) {
        if (grp[i] & 0x80) empty = true;
        if (grp[i] != h7) continue;
        uint32_t key;
        std::memcpy(&key, grp + 0x10 + i * 0x18, 4);
        if (key != k.hash) continue;
        found = true;
        const uint64_t slot = base + uint64_t(g) * 0x190 + 0x10 + uint64_t(i) * 0x18;
        uint64_t ents = 0;
        uint16_t n = 0;
        std::memcpy(&ents, grp + 0x10 + i * 0x18 + 8, 8);
        std::memcpy(&n, grp + 0x10 + i * 0x18 + 0x10, 2);
        L("key %08x (%s): group %u slot %d at %#llx, %u entr%s at %#llx", k.hash, k.what, g, i,
          (unsigned long long)slot, n, n == 1 ? "y" : "ies", (unsigned long long)ents);
        hexdump(m, "slot", slot, 0x18);
        for (uint16_t e = 0; e < n && e < 8; ++e) {
          uint32_t pr[2] = {};
          rd(m, ents + 8u * e, pr);
          L("    entry %u: id %08x mask %08x%s", e, pr[0], pr[1], (pr[1] & ~mask) == 0 && pr[0] ? "  (applies)" : "");
        }
      }
      if (empty && !found) {
        L("key %08x (%s): not in the map", k.hash, k.what);
        break;
      }
    }
  }
  // The game's own path: every text store's Swiss table, looked up by hash.
  uint64_t sc = 0, sb = 0, sp = 0, ss = 0;
  if (need("text_store.count", sc) && need("text_store.bitmap", sb) && need("text_store.pool", sp) &&
      need("text_store.stride", ss)) {
    uint32_t count = 0, stride = 0;
    uint64_t bitmap = 0, pool = 0;
    rd(m, kBase + sc, count);
    rd(m, kBase + sb, bitmap);
    rd(m, kBase + sp, pool);
    rd(m, kBase + ss, stride);
    L("text stores: %u, bitmap %#llx, pool %#llx, stride %#x", count, (unsigned long long)bitmap,
      (unsigned long long)pool, stride);
    if (count && count < 0x400000 && bitmap && pool && stride && stride < 0x1000) {
      std::vector<uint8_t> bits((count + 7) / 8);
      m.read(bitmap, bits.data(), bits.size());
      size_t live = 0;
      for (const auto& k : keys) {
        int hits = 0;
        for (uint32_t idx = 0; idx < count; ++idx) {
          if (!(bits[idx >> 3] >> (idx & 7) & 1)) continue;
          if (&k == &keys[0]) ++live;
          uint64_t store = 0, table = 0, groupsPtr = 0;
          uint32_t gcount = 0;
          if (!rd(m, pool + uint64_t(idx) * stride, store) || !store || !rd(m, store, table) || !table ||
              !rd(m, table, gcount) || !gcount || (gcount & (gcount - 1)) || !rd(m, table + 8, groupsPtr) || !groupsPtr)
            continue;
          const uint8_t h7 = k.hash & 0x7F;
          uint32_t g = (k.hash >> 7) & (gcount - 1);
          for (uint32_t probe = 0; probe < gcount; ++probe, g = (g + 1) & (gcount - 1)) {
            uint8_t grp[0x110];
            if (!m.read(groupsPtr + uint64_t(g) * 0x110, grp, sizeof grp)) break;
            bool empty = false, done = false;
            for (int i = 0; i < 16; ++i) {
              if (grp[i] & 0x80) empty = true;
              uint32_t key;
              std::memcpy(&key, grp + 0x10 + i * 16, 4);
              if (grp[i] != h7 || key != k.hash) continue;
              uint64_t obj = 0;
              std::memcpy(&obj, grp + 0x10 + i * 16 + 8, 8);
              uint64_t f[2] = {};
              rd(m, obj, f);
              L("key %08x (%s): store %u -> text object %#llx (vtable %#llx) string %#llx \"%s\"", k.hash, k.what, idx,
                (unsigned long long)obj, (unsigned long long)(f[0] >= kBase ? f[0] - kBase : f[0]),
                (unsigned long long)f[1], cstr(m, f[1]).c_str());
              ++hits;
              done = true;
            }
            if (done || empty) break;
          }
        }
        if (!hits) L("key %08x (%s): in no text store", k.hash, k.what);
      }
      L("text stores in use: %zu", live);
    }
  }
  // Icons: UI table [mgr+0x8] (u16 count [mgr+0x10]) entries {u32 hash, u32 text key, u64 icon key, ..};
  // icon key -> row (game 0x2917FA0, read-only emulation) -> streaming slot [0xE76F230] + (u16 [row+6] << 4)
  // {+0 texture, +0xC / +0xE in use} -> texture -> [[tex+0x60]] grcTexture (+0x18 pixels, +0x38 dims).
  uint64_t mgrG = 0, mgr = 0;
  if (need("radio_mgr", mgrG) && rd(m, kBase + mgrG, mgr) && mgr) {
    uint64_t tab = 0;
    uint16_t cnt = 0;
    rd(m, mgr + 0x8, tab);
    rd(m, mgr + 0x10, cnt);
    L("UI table %#llx, %u entries", (unsigned long long)tab, cnt);
    for (uint16_t i = 0; tab && i < cnt && i < 64; ++i) {
      struct {
        uint32_t hash, textKey;
        uint64_t iconKey;
        uint64_t extra;
      } e{};
      rd(m, tab + 0x18ull * i, e);
      const bool interesting = e.hash == 0xFD094486u || e.hash == 0x914C61B6u || e.hash == 0xF3992334u ||
                               e.textKey == 0xFD094486u;
      if (!interesting && i > 2) continue;
      L("  UI %2u: hash %08x text %08x icon key %016llx extra %016llx", i, e.hash, e.textKey,
        (unsigned long long)e.iconKey, (unsigned long long)e.extra);
      if (!e.iconKey) continue;
      const uint64_t key = e.iconKey;
      uint64_t bucket = 0;
      uint16_t n = 0;
      rd(m, kBase + 0xE379C10 + (key & 0xFFF) * 8, bucket);
      rd(m, kBase + 0xE377C00 + (key & 0xFFF) * 2, n);
      uint64_t row = 0;
      for (uint16_t j = 0; bucket && j < n && j < 64; ++j) {
        uint64_t v = 0;
        rd(m, bucket + 8ull * j, v);
        if ((v & ((1ull << 41) - 1)) != (key >> 23)) continue;
        const uint64_t page = (v >> 41) & 0xFF, off = (v >> 49) * 8;
        uint64_t pg = 0, pgp = 0;
        rd(m, kBase + 0xE376C00 + page * 8, pg);
        if (pg) rd(m, pg, pgp);
        row = pgp ? pgp + off : 0;
        break;
      }
      L("    row %#llx (bucket %#llx, %u entries)", (unsigned long long)row, (unsigned long long)bucket, n);
      if (!row) continue;
      uint16_t slotIdx = 0;
      uint64_t slots = 0;
      rd(m, row + 6, slotIdx);
      rd(m, kBase + 0xE76F230, slots);
      const uint64_t slot = slots + (uint64_t(slotIdx) << 4);
      uint64_t tex = 0;
      uint8_t use[4] = {};
      rd(m, slot, tex);
      m.read(slot + 0xC, use, 4);
      L("    slot %u at %#llx: texture %#llx, in use %u/%u", slotIdx, (unsigned long long)slot, (unsigned long long)tex,
        use[0], use[2]);
      hexdump(m, "row", row, 0x40);
      if (!tex) continue;
      uint64_t tvt = 0, t60 = 0, grc = 0;
      rd(m, tex, tvt);
      rd(m, tex + 0x60, t60);
      if (t60) rd(m, t60, grc);
      L("    texture vtable %#llx, [tex+0x60] %#llx -> grcTexture %#llx", (unsigned long long)(tvt - kBase),
        (unsigned long long)t60, (unsigned long long)grc);
      hexdump(m, "tex", tex, 0x80);
      uint64_t px = 0;
      rd(m, tex + 0x18, px);
      if (px) {
        hexdump(m, "pixels", px, 0x80);
        hexdump(m, "pixels+0x800", px + 0x800, 0x40);
      }
    }
  }
  // What VI-Patch captured for Custom's name (its own block; read only, for comparison)
  uint64_t cap = 0;
  uint32_t hits = 0;
  rd(m, kBase + 0xE7C7180, cap);
  rd(m, kBase + 0xE7C7188, hits);
  L("VI-Patch name capture: object %#llx, hits %u", (unsigned long long)cap, hits);
  dumpObject(m, "captured text object", cap);
  L("VI-Patch label buffers: A \"%s\" B \"%s\"", cstr(m, kBase + 0xE7C6D80).c_str(), cstr(m, kBase + 0xE7C6E80).c_str());
}

// ---- icon write test (mode "icontest"): the FIRST write into the game ----
// BC7 mode 6 block of one solid colour: 7 mode bits (0000001), R0 R1 G0 G1 B0 B1 A0 A1 (7 bits
// each), P0 P1, then 16 indices (index 0 has 3 bits). Endpoint = (c7 << 1) | p; all indices 0.
struct BitWriter {
  uint8_t b[16] = {};
  int pos = 0;
  void put(uint32_t v, int n) {
    for (int i = 0; i < n; ++i, ++pos)
      if (v >> i & 1) b[pos >> 3] |= uint8_t(1 << (pos & 7));
  }
};
void bc7Solid(uint8_t out[16], uint8_t r, uint8_t g, uint8_t bl, uint8_t a) {
  BitWriter w;
  w.put(1u << 6, 7);  // mode 6
  const uint8_t c[4] = {r, g, bl, a};
  for (int ch = 0; ch < 4; ++ch) {
    w.put(c[ch] >> 1, 7);
    w.put(c[ch] >> 1, 7);
  }
  w.put(c[0] & 1, 1);  // p-bits (low bit of the 8-bit values; close enough for a test)
  w.put(c[0] & 1, 1);
  w.put(0, 3);
  for (int i = 1; i < 16; ++i) w.put(0, 4);
  std::memcpy(out, w.b, 16);
}
void iconTest(sr::GameMemory& m, uint32_t stationHash) {
  uint64_t mgrG = 0, mgr = 0, tab = 0;
  uint16_t cnt = 0;
  if (!need("radio_mgr", mgrG) || !rd(m, kBase + mgrG, mgr) || !mgr) return;
  rd(m, mgr + 0x8, tab);
  rd(m, mgr + 0x10, cnt);
  uint64_t key = 0;
  for (uint16_t i = 0; tab && i < cnt && i < 64; ++i) {
    uint32_t h = 0;
    rd(m, tab + 0x18ull * i, h);
    if (h == stationHash) rd(m, tab + 0x18ull * i + 8, key);
  }
  if (!key) return L("icon test: station %08x has no icon key", stationHash);
  // key -> row -> slot (same emulation as the text dump)
  uint64_t bucket = 0, row = 0;
  uint16_t n = 0;
  rd(m, kBase + 0xE379C10 + (key & 0xFFF) * 8, bucket);
  rd(m, kBase + 0xE377C00 + (key & 0xFFF) * 2, n);
  for (uint16_t j = 0; bucket && j < n && j < 64 && !row; ++j) {
    uint64_t v = 0, pg = 0, pgp = 0;
    rd(m, bucket + 8ull * j, v);
    if ((v & ((1ull << 41) - 1)) != (key >> 23)) continue;
    rd(m, kBase + 0xE376C00 + ((v >> 41) & 0xFF) * 8, pg);
    if (pg) rd(m, pg, pgp);
    if (pgp) row = pgp + (v >> 49) * 8;
  }
  if (!row) return L("icon test: no row for key %016llx (open the radio wheel once first)", (unsigned long long)key);
  uint16_t slotIdx = 0;
  uint64_t slots = 0;
  rd(m, row + 6, slotIdx);
  rd(m, kBase + 0xE76F230, slots);
  const uint64_t slot = slots + (uint64_t(slotIdx) << 4);
  // Everything the write depends on, read again right before every write.
  struct State {
    uint64_t tex = 0, px = 0, vt = 0;
    uint32_t size = 0, bytes = 0;  // +0x08 tile size, +0x54 total bytes
    uint16_t tiles = 0;            // +0x0C tile count
    uint8_t use0 = 0, use2 = 0;
  };
  auto state = [&] {
    State st;
    uint8_t use[4] = {};
    rd(m, slot, st.tex);
    m.read(slot + 0xC, use, 4);
    st.use0 = use[0], st.use2 = use[2];
    if (st.tex) {
      rd(m, st.tex, st.vt);
      rd(m, st.tex + 0x8, st.size);
      rd(m, st.tex + 0xC, st.tiles);
      rd(m, st.tex + 0x54, st.bytes);
      rd(m, st.tex + 0x18, st.px);
    }
    return st;
  };
  const State s0 = state();
  L("icon test: station %08x key %016llx slot %u texture %#llx vtable %#llx size %#x pixels %#llx in use %u/%u", stationHash,
    (unsigned long long)key, slotIdx, (unsigned long long)s0.tex, (unsigned long long)(s0.vt - kBase), s0.size,
    (unsigned long long)s0.px, s0.use0, s0.use2);
  auto same = [&](const State& a) {
    return a.tex == s0.tex && a.px == s0.px && a.vt == s0.vt && a.size == s0.size && a.tiles == s0.tiles &&
           a.bytes == s0.bytes && a.use0 && a.use2;
  };
  L("icon test: %u tiles of %#x, %#x bytes", s0.tiles, s0.size, s0.bytes);
  // Only a 256x256 icon (16 tiles of 64x64 = 64 KB, both size fields agreeing) is written.
  if (!s0.tex || s0.vt != kBase + 0xA398C50 || s0.size != 0x1000 || s0.tiles != 16 || s0.bytes != 0x10000 || !s0.px ||
      !s0.use0 || !s0.use2)
    return L("icon test: not a 256x256 streamed icon in use: no write");
  const size_t N = s0.bytes;
  std::vector<uint8_t> orig(N);
  if (!m.read(s0.px, orig.data(), N)) return L("icon test: pixels unreadable: no write");
  if (FILE* f = std::fopen("/data/sr/icon-orig.bin", "wb")) std::fwrite(orig.data(), 1, N, f), std::fclose(f);
  // A whole-icon gradient (red = x, green = y over 64x64 blocks of 4x4 px), tiles of 16x16 blocks
  // placed row by row (order 0) or in Morton / Z order (order 1); blocks row by row inside a tile.
  auto pattern = [&](int order) {
    std::vector<uint8_t> pat(N);
    for (int t = 0; t < 16; ++t) {
      int tx, ty;
      if (order == 0) tx = t % 4, ty = t / 4;
      else tx = (t & 1) | ((t >> 1) & 2), ty = ((t >> 1) & 1) | ((t >> 2) & 2);
      for (int b = 0; b < 256; ++b) {
        const int bx = tx * 16 + b % 16, by = ty * 16 + b / 16;  // 0..63
        bc7Solid(&pat[size_t(t) * 4096 + size_t(b) * 16], uint8_t(bx * 4), uint8_t(by * 4), 0x40, 0xFF);
      }
    }
    return pat;
  };
  // The real thing: the last Spotify cover (128x128 RGBA saved by the radio payload), doubled to
  // 256x256 and BC7-encoded in the game's layout (src/art/bc7.cpp). Test pattern if there is none.
  std::vector<uint8_t> pat;
  {
    std::vector<uint8_t> c128(128 * 128 * 4);
    FILE* f = std::fopen("/data/spotify-radio/spotify-cover.rgba", "rb");
    const bool have = f && std::fread(c128.data(), 1, c128.size(), f) == c128.size();
    if (f) std::fclose(f);
    if (have) {
      std::vector<uint8_t> img(256 * 256 * 4);
      for (int y = 0; y < 256; ++y)
        for (int x = 0; x < 256; ++x) {  // bilinear 2x
          const float fx = (x + 0.5f) / 2 - 0.5f, fy = (y + 0.5f) / 2 - 0.5f;
          const int x0 = std::max(0, int(fx)), y0 = std::max(0, int(fy));
          const int x1 = std::min(127, x0 + 1), y1 = std::min(127, y0 + 1);
          const float ax = std::clamp(fx - x0, 0.f, 1.f), ay = std::clamp(fy - y0, 0.f, 1.f);
          for (int c = 0; c < 4; ++c) {
            auto P = [&](int xx, int yy) { return float(c128[(size_t(yy) * 128 + size_t(xx)) * 4 + size_t(c)]); };
            const float v = (P(x0, y0) * (1 - ax) + P(x1, y0) * ax) * (1 - ay) + (P(x0, y1) * (1 - ax) + P(x1, y1) * ax) * ay;
            img[(size_t(y) * 256 + size_t(x)) * 4 + size_t(c)] = uint8_t(std::clamp(v + 0.5f, 0.f, 255.f));
          }
        }
      pat = sr::bc7::encodeIcon(img.data());
      L("icon test: Spotify cover encoded (%zu bytes)", pat.size());
    } else {
      pat = pattern(0);
      L("icon test: no saved cover, using the test pattern");
    }
  }
  toast("Radio probe: open the radio wheel and look at AfroBank FM's icon: album cover (30 s)");
  int writes = 0, refused = 0;
  const double start = now();
  while (now() < start + 30 && !quit()) {
    if (!same(state())) {
      ++refused;
      usleep(100000);
      continue;
    }
    const bool ok = m.write(s0.px, pat.data(), N);
    if (!writes) L("icon test: first write %s", ok ? "ok" : "FAILED");
    if (!ok) break;
    ++writes;
    usleep(100000);
  }
  // Put the game's pixels back (only if it is still the same texture).
  const bool restored = same(state()) && m.write(s0.px, orig.data(), N);
  L("icon test: %d writes, %d skipped (slot changed), original %s", writes, refused, restored ? "restored" : "NOT restored (slot changed: the game reloads it)");
  toast("Radio probe: icon test done, the icon is back to normal");
}

// ---- ptrace helpers (debugger credentials, remote system calls) ----
pid_t gamePid() {
  int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
  size_t len = 0;
  sysctl(mib, 3, nullptr, &len, nullptr, 0);
  len += len / 4;
  std::vector<char> buf(len);
  if (sysctl(mib, 3, buf.data(), &len, nullptr, 0)) return -1;
  const auto* k0 = reinterpret_cast<const kinfo_proc*>(buf.data());
  const size_t stride = k0->ki_structsize > 0 ? size_t(k0->ki_structsize) : sizeof *k0;
  pid_t pid = -1;
  for (size_t o = 0; o + stride <= len; o += stride) {
    const auto* k = reinterpret_cast<const kinfo_proc*>(buf.data() + o);
    if (!std::strcmp(k->ki_comm, "eboot.bin")) pid = k->ki_pid;
  }
  return pid;
}
struct DebugCreds {  // debugger authid + all caps while alive
  pid_t me = getpid();
  uint64_t authid0 = 0;
  uint8_t caps0[16] = {};
  DebugCreds() {
    authid0 = kernel_get_ucred_authid(me);
    kernel_get_ucred_caps(me, caps0);
    uint8_t all[16];
    std::memset(all, 0xff, sizeof all);
    kernel_set_ucred_authid(me, 0x4800000000010003ull);
    kernel_set_ucred_caps(me, all);
  }
  ~DebugCreds() {
    kernel_set_ucred_authid(me, authid0);
    kernel_set_ucred_caps(me, caps0);
  }
};
struct Attached {  // the game stopped under ptrace while alive
  pid_t pid;
  bool ok = false;
  explicit Attached(pid_t p) : pid(p) {
    if (!ptrace(PT_ATTACH, pid, nullptr, 0)) {
      int st = 0;
      waitpid(pid, &st, 0);
      ok = true;
    }
  }
  ~Attached() {
    if (ok) ptrace(PT_DETACH, pid, reinterpret_cast<caddr_t>(1), 0);
  }
};
// A `syscall` instruction near the stopped thread's rip (libkernel), read through the kernel.
uint64_t syscallSite(sr::GameMemory& m, pid_t pid) {
  struct reg r {};
  if (ptrace(PT_GETREGS, pid, reinterpret_cast<caddr_t>(&r), 0)) return 0;
  uint8_t code[128] = {};
  if (!m.read(r.r_rip - 64, code, sizeof code)) return 0;
  for (int i = 62; i >= 0; --i)
    if (code[i] == 0x0F && code[i + 1] == 0x05) return r.r_rip - 64 + uint64_t(i);
  for (int i = 64; i < 126; ++i)
    if (code[i] == 0x0F && code[i + 1] == 0x05) return r.r_rip - 64 + uint64_t(i);
  return 0;
}
// One system call in the stopped game (registers saved and always restored). -1 + *err on error.
int64_t remoteSyscall(pid_t pid, uint64_t site, long num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                      uint64_t a5, uint64_t a6, int* err) {
  struct reg save {}, r {};
  *err = 0;
  if (ptrace(PT_GETREGS, pid, reinterpret_cast<caddr_t>(&save), 0)) return *err = errno, -1;
  r = save;
  r.r_rip = site;
  r.r_rax = uint64_t(num);
  r.r_rdi = a1, r.r_rsi = a2, r.r_rdx = a3, r.r_r10 = a4, r.r_rcx = a4, r.r_r8 = a5, r.r_r9 = a6;
  int64_t ret = -1;
  if (ptrace(PT_SETREGS, pid, reinterpret_cast<caddr_t>(&r), 0) || ptrace(PT_STEP, pid, reinterpret_cast<caddr_t>(1), 0)) {
    *err = errno;
  } else {
    int st = 0;
    waitpid(pid, &st, 0);
    struct reg out {};
    ptrace(PT_GETREGS, pid, reinterpret_cast<caddr_t>(&out), 0);
    if (out.r_rflags & 1) *err = int(out.r_rax);
    else ret = int64_t(out.r_rax);
  }
  ptrace(PT_SETREGS, pid, reinterpret_cast<caddr_t>(&save), 0);
  return ret;
}

// ---- pass-through hook (mode "hooktest"): our code runs in the game for the first time ----
// Block layout: +0x000 stub, +0x100 u64 all calls, +0x108 u64 calls for station 52, +0x110 u64 old slot 0.
//   lock inc qword [rip+0xF8] ; cmp word [rdi+0x34], 0x34 ; jne +8 ; lock inc qword [rip+0xF0] ; jmp [rip+0xF2]
// A pure tail jump: arguments, stack and the callee's return path are untouched.
void hookTest(sr::GameMemory& m) {
  static const uint8_t kStub[30] = {0xF0, 0x48, 0xFF, 0x05, 0xF8, 0x00, 0x00, 0x00, 0x66, 0x81,
                                    0x7F, 0x34, 0x34, 0x00, 0x75, 0x08, 0xF0, 0x48, 0xFF, 0x05,
                                    0xF0, 0x00, 0x00, 0x00, 0xFF, 0x25, 0xF2, 0x00, 0x00, 0x00};
  uint64_t vt = 0, gen = 0;
  if (!need("wave_player_vtable", vt) || !need("wave_player_generate", gen)) return;
  const uint64_t slotVa = kBase + vt;
  const pid_t pid = gamePid();
  if (pid <= 0) return L("hooktest: no eboot.bin");
  DebugCreds creds;
  const uint64_t size = 0x4000;
  uint64_t block = 0, site = 0, old = 0;
  {
    Attached at(pid);
    if (!at.ok) return L("hooktest: attach FAILED: errno %d", errno);
    site = syscallSite(m, pid);
    int err = 0;
    const int64_t a = site ? remoteSyscall(pid, site, 477, 0, size, 3, 0x1002, uint64_t(-1), 0, &err) : -1;
    if (a <= 0) return L("hooktest: mmap FAILED (site %#llx, errno %d)", (unsigned long long)site, err);
    block = uint64_t(a);
  }
  rd(m, slotVa, old);
  const bool oldOk = old == kBase + gen || (old >= kBase + 0x8F692DC && old < kBase + 0x10000000);
  L("hooktest: block %#llx; slot 0 holds %#llx (%s)", (unsigned long long)block, (unsigned long long)old,
    old == kBase + gen ? "GenerateFrame" : oldOk ? "another mod's hook: chained" : "UNEXPECTED");
  if (!oldOk) return;
  std::vector<uint8_t> img(0x118, 0xCC);
  std::memcpy(img.data(), kStub, sizeof kStub);
  std::memset(&img[0x100], 0, 16);
  std::memcpy(&img[0x110], &old, 8);
  std::vector<uint8_t> back(img.size());
  const int ps = kernel_set_vmem_protection(pid, intptr_t(block), size, 5 /* R+X */ | 2 /* W for our counters */);
  if (ps || !m.write(block, img.data(), img.size()) || !m.read(block, back.data(), back.size()) || back != img)
    return L("hooktest: block setup FAILED (prot %d): not installed", ps);
  // Install: one 8-byte pointer, written with every game thread stopped.
  {
    Attached at(pid);
    if (!at.ok) return L("hooktest: attach for install FAILED");
    const bool w = m.write(slotVa, &block, 8);
    uint64_t now8 = 0;
    rd(m, slotVa, now8);
    L("hooktest: installed %s (slot 0 now %#llx)", w && now8 == block ? "OK" : "FAILED", (unsigned long long)now8);
    if (now8 != block) {
      m.write(slotVa, &old, 8);
      return;
    }
  }
  toast("Radio probe: hook test running (15 s): stay in a car with the radio on");
  uint64_t lastAll = 0;
  for (int i = 0; i < 15 && !quit(); ++i) {
    sleepS(1);
    uint64_t c[2] = {};
    m.read(block + 0x100, c, 16);
    L("hooktest: t=%2ds calls %llu (+%llu/s), station 52 calls %llu", i + 1, (unsigned long long)c[0],
      (unsigned long long)(c[0] - lastAll), (unsigned long long)c[1]);
    lastAll = c[0];
  }
  // Uninstall: the old pointer back, again with the game stopped.
  {
    Attached at(pid);
    const bool w = at.ok && m.write(slotVa, &old, 8);
    uint64_t now8 = 0;
    rd(m, slotVa, now8);
    L("hooktest: uninstalled %s (slot 0 back to %#llx)", w && now8 == old ? "OK" : "FAILED", (unsigned long long)now8);
  }
  // A thread may have been inside the stub when it was removed: give it time before freeing.
  sleepS(3);
  {
    Attached at(pid);
    int err = 0;
    const int64_t u = at.ok ? remoteSyscall(pid, syscallSite(m, pid), 73, block, size, 0, 0, 0, 0, &err) : -1;
    L("hooktest: block freed %s (errno %d)", u == 0 ? "OK" : "FAILED", err);
  }
  toast("Radio probe: hook test done");
}

// ---- the mixer (mode "mixtest"): our audio through our own hook ----
// Block (256 KB): +0 mixer.c image, +0x1000 state (struct St in mixer.c), +0x2000 float block,
// +0x4000 ring of 16384 s16 stereo frames. A 440 Hz tone for 15 s on station 52.
void mixTest(sr::GameMemory& m) {
  uint64_t vt = 0, gen = 0, mixG = 0, pool = 0, engG = 0, tickOff = 0;
  if (!need("wave_player_vtable", vt) || !need("wave_player_generate", gen) || !need("mixer", mixG) ||
      !need("mixer.pool", pool) || !need("audio_engine", engG) || !need("audio_engine.tick", tickOff))
    return;
  const uint64_t slotVa = kBase + vt;
  const pid_t pid = gamePid();
  if (pid <= 0) return L("mixtest: no eboot.bin");
  DebugCreds creds;
  const uint64_t size = 0x40000, kState = 0x1000, kRing = 0x4000, kRingFrames = 16384;
  uint64_t block = 0, old = 0;
  {
    Attached at(pid);
    if (!at.ok) return L("mixtest: attach FAILED: errno %d", errno);
    int err = 0;
    const uint64_t site = syscallSite(m, pid);
    const int64_t a = site ? remoteSyscall(pid, site, 477, 0, size, 3, 0x1002, uint64_t(-1), 0, &err) : -1;
    if (a <= 0) return L("mixtest: mmap FAILED (errno %d)", err);
    block = uint64_t(a);
  }
  rd(m, slotVa, old);
  const bool oldOk = old == kBase + gen || (old >= kBase + 0x8F692DC && old < kBase + 0x10000000);
  L("mixtest: block %#llx; slot 0 holds %#llx (%s)", (unsigned long long)block, (unsigned long long)old,
    old == kBase + gen ? "GenerateFrame" : oldOk ? "another mod's hook: chained" : "UNEXPECTED");
  if (!oldOk) return;
  if (kernel_set_vmem_protection(pid, intptr_t(block), size, 7)) return L("mixtest: protection FAILED");
  struct St {
    uint64_t old, mixer, engine;
    uint32_t poolOff, tickOff, target, wpos, rpos, lastTick;
    float gain;
    uint32_t calls, hits, ticks, under, enabled;
  } st{};
  static_assert(offsetof(St, gain) == 0x30 && offsetof(St, enabled) == 0x44, "layout = mixer.c");
  st.old = old, st.mixer = kBase + mixG, st.engine = kBase + engG;
  st.poolOff = uint32_t(pool), st.tickOff = uint32_t(tickOff), st.target = 52;
  st.gain = 0.5f / 32768.0f;  // half scale: a clear but not loud tone
  st.enabled = 1;
  // prime the ring with 0.15 s of tone, then the image, then the state (code last-but-one,
  // nothing runs until the slot points at it)
  std::vector<int16_t> tone(2 * kRingFrames);
  double phase = 0;
  uint32_t wpos = 0;
  auto make = [&](uint32_t n) {  // n frames of 440 Hz at the ring position wpos
    for (uint32_t i = 0; i < n; ++i) {
      const int16_t v = int16_t(std::lrint(std::sin(phase) * 16000.0));
      phase += 2.0 * M_PI * 440.0 / 48000.0;
      if (phase > 2.0 * M_PI) phase -= 2.0 * M_PI;
      const uint32_t k = ((wpos + i) & (kRingFrames - 1)) * 2;
      tone[k] = v, tone[k + 1] = v;
    }
  };
  auto push = [&](uint32_t n) {  // write frames [wpos, wpos+n) of `tone` into the game ring
    for (uint32_t i = 0; i < n;) {
      const uint32_t at0 = (wpos + i) & (kRingFrames - 1), run = std::min<uint32_t>(n - i, uint32_t(kRingFrames) - at0);
      m.write(block + kRing + uint64_t(at0) * 4, &tone[size_t(at0) * 2], size_t(run) * 4);
      i += run;
    }
    wpos += n;
    m.write(block + kState + offsetof(St, wpos), &wpos, 4);
  };
  make(7200);
  {
    std::vector<uint8_t> img(sizeof kMixer);
    std::memcpy(img.data(), kMixer, sizeof kMixer);
    std::vector<uint8_t> back(img.size());
    if (!m.write(block, img.data(), img.size()) || !m.read(block, back.data(), back.size()) || back != img)
      return L("mixtest: code write FAILED: not installed");
    for (uint32_t i = 0; i < 7200;) {
      const uint32_t run = std::min<uint32_t>(7200 - i, 4096);
      m.write(block + kRing + uint64_t(i) * 4, &tone[size_t(i) * 2], size_t(run) * 4);
      i += run;
    }
    st.wpos = wpos = 7200;
    if (!m.write(block + kState, &st, sizeof st)) return L("mixtest: state write FAILED");
  }
  {
    Attached at(pid);
    if (!at.ok) return L("mixtest: attach for install FAILED");
    m.write(slotVa, &block, 8);
    uint64_t now8 = 0;
    rd(m, slotVa, now8);
    L("mixtest: installed %s", now8 == block ? "OK" : "FAILED");
    if (now8 != block) {
      m.write(slotVa, &old, 8);
      return;
    }
  }
  toast("Radio probe: mixer test (15 s): Custom should play a 440 Hz tone");
  const double end = now() + 15;
  double nextLog = now() + 1;
  while (now() < end && !quit()) {
    uint32_t rpos = 0;
    rd(m, block + kState + offsetof(St, rpos), rpos);
    const uint32_t ahead = wpos - rpos;
    if (ahead < 7200) {  // keep ~0.15 s queued
      const uint32_t n = 7200 - ahead;
      make(n);
      push(n);
    }
    if (now() >= nextLog) {
      nextLog += 1;
      St cur{};
      m.read(block + kState, &cur, sizeof cur);
      L("mixtest: calls %u hits %u ticks %u under %u rpos %u wpos %u", cur.calls, cur.hits, cur.ticks, cur.under,
        cur.rpos, wpos);
    }
    usleep(20000);
  }
  {
    Attached at(pid);
    const bool w = at.ok && m.write(slotVa, &old, 8);
    uint64_t now8 = 0;
    rd(m, slotVa, now8);
    L("mixtest: uninstalled %s (slot 0 back to %#llx)", w && now8 == old ? "OK" : "FAILED", (unsigned long long)now8);
  }
  sleepS(3);
  {
    Attached at(pid);
    int err = 0;
    const int64_t u = at.ok ? remoteSyscall(pid, syscallSite(m, pid), 73, block, size, 0, 0, 0, 0, &err) : -1;
    L("mixtest: block freed %s (errno %d)", u == 0 ? "OK" : "FAILED", err);
  }
  toast("Radio probe: mixer test done");
}

bool countdown(int delay, const char* what);
int probeDelay();

// Text objects {vtable, const char*} for a hash, through every live text store (as textDump).
std::vector<uint64_t> textObjects(sr::GameMemory& m, uint32_t hash) {
  std::vector<uint64_t> out;
  uint64_t sc = 0, sb = 0, sp = 0, ss = 0;
  if (!need("text_store.count", sc) || !need("text_store.bitmap", sb) || !need("text_store.pool", sp) ||
      !need("text_store.stride", ss))
    return out;
  uint32_t count = 0, stride = 0;
  uint64_t bitmap = 0, pool = 0;
  rd(m, kBase + sc, count), rd(m, kBase + sb, bitmap), rd(m, kBase + sp, pool), rd(m, kBase + ss, stride);
  if (!count || count >= 0x400000 || !bitmap || !pool || !stride || stride >= 0x1000) return out;
  std::vector<uint8_t> bits((count + 7) / 8);
  m.read(bitmap, bits.data(), bits.size());
  for (uint32_t idx = 0; idx < count; ++idx) {
    if (!(bits[idx >> 3] >> (idx & 7) & 1)) continue;
    uint64_t store = 0, table = 0, groupsPtr = 0;
    uint32_t gcount = 0;
    if (!rd(m, pool + uint64_t(idx) * stride, store) || !store || !rd(m, store, table) || !table || !rd(m, table, gcount) ||
        !gcount || (gcount & (gcount - 1)) || !rd(m, table + 8, groupsPtr) || !groupsPtr)
      continue;
    const uint8_t h7 = hash & 0x7F;
    uint32_t g = (hash >> 7) & (gcount - 1);
    for (uint32_t probe = 0; probe < gcount; ++probe, g = (g + 1) & (gcount - 1)) {
      uint8_t grp[0x110];
      if (!m.read(groupsPtr + uint64_t(g) * 0x110, grp, sizeof grp)) break;
      bool empty = false, done = false;
      for (int i = 0; i < 16; ++i) {
        if (grp[i] & 0x80) empty = true;
        uint32_t key;
        std::memcpy(&key, grp + 0x10 + i * 16, 4);
        if (grp[i] != h7 || key != hash) continue;
        uint64_t obj = 0;
        std::memcpy(&obj, grp + 0x10 + i * 16 + 8, 8);
        if (obj) out.push_back(obj);
        done = true;
      }
      if (done || empty) break;
    }
  }
  return out;
}

void bootMap(sr::GameMemory& m);

// ---- where does the wheel's "now playing" line come from? (mode "findtext", read only) ----
// /data/sr/probe-arg.txt: one search string per line (case-insensitive substring). Walks every
// text in every live text store, prints matches (hash, object, string), then looks for those
// hashes (as u32) in the hidden station, its asset, the radio manager, and the objects those
// point to one level down.
void findText(sr::GameMemory& m) {
  std::vector<std::string> needles;
  if (FILE* f = std::fopen("/data/sr/probe-arg.txt", "r")) {
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
      line[std::strcspn(line, "\r\n")] = 0;
      std::string s(line);
      for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
      if (!s.empty()) needles.push_back(s);
    }
    std::fclose(f);
  }
  if (needles.empty()) return L("findtext: no search strings in /data/sr/probe-arg.txt");
  uint64_t sc = 0, sb = 0, sp = 0, ss = 0;
  if (!need("text_store.count", sc) || !need("text_store.bitmap", sb) || !need("text_store.pool", sp) ||
      !need("text_store.stride", ss))
    return;
  uint32_t count = 0, stride = 0;
  uint64_t bitmap = 0, pool = 0;
  rd(m, kBase + sc, count), rd(m, kBase + sb, bitmap), rd(m, kBase + sp, pool), rd(m, kBase + ss, stride);
  if (!count || count >= 0x400000 || !bitmap || !pool || !stride || stride >= 0x1000) return L("findtext: text stores not plausible");
  std::vector<uint8_t> bits((count + 7) / 8);
  m.read(bitmap, bits.data(), bits.size());
  std::vector<uint32_t> found;
  size_t texts = 0;
  const double t0 = now();
  for (uint32_t idx = 0; idx < count && !quit(); ++idx) {
    if (!(bits[idx >> 3] >> (idx & 7) & 1)) continue;
    uint64_t store = 0, table = 0, groupsPtr = 0;
    uint32_t gcount = 0;
    if (!rd(m, pool + uint64_t(idx) * stride, store) || !store || !rd(m, store, table) || !table || !rd(m, table, gcount) ||
        !gcount || gcount > 4096 || (gcount & (gcount - 1)) || !rd(m, table + 8, groupsPtr) || !groupsPtr)
      continue;
    std::vector<uint8_t> grps(size_t(gcount) * 0x110);
    if (!m.read(groupsPtr, grps.data(), grps.size())) continue;
    for (uint32_t g = 0; g < gcount; ++g) {
      const uint8_t* grp = grps.data() + size_t(g) * 0x110;
      for (int i = 0; i < 16; ++i) {
        if (grp[i] & 0x80) continue;  // empty / deleted
        uint32_t key;
        uint64_t obj;
        std::memcpy(&key, grp + 0x10 + i * 16, 4);
        std::memcpy(&obj, grp + 0x10 + i * 16 + 8, 8);
        uint64_t sptr = 0;
        if (!obj || !rd(m, obj + 8, sptr) || !sptr) continue;
        char s[160] = {};
        if (!m.read(sptr, s, sizeof s - 1)) continue;
        ++texts;
        std::string low(s);
        for (auto& c : low) c = char(std::tolower(static_cast<unsigned char>(c)));
        for (const auto& n : needles)
          if (low.find(n) != std::string::npos) {
            L("findtext: \"%s\" in store %u: hash %08x object %#llx", s, idx, key, (unsigned long long)obj);
            found.push_back(key);
            break;
          }
      }
    }
  }
  L("findtext: %zu texts searched in %.1f s, %zu match(es)", texts, now() - t0, found.size());
  if (found.empty()) return;
  // where are those hashes referenced?
  uint64_t mgrG = 0, oCount = 0, oList = 0, oAsset = 0, mgr = 0;
  if (!need("radio_mgr", mgrG) || !need("radio_mgr.count", oCount) || !need("radio_mgr.list", oList) ||
      !need("station.asset", oAsset) || !rd(m, kBase + mgrG, mgr) || !mgr)
    return;
  uint32_t n = 0;
  rd(m, mgr + oCount, n);
  uint64_t st = 0, asset = 0;
  for (uint32_t i = 0; i < n && i < 512 && !st; ++i) {
    uint64_t s = 0, a = 0;
    uint32_t h = 0;
    if (rd(m, mgr + oList + 8u * i, s) && s && rd(m, s + oAsset, a) && a && rd(m, a + 8, h) && h == 0xFD094486u) st = s, asset = a;
  }
  struct Region {
    std::string name;
    uint64_t va;
    size_t size;
  };
  std::vector<Region> regs = {{"station", st, 0x800}, {"asset", asset, 0x200}, {"radio_mgr", mgr, 0x1200}};
  // one level down: 8-aligned pointers in the station that look like heap objects
  {
    std::vector<uint64_t> q(0x800 / 8);
    if (st && m.read(st, q.data(), 0x800))
      for (size_t i = 0; i < q.size(); ++i)
        if (q[i] >= 0x1000000000ull && q[i] < 0x2000000000ull && regs.size() < 64) {
          char nm[32];
          std::snprintf(nm, sizeof nm, "[station+%#zx]", i * 8);
          regs.push_back({nm, q[i], 0x200});
        }
  }
  for (const auto& r : regs) {
    if (!r.va) continue;
    std::vector<uint32_t> w(r.size / 4);
    if (!m.read(r.va, w.data(), r.size)) continue;
    for (size_t i = 0; i < w.size(); ++i)
      for (uint32_t h : found)
        if (w[i] == h) L("findtext: hash %08x at %s+%#zx (%#llx)", h, r.name.c_str(), i * 4, (unsigned long long)(r.va + i * 4));
  }
  L("findtext: searched the station %#llx, its asset, radio_mgr and %zu objects one level down", (unsigned long long)st,
    regs.size() - 3);
}

// ---- the now-playing hashes in the eboot's data (mode "findhash", read only) ----
// probe-arg.txt line 1: a text store index; lines 2..: search strings. Looks the strings up in
// that one store (seconds, not minutes), then scans the eboot's data+bss (0xA3F0000..bss end)
// for the matching hashes as u32 and prints every hit (module-relative).
void findHash(sr::GameMemory& m) {
  std::vector<std::string> args;
  if (FILE* f = std::fopen("/data/sr/probe-arg.txt", "r")) {
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
      line[std::strcspn(line, "\r\n")] = 0;
      if (line[0]) args.push_back(line);
    }
    std::fclose(f);
  }
  if (args.size() < 2) return L("findhash: probe-arg.txt needs a store index, then search strings");
  const uint32_t want = uint32_t(std::strtoul(args[0].c_str(), nullptr, 0));
  uint64_t sp = 0, ss = 0, bssEnd = 0;
  if (!need("text_store.pool", sp) || !need("text_store.stride", ss) || !need("image.bss_end", bssEnd)) return;
  uint64_t pool = 0, store = 0, table = 0, groupsPtr = 0;
  uint32_t stride = 0, gcount = 0;
  rd(m, kBase + sp, pool), rd(m, kBase + ss, stride);
  if (!pool || !stride || !rd(m, pool + uint64_t(want) * stride, store) || !store || !rd(m, store, table) || !table ||
      !rd(m, table, gcount) || !gcount || gcount > 4096 || !rd(m, table + 8, groupsPtr))
    return L("findhash: store %u not readable", want);
  std::vector<uint8_t> grps(size_t(gcount) * 0x110);
  m.read(groupsPtr, grps.data(), grps.size());
  std::vector<std::pair<uint32_t, std::string>> found;
  size_t texts = 0;
  for (uint32_t g = 0; g < gcount; ++g)
    for (int i = 0; i < 16; ++i) {
      const uint8_t* grp = grps.data() + size_t(g) * 0x110;
      if (grp[i] & 0x80) continue;
      uint32_t key;
      uint64_t obj, sptr = 0;
      std::memcpy(&key, grp + 0x10 + i * 16, 4);
      std::memcpy(&obj, grp + 0x10 + i * 16 + 8, 8);
      char s[160] = {};
      if (!obj || !rd(m, obj + 8, sptr) || !sptr || !m.read(sptr, s, sizeof s - 1)) continue;
      ++texts;
      std::string low(s);
      for (auto& c : low) c = char(std::tolower(static_cast<unsigned char>(c)));
      for (size_t a = 1; a < args.size(); ++a) {
        std::string n = args[a];
        for (auto& c : n) c = char(std::tolower(static_cast<unsigned char>(c)));
        if (low.find(n) != std::string::npos) {
          L("findhash: \"%s\": hash %08x", s, key);
          found.push_back({key, s});
          break;
        }
      }
    }
  L("findhash: store %u: %zu texts, %zu match(es)", want, texts, found.size());
  if (found.empty()) return;
  const uint64_t lo = 0xA3F0000, hi = bssEnd;
  std::vector<uint32_t> w(0x10000 / 4);
  int hits = 0;
  const double t0 = now();
  for (uint64_t a = lo; a < hi && hits < 200 && !quit(); a += 0x10000) {
    const size_t n = size_t(std::min<uint64_t>(0x10000, hi - a));
    if (!m.read(kBase + a, w.data(), n)) continue;
    for (size_t i = 0; i < n / 4; ++i)
      for (const auto& f : found)
        if (w[i] == f.first) {
          L("findhash: %08x (%s) at %#llx", f.first, f.second.c_str(), (unsigned long long)(a + i * 4));
          ++hits;
        }
  }
  L("findhash: data+bss %#llx..%#llx scanned in %.1f s: %d hit(s)", (unsigned long long)lo, (unsigned long long)hi, now() - t0, hits);
}

// ---- the now-playing hashes on the heap (mode "heapscan", read only) ----
// probe-arg.txt: hash values (hex), one per line. Reads the game's memory map (KERN_PROC_VMMAP),
// scans readable+writable regions up to 1 GB each for those u32 values, logs every hit with
// the region. Saves the hit addresses to /data/sr/heap-hits.txt; mode "heapcheck" rereads them.
void heapScan(sr::GameMemory& m, bool recheck) {
  const int pid = m.pid();
  if (recheck) {
    FILE* f = std::fopen("/data/sr/heap-hits.txt", "r");
    if (!f) return L("heapcheck: no /data/sr/heap-hits.txt");
    unsigned long long a = 0;
    unsigned h = 0;
    bool first = true;
    while (std::fscanf(f, "%llx %x", &a, &h) == 2) {
      if (first) hexdump(m, "around", (uint64_t(a) & ~0xFull) - 0x80, 0x140), first = false;
      uint32_t v = 0;
      const bool ok = rd(m, uint64_t(a), v);
      L("heapcheck: %#llx was %08x now %s%08x%s", a, h, ok ? "" : "(unreadable) ", v, v != h ? "  CHANGED" : "");
    }
    std::fclose(f);
    return;
  }
  std::vector<uint32_t> hs;
  if (FILE* f = std::fopen("/data/sr/probe-arg.txt", "r")) {
    unsigned h = 0;
    while (std::fscanf(f, "%x", &h) == 1) hs.push_back(h);
    std::fclose(f);
  }
  if (hs.empty()) return L("heapscan: no hashes in probe-arg.txt");
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
  size_t sz = 0;
  if (sysctl(mib, 4, nullptr, &sz, nullptr, 0) || !sz) return L("heapscan: vmmap size failed (errno %d)", errno);
  sz += sz / 4;
  std::vector<uint8_t> mb(sz);
  if (sysctl(mib, 4, mb.data(), &sz, nullptr, 0)) return L("heapscan: vmmap read failed (errno %d)", errno);
  struct R {
    uint64_t s, e;
    int prot;
  };
  std::vector<R> regs;
  uint64_t total = 0;
  for (size_t o = 0; o + sizeof(kinfo_vmentry) <= sz;) {
    const auto* e = reinterpret_cast<const kinfo_vmentry*>(mb.data() + o);
    if (e->kve_structsize <= 0) break;
    o += size_t(e->kve_structsize);
    const uint64_t s = e->kve_start, en = e->kve_end;
    if ((e->kve_protection & 3) != 3 || en <= s || en - s > (1ull << 30)) continue;
    regs.push_back({s, en, e->kve_protection});
    total += en - s;
  }
  L("heapscan: %zu RW regions, %.1f MB to scan for %zu hash(es)", regs.size(), double(total) / 1048576.0, hs.size());
  FILE* out = std::fopen("/data/sr/heap-hits.txt", "w");
  std::vector<uint32_t> w(0x10000 / 4);
  int hits = 0;
  uint64_t done = 0;
  const double t0 = now();
  double nextLog = t0 + 10;
  for (const auto& r : regs) {
    for (uint64_t a = r.s; a < r.e && hits < 400 && !quit(); a += 0x10000) {
      const size_t n = size_t(std::min<uint64_t>(0x10000, r.e - a));
      done += n;
      if (!m.read(a, w.data(), n)) continue;
      for (size_t i = 0; i < n / 4; ++i)
        for (uint32_t h : hs)
          if (w[i] == h) {
            L("heapscan: %08x at %#llx (region %#llx..%#llx prot %d)", h, (unsigned long long)(a + i * 4),
              (unsigned long long)r.s, (unsigned long long)r.e, r.prot);
            if (out) std::fprintf(out, "%llx %x\n", (unsigned long long)(a + i * 4), h);
            ++hits;
          }
      if (now() > nextLog) {
        nextLog += 10;
        L("heapscan: %.0f%% (%d hits)", 100.0 * double(done) / double(total), hits);
      }
    }
  }
  if (out) std::fclose(out);
  L("heapscan: done in %.1f s, %d hit(s) (saved to heap-hits.txt)", now() - t0, hits);
}

// ---- peek (mode "peek", read only): probe-arg.txt lines "ADDR [BYTES]" (hex), hexdumped; with
// "find HASH" lines, the dumped ranges are also searched for that u32 ----
void peek(sr::GameMemory& m) {
  FILE* f = std::fopen("/data/sr/probe-arg.txt", "r");
  if (!f) return L("peek: no probe-arg.txt");
  std::vector<std::pair<uint64_t, size_t>> rs;
  std::vector<uint32_t> finds;
  char line[128];
  while (std::fgets(line, sizeof line, f)) {
    unsigned long long a = 0, n = 0x100;
    unsigned h = 0;
    if (std::sscanf(line, "find %x", &h) == 1) finds.push_back(h);
    else if (std::sscanf(line, "%llx %llx", &a, &n) >= 1 && a) rs.push_back({a, size_t(std::min<unsigned long long>(n, 0x1000))});
  }
  std::fclose(f);
  for (const auto& r : rs) {
    char nm[48];
    std::snprintf(nm, sizeof nm, "%#llx", (unsigned long long)r.first);
    hexdump(m, nm, r.first, (r.second + 7) & ~size_t(7));
    std::vector<uint32_t> w(r.second / 4);
    if (m.read(r.first, w.data(), w.size() * 4))
      for (size_t i = 0; i < w.size(); ++i)
        for (uint32_t h : finds)
          if (w[i] == h) L("peek: %08x at %#llx", h, (unsigned long long)(r.first + i * 4));
  }
}

// ---- the hidden station's stream list (mode "streams", read only) ----
// "Current track of a station" (game 0x1B482B0) walks station+0x14 (u32 count) / +0x18 (array)
// from the end for a stream with ([s+0x90] & 0x1F) == 1 and a playing state at +0x54. Dumps each
// stream's fields and searches its first 0x800 bytes (and objects it points to) for the hashes
// in probe-arg.txt (hex, e.g. the now-playing title/artist).
void streams(sr::GameMemory& m) {
  std::vector<uint32_t> hs;
  if (FILE* f = std::fopen("/data/sr/probe-arg.txt", "r")) {
    unsigned h = 0;
    while (std::fscanf(f, "%x", &h) == 1) hs.push_back(h);
    std::fclose(f);
  }
  uint64_t mgrG = 0, oCount = 0, oList = 0, oAsset = 0, mgr = 0;
  if (!need("radio_mgr", mgrG) || !need("radio_mgr.count", oCount) || !need("radio_mgr.list", oList) ||
      !need("station.asset", oAsset) || !rd(m, kBase + mgrG, mgr) || !mgr)
    return;
  uint32_t n = 0;
  rd(m, mgr + oCount, n);
  uint64_t st = 0;
  for (uint32_t i = 0; i < n && i < 512 && !st; ++i) {
    uint64_t s = 0, a = 0;
    uint32_t h = 0;
    if (rd(m, mgr + oList + 8u * i, s) && s && rd(m, s + oAsset, a) && a && rd(m, a + 8, h) && h == 0xFD094486u) st = s;
  }
  if (!st) return L("streams: hidden station not found");
  uint32_t cnt = 0;
  uint64_t arr = 0, tuned = 0;
  rd(m, st + 0x14, cnt), rd(m, st + 0x18, arr), rd(m, mgr + 0xF68, tuned);
  L("streams: station %#llx (tuned: %s): %u stream(s) at %#llx", (unsigned long long)st, tuned == st ? "yes" : "no", cnt,
    (unsigned long long)arr);
  for (uint32_t i = 0; i < cnt && i < 32; ++i) {
    uint64_t s = 0;
    uint32_t type = 0, state = 0;
    uint16_t id = 0;
    if (!rd(m, arr + 8u * i, s) || !s) continue;
    rd(m, s + 0x90, type), rd(m, s + 0x54, state), rd(m, s + 0x50, id);
    L("  stream %u %#llx: type %#x (&0x1f = %u) state %u id %u", i, (unsigned long long)s, type, type & 0x1F, state, id);
    std::vector<uint64_t> q(0x800 / 8);
    if (!m.read(s, q.data(), 0x800)) continue;
    const uint32_t* w = reinterpret_cast<const uint32_t*>(q.data());
    for (size_t k = 0; k < 0x800 / 4; ++k)
      for (uint32_t h : hs)
        if (w[k] == h) L("    hash %08x at stream+%#zx", h, k * 4);
    for (size_t k = 0; k < q.size(); ++k) {  // one level down
      if (q[k] < 0x1000000000ull || q[k] >= 0x10000000000ull) continue;
      std::vector<uint32_t> w2(0x200 / 4);
      if (!m.read(q[k], w2.data(), 0x200)) continue;
      for (size_t j = 0; j < w2.size(); ++j)
        for (uint32_t h : hs)
          if (w2[j] == h) L("    hash %08x at [stream+%#zx]+%#zx (%#llx)", h, k * 8, j * 4, (unsigned long long)(q[k] + j * 4));
    }
  }
}

// ---- "no track" for the hidden station (mode "notrack"; src/game/no_track.*) ----
// probe-arg.txt: "check" (read only: entry bytes, stub, counters), "test" (install, watch the
// counters for 60 s, remove), "keep" (install and leave it), "remove".
void noTrack(sr::GameMemory& m) {
  char arg[16] = "check";
  if (FILE* f = std::fopen("/data/sr/probe-arg.txt", "r")) {
    if (std::fscanf(f, "%15s", arg) != 1) std::strcpy(arg, "check");
    std::fclose(f);
  }
  const int pid = m.pid();
  const uint64_t B = kBase + 0xE880000, kStub = B + 0x38000;
  uint64_t fnRva = 0, mgrG = 0, oCount = 0, oList = 0, oAsset = 0, mgr = 0;
  if (!need("station_current_track", fnRva) || !need("radio_mgr", mgrG) || !need("radio_mgr.count", oCount) ||
      !need("radio_mgr.list", oList) || !need("station.asset", oAsset) || !rd(m, kBase + mgrG, mgr) || !mgr)
    return;
  const uint64_t fn = kBase + fnRva;
  uint32_t n = 0;
  rd(m, mgr + oCount, n);
  uint64_t st = 0;
  for (uint32_t i = 0; i < n && i < 512 && !st; ++i) {
    uint64_t s = 0, a = 0;
    uint32_t h = 0;
    if (rd(m, mgr + oList + 8u * i, s) && s && rd(m, s + oAsset, a) && a && rd(m, a + 8, h) && h == 0xFD094486u) st = s;
  }
  const int prot = kernel_get_vmem_protection(pid, intptr_t(B), 0x1000);
  uint8_t e8[8] = {};
  const bool er = m.read(fn, e8, 8);
  sr::NoTrackHook h(m, fn, kStub);
  static const char* const kEntry[] = {"original", "OURS", "FOREIGN (another hook)", "unreadable"};
  L("notrack: function %#llx entry %s %02x %02x %02x %02x %02x %02x %02x %02x = %s; station %#llx; block prot %d",
    (unsigned long long)fn, er ? "" : "(read failed)", e8[0], e8[1], e8[2], e8[3], e8[4], e8[5], e8[6], e8[7],
    kEntry[int(h.entry())], (unsigned long long)st, prot);
  sr::NoTrackHook::Stats s;
  if (prot == 7 && h.stats(s)) L("notrack: stub counters: calls %llu, null answers %llu, table %u", (unsigned long long)s.calls,
                                 (unsigned long long)s.nulls, s.count);
  if (!std::strcmp(arg, "check")) return;
  if (!std::strcmp(arg, "remove")) {
    std::string why;
    return L("notrack: remove %s %s", h.remove(&why) ? "ok" : "FAILED:", why.c_str());
  }
  if (!st || prot != 7) return L("notrack: no hidden station or no block in this session: nothing done");
  if (!countdown(probeDelay(), "no-track hook (open the wheel on Thrillbilly)")) return;
  std::string why;
  const double t0 = now();
  if (!h.install({st}, &why)) return L("notrack: install FAILED: %s", why.c_str()), toast("Radio probe: no-track install failed");
  L("notrack: installed in %.1f ms (entry now %s)", (now() - t0) * 1000.0, kEntry[int(h.entry())]);
  toast("Radio probe: no-track hook on. Is the line under the station name empty?");
  for (int t = 0; t < 60 && !quit(); t += 5) {
    sleepS(5);
    if (h.stats(s)) L("notrack: t=%2ds calls %llu, null answers %llu", t + 5, (unsigned long long)s.calls, (unsigned long long)s.nulls);
  }
  if (!std::strcmp(arg, "keep")) return L("notrack: left installed (keep)");
  L("notrack: remove %s %s", h.remove(&why) ? "ok" : "FAILED:", why.c_str());
  toast("Radio probe: no-track hook removed (the song line should come back)");
}

// ---- which module holds an address? (mode "vmwhere", read only: only the kernel's map) ----
// probe-arg.txt: one address (hex). Logs the game's map entries within 64 MB below / 16 MB above
// it, with protection and path, and the one that contains it.
void vmWhere(sr::GameMemory& m) {
  unsigned long long t = 0;
  if (FILE* f = std::fopen("/data/sr/probe-arg.txt", "r")) {
    if (std::fscanf(f, "%llx", &t) != 1) t = 0;
    std::fclose(f);
  }
  if (!t) return L("vmwhere: probe-arg.txt needs an address");
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, m.pid()};
  size_t sz = 0;
  if (sysctl(mib, 4, nullptr, &sz, nullptr, 0) || !sz) return L("vmwhere: vmmap size failed (errno %d)", errno);
  sz += sz / 4;
  std::vector<uint8_t> mb(sz);
  if (sysctl(mib, 4, mb.data(), &sz, nullptr, 0)) return L("vmwhere: vmmap read failed (errno %d)", errno);
  int n = 0;
  for (size_t o = 0; o + sizeof(kinfo_vmentry) <= sz;) {
    const auto* e = reinterpret_cast<const kinfo_vmentry*>(mb.data() + o);
    if (e->kve_structsize <= 0) break;
    o += size_t(e->kve_structsize);
    ++n;
    const uint64_t s = e->kve_start, en = e->kve_end;
    if (en + 0x4000000ull < t || s > t + 0x1000000ull) continue;
    L("vmwhere: %#llx..%#llx prot %d off %#llx %s%s", (unsigned long long)s, (unsigned long long)en, e->kve_protection,
      (unsigned long long)e->kve_offset, e->kve_path[0] ? e->kve_path : "(no path)", t >= s && t < en ? "   <== CONTAINS" : "");
  }
  L("vmwhere: %d map entries", n);
}

// ---- who points at an object? (mode "findptr", read only) ----
// probe-arg.txt: "LO HI" (hex): finds 8-aligned qwords in [LO, HI) in the eboot's data+bss and
// in the UI heap region 0xF000000000..0xF000D00000 (this session's), prints where.
void findPtr(sr::GameMemory& m) {
  unsigned long long lo = 0, hi = 0;
  if (FILE* f = std::fopen("/data/sr/probe-arg.txt", "r")) {
    if (std::fscanf(f, "%llx %llx", &lo, &hi) != 2) lo = hi = 0;
    std::fclose(f);
  }
  uint64_t bssEnd = 0;
  if (!lo || hi <= lo || !need("image.bss_end", bssEnd)) return L("findptr: probe-arg.txt needs LO HI");
  const struct {
    const char* name;
    uint64_t s, e;
  } regs[] = {{"eboot data+bss", kBase + 0x9ECC000, kBase + bssEnd}, {"UI heap", 0xF000000000ull, 0xF000D00000ull}};
  std::vector<uint64_t> q(0x10000 / 8);
  int hits = 0;
  for (const auto& r : regs) {
    for (uint64_t a = r.s; a < r.e && hits < 100; a += 0x10000) {
      const size_t n = size_t(std::min<uint64_t>(0x10000, r.e - a));
      if (!m.read(a, q.data(), n)) continue;
      for (size_t i = 0; i < n / 8; ++i)
        if (q[i] >= lo && q[i] < hi) {
          const uint64_t at = a + i * 8;
          L("findptr: %#llx -> %#llx (%s%s%#llx)", (unsigned long long)at, (unsigned long long)q[i], r.name,
            r.s == kBase + 0x9ECC000 ? ", module-relative " : " ", (unsigned long long)(r.s == kBase + 0x9ECC000 ? at - kBase : at));
          ++hits;
        }
    }
  }
  L("findptr: %d hit(s) for [%#llx, %#llx)", hits, lo, hi);
}

// ---- override the wheel's now-playing {title, artist} hashes (mode "nowplaying") ----
// The record's address comes from heap-hits.txt (heapscan, this game session). Writes probe-arg
// "title artist" (hex; default 0 0) every 100 ms for 30 s and counts how often the game had put
// its own values back in between. Then stops (the game restores it on the next song).
void nowPlaying(sr::GameMemory& m) {
  unsigned long long a = 0;
  unsigned h0 = 0;
  if (FILE* f = std::fopen("/data/sr/heap-hits.txt", "r")) {
    if (std::fscanf(f, "%llx %x", &a, &h0) != 2) a = 0;
    std::fclose(f);
  }
  if (!a) return L("nowplaying: no record address (run heapscan first)");
  uint32_t ours[2] = {0, 0};
  if (FILE* f = std::fopen("/data/sr/probe-arg.txt", "r")) {
    unsigned t = 0, r = 0;
    if (std::fscanf(f, "%x %x", &t, &r) == 2) ours[0] = t, ours[1] = r;
    std::fclose(f);
  }
  uint32_t cur[2] = {};
  rd(m, uint64_t(a), cur);
  L("nowplaying: record %#llx holds %08x %08x; writing %08x %08x every 100 ms for 30 s", a, cur[0], cur[1], ours[0], ours[1]);
  if (!countdown(probeDelay(), "now-playing test (open the wheel on the station)")) return;
  int restored = 0;
  uint32_t seen[2] = {cur[0], cur[1]};
  for (int i = 0; i < 300 && !quit(); ++i) {
    rd(m, uint64_t(a), cur);
    if (i && (cur[0] != ours[0] || cur[1] != ours[1])) {
      if (!restored || cur[0] != seen[0]) L("nowplaying: t=%.1fs the game wrote %08x %08x", i / 10.0, cur[0], cur[1]);
      ++restored, seen[0] = cur[0], seen[1] = cur[1];
    }
    m.write(uint64_t(a), ours, 8);
    sleepS(0.1);
  }
  L("nowplaying: done; the game put its values back %d time(s) in 30 s", restored);
  toast("Radio probe now-playing test done");
}

// ---- the station's name / song line (mode "nametest"): one pointer write, data only ----
// Our text goes into our block (made by bootMap if this game session has none yet); the hidden
// station's text object(s) get their string pointer pointed at it. Kept until the game restarts.
void nameTest(sr::GameMemory& m) {
  const int pid = m.pid();
  const uint64_t B = kBase + 0xE880000, kText = B + 0x30000;
  if (kernel_get_vmem_protection(pid, intptr_t(B), 0x1000) != 7) {
    L("nametest: no block in this game session yet: making it (bootmap)");
    bootMap(m);
    if (kernel_get_vmem_protection(pid, intptr_t(B), 0x1000) != 7) return L("nametest: no block: nothing done");
  }
  const auto objs = textObjects(m, 0xFD094486u);
  if (objs.empty()) return L("nametest: no text object for 0xFD094486: nothing done");
  static const char kName[] = "Spotify~n~Test title~n~Test artist";
  char back[sizeof kName] = {};
  if (!m.write(kText, kName, sizeof kName) || !m.read(kText, back, sizeof back) || std::memcmp(back, kName, sizeof kName))
    return L("nametest: text write into our block FAILED: nothing done");
  for (uint64_t o : objs) {
    uint64_t f[2] = {};
    rd(m, o, f);
    L("nametest: text object %#llx (vtable %#llx) string %#llx \"%s\"", (unsigned long long)o,
      (unsigned long long)(f[0] >= kBase ? f[0] - kBase : f[0]), (unsigned long long)f[1], cstr(m, f[1]).c_str());
    if (f[0] != kBase + 0xA3B7D20) {  // the text object class (docs: vtable 0xA3B7D20)
      L("nametest: unexpected vtable: skipped");
      continue;
    }
    m.write(o + 8, &kText, 8);
    uint64_t now8 = 0;
    rd(m, o + 8, now8);
    L("nametest: string pointer -> our text %s", now8 == kText ? "ok" : "FAILED");
  }
  toast("Radio probe: open the radio wheel on the new station: does it say Spotify?");
  for (int s = 0; s < 60 && !quit(); s += 10) {
    sleepS(10);
    uint64_t p = 0;
    rd(m, objs[0] + 8, p);
    L("nametest: t=%2ds string pointer %s", s + 10, p == kText ? "still ours" : "CHANGED by the game");
  }
  toast("Radio probe name test done");
}

// ---- does the song line refresh while the wheel is open? (mode "nameupdate") ----
// After nametest (the station's string pointer already at our text): rewrites only our own text
// every 5 s for 30 s. The user keeps the wheel open on the station and watches.
void nameUpdate(sr::GameMemory& m) {
  const uint64_t kText = kBase + 0xE880000 + 0x30000;
  const auto objs = textObjects(m, 0xFD094486u);
  uint64_t p = 0;
  if (objs.empty() || !rd(m, objs[0] + 8, p) || p != kText) return L("nameupdate: the station's name isn't ours (run nametest first)");
  if (!countdown(probeDelay(), "name update test (open the wheel on the station)")) return;
  for (int n = 1; n <= 6 && !quit(); ++n) {
    char s[64];
    const int k = std::snprintf(s, sizeof s, "Spotify~n~Update %d~n~Live test", n);
    m.write(kText, s, size_t(k) + 1);
    L("nameupdate: wrote \"%s\"", s);
    sleepS(5);
  }
  toast("Radio probe name update test done");
}

// ---- the unlock, write side (mode "unlocktest"): the hidden station onto the wheel, data only ----
// Needs a game session WITHOUT VI-Patch (the station still hidden). Refuses if the wheel is open.
// Writes, logging the originals first: asset+1 &= ~0x10 (hidden bit), asset+0xC = highest wheel
// order + 1000, asset+0x2C = 0xFFFFFFFF (no mono effect); then moves the station pointer to index
// `wheel` (entries in between shift up one, highest first) and wheel count + 1. Then watches 60 s
// whether the game keeps it that way. Nothing is undone: a game restart resets it.
void unlockTest(sr::GameMemory& m) {
  uint64_t mgrG = 0, oCount = 0, oList = 0, oWheel = 0, oAsset = 0, oCb = 0;
  if (!need("radio_mgr", mgrG) || !need("radio_mgr.count", oCount) || !need("radio_mgr.list", oList) ||
      !need("radio_mgr.wheel", oWheel) || !need("station.asset", oAsset) || !need("radio_mgr.callbacks", oCb))
    return;
  uint64_t mgr = 0;
  uint32_t count = 0, wheel = 0;
  rd(m, kBase + mgrG, mgr);
  if (mgr) rd(m, mgr + oCount, count), rd(m, mgr + oWheel, wheel);
  if (!mgr || !count || count > 512 || !wheel || wheel >= count) return L("unlocktest: radio manager not plausible");
  std::vector<uint64_t> list(count);
  if (!m.read(mgr + oList, list.data(), 8 * size_t(count))) return L("unlocktest: list unreadable");
  int idx = -1;
  uint32_t maxOrder = 0;
  for (uint32_t i = 0; i < count; ++i) {
    uint64_t a = 0;
    uint32_t h = 0, o = 0;
    if (!list[i] || !rd(m, list[i] + oAsset, a) || !a) continue;
    rd(m, a + 8, h);
    if (h == 0xFD094486u) idx = int(i);
    if (i < wheel && rd(m, a + 0xC, o)) maxOrder = std::max(maxOrder, o);
  }
  if (idx < 0) return L("unlocktest: hidden station not in the list");
  const uint64_t st = list[size_t(idx)];
  uint64_t asset = 0;
  rd(m, st + oAsset, asset);
  uint8_t flags = 0;
  uint32_t order = 0, eff = 0;
  rd(m, asset + 1, flags), rd(m, asset + 0xC, order), rd(m, asset + 0x2C, eff);
  L("unlocktest: hidden station index %d (wheel %u, count %u), asset %#llx: byte+1 %02x order %u effect %#010x; "
    "highest wheel order %u",
    idx, wheel, count, (unsigned long long)asset, flags, order, eff, maxOrder);
  if (uint32_t(idx) < wheel || !(flags & 0x10)) return L("unlocktest: already on the wheel / not hidden (VI-Patch?): nothing done");
  if (!countdown(probeDelay(), "unlock test")) return L("unlocktest: quit during the delay: nothing done");
  struct {
    uint32_t cap, count;
    uint64_t arr;
  } cb{};
  for (int i = 0; i < 100; ++i) {  // up to 10 s for the wheel to be closed
    rd(m, mgr + oCb + 0x10, cb);
    if (!cb.count) break;
    sleepS(0.1);
  }
  if (cb.count) return L("unlocktest: the radio wheel stays open: nothing done");
  // the asset first (harmless on its own), then the list, then the count
  const uint8_t nf = uint8_t(flags & ~0x10);
  const uint32_t no = maxOrder + 1000, ne = 0xFFFFFFFFu;
  m.write(asset + 1, &nf, 1);
  m.write(asset + 0xC, &no, 4);
  m.write(asset + 0x2C, &ne, 4);
  for (int i = idx; i > int(wheel); --i) m.write(mgr + oList + uint64_t(i) * 8, &list[size_t(i - 1)], 8);
  m.write(mgr + oList + uint64_t(wheel) * 8, &st, 8);
  const uint32_t nw = wheel + 1;
  m.write(mgr + oWheel, &nw, 4);
  uint8_t f2 = 0;
  uint32_t o2 = 0, e2 = 0, w2 = 0;
  uint64_t at = 0;
  rd(m, asset + 1, f2), rd(m, asset + 0xC, o2), rd(m, asset + 0x2C, e2), rd(m, mgr + oWheel, w2),
      rd(m, mgr + oList + uint64_t(wheel) * 8, at);
  L("unlocktest: written: byte+1 %02x order %u effect %#010x, list[%u] %s, wheel %u", f2, o2, e2, wheel,
    at == st ? "= hidden station" : "WRONG", w2);
  toast("Radio probe: open the radio wheel: is there a new station at the end?");
  for (int s = 0; s < 60 && !quit(); s += 5) {
    sleepS(5);
    rd(m, mgr + oWheel, w2), rd(m, mgr + oList + uint64_t(wheel) * 8, at), rd(m, asset + 1, f2), rd(m, mgr + oCb + 0x10, cb);
    L("unlocktest: t=%2ds wheel %u, list[%u] %s, byte+1 %02x, wheel open %u", s + 5, w2, wheel,
      at == st ? "hidden station" : "OTHER", f2, cb.count);
  }
  toast("Radio probe unlock test done");
}

// ---- the unlock, read side (mode "stationdump"): where are the "flags" VI-Patch changes? ----
// Finds the hidden station 0xFD094486 and its asset, searches both for dwords whose low 12
// bits look like VI-Patch's aaaaa012/aaaaa002 (top 20 bits 0xAAAAA), and prints the same offsets
// for some ordinary stations. Read only.
void stationDump(sr::GameMemory& m) {
  uint64_t mgrG = 0, oCount = 0, oList = 0, oWheel = 0, oAsset = 0;
  if (!need("radio_mgr", mgrG) || !need("radio_mgr.count", oCount) || !need("radio_mgr.list", oList) ||
      !need("radio_mgr.wheel", oWheel) || !need("station.asset", oAsset))
    return;
  uint64_t mgr = 0;
  uint32_t count = 0, wheel = 0;
  rd(m, kBase + mgrG, mgr);
  if (mgr) rd(m, mgr + oCount, count), rd(m, mgr + oWheel, wheel);
  L("stationdump: mgr %#llx, %u stations, %u on the wheel", (unsigned long long)mgr, count, wheel);
  if (!mgr || !count || count > 512) return;
  std::vector<uint64_t> list(count);
  m.read(mgr + oList, list.data(), 8 * size_t(count));
  int hidden = -1;
  for (uint32_t i = 0; i < count; ++i) {
    uint64_t a = 0;
    uint32_t h = 0;
    if (list[i] && rd(m, list[i] + oAsset, a) && a && rd(m, a + 8, h) && h == 0xFD094486u) hidden = int(i);
  }
  if (hidden < 0) return L("stationdump: hidden station not in the list");
  const uint64_t st = list[size_t(hidden)];
  uint64_t asset = 0;
  rd(m, st + oAsset, asset);
  L("stationdump: hidden station at index %d: station %#llx asset %#llx", hidden, (unsigned long long)st,
    (unsigned long long)asset);
  std::vector<uint32_t> sw(0x400 / 4), aw(0x100 / 4);
  m.read(st, sw.data(), 0x400);
  m.read(asset, aw.data(), 0x100);
  std::vector<std::pair<const char*, size_t>> hits;
  for (size_t i = 0; i < sw.size(); ++i)
    if ((sw[i] >> 12) == 0xAAAAA) L("stationdump: station +%#zx = %#010x", i * 4, sw[i]), hits.push_back({"station", i * 4});
  for (size_t i = 0; i < aw.size(); ++i)
    if ((aw[i] >> 12) == 0xAAAAA) L("stationdump: asset +%#zx = %#010x", i * 4, aw[i]), hits.push_back({"asset", i * 4});
  if (hits.empty()) L("stationdump: no 0xAAAAAxxx dword in the station (0x400) or asset (0x100)");
  // the same offsets, plus order (+0xC) and effect (+0x2C), for the first wheel stations and a few hidden ones
  for (uint32_t i = 0; i < count; i += (i < 4 || (i >= 20 && i < 26) || (i >= 36 && i < 42)) ? 1 : 1) {
    if (!(i < 4 || (i >= 20 && i < 26) || (i >= 36 && i < 42) || int(i) == hidden)) continue;
    uint64_t a = 0;
    uint32_t h = 0, order = 0, eff = 0;
    uint16_t sid = 0;
    if (!list[i] || !rd(m, list[i] + oAsset, a) || !a) continue;
    rd(m, a + 8, h), rd(m, a + 0xC, order), rd(m, a + 0x2C, eff), rd(m, list[i] + 8, sid);
    char extra[256] = "";
    size_t n = 0;
    for (const auto& hp : hits) {
      uint32_t v = 0;
      rd(m, (std::strcmp(hp.first, "station") ? a : list[i]) + hp.second, v);
      n += size_t(std::snprintf(extra + n, sizeof extra - n, " %s+%#zx=%#010x", hp.first, hp.second, v));
      if (n >= sizeof extra) break;
    }
    uint64_t head = 0;
    rd(m, a, head);
    L("  [%3u]%s sid %3u hash %08x order %6u effect %#010x asset+0 %016llx (byte+1 %02x)%s", i, i < wheel ? " wheel" : "      ",
      sid, h, order, eff, (unsigned long long)head, unsigned((head >> 8) & 0xFF), extra);
  }
  hexdump(m, "hidden asset", asset, 0x60);
}

// ---- the mixer with no ptrace at all (mode "mixnative") ----
// Uses the block bootmap left at 0xEC80000 (must already be RWX). The mixer image and state go
// in, slot 0 is pointed at it with one live write, and a 440 Hz tone replaces the station the
// user is tuned to for 15 s. Then the slot is put back (only if it still holds ours) and the
// mixer disabled; the block stays for the next run.
void mixNative(sr::GameMemory& m) {
  uint64_t vt = 0, gen = 0, mixG = 0, pool = 0, engG = 0, tickOff = 0, mgrG = 0;
  if (!need("wave_player_vtable", vt) || !need("wave_player_generate", gen) || !need("mixer", mixG) ||
      !need("mixer.pool", pool) || !need("audio_engine", engG) || !need("audio_engine.tick", tickOff) ||
      !need("radio_mgr", mgrG))
    return;
  const int pid = m.pid();
  const uint64_t slotVa = kBase + vt, block = kBase + 0xE880000, size = 0x40000;
  const uint64_t kState = 0x1000, kRing = 0x4000, kRingFrames = 16384;
  const int prot = kernel_get_vmem_protection(pid, intptr_t(block), size);
  uint64_t old = 0, mgr = 0;
  rd(m, slotVa, old);
  rd(m, kBase + mgrG, mgr);
  // +0xF68 = the tuned station object; its u16 sound id is at +8 (as in watch())
  uint64_t stObj = 0;
  uint16_t sid = 0;
  uint8_t on = 0;
  if (mgr) rd(m, mgr + 0xF68, stObj), rd(m, mgr + 0x1008, on);
  if (stObj) rd(m, stObj + 8, sid);
  const uint32_t tuned = sid;
  const bool oldOk = old == kBase + gen || (old >= kBase + 0x8F692DC && old < kBase + 0x10000000 && old != block);
  L("mixnative: block %#llx protection %d; slot 0 holds %#llx (%s); tuned station %#llx sound id %u, radio on %u",
    (unsigned long long)block, prot, (unsigned long long)old,
    old == kBase + gen ? "GenerateFrame" : oldOk ? "another mod's hook: chained" : "UNEXPECTED",
    (unsigned long long)stObj, tuned, on);
  if (prot != 7) return L("mixnative: no RWX block at %#llx (run bootmap first): nothing done", (unsigned long long)block);
  if (!oldOk) return L("mixnative: nothing done");
  const uint32_t target = tuned & 0xFFFF;
  if (!target || target > 0x400) return L("mixnative: tuned station %u not plausible: nothing done", tuned);

  struct St {
    uint64_t old, mixer, engine;
    uint32_t poolOff, tickOff, target, wpos, rpos, lastTick;
    float gain;
    uint32_t calls, hits, ticks, under, enabled;
  } st{};
  static_assert(offsetof(St, gain) == 0x30 && offsetof(St, enabled) == 0x44, "layout = mixer.c");
  st.old = old, st.mixer = kBase + mixG, st.engine = kBase + engG;
  st.poolOff = uint32_t(pool), st.tickOff = uint32_t(tickOff), st.target = target;
  st.gain = 0.5f / 32768.0f;
  st.enabled = 1;
  std::vector<int16_t> tone(2 * kRingFrames);
  double phase = 0;
  uint32_t wpos = 0;
  auto make = [&](uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
      const int16_t v = int16_t(std::lrint(std::sin(phase) * 16000.0));
      phase += 2.0 * M_PI * 440.0 / 48000.0;
      if (phase > 2.0 * M_PI) phase -= 2.0 * M_PI;
      const uint32_t k = ((wpos + i) & (kRingFrames - 1)) * 2;
      tone[k] = v, tone[k + 1] = v;
    }
  };
  auto push = [&](uint32_t n) {
    for (uint32_t i = 0; i < n;) {
      const uint32_t at0 = (wpos + i) & (kRingFrames - 1), run = std::min<uint32_t>(n - i, uint32_t(kRingFrames) - at0);
      m.write(block + kRing + uint64_t(at0) * 4, &tone[size_t(at0) * 2], size_t(run) * 4);
      i += run;
    }
    wpos += n;
    m.write(block + kState + offsetof(St, wpos), &wpos, 4);
  };

  if (!countdown(probeDelay(), "tone test")) return L("mixnative: quit during the delay: nothing done");
  // image, ring, state; the slot last (nothing runs before that)
  std::vector<uint8_t> img(kMixer, kMixer + sizeof kMixer), back(sizeof kMixer);
  if (!m.write(block, img.data(), img.size()) || !m.read(block, back.data(), back.size()) || back != img)
    return L("mixnative: code write FAILED: not installed");
  make(7200);
  for (uint32_t i = 0; i < 7200;) {
    const uint32_t run = std::min<uint32_t>(7200 - i, 4096);
    m.write(block + kRing + uint64_t(i) * 4, &tone[size_t(i) * 2], size_t(run) * 4);
    i += run;
  }
  st.wpos = wpos = 7200;
  St chk{};
  if (!m.write(block + kState, &st, sizeof st) || !m.read(block + kState, &chk, sizeof chk) ||
      std::memcmp(&chk, &st, sizeof st))
    return L("mixnative: state write FAILED: not installed");
  m.write(slotVa, &block, 8);  // live swap, no stop
  uint64_t now8 = 0;
  rd(m, slotVa, now8);
  L("mixnative: installed %s (target station %u)", now8 == block ? "OK" : "FAILED", target);
  if (now8 != block) {
    if (now8 != old) L("mixnative: slot holds %#llx: left alone", (unsigned long long)now8);
    return;
  }
  toast("Radio probe: your station should now be a 440 Hz tone (15 s)");
  const double end = now() + 15;
  double nextLog = now() + 1;
  while (now() < end && !quit()) {
    uint32_t rpos = 0;
    rd(m, block + kState + offsetof(St, rpos), rpos);
    const uint32_t ahead = wpos - rpos;
    if (ahead < 7200) {
      const uint32_t n = 7200 - ahead;
      make(n);
      push(n);
    }
    if (now() >= nextLog) {
      nextLog += 1;
      St cur{};
      m.read(block + kState, &cur, sizeof cur);
      L("mixnative: calls %u hits %u ticks %u under %u rpos %u wpos %u", cur.calls, cur.hits, cur.ticks, cur.under,
        cur.rpos, wpos);
    }
    usleep(20000);
  }
  rd(m, slotVa, now8);
  if (now8 == block) {
    m.write(slotVa, &old, 8);
    rd(m, slotVa, now8);
    L("mixnative: uninstalled %s (slot 0 back to %#llx)", now8 == old ? "OK" : "FAILED", (unsigned long long)now8);
  } else {
    L("mixnative: slot holds %#llx, not ours: left alone", (unsigned long long)now8);
  }
  sleepS(1);
  const uint32_t off = 0;
  m.write(block + kState + offsetof(St, enabled), &off, 4);  // pass-through if anything still enters
  L("mixnative: mixer disabled; block kept at %#llx", (unsigned long long)block);
  toast("Radio probe: tone test done");
}

// Countdown with toasts (the user walks to the TV / unpauses). false = quit file seen.
bool countdown(int delay, const char* what) {
  if (delay <= 0) return !quit();
  char msg[96];
  std::snprintf(msg, sizeof msg, "Radio probe %s in %d s: unpause, stay in game", what, delay);
  toast(msg);
  for (int left = delay; left > 0 && !quit(); --left) {
    if (left != delay && (left == 30 || left == 20 || left == 10 || left == 5)) {
      std::snprintf(msg, sizeof msg, "Radio probe %s in %d s", what, left);
      toast(msg);
    }
    sleepS(1);
  }
  if (quit()) return false;
  std::snprintf(msg, sizeof msg, "Radio probe %s running", what);
  toast(msg);
  return true;
}
int probeDelay() {
  int delay = 0;
  if (FILE* f = std::fopen("/data/sr/probe-delay.txt", "r")) {
    if (std::fscanf(f, "%d", &delay) != 1) delay = 0;
    std::fclose(f);
  }
  return delay;
}

// ---- our own block in the game, no ptrace (mode "bootmap") ----
// The bootstrap (src/game/boot/boot.s) goes into the bss gap, slot 0 points at it for one call:
// that audio-thread call runs the game's libkernel mmap at a fixed address right after the
// image, touches the pages and goes on into the old slot. Then the slot is put back, the block
// made RWX by the kernel and checked with a write/read. The block is left mapped (as VI-Patch
// leaves its own): the next step (the mixer) reuses it.
void bootMap(sr::GameMemory& m) {
  const int pid = m.pid();
  const uint64_t G = kBase + 0xE7C5D00;   // bss gap (proven by bssexec, 2026-12-09)
  const uint64_t B = kBase + 0xE880000;   // our block: after the image, clear of VI-Patch's 0xE800000..0xE840000
  const uint64_t kSize = 0x40000;
  // GOT slots of two libkernel imports in this eboot (01.002.001), to cross-check the lookup
  const uint64_t kGotMprotect = kBase + 0xA3EA9A8, kGotError = kBase + 0xA3EA5F0;
  uint64_t vt = 0, gen = 0;
  if (!need("wave_player_vtable", vt) || !need("wave_player_generate", gen) || pid <= 0) return;
  const uint64_t slot = kBase + vt;

  // 1. libkernel in the game, through the kernel's module list (read only)
  uint32_t h = 0;
  const char* lib = nullptr;
  for (const char* n : {"libkernel.sprx", "libkernel_web.sprx", "libkernel_sys.sprx"})
    if (!kernel_dynlib_handle(pid, n, &h)) {
      lib = n;
      break;
    }
  if (!lib) return L("bootmap: no libkernel module found in the game: nothing done");
  const uint64_t fnMmap = uint64_t(kernel_dynlib_resolve(pid, h, "BPE9s9vQQXo"));
  const uint64_t fnMprot = uint64_t(kernel_dynlib_resolve(pid, h, "vSMAm3cxYTY"));
  const uint64_t fnErr = uint64_t(kernel_dynlib_resolve(pid, h, "9BcDykPmo1I"));
  const uint64_t base = uint64_t(kernel_dynlib_mapbase_addr(pid, h));
  uint64_t gotMprot = 0, gotErr = 0;
  rd(m, kGotMprotect, gotMprot);
  rd(m, kGotError, gotErr);
  L("bootmap: %s handle %#x base %#llx: mmap %#llx, sceKernelMprotect %#llx (GOT %#llx), __error %#llx (GOT %#llx)", lib, h,
    (unsigned long long)base, (unsigned long long)fnMmap, (unsigned long long)fnMprot, (unsigned long long)gotMprot,
    (unsigned long long)fnErr, (unsigned long long)gotErr);
  const bool agree = fnMprot && fnMprot == gotMprot && fnErr && fnErr == gotErr;
  const bool inLib = fnMmap > base && fnMmap - base < 0x1000000;
  uint8_t code[16] = {};
  const bool codeOk = fnMmap && m.read(fnMmap, code, sizeof code);
  char hx[64] = "";
  for (int i = 0; i < 16; ++i) std::snprintf(hx + i * 3, 4, "%02x ", code[i]);
  L("bootmap: lookup %s the game's own imports; mmap %s libkernel; first bytes %s", agree ? "AGREES with" : "DISAGREES with",
    inLib ? "inside" : "OUTSIDE", codeOk ? hx : "(unreadable)");
  if (!agree || !inLib || !codeOk) return L("bootmap: mmap address not trusted: nothing done");

  // 2. the gap, the slot and the target range
  uint8_t cur[0x100] = {}, zero[0x100] = {};
  uint64_t old = 0;
  rd(m, slot, old);
  const bool clear = m.read(G, cur, sizeof cur) && !std::memcmp(cur, zero, sizeof cur);
  const bool oldOk = old == kBase + gen || (old >= kBase && old < kBase + 0x10000000);
  const int pb = kernel_get_vmem_protection(pid, intptr_t(B), 0x1000);
  L("bootmap: gap %s; slot 0 holds %#llx%s; block range %#llx protection query %d", clear ? "all zeros" : "NOT free",
    (unsigned long long)old, old == kBase + gen ? " (GenerateFrame)" : "", (unsigned long long)B, pb);
  if (!clear || !oldOk) return L("bootmap: nothing done");
  if (pb > 0) return L("bootmap: something is already mapped at %#llx: nothing done", (unsigned long long)B);

  if (!countdown(probeDelay(), "block test")) return L("bootmap: quit during the delay: nothing done");

  // 3. the bootstrap into the gap, executable
  const int p0 = kernel_get_vmem_protection(pid, intptr_t(G), sizeof kBoot);
  const int ps = p0 >= 0 ? kernel_set_vmem_protection(pid, intptr_t(G), sizeof kBoot, 7) : -1;
  const int p1 = kernel_get_vmem_protection(pid, intptr_t(G), sizeof kBoot);
  L("bootmap: gap protection %d -> %d", p0, p1);
  if (ps || p1 != 7) {
    if (!ps) kernel_set_vmem_protection(pid, intptr_t(G), sizeof kBoot, p0);
    return L("bootmap: no RWX on the gap: nothing installed");
  }
  uint8_t img[sizeof kBoot];
  std::memcpy(img, kBoot, sizeof img);
  auto put = [&](unsigned off, uint64_t v) { std::memcpy(img + off, &v, 8); };
  put(kBootOld, old);
  put(kBootMmap, fnMmap);
  put(kBootError, fnErr);
  put(kBootBlk, B);
  put(kBootSize, kSize);
  uint8_t back[sizeof img] = {};
  if (!m.write(G, img, sizeof img) || !m.read(G, back, sizeof back) || std::memcmp(back, img, sizeof img)) {
    m.write(G, zero, sizeof zero);
    kernel_set_vmem_protection(pid, intptr_t(G), sizeof kBoot, p0);
    return L("bootmap: bootstrap write FAILED: nothing installed");
  }

  // 4. one live slot swap; wait for the one call (flag 2), put the slot back at once
  const double t0 = now();
  m.write(slot, &G, 8);
  uint32_t flag = 0;
  while (now() - t0 < 5 && !quit()) {
    rd(m, G + kBootFlag, flag);
    if (flag == 2) break;
    usleep(2000);
  }
  const double took = now() - t0;
  uint64_t s8 = 0;
  rd(m, slot, s8);
  bool restored = false;
  if (s8 == G) {
    m.write(slot, &old, 8);
    rd(m, slot, s8);
    restored = s8 == old;
  }
  L("bootmap: flag %u after %.1f ms; slot 0 %s", flag, took * 1000,
    restored ? "back" : "NOT ours any more: left alone");
  sleepS(1);  // let any thread still on the stub's jmp leave it
  rd(m, G + kBootFlag, flag);
  uint64_t result = 0;
  uint32_t err = 0;
  rd(m, G + kBootResult, result);
  rd(m, G + kBootErr, err);
  L("bootmap: mmap in the game returned %#llx (errno %u)%s", (unsigned long long)result, err,
    result == B ? ": OUR BLOCK" : "");
  if (restored && flag != 1) {
    m.write(G, zero, sizeof zero);
    kernel_set_vmem_protection(pid, intptr_t(G), sizeof kBoot, p0);
    L("bootmap: bootstrap removed, gap protection back to %d", kernel_get_vmem_protection(pid, intptr_t(G), sizeof kBoot));
  } else {
    L("bootmap: bootstrap LEFT in place (flag %u, slot %s): restart the game when convenient", flag,
      restored ? "restored" : "not ours");
  }

  // 5. the block: RWX through the kernel, then a write/read check
  if (result == B) {
    const int q0 = kernel_get_vmem_protection(pid, intptr_t(B), kSize);
    const int qs = kernel_set_vmem_protection(pid, intptr_t(B), kSize, 7);
    const int q1 = kernel_get_vmem_protection(pid, intptr_t(B), kSize);
    std::vector<uint8_t> pat(0x1000), rb(0x1000);
    for (size_t i = 0; i < pat.size(); ++i) pat[i] = uint8_t(i * 7 + 3);
    bool okAll = true;
    for (uint64_t o = 0; o < kSize; o += 0x10000) {  // a page in each 64 KB
      const bool ok = m.write(B + o, pat.data(), pat.size()) && m.read(B + o, rb.data(), rb.size()) && rb == pat;
      okAll = okAll && ok;
      std::fill(rb.begin(), rb.end(), 0);
      m.write(B + o, rb.data(), rb.size());
    }
    L("bootmap: block protection %d -> %s -> %d; write/read %s", q0, qs ? "set FAILED" : "set ok", q1, okAll ? "OK" : "FAILED");
    L("bootmap: block left mapped at %#llx (%llu KB) for the mixer step", (unsigned long long)B,
      (unsigned long long)(kSize >> 10));
  }
  toast(result == B ? "Radio probe block test done: block OK" : "Radio probe block test done: no block");
}

}  // namespace

int main() {
  mkdir(kDir, 0777);
  unlink("/data/sr/probe-quit");
  g_log = std::fopen("/data/sr/radio-probe.log", "w");
  L("radio-probe (read-only) pid %d", int(getpid()));
  if (!loadSigs()) {
    L("no /data/sr/gta6-sigs.txt (sigscan EBOOT export)");
    return 1;
  }
  L("%zu signature values loaded", g_sig.size());
  auto mem = sr::makePs5GameMemory("PPSA38500");
  if (!mem || !mem->attach()) {
    L("GTA VI is not running");
    toast("Radio probe: start GTA VI first");
    return 1;
  }
  char mode[32] = "";
  if (FILE* f = std::fopen("/data/sr/probe-mode.txt", "r")) {
    if (!std::fgets(mode, sizeof mode, f)) mode[0] = 0;
    std::fclose(f);
    mode[std::strcspn(mode, "\r\n")] = 0;
  }
  if (!std::strcmp(mode, "streams")) {
    streams(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "notrack")) {
    noTrack(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "vmwhere")) {
    vmWhere(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "findptr")) {
    findPtr(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "peek")) {
    peek(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "nowplaying")) {
    nowPlaying(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "heapscan") || !std::strcmp(mode, "heapcheck")) {
    heapScan(*mem, !std::strcmp(mode, "heapcheck"));
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "findhash")) {
    findHash(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "findtext")) {
    findText(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "nameupdate")) {
    nameUpdate(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "nametest")) {
    nameTest(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "unlocktest")) {
    unlockTest(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "stationdump")) {
    stationDump(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "mixnative")) {
    mixNative(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "bootmap")) {
    bootMap(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "bssexec")) {
    // Can code run from the eboot's data/bss tail? No ptrace: protection via the kernel, the slot
    // swapped with one 8-byte write while the game runs. Stub at G: lock inc qword [G+0x20];
    // jmp [G+0x28] (old slot 0). 10 s, then everything is put back.
    int delay = 0;
    if (FILE* f = std::fopen("/data/sr/probe-delay.txt", "r")) {
      if (std::fscanf(f, "%d", &delay) != 1) delay = 0;
      std::fclose(f);
    }
    if (delay > 0) {
      char msg[96];
      std::snprintf(msg, sizeof msg, "Radio probe exec test in %d s: unpause, stay in game", delay);
      toast(msg);
      for (int left = delay; left > 0 && !quit(); --left) {
        if (left != delay && (left == 30 || left == 20 || left == 10 || left == 5)) {
          std::snprintf(msg, sizeof msg, "Radio probe exec test in %d s", left);
          toast(msg);
        }
        sleepS(1);
      }
      if (quit()) {
        L("bssexec: quit during the delay: nothing done");
        if (g_log) std::fclose(g_log);
        return 0;
      }
      toast("Radio probe exec test running (10 s)");
    }
    uint64_t vt = 0, gen = 0;
    const int pid = mem->pid();
    const uint64_t G = kBase + 0xE7C5D00, slotVa = kBase + 0;
    (void)slotVa;
    if (need("wave_player_vtable", vt) && need("wave_player_generate", gen) && pid > 0) {
      const uint64_t slot = kBase + vt;
      uint8_t z[0x40] = {}, cur[0x40] = {};
      uint64_t old = 0;
      rd(*mem, slot, old);
      const bool clear = mem->read(G, cur, sizeof cur) && !std::memcmp(cur, z, sizeof z);
      const bool oldOk = old == kBase + gen || (old >= kBase && old < kBase + 0x10000000);
      L("bssexec: gap %#llx %s; slot 0 holds %#llx", (unsigned long long)G, clear ? "is all zeros" : "NOT free", (unsigned long long)old);
      if (clear && oldOk) {
        const int p0 = kernel_get_vmem_protection(pid, intptr_t(G), 0x40);
        // Only touch a protection we could read (so it can be put back), and go on only if it
        // really became RWX: a jump into non-executable memory would crash the game.
        const int ps = p0 >= 0 ? kernel_set_vmem_protection(pid, intptr_t(G), 0x40, 7) : -1;
        const int p1 = kernel_get_vmem_protection(pid, intptr_t(G), 0x40);
        L("bssexec: protection %d -> set %s -> %d", p0, ps ? "FAILED" : "ok", p1);
        if (!ps && p1 != 7) {
          L("bssexec: protection is %d, not 7: nothing installed", p1);
          kernel_set_vmem_protection(pid, intptr_t(G), 0x40, p0);
          L("bssexec: protection restored to %d", kernel_get_vmem_protection(pid, intptr_t(G), 0x40));
          toast("Radio probe exec test: refused (no RWX)");
          if (g_log) std::fclose(g_log);
          return 0;
        }
        uint8_t stub[0x30] = {0xF0, 0x48, 0xFF, 0x05, 0x18, 0x00, 0x00, 0x00,  // lock inc qword [rip+0x18] -> G+0x20
                              0xFF, 0x25, 0x1A, 0x00, 0x00, 0x00};               // jmp [rip+0x1A] -> G+0x28
        std::memcpy(stub + 0x28, &old, 8);
        uint8_t back[0x30] = {};
        const bool w = !ps && mem->write(G, stub, sizeof stub) && mem->read(G, back, sizeof back) && !std::memcmp(back, stub, sizeof stub);
        if (!w) {
          L("bssexec: stub write FAILED: nothing installed");
        } else {
          mem->write(slot, &G, 8);  // live swap, no stop
          uint64_t now8 = 0;
          rd(*mem, slot, now8);
          L("bssexec: slot 0 -> stub %s", now8 == G ? "ok" : "FAILED");
          uint64_t last = 0;
          for (int i = 0; i < 10 && !quit(); ++i) {
            sleepS(1);
            uint64_t c = 0;
            rd(*mem, G + 0x20, c);
            L("bssexec: t=%2ds calls %llu (+%llu)", i + 1, (unsigned long long)c, (unsigned long long)(c - last));
            last = c;
          }
          rd(*mem, slot, now8);
          if (now8 == G) {
            mem->write(slot, &old, 8);
            rd(*mem, slot, now8);
            L("bssexec: slot 0 back %s", now8 == old ? "ok" : "FAILED");
          } else {
            // Someone else (VI-Patch?) rewrote the slot meanwhile: leave theirs, keep the stub
            // (it still forwards to the old slot), and leave the memory executable.
            L("bssexec: slot 0 changed to %#llx while ours: left alone, stub kept", (unsigned long long)now8);
            toast("Radio probe exec test: slot changed, restart the game when convenient");
            if (g_log) std::fclose(g_log);
            return 0;
          }
          sleepS(1);
          mem->write(G, z, sizeof stub);
        }
        if (!ps) kernel_set_vmem_protection(pid, intptr_t(G), 0x40, p0);
        L("bssexec: protection restored to %d", kernel_get_vmem_protection(pid, intptr_t(G), 0x40));
      }
    }
    toast("Radio probe exec test done");
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "glitchtest-attach") || !std::strcmp(mode, "glitchtest-call")) {
    // Which ptrace step breaks the game's menus/animations? 20 stops, 0.5 s apart; "call" also
    // runs a borrowed getpid on the stopped thread. The user checks the pause menu afterwards.
    const bool call = !std::strcmp(mode, "glitchtest-call");
    int delay = 0;
    if (FILE* f = std::fopen("/data/sr/probe-delay.txt", "r")) {
      if (std::fscanf(f, "%d", &delay) != 1) delay = 0;
      std::fclose(f);
    }
    if (delay > 0) {
      toast(call ? "Radio probe glitch test (call) starts soon" : "Radio probe glitch test (attach) starts soon");
      for (int left = delay; left > 0 && !quit(); --left) sleepS(1);
    }
    const pid_t pid = gamePid();
    DebugCreds creds;
    int ok = 0, bad = 0;
    for (int i = 0; i < 20 && pid > 0 && !quit(); ++i) {
      {
        Attached at(pid);  // detaches at the end of this scope
        if (!at.ok) {
          ++bad;
          continue;
        }
        if (call) {
          struct reg r {};
          ptrace(PT_GETREGS, pid, reinterpret_cast<caddr_t>(&r), 0);
          int err = 0;
          const int64_t g = remoteSyscall(pid, syscallSite(*mem, pid), 20 /* getpid */, 0, 0, 0, 0, 0, 0, &err);
          if (i < 3 || g != pid)
            L("glitchtest: stop %d at rip %#llx rax %#llx: getpid -> %lld (errno %d)", i, (unsigned long long)r.r_rip,
              (unsigned long long)r.r_rax, (long long)g, err);
          (g == pid ? ok : bad)++;
        } else {
          ++ok;
        }
      }
      sleepS(0.5);
    }
    L("glitchtest %s: %d ok, %d failed", call ? "call" : "attach", ok, bad);
    toast("Radio probe glitch test done: open the pause menu, get in/out of a car");
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "mixtest")) {
    int delay = 0;
    if (FILE* f = std::fopen("/data/sr/probe-delay.txt", "r")) {
      if (std::fscanf(f, "%d", &delay) != 1) delay = 0;
      std::fclose(f);
    }
    if (delay > 0) {
      char msg[160];
      std::snprintf(msg, sizeof msg, "Radio probe mixer test starts in %d s: get in a car, radio on Custom", delay);
      toast(msg);
      for (int left = delay; left > 0 && !quit(); --left) sleepS(1);
    }
    mixTest(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "hooktest")) {
    int delay = 0;
    if (FILE* f = std::fopen("/data/sr/probe-delay.txt", "r")) {
      if (std::fscanf(f, "%d", &delay) != 1) delay = 0;
      std::fclose(f);
    }
    if (delay > 0) {
      char msg[160];
      std::snprintf(msg, sizeof msg, "Radio probe hook test starts in %d s: get in a car, radio on Custom", delay);
      toast(msg);
      for (int left = delay; left > 0 && !quit(); --left) sleepS(1);
    }
    hookTest(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "mmaptest")) {  // allocate a block inside the game via ptrace, check it, free it
    pid_t pid = -1;
    {
      int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
      size_t len = 0;
      sysctl(mib, 3, nullptr, &len, nullptr, 0);
      len += len / 4;
      std::vector<char> buf(len);
      if (!sysctl(mib, 3, buf.data(), &len, nullptr, 0)) {
        const auto* k0 = reinterpret_cast<const kinfo_proc*>(buf.data());
        const size_t stride = k0->ki_structsize > 0 ? size_t(k0->ki_structsize) : sizeof *k0;
        for (size_t o = 0; o + stride <= len; o += stride) {
          const auto* k = reinterpret_cast<const kinfo_proc*>(buf.data() + o);
          if (!std::strcmp(k->ki_comm, "eboot.bin")) pid = k->ki_pid;
        }
      }
    }
    const pid_t me = getpid();
    const uint64_t authid0 = kernel_get_ucred_authid(me);
    uint8_t caps0[16], all[16];
    kernel_get_ucred_caps(me, caps0);
    std::memset(all, 0xff, sizeof all);
    kernel_set_ucred_authid(me, 0x4800000000010003ull);
    kernel_set_ucred_caps(me, all);
    // One system call inside the stopped game: registers in, single step over a `syscall`
    // instruction, registers out. Returns rax, or -1 with *err set (CF on the PS5/FreeBSD ABI).
    auto remoteSyscall = [&](uint64_t site, long num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                             uint64_t a6, int* err) -> int64_t {
      struct reg save {}, r {};
      if (ptrace(PT_GETREGS, pid, reinterpret_cast<caddr_t>(&save), 0)) return *err = errno, -1;
      r = save;
      r.r_rip = site;
      r.r_rax = uint64_t(num);
      r.r_rdi = a1, r.r_rsi = a2, r.r_rdx = a3, r.r_r10 = a4, r.r_r8 = a5, r.r_r9 = a6;
      r.r_rcx = a4;  // the kernel reads arg 4 from r10; rcx is clobbered by syscall anyway
      int64_t ret = -1;
      *err = 0;
      if (ptrace(PT_SETREGS, pid, reinterpret_cast<caddr_t>(&r), 0)) {
        *err = errno;
      } else if (ptrace(PT_STEP, pid, reinterpret_cast<caddr_t>(1), 0)) {
        *err = errno;
      } else {
        int st = 0;
        waitpid(pid, &st, 0);
        struct reg out {};
        ptrace(PT_GETREGS, pid, reinterpret_cast<caddr_t>(&out), 0);
        if (out.r_rflags & 1) *err = int(out.r_rax);
        else ret = int64_t(out.r_rax);
        if (out.r_rip != site + 2) L("mmaptest: after the step rip %#llx (expected %#llx)", (unsigned long long)out.r_rip, (unsigned long long)(site + 2));
      }
      ptrace(PT_SETREGS, pid, reinterpret_cast<caddr_t>(&save), 0);  // always put the thread back
      return ret;
    };
    if (pid <= 0) {
      L("mmaptest: no eboot.bin");
    } else if (ptrace(PT_ATTACH, pid, nullptr, 0)) {
      L("mmaptest: attach FAILED: errno %d", errno);
    } else {
      int st = 0;
      waitpid(pid, &st, 0);
      const double t0 = now();
      struct reg r0 {};
      ptrace(PT_GETREGS, pid, reinterpret_cast<caddr_t>(&r0), 0);
      // a `syscall` (0F 05) near where the thread stopped (libkernel), read through the kernel
      uint64_t site = 0;
      uint8_t code[128] = {};
      if (mem->read(r0.r_rip - 64, code, sizeof code))
        for (int i = 62; i >= 0 && !site; --i)  // nearest one before rip first
          if (code[i] == 0x0F && code[i + 1] == 0x05) site = r0.r_rip - 64 + uint64_t(i);
      for (int i = 64; i < 126 && !site; ++i)
        if (code[i] == 0x0F && code[i + 1] == 0x05) site = r0.r_rip - 64 + uint64_t(i);
      L("mmaptest: stopped at rip %#llx; syscall instruction at %#llx", (unsigned long long)r0.r_rip, (unsigned long long)site);
      uint64_t block = 0;
      const uint64_t size = 0x40000;
      if (site) {
        int err = 0;
        const int64_t a = remoteSyscall(site, 477 /* mmap */, 0, size, 3 /* RW */, 0x1002 /* ANON|PRIVATE */,
                                        uint64_t(-1), 0, &err);
        L("mmaptest: mmap in the game -> %#llx (errno %d)", (unsigned long long)a, err);
        if (a > 0) block = uint64_t(a);
      }
      ptrace(PT_DETACH, pid, reinterpret_cast<caddr_t>(1), 0);
      L("mmaptest: game paused %.1f ms for the call", (now() - t0) * 1000);
      if (block) {
        const int p0 = kernel_get_vmem_protection(pid, intptr_t(block), size);
        const int ps = kernel_set_vmem_protection(pid, intptr_t(block), size, 7 /* RWX */);
        const int p1 = kernel_get_vmem_protection(pid, intptr_t(block), size);
        std::vector<uint8_t> pat(4096), back(4096);
        for (size_t i = 0; i < pat.size(); ++i) pat[i] = uint8_t(i * 7 + 3);
        const bool w = mem->write(block, pat.data(), pat.size());
        const bool rb = mem->read(block, back.data(), back.size());
        L("mmaptest: protection %d -> set RWX %s -> %d; write %s, read back %s", p0, ps == 0 ? "ok" : "FAILED", p1,
          w ? "ok" : "FAILED", rb && back == pat ? "matches" : "DIFFERS");
        // free it again (second remote call)
        if (!ptrace(PT_ATTACH, pid, nullptr, 0)) {
          waitpid(pid, &st, 0);
          int err = 0;
          const int64_t u = remoteSyscall(site, 73 /* munmap */, block, size, 0, 0, 0, 0, &err);
          ptrace(PT_DETACH, pid, reinterpret_cast<caddr_t>(1), 0);
          L("mmaptest: munmap -> %lld (errno %d)", (long long)u, err);
        }
      }
    }
    kernel_set_ucred_authid(me, authid0);
    kernel_set_ucred_caps(me, caps0);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "ptrace")) {  // permission check: attach to the game, read registers, detach
    pid_t pid = -1;
    {
      int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
      size_t len = 0;
      sysctl(mib, 3, nullptr, &len, nullptr, 0);
      len += len / 4;
      std::vector<char> buf(len);
      if (!sysctl(mib, 3, buf.data(), &len, nullptr, 0)) {
        const auto* k0 = reinterpret_cast<const kinfo_proc*>(buf.data());
        const size_t stride = k0->ki_structsize > 0 ? size_t(k0->ki_structsize) : sizeof *k0;
        for (size_t o = 0; o + stride <= len; o += stride) {
          const auto* k = reinterpret_cast<const kinfo_proc*>(buf.data() + o);
          if (!std::strcmp(k->ki_comm, "eboot.bin")) pid = k->ki_pid;
        }
      }
    }
    if (pid <= 0) {
      L("ptrace: no eboot.bin");
    } else {
      const pid_t me = getpid();
      const uint64_t authid0 = kernel_get_ucred_authid(me);
      uint8_t caps0[16], all[16];
      kernel_get_ucred_caps(me, caps0);
      std::memset(all, 0xff, sizeof all);
      kernel_set_ucred_authid(me, 0x4800000000010003ull);  // debugger
      kernel_set_ucred_caps(me, all);
      const double t0 = now();
      if (ptrace(PT_ATTACH, pid, nullptr, 0)) {
        L("ptrace: attach to game pid %d FAILED: errno %d", pid, errno);
      } else {
        int st = 0;
        const pid_t w = waitpid(pid, &st, 0);
        struct reg r {};
        const int gr = ptrace(PT_GETREGS, pid, reinterpret_cast<caddr_t>(&r), 0);
        const int dt = ptrace(PT_DETACH, pid, reinterpret_cast<caddr_t>(1), 0);
        L("ptrace: attached to game pid %d (wait %d, stopped %d, sig %d); regs %s rip %#llx; detach %s (errno %d); "
          "paused %.1f ms",
          pid, w, WIFSTOPPED(st) ? 1 : 0, WIFSTOPPED(st) ? WSTOPSIG(st) : -1, gr ? "FAILED" : "ok",
          (unsigned long long)r.r_rip, dt ? "FAILED" : "ok", dt ? errno : 0, (now() - t0) * 1000);
      }
      kernel_set_ucred_authid(me, authid0);
      kernel_set_ucred_caps(me, caps0);
    }
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "hookprep")) {  // audio-hook prerequisites, no visible effect
    uint64_t vt = 0, gen = 0;
    if (need("wave_player_vtable", vt) && need("wave_player_generate", gen)) {
      // 1. read-only (RELRO) page: write slot 0 with the value it already holds
      uint64_t slot = 0, back = 0;
      const bool r1 = rd(*mem, kBase + vt, slot);
      const bool w = r1 && slot && mem->write(kBase + vt, &slot, 8);
      const bool r2 = rd(*mem, kBase + vt, back);
      L("hookprep 1: vtable slot 0 at %#llx holds %#llx (%s); same-value write %s; read back %#llx %s",
        (unsigned long long)(kBase + vt), (unsigned long long)slot,
        slot == kBase + gen ? "GenerateFrame" : "hooked by another mod", w ? "OK" : "FAILED", (unsigned long long)back,
        r2 && back == slot ? "unchanged" : "CHANGED?!");
      // 2. execute-only code: read GenerateFrame's first bytes and compare with the eboot
      static const uint8_t want[24] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                       0x53, 0x48, 0x83, 0xe4, 0xe0, 0x48, 0x81, 0xec, 0xc0, 0x03, 0x00, 0x00};
      uint8_t code[24] = {};
      const bool rc = mem->read(kBase + gen, code, sizeof code);
      char hx[80];
      for (int i = 0; i < 24; ++i) std::snprintf(hx + 2 * i, 3, "%02x", code[i]);
      L("hookprep 2: code read at GenerateFrame %s: %s (%s)", rc ? "OK" : "FAILED", hx,
        rc && !std::memcmp(code, want, sizeof want) ? "matches the eboot" : "does NOT match");
    }
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "texhdr")) {  // read only: AfroBank's icon texture object, in full
    uint64_t mgrG = 0, mgr = 0;
    if (need("radio_mgr", mgrG) && rd(*mem, kBase + mgrG, mgr) && mgr) {
      uint64_t slots = 0, tex = 0;
      rd(*mem, kBase + 0xE76F230, slots);
      for (uint16_t idx : {uint16_t(2936), uint16_t(2952), uint16_t(2928)}) {
        rd(*mem, slots + (uint64_t(idx) << 4), tex);
        L("slot %u texture %#llx", idx, (unsigned long long)tex);
        if (tex) hexdump(*mem, "tex", tex, 0x100);
        uint64_t p28 = 0, p30 = 0;
        rd(*mem, tex + 0x28, p28);
        rd(*mem, tex + 0x30, p30);
        if (p28) hexdump(*mem, "tex+28->", p28, 0x40);
        if (p30) hexdump(*mem, "tex+30->", p30, 0x40);
      }
    }
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "icontest")) {  // the first write test: AfroBank FM's icon pixels
    int delay = 0;
    if (FILE* f = std::fopen("/data/sr/probe-delay.txt", "r")) {
      if (std::fscanf(f, "%d", &delay) != 1) delay = 0;
      std::fclose(f);
    }
    if (delay > 0) {
      char msg[160];
      std::snprintf(msg, sizeof msg, "Radio probe icon test starts in %d s: get in a car", delay);
      toast(msg);
      for (int left = delay; left > 0 && !quit(); --left) {
        if (left == 10) toast("Radio probe icon test starts in 10 s");
        sleepS(1);
      }
    }
    iconTest(*mem, 0xF3992334u);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  if (!std::strcmp(mode, "text")) {  // read-only dump, no toasts, no waiting
    textDump(*mem);
    L("done");
    if (g_log) std::fclose(g_log);
    return 0;
  }
  checks(*mem);
  L("checks: %d passed, %d failed", g_pass, g_fail);
  // Time to get to the controller: the guided part starts after a countdown.
  int delay = 180;
  if (FILE* f = std::fopen("/data/sr/probe-delay.txt", "r")) {
    if (std::fscanf(f, "%d", &delay) != 1) delay = 180;
    std::fclose(f);
  }
  if (delay > 0) {
    char msg[160];
    std::snprintf(msg, sizeof msg, "Radio probe starts in %d s: sit in a car with the radio on", delay);
    toast(msg);
    for (int left = delay; left > 0 && !quit(); --left) {
      if (left == 30) toast("Radio probe starts in 30 s: be in a car, wheel closed");
      if (left == 10) toast("Radio probe starts in 10 s");
      sleepS(1);
    }
  }
  if (!quit()) wheelTest(*mem);  // buttons and stations are confirmed (run 2026-12-08)
  L("done");
  if (g_log) std::fclose(g_log);
  return 0;
}

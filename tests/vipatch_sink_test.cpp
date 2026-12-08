// Host test for VipatchSink + VipatchControl against a simulated game:
// sparse fake process memory + a fake "cave" thread that consumes the ring exactly
// like VI-Patch's ri.c (256 frames per mixer tick, only when >= 256 are queued,
// flushreq/flushseen, rpos resync), plus a game clock that stops when "paused".
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "art/cover_art.hpp"
#include "game/game_memory.hpp"
#include "game/vipatch_layout.hpp"
#include "sink/vipatch_control.hpp"
#include "sink/vipatch_sink.hpp"

using namespace sr;
namespace vp = sr::vipatch;
using namespace std::chrono_literals;

#define CHECK(c)                                                         \
  do {                                                                   \
    if (!(c)) {                                                          \
      std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #c); \
      std::exit(1);                                                      \
    }                                                                    \
  } while (0)

class FakeGame final : public GameMemory {
 public:
  bool attach() override { return true; }
  bool attached() const override { return true; }
  bool read(uint64_t va, void* dst, size_t n) override {
    std::lock_guard<std::mutex> lk(mx_);
    auto* d = static_cast<uint8_t*>(dst);
    for (size_t i = 0; i < n; ++i) d[i] = byte(va + i);
    return true;
  }
  bool write(uint64_t va, const void* src, size_t n) override {
    std::lock_guard<std::mutex> lk(mx_);
    auto* s = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < n; ++i) byte(va + i) = s[i];
    return true;
  }
  template <typename T> T get(uint64_t va) { T v; read(va, &v, sizeof v); return v; }
  template <typename T> void put(uint64_t va, T v) { write(va, &v, sizeof v); }

 private:
  uint8_t& byte(uint64_t va) {
    auto& page = pages_[va >> 12];
    if (page.empty()) page.resize(4096);
    return page[va & 4095];
  }
  std::mutex mx_;
  std::map<uint64_t, std::vector<uint8_t>> pages_;
};

constexpr uint64_t kState = vp::kEbootBase + vp::kRvaState;
constexpr uint64_t kRingVa = 0x200000000ull;

struct FakeCave {
  FakeGame& g;
  std::atomic<bool> tuned{true}, paused{false}, run{true};
  std::atomic<uint64_t> consumed{0}, discontinuities{0};
  int32_t expect = -1;
  std::thread th;

  explicit FakeCave(FakeGame& game) : g(game) {
    vp::RiState st{};
    st.mallocfn = 1;
    st.ring = kRingVa;
    st.target = 52;
    st.ver = vp::kMagic;
    g.write(kState, &st, sizeof st);
    th = std::thread([this] { loop(); });
  }
  ~FakeCave() { run = false; th.join(); }

  void loop() {
    uint32_t ms = 1000;
    while (run) {
      std::this_thread::sleep_for(5333us);  // one 256-frame mixer tick
      if (paused) continue;                 // pause menu: game clock and mixer stop
      ms += 5;
      g.put<uint32_t>(vp::kEbootBase + vp::kRvaGameMs, ms);
      if (!tuned) continue;
      vp::RiState st;
      g.read(kState, &st, sizeof st);
      uint32_t rp = st.rpos;
      if (st.flushreq != st.flushseen) {
        g.put<uint32_t>(kState + 0x44, st.flushreq);
        rp = st.wpos;
        expect = -1;
      }
      uint32_t avail = st.wpos - rp;
      if (avail > vp::kRingFrames) { rp = st.wpos; avail = 0; }
      if (avail >= vp::kBlockFrames) {
        for (uint32_t k = 0; k < vp::kBlockFrames; ++k) {
          int16_t f[2];
          g.read(kRingVa + vp::kRingHeader + uint64_t((rp + k) & (vp::kRingFrames - 1)) * 4, f, 4);
          if (expect >= 0 && f[0] != expect) discontinuities++;
          expect = (f[0] + 1) & 0x7fff;
          CHECK(f[1] == static_cast<int16_t>(f[0] ^ 0x1234));
        }
        rp += vp::kBlockFrames;
        consumed += vp::kBlockFrames;
      }
      g.put<uint32_t>(kState + 0x14, rp);
    }
  }
};

static void sinkTest() {
  FakeGame game;
  PcmPipeline pipe(48000, {48000, 2}, 750);
  std::atomic<bool> producing{true};
  std::thread producer([&] {
    std::vector<int16_t> chunk(256 * 2);
    uint32_t idx = 0;
    while (producing) {
      for (int i = 0; i < 256; ++i) {
        chunk[2 * i] = static_cast<int16_t>((idx + i) & 0x7fff);
        chunk[2 * i + 1] = static_cast<int16_t>(chunk[2 * i] ^ 0x1234);
      }
      size_t off = 0, bytes = chunk.size() * 2;
      while (producing && off < bytes) {
        size_t t = pipe.pushInput(reinterpret_cast<uint8_t*>(chunk.data()) + off, bytes - off);
        off += t;
        if (!t) std::this_thread::sleep_for(2ms);
      }
      idx += 256;
    }
  });

  FakeCave cave(game);
  VipatchSink sink(game);
  sink.onNowPlaying({"Song~Name", "The Artist", "Album", "", "id", 1000});
  CHECK(sink.start(pipe));

  // A: on air
  std::this_thread::sleep_for(1000ms);
  CHECK(sink.ringReady());
  CHECK(cave.consumed > 40000);  // ~1 s at 48 kHz minus start-up
  CHECK(cave.discontinuities == 0);
  char title[96] = {};
  game.read(vp::kEbootBase + vp::kRvaTitle, title, sizeof title - 1);
  CHECK(std::string(title) == "Spotify~n~Song-Name~n~The Artist");
  CHECK(std::abs(game.get<float>(kState + 0x20) - 0.7f / 32768.0f) < 1e-9f);
  std::printf("on-air: %llu frames, title \"%s\" ok\n", (unsigned long long)cave.consumed.load(), title);

  // B: station not tuned, game running -> station keeps running (drain at game rate)
  cave.tuned = false;
  uint64_t out0 = pipe.stats().framesOut;
  std::this_thread::sleep_for(2600ms);
  CHECK(sink.offAir());
  uint64_t drained = pipe.stats().framesOut - out0;
  CHECK(drained > 25000 && drained < 90000);  // ~1.1 s of game time after the 1.5 s grace
  std::printf("off-air: drained %llu frames ok\n", (unsigned long long)drained);

  // C: pause menu -> game clock stops -> no drain
  cave.paused = true;
  std::this_thread::sleep_for(100ms);
  out0 = pipe.stats().framesOut;
  std::this_thread::sleep_for(1000ms);
  CHECK(pipe.stats().framesOut - out0 < 1000);
  std::puts("pause menu: held ok");

  // D: back on air
  cave.paused = false;
  cave.tuned = true;
  uint64_t c0 = cave.consumed;
  std::this_thread::sleep_for(600ms);
  CHECK(!sink.offAir());
  CHECK(cave.consumed - c0 > 20000);
  CHECK(cave.discontinuities <= 1);  // one jump where the station moved on
  std::puts("re-tune: ok");

  // E: Spotify skip -> game ring flushed
  uint32_t fr0 = game.get<uint32_t>(kState + 0x40);
  pipe.requestFlush();
  std::this_thread::sleep_for(100ms);
  CHECK(game.get<uint32_t>(kState + 0x40) == fr0 + 1);
  CHECK(game.get<uint32_t>(kState + 0x44) == fr0 + 1);
  std::puts("flush: ok");

  // F: volume
  sink.setVolume(40);
  std::this_thread::sleep_for(50ms);
  CHECK(std::abs(game.get<float>(kState + 0x20) - 0.4f / 32768.0f) < 1e-9f);

  producing = false;
  producer.join();
  sink.stop();

  // label limits
  std::string l = VipatchSink::formatLabel("Spotify", std::string(200, 'x'), std::string(200, 'y'));
  CHECK(l.size() <= vp::kTitleMax);
  std::string u = VipatchSink::formatLabel("S", std::string(35, 'a') + "\xC3\xA9\xC3\xA9", "");
  CHECK(u.back() != '\xC3');  // never split a UTF-8 sequence
  std::puts("label: ok");
}

// ---- wheel icon ----
struct FakeIcon {  // VI-Patch's published icon entry + texture objects, as ip_tick leaves them
  FakeGame& g;
  uint64_t pix;
  FakeIcon(FakeGame& game, uint64_t grc, uint64_t pixmem, int entry = 0) : g(game), pix(pixmem) {
    const uint64_t B = vp::kEbootBase, img = grc + 0x10000, ui = grc + 0x20000, p60 = grc + 0x30000;
    const uint64_t e = B + vp::kRvaIpEnt0 + entry * vp::kIpEntStride;
    uint64_t ent[3] = {grc, img, ui};
    g.write(e, ent, sizeof ent);
    g.put<uint64_t>(img + 0x10, ui);
    g.put<uint64_t>(ui, B + vp::kRvaUiTexVtable);
    g.put<uint64_t>(ui + 0x60, p60);
    g.put<uint64_t>(p60, grc);
    g.put<uint16_t>(grc + vp::kGrcDims, 128);
    g.put<uint16_t>(grc + vp::kGrcDims + 2, 128);
    g.put<uint16_t>(grc + vp::kGrcRefcount, 2);
    g.put<uint64_t>(grc + vp::kGrcPixels, pixmem);
    g.put<uint64_t>(B + vp::kRvaIpCur, e);
  }
  std::vector<uint8_t> pixels() {
    std::vector<uint8_t> v(kIconBytes);
    g.read(pix, v.data(), v.size());
    return v;
  }
};

static void iconTest() {
  FakeGame game;
  PcmPipeline pipe(48000, {48000, 2}, 200);
  FakeCave cave(game);
  VipatchSink sink(game);
  CHECK(sink.start(pipe));
  std::vector<uint8_t> art(kIconBytes);
  for (size_t i = 0; i < art.size(); ++i) art[i] = uint8_t(i * 7 + (i >> 9));

  // Cover arrives before VI-Patch has built its icon: nothing written, no crash.
  sink.onCoverArt(art);
  std::this_thread::sleep_for(700ms);
  CHECK(sink.iconWrites() == 0);

  // VI-Patch publishes its texture: the art lands in its pixel memory.
  FakeIcon icon(game, 0x300000000ull, 0x400000100ull);
  std::this_thread::sleep_for(800ms);
  CHECK(icon.pixels() == art);
  const uint64_t w1 = sink.iconWrites();
  std::puts("icon: written after VI-Patch published its texture");

  // Something else (VI-Patch folder switch) overwrites it: re-asserted.
  std::vector<uint8_t> zero(512, 0);
  game.write(icon.pix, zero.data(), zero.size());
  std::this_thread::sleep_for(800ms);
  CHECK(icon.pixels() == art && sink.iconWrites() == w1 + 1);

  // New track: new art.
  std::vector<uint8_t> art2(kIconBytes, 0x42);
  sink.onCoverArt(art2);
  std::this_thread::sleep_for(800ms);
  CHECK(icon.pixels() == art2);

  // Texture no longer valid (refcount 0 = unpinned): must not be touched.
  game.put<uint16_t>(0x300000000ull + vp::kGrcRefcount, 0);
  std::vector<uint8_t> marker(kIconBytes, 0x11);
  game.write(icon.pix, marker.data(), marker.size());
  sink.onCoverArt(art);
  std::this_thread::sleep_for(800ms);
  CHECK(icon.pixels() == marker);
  // Wrong vtable / wrong size / misaligned pixels: also refused.
  game.put<uint16_t>(0x300000000ull + vp::kGrcRefcount, 2);
  game.put<uint64_t>(0x300000000ull + 0x20000, 0x1234);
  std::this_thread::sleep_for(800ms);
  CHECK(icon.pixels() == marker);
  std::puts("icon: refuses unpinned / foreign textures");

  // VI-Patch rebuilt its pictures (new texture, entry 1): follows it.
  FakeIcon icon2(game, 0x500000000ull, 0x600000000ull, 1);
  std::this_thread::sleep_for(800ms);
  CHECK(icon2.pixels() == art);
  sink.stop();
  std::puts("icon: follows a rebuilt texture");
}

// ---- control port ----
static int bindUdp(uint16_t port) {
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a)) { close(s); return -1; }
  return s;
}
static std::string send(const char* cmd, bool wantReply = false) {
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  timeval tv{0, 300000};
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(vp::kControlPort);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sendto(s, cmd, std::strlen(cmd), 0, reinterpret_cast<sockaddr*>(&a), sizeof a);
  char b[256] = {};
  if (wantReply) recv(s, b, sizeof b - 1, 0);
  close(s);
  return b;
}

static void controlTest() {
  // A stand-in vi-radio.elf that exits (frees its ports) on "stop".
  int lock = bindUdp(vp::kLockPort), ctl = bindUdp(vp::kControlPort);
  if (lock < 0 || ctl < 0) { std::puts("control: ports 9112/9118 busy on host, skipped"); return; }
  std::thread fakePlayer([&] {
    char b[64];
    ssize_t n = recv(ctl, b, sizeof b, 0);
    CHECK(n == 4 && !std::memcmp(b, "stop", 4));
    close(ctl);
    close(lock);
  });

  std::atomic<int> nexts{0}, prevs{0}, vol{-1}, paused{-1};
  VipatchControl c;
  VipatchControl::Handlers h;
  h.next = [&] { nexts++; };
  h.prev = [&] { prevs++; };
  h.setPaused = [&](bool p) { paused = p; };
  h.setVolume = [&](int v) { vol = v; };
  h.status = [] { return std::string("playing 1/1 vol 40 mode always Spotify"); };
  CHECK(c.start(h));  // takes over from the stand-in
  fakePlayer.join();

  send("next"); send("next"); send("prev"); send("pause"); send("vol 40");
  CHECK(send("status", true) == "playing 1/1 vol 40 mode always Spotify");
  send("stop");  // must be ignored
  std::this_thread::sleep_for(100ms);
  CHECK(nexts == 2 && prevs == 1 && paused == 1 && vol == 40);
  CHECK(bindUdp(vp::kLockPort) < 0);  // still holding 9118 -> VI-Patch sees "player running"
  send("resume");
  std::this_thread::sleep_for(50ms);
  CHECK(paused == 0);
  c.stop();
  std::puts("control: takeover + commands ok");
}

int main() {
  sinkTest();
  iconTest();
  controlTest();
  std::puts("all vipatch tests passed");
}

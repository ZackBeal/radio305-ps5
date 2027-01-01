// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// sink=native: our own audio path into GTA VI's radio, without ever stopping the game (see
// docs/gta6-radio-re.md and docs/history/native-radio-plan.md).
//
// Once the game's radio is live, BlockMapper gives us an RWX block at a fixed address right after
// the image (made through a one-shot bootstrap the game's own audio thread runs; reused if an
// earlier run left it). Our mixer (src/game/mixer/mixer.c) goes into it, and the radio wave
// player's vtable slot 0 is pointed at it with one live 8-byte write. The mixer calls whatever
// slot 0 held before (GenerateFrame, or another mod's hook), then, for players
// of the target station, writes this mixer tick's 256 frames from the ring into their channel
// buffers. This sink keeps that ring fed from the pipeline (<= 0.3 s ahead), follows skips
// (flush), other mods re-hooking and game restarts. On stop it puts the old pointer back and
// disables the mixer; the block stays (the game's process owns it) for the next run.
//
// Target station: a hidden station (default Thrillbilly 0xFD094486; sound id read from the
// station list). With setTakeover(true) (always, in the payload) StationTakeover (src/game/)
// unlocks it, names it and shows the song, which this sink feeds (it is a MetadataSink too), and
// the wheel's triggers, the icon and the live label follow. Without it (unit tests): audio only.
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../audio/leveler.hpp"
#include "../game/block_mapper.hpp"
#include "../game/game_kernel.hpp"
#include "../game/game_memory.hpp"
#include "../game/radio_hint.hpp"
#include "../game/settings_menu.hpp"
#include "../game/sig_values.hpp"
#include "../game/station_icon.hpp"
#include "../game/station_takeover.hpp"
#include "../game/trigger_gesture.hpp"
#include "../game/wheel_refresh.hpp"
#include "../source/controllable.hpp"
#include "sinks.hpp"

namespace sr {

// = struct St in src/game/mixer/mixer.c (mixer.c's _Static_asserts pin the offsets).
struct MixerState {
  uint64_t old, mixer, engine;
  uint32_t poolOff, tickOff, target, wpos, rpos, lastTick;
  float gain;
  uint32_t calls, hits, ticks, under, enabled;
  uint64_t owner;  // at +0x48 (natural alignment, as in mixer.c)
  uint32_t ownerTick, silenced, switches;
  uint32_t jobSeq;  // +0x5C: copy jobs (the wheel icon), see mixer.c
  uint64_t jobSrc, jobDst, jobSlot, jobTex;
  uint32_t jobLen, jobDone, jobOk, jobRefused, jobBusy;
  float lastL, lastR;  // +0x94: the fade-out's start
  uint32_t quiet;      // +0x9C
};
static_assert(offsetof(MixerState, quiet) == 0x9C && offsetof(MixerState, wpos) == 0x24 && offsetof(MixerState, rpos) == 0x28 &&
                  offsetof(MixerState, gain) == 0x30 && offsetof(MixerState, enabled) == 0x44 &&
                  offsetof(MixerState, owner) == 0x48 && offsetof(MixerState, switches) == 0x58 &&
                  offsetof(MixerState, jobSeq) == 0x5C && offsetof(MixerState, jobSrc) == 0x60 &&
                  offsetof(MixerState, jobLen) == 0x80 && offsetof(MixerState, jobBusy) == 0x90 &&
                  sizeof(MixerState) == 0xA0,
              "MixerState must match mixer.c");

class NativeSink final : public PcmSink, public MetadataSink {
 public:
  static constexpr uint32_t kStationHash = 0xFD094486u;  // Thrillbilly Mud Club Radio
  static constexpr uint64_t kBlockSize = 0x40000;
  static constexpr uint64_t kOffState = 0x1000, kOffRing = 0x4000;
  static constexpr uint32_t kRingFrames = 16384;  // = mixer.c RING
  static constexpr uint32_t kHighWater = 48000 * 3 / 10;

  // Signature tables in order of preference (e.g. the console's gta6-sigs.txt, then the built-in
  // one). The first whose live checks match the running game is used; one without checks (an
  // older export) is allowed only by explicit opt-in if none matches.
  struct SigTable {
    std::string origin;  // for the log
    SigValues values;
    std::string titleId;  // built-in: the game Title ID this table is for (empty = any)
    bool builtin = false;  // compiled-in table: never the unchecked fallback, checked against titleId
    bool audited = false;  // audited against a live game session
    SigTable() = default;
    // origin and values stay first so existing 2-argument braces keep working.
    SigTable(std::string o, SigValues v, std::string t = {}, bool b = false, bool a = false)
        : origin(std::move(o)), values(std::move(v)), titleId(std::move(t)), builtin(b), audited(a) {}
  };
  NativeSink(GameMemory& mem, GameKernel& kern, std::vector<SigTable> tables, bool allowUnchecked = false)
      : mem_(mem), kern_(kern), mapper_(mem, kern), tables_(std::move(tables)), allowUnchecked_(allowUnchecked) {
    // The hint controller starts in step with hintMode_ (Auto) and the default capabilities.
    hintCtrl_.setMode(hintMode());
    hintCtrl_.setCapabilities(0, HintCapabilities{true, PauseAction::None, false, false, std::string()});
  }
  NativeSink(GameMemory& mem, GameKernel& kern, SigValues sigs)
      : NativeSink(mem, kern, std::vector<SigTable>{{"test", std::move(sigs)}}) {}
  const std::string& sigsOrigin() const { return sigsOrigin_; }  // the table in use; empty until chosen
  bool sigsAudited() const { return sigsAudited_; }  // the chosen table (and image) passed the audited gates
  bool noTrackEnabled() const { return noTrackOn_; }  // M3 gate result for the chosen table
  bool codeReadable() const { return codeReadable_; }  // the code probe (mdbg) could read game code this session
  bool iconSigsOk() const { return iconSigsOk_.load(); }
  bool settingsSigsOk() const { return settingsSigsOk_.load(); }
  bool sigsRefused() const { return sigsRefused_; }  // no table fits the running game (already notified)
  ~NativeSink() override { stop(); }

  const char* name() const override { return "native"; }
  AudioFormat format() const override { return {48000, 2}; }
  bool start(PcmPipeline& pipe) override;
  void stop() override;
  bool handlesOffAir() const override { return true; }

  void setVolume(int v) { volume_ = v < 0 ? 0 : v > 100 ? 100 : v; gainDirty_ = true; }
  int volume() const { return volume_.load(); }
  void setBoostDb(float db) { leveler_.setBoostDb(db); }
  // Our station takeover (unlock, name + song text, no game song line, triggers, icon). Set
  // before start().
  void setTakeover(bool on) { takeover_ = on; }
  void setSongLine(bool on) { songLineCfg_ = on, songLineOn_ = on; }  // before start()
  void setStationHash(uint32_t h) { hash_ = h; }
  void setChannel(const std::string& name);  // first line of the station's name ("Spotify")
  // MetadataSink: the song shown under the channel name (takeover only).
  void onNowPlaying(const NowPlaying& np) override;
  StationTakeover::Status takeoverStatus() const { return tkStatus_; }
  // Wheel triggers on our station (takeover only): L2 previous, R2 next, L2+R2 next channel,
  // Triangle play/pause (TriggerGesture). The handler runs on its own thread, never on the audio one.
  void setOnInput(std::function<void(TriggerGesture::Event)> h) { onInput_ = std::move(h); }
  // Periodic housekeeping (~500 ms) on the input thread, never on the audio thread. Runs even
  // without setOnInput and stops cleanly on stop().
  void setOnTick(std::function<void()> cb) { onTick_ = std::move(cb); }
  // The trigger hint line (the game's button glyphs) under the song: Off = none, Minimal = compact,
  // Auto = expanded until the listener knows the controls, Always = expanded (RadioHintController).
  // setHint(bool) keeps the old switch: on = Always, off = Off.
  void setHintMode(HintMode m);
  HintMode hintMode() const { return clampHintMode(hintMode_.load()); }
  void setHint(bool on) { setHintMode(on ? HintMode::Always : HintMode::Off); }
  bool hint() const { return hintMode() != HintMode::Off; }
  // The hint line: Triangle play/pause, L2 or R2 skip; L2+R2 together = the next input (Spotify, music folders).
  static constexpr const char* kHintSkip = "~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip";
  static constexpr const char* kHintInputs = "~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input";
  static constexpr const char* kHintInputOnly = "~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input";  // nothing to skip
  // Builds the wheel hint (the game's button glyphs) for a mode, via NativeWheelHintAdapter:
  // Play/Pause (Triangle) on the left when pause != None, Skip (L2/R2) in the middle when
  // skippable, and Input (L2+R2) on the right when multiInput (Minimal drops Input (L2+R2) when a
  // Skip or Pause is shown; Off gives nothing). A non-empty hint file override applies as a
  // complete replacement only while skippable (never resurrecting Skip on DLNA or idle Spotify).
  static std::string buildHint(bool skippable, PauseAction pause, bool multiInput,
                               const std::string& customMulti, const std::string& customSingle,
                               HintMode mode = HintMode::Always);
  // Preview file: line 1 replaces the hint with several inputs, line 2 (optional) with one;
  // picked up within a second, shown at once in an open wheel (live label).
  static constexpr const char* kHintFile = "/data/radio305/wheel-hint.txt";
  // Rebuild the open wheel's label when our text changes (WheelRefresh): Off, Watch (log only), On.
  // Any thread; the sink thread recreates/resets its WheelRefresh when the value changes.
  void setLiveLabel(WheelRefresh::Mode m) { liveLabel_.store(int(m)); }
  void setLiveLabel(int m) { liveLabel_.store(m); }  // 0 Off, 1 Watch, 2 On (as liveLabel() returns)
  int liveLabel() const { return liveLabel_.load(); }
  // Album art on our station's wheel icon (StationIcon); off = the station's own icon.
  void setIcon(bool on) { iconOn_.store(on); }
  void setWheelIcon(bool on) { iconOn_.store(on); }
  bool wheelIcon() const { return iconOn_.load(); }
  // The Pause -> Settings -> Audio rows (SettingsMenu); set before start() for the on/off.
  void setSettingsMenu(bool on) { settingsMenuOn_.store(on); }
  // Live values for the settings menu: any thread, after start() once the sources it reads
  // exist. readLive runs on the sink thread for each poll; onChanged runs on the settings
  // worker thread (never the sink thread) with the SettingsMenu::kChanged* mask of the
  // fields that changed, so it may touch the sources and the config file directly.
  void setSettingsConfig(SettingsMenuOptions opts, SettingsValues initial,
                         std::function<SettingsValues()> readLive,
                         std::function<void(const SettingsValues&, uint32_t)> onChanged) {
    std::lock_guard<std::mutex> l(settingsMu_);
    settingsOpts_ = std::move(opts);
    settingsInitial_ = initial;
    settingsReadLive_ = std::move(readLive);
    settingsOnChanged_ = std::move(onChanged);
    settingsConfigured_ = true;
  }
  // MetadataSink: the album art (128x128 RGBA) for the icon (takeover only). Any thread.
  void onCoverArt(const std::vector<uint8_t>& rgba) override;
  // A music folder's (or song's) picture, 128x128 RGBA; empty = our "no artwork" picture. Any thread.
  void setFolderPicture(const std::vector<uint8_t>& rgba);
  // Channels behind the station (> 1 adds the L2+R2 hint to the station's text). Any thread.
  void setChannelCount(int n);
  // Whether more than one input is enabled (> 1 adds the L2+R2 hint). Any thread: the settings
  // worker may call this directly.
  void setMultiInput(bool on);
  // Whether the input has something to skip (Spotify with nothing playing hasn't): the hint
  // then only offers the input switch, or nothing with a single input. Any thread.
  void setSkippable(bool on);
  // The Skip / Pause or Play hint state together. Any thread. Each change of the state goes to
  // the hint controller (textMu_); textGen_ moves only when its line does.
  void setControls(bool skippable, PauseAction pause);
  bool installed() const { return block_ != 0; }
  bool offAir() const { return offAir_; }

  // start() without the thread (tests drive step() themselves).
  bool prepare(PcmPipeline& pipe);
  // One step of the sink thread (public for tests; start() runs it every 10 ms).
  void step(double nowSeconds);
  // Old pointer back into slot 0 and the mixer disabled (the sink thread does this on stop).
  void uninstall();
  BlockMapper& mapper() { return mapper_; }  // tests: fake clock

  // Where the bootstrap and the block go, from the end of the eboot's bss (sigscan export
  // image.bss_end): 0x800 into the free tail after it (2026-12-09: 0xE7C5D00), and the third
  // 256 KB slot after the image (0xE880000; VI-Patch's block takes the first), or, if something
  // else holds that one, one of the next kBlockChoices - 1 slots.
  // The bootstrap window: six candidates in the bss tail page first (live-tested; all statically
  // unreferenced and not in the patch set, docs/gta6-radio-re.md task C). A frame-generation mod
  // keeps its data and menu rows in that page too (issue #3: all six in use), so for the audited
  // image only, eight more sit in the RELRO segment's page padding (0xA3ED9E0..0xA3F0000, after the
  // process parameters: zero fill no code, pointer, relocation or patch refers to). The mapper
  // still checks every byte live and skips the rest of the tail once one tail window is in use.
  static constexpr int kBssGapChoices = 6;
  static constexpr int kRelroGapChoices = 8;
  static constexpr int kGapChoices = kBssGapChoices + kRelroGapChoices;
  // Safe .bss pocket windows beside another mod's reserved .bss area (PPSA01547: ps5-fg-ng
  // PR #281 holds 0xE6E1DB0..0xE6E2928 and 0xE6E3000..0xE6E4000, leaving 0xE6E2B00..0xE6E2F00 free).
  // Tried only for the compiled-in audited table matching the image, after the RELRO windows.
  static constexpr int kSafeBssGapChoices = 4;
  static uint64_t gapFor(uint64_t bssEnd) { return gapFor(bssEnd, 0); }
  // Audited builds: the image facts a checked signature table must match to be treated as
  // audited (title id, bss end, libkernel GOT entries, wave player vtable/GenerateFrame, audio
  // engine, radio manager, mixer, station_current_track), and the RELRO tail windows for its
  // bootstrap. skipBssTail: the .bss tail page lies inside another mod's reserved area (FGNG
  // PR #281 reserves 0xE6E2000..0xE6E4000 on PPSA01547), so the shared tail windows are never
  // used there; the RELRO windows and safeBssGaps are used instead.
  struct AuditedBuild {
    const char* titleId;
    uint64_t bssEnd, relroFileEnd, relroMapEnd, gotMprot, gotErr, waveVtable, waveGenerate;
    uint64_t audioEngine, radioMgr, mixer, currentTrack;
    bool skipBssTail;
    uint64_t relroGaps[kRelroGapChoices];
    uint64_t safeBssGaps[kSafeBssGapChoices];
  };
  static constexpr AuditedBuild kAuditedBuilds[3] = {
      // PPSA38500 01.002.001
      {"PPSA38500", 0xE7C54E8, 0xA3ED9E0, 0xA3F0000, 0xA3EA9A8, 0xA3EA5F0, 0xA395598, 0x6049F0,
       0xE7BB860, 0xDCEC6C0, 0xDD42B98, 0x1B482B0, false,
       {0xA3EDC40, 0xA3EDE80, 0xA3EE450, 0xA3EE5C0, 0xA3EEC00, 0xA3EEEC0, 0xA3EF240, 0xA3EE040},
       {0, 0, 0, 0}},
      // PPSA01547 01.003.001
      {"PPSA01547", 0xE6E1DA8, 0xA349B50, 0xA34C000, 0xA346AA0, 0xA3466E0, 0xA2F1688, 0x5CC5E0,
       0xE6D7F80, 0xDC08A10, 0xDC5F198, 0xF9C0B0, true,
       {0xA349E00, 0xA34A000, 0xA34A600, 0xA34A800, 0xA34AE00, 0xA34B100, 0xA34B400, 0xA34B800},
       // The free upper .bss pocket 0xE6E2B00..0xE6E2F00 (middle-out safest order), all 256-byte aligned.
       {0xE6E2C00, 0xE6E2D00, 0xE6E2E00, 0xE6E2B00}},
      // PPSA38500 01.003.001: assumed identical to PPSA01547 01.003.001 (maintainer decision:
      // shipped without verification on this title, experimental). NOT verified on PPSA38500.
      {"PPSA38500", 0xE6E1DA8, 0xA349B50, 0xA34C000, 0xA346AA0, 0xA3466E0, 0xA2F1688, 0x5CC5E0,
       0xE6D7F80, 0xDC08A10, 0xDC5F198, 0xF9C0B0, true,
       {0xA349E00, 0xA34A000, 0xA34A600, 0xA34A800, 0xA34AE00, 0xA34B100, 0xA34B400, 0xA34B800},
       {0xE6E2C00, 0xE6E2D00, 0xE6E2E00, 0xE6E2B00}},
  };
  // bss end AND title id; falls back to the first bss-end match when the title is empty or matches none.
  static const AuditedBuild* auditedBuildForBss(uint64_t bssEnd, const std::string& titleId) {
    const AuditedBuild* first = nullptr;
    for (const auto& ab : kAuditedBuilds) {
      if (ab.bssEnd != bssEnd) continue;
      if (!first) first = &ab;
      if (titleId.empty() || titleId == ab.titleId) return &ab;
    }
    return first;
  }
  // First row with this bss end (PPSA01547 01.003.001 and PPSA38500 01.003.001 share it and have
  // identical windows, so the bss-end-only lookup is enough for gapFor()).
  static const AuditedBuild* auditedBuildForBss(uint64_t bssEnd) { return auditedBuildForBss(bssEnd, std::string()); }
  // Back-compat aliases for the PPSA38500 01.002.001 build.
  static constexpr uint64_t kAuditedBssEnd = kAuditedBuilds[0].bssEnd;
  static constexpr uint64_t kRelroFileEnd = kAuditedBuilds[0].relroFileEnd, kRelroMapEnd = kAuditedBuilds[0].relroMapEnd;
  static constexpr uint64_t kAuditedGotMprotect = kAuditedBuilds[0].gotMprot, kAuditedGotError = kAuditedBuilds[0].gotErr;
  static uint64_t gapFor(uint64_t bssEnd, int i) {
    static constexpr uint64_t kOff[kBssGapChoices] = {0x800, 0x600, 0xA00, 0x300, 0x1B00, 0x1D00};
    if (i < 0 || i >= kGapChoices || bssEnd > UINT64_MAX - 0x4000) return 0;
    if (i < kBssGapChoices) return ((bssEnd + 0xFF) & ~0xFFull) + kOff[i];
    const AuditedBuild* ab = auditedBuildForBss(bssEnd);
    return ab ? ab->relroGaps[i - kBssGapChoices] : 0;
  }
  static uint64_t blockFor(uint64_t bssEnd) { return ((((bssEnd + 0x3FFF) & ~0x3FFFull) + 0x3FFFF) & ~0x3FFFFull) + 0x80000; }
  static constexpr int kBlockChoices = 4;
  static uint64_t blockFor(uint64_t bssEnd, int i) { return blockFor(bssEnd) + uint64_t(i) * kBlockSize; }
  // Our mark in the block (+ the block's own address): a later run tells our block from
  // someone else's mapping at the same place.
  static constexpr uint64_t kOffTag = 0x3F000;
  static constexpr char kTag[8] = {'S', 'R', 'B', 'L', 'O', 'C', 'K', '1'};

 private:
  struct Addrs {  // module-relative values from the signature table
    uint64_t vt = 0, gen = 0, soundId = 0, channels = 0, buffers = 0, mixer = 0, pool = 0, engine = 0, tick = 0, mgr = 0,
             count = 0, list = 0, asset = 0;
    uint64_t bssEnd = 0, gotMprot = 0, gotErr = 0;
    uint64_t wheel = 0, callbacks = 0, currentTrack = 0, tCount = 0, tBitmap = 0, tPool = 0, tStride = 0;  // takeover
    uint64_t tuned = 0, textVtable = 0;
    uint64_t listDirty = 0, reception = 0;  // radio_mgr.list_dirty (takeover), station.reception (geofence)
    uint64_t vehVt = 0, vehEvict = 0, portVt = 0, portEvict = 0, evictSlot = 0;  // emitter vtables + eviction
    uint64_t vehChecks[4] = {}, portChecks[4] = {};  // immutable slot values (module base + expected RVA)
    uint64_t pad0 = 0, padHeld = 0, cbVtable = 0;                                                         // input
    uint64_t events = 0;  // live label (optional)
    uint64_t ui = 0, uiCount = 0, iconBuckets = 0, iconCounts = 0, iconPages = 0, iconSlots = 0, iconVt = 0;  // icon (optional)
    uint64_t setTextLookup = 0, setTabHashOff = 0, setTabPopulate = 0, setTabEnumFn = 0;                      // settings menu (optional)
    uint64_t setAddRow = 0, setRowPool = 0, setCommitRet = 0, setRowVtable = 0;
    uint64_t setAttrCategory = 0, setAttrSection = 0, setAttrTitle = 0, setAttrDesc = 0;
    uint64_t setAttrSort = 0, setAttrWidget = 0, setAttrUmin = 0, setAttrUmax = 0;
    uint64_t setAttrUstep = 0, setAttrSmin = 0, setAttrSmax = 0, setAttrSstep = 0, setAttrNosave = 0;
  };
  void stepTakeover(double now);
  void pollInput(double now);
  // The radio wheel is open: its station callback is registered (fills mgr, the radio manager,
  // for wheelStationIsOurs; one read group). The tuned station is read only when this holds.
  bool wheelCallbackOpen(uint64_t& mgr);
  bool wheelStationIsOurs(uint64_t mgr);  // the tuned station is ours (after wheelCallbackOpen)
  void syncText(double now);              // sink thread: pushes the text once it has settled
  void applyCapsLocked();                 // textMu_ held: the hint controller's capabilities
  bool resolve(double now);
  bool install(double now);
  // Process identity: follows the attached game (pid + image base); a change drops everything
  // resolved for the old one. resetResolvedState() = signature/address state; resetSessionHandles()
  // = the live block's session (takeover, icon, settings, wheel, input, block_).
  bool followGame();
  void resetResolvedState();
  void resetSessionHandles();
  void publishHealth(uint32_t ticks, double playersPerTick, uint32_t underruns);
  bool addVa(uint64_t rva, uint64_t span, uint64_t& out) const;  // overflow-safe base_ + rva
  bool isExecutableCode(uint64_t va);
  bool isCandidateBlock(uint64_t va) const;
  bool isValidChainTarget(uint64_t va, uint64_t genVa, uint64_t selfBlock, bool rejectCandidates);
  void rejectChain(const char* why);  // logs a refused chain target once, until the reason changes
  bool isOurBlock(uint64_t b);  // our tag, or (a block from before the tag) our mixer state
  bool writeFrames(const int16_t* f, uint32_t n);
  bool probeCodeEntry(uint64_t va);  // a code entry reads as real bytes (not a stale/zero buffer)
  int targetSoundId();
  void sleepS(double s);

  GameMemory& mem_;
  GameKernel& kern_;
  BlockMapper mapper_;
  int sigPid_ = -1;      // the game process the signature state was resolved for (-1 = none)
  uint64_t base_ = 0;    // its image base (0 = none); every game address is base_ + an RVA
  std::string attachedTitleId_;  // the attached game's matched title id (M8)
  bool wasAttached_ = false;
  double nextAttach_ = 0;
  static constexpr double kSigStartupGraceS = 15.0;  // a signature mismatch is final only after this long
  std::vector<SigTable> tables_;
  bool allowUnchecked_;
  SigValues sigs_;           // the chosen table
  std::string sigsOrigin_;   // its origin; empty until chosen
  bool sigsHaveChecks_ = false;  // the chosen table carries live checks
  bool sigsAllChecksMatched_ = false;  // every live check matched (100%, not just the 3/4 verdict)
  bool sigsAudited_ = false;     // chosen table is audited (or the audited image facts matched)
  bool sigsBuiltinAudited_ = false;  // chosen table is a compiled-in audited table with all checks matched
  bool noTrackOn_ = false;       // M3 gate: NoTrackHook allowed for this table
  bool codeProbed_ = false;      // the once-per-session code probe ran (sink thread)
  bool codeReadable_ = true;     // the probe found readable code (mdbg did not refuse, stale or zero-fill)
  bool sigsRefused_ = false; // no table fits this game: never install
  bool chooseSigs(double now);  // now < 0: from prepare(), no timer and no refusal on a mismatch
  Addrs a_;
  bool resolved_ = false;
  double sigFirstMismatchT_ = -1.0;  // when the current mismatch first showed (< 0 = none)
  bool sigRetryLogged_ = false;
  std::vector<uint64_t> candidateBlocks_;  // absolute: the block candidates (blockFor order), from resolve()
  const char* lastRechainWhy_ = nullptr;   // the last refused chain target (logged once per reason)
  int target_ = -1;  // the sound id our mixer serves (MixerState.target)
  std::vector<uint64_t> gaps_;  // bootstrap window candidates (absolute), from resolve()
  size_t sharedGaps_ = 0;       // how many of them lie in the bss tail (other mods use it too)
  uint32_t hash_ = kStationHash;
  bool takeover_ = false;
  bool songLineCfg_ = false;  // configured (setSongLine)
  bool songLineOn_ = false;   // this session: off when the song line's signatures are missing
  SongLineAddrs songLineAddrs_;
  std::unique_ptr<StationTakeover> tk_;
  std::atomic<StationTakeover::Status> tkStatus_{StationTakeover::Status::Waiting};
  const char* tkWhy_ = nullptr;
  std::mutex textMu_;  // the track info, from the metadata threads
  std::string channel_ = "Spotify", title_, artist_;
  std::atomic<uint64_t> textGen_{1};
  uint64_t tkTextGen_ = 0;
  std::atomic<int> channels_{1};
  bool skippable_ = true;  // textMu_
  PauseAction pauseAction_ = PauseAction::None;  // textMu_
  // input: polled from the sink thread, handled on inputThread_
  TriggerGesture gesture_;
  double nextPoll_ = 0;
  bool wasOpen_ = false;
  std::function<void(TriggerGesture::Event)> onInput_;
  std::function<void()> onTick_;
  std::atomic<int> hintMode_{int(HintMode::Auto)};  // a HintMode, clamped on read
  RadioHintController hintCtrl_;                     // guarded by textMu_
  void checkHintFile(double now);
  double nextHintCheck_ = 0;
  long long hintStamp_ = -1;
  std::atomic<int> liveLabel_{int(WheelRefresh::Mode::On)};
  int appliedLiveLabel_ = -1;  // sink thread: the mode wr_ was built for (-1 = none yet)
  void applyLiveLabel();       // sink thread: recreate/reset wr_ after a setLiveLabel change
  std::unique_ptr<WheelRefresh> wr_;
  // icon: pictures are encoded on artThread_ (BC7, 256x256), handed to icon_ on the sink thread
  void stepIcon(double now);
  void stepSettings(double now);
  void applyWheelIcon();  // sink thread: restore/re-trigger after a setIcon/setWheelIcon change
  void queueArt(const std::vector<uint8_t>& rgba);
  std::atomic<bool> iconOn_{true};
  int appliedIconOn_ = -1;  // sink thread: iconOn_ as last applied (-1 = none yet)
  std::atomic<bool> iconSigsOk_{false};  // icon signatures were present at resolve()
  std::unique_ptr<StationIcon> icon_;
  const char* iconWhy_ = nullptr;
  std::thread artThread_;
  std::mutex artMu_;
  std::condition_variable artCv_;
  std::vector<uint8_t> artIn_;                         // guarded by artMu_
  bool artPending_ = false;                            // guarded by artMu_
  std::shared_ptr<const std::vector<uint8_t>> art_;    // guarded by artMu_ (null = the station's own icon)
  std::atomic<uint64_t> artGen_{0};
  uint64_t iconGen_ = 0;
  uint64_t pendGen_ = 0;  // the text generation waiting to settle, since pendSince_
  double pendSince_ = 0;
  // settings menu: configured from any thread (settingsMu_), created/stepped on the sink
  // thread; changed rows are queued (settingsWorkMu_) and applied by settingsThread_
  std::atomic<bool> settingsMenuOn_{true};
  std::atomic<bool> settingsSigsOk_{false};  // all settings signatures were present at resolve()
  std::mutex settingsMu_;
  bool settingsConfigured_ = false;                                  // settingsMu_
  SettingsMenuOptions settingsOpts_;                                 // settingsMu_
  SettingsValues settingsInitial_;                                   // settingsMu_
  std::function<SettingsValues()> settingsReadLive_;                 // settingsMu_
  std::function<void(const SettingsValues&, uint32_t)> settingsOnChanged_;  // settingsMu_
  std::unique_ptr<SettingsMenu> settingsMenu_;                       // sink thread
  double settingsRetryAt_ = 0;                                       // sink thread
  bool settingsRefused_ = false;                                     // sink thread
  bool settingsRetryLogged_ = false;                                 // sink thread
  std::thread settingsThread_;
  std::mutex settingsWorkMu_;
  std::condition_variable settingsWorkCv_;
  SettingsValues pendingSettingsVals_;  // guarded by settingsWorkMu_
  uint32_t pendingSettingsMask_ = 0;    // guarded by settingsWorkMu_
  bool settingsStop_ = false;           // guarded by settingsWorkMu_
  std::thread inputThread_;
  std::mutex inputMu_;
  std::condition_variable inputCv_;
  std::deque<TriggerGesture::Event> inputQ_;
  PcmPipeline* pipe_ = nullptr;
  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<int> volume_{100};
  std::atomic<bool> gainDirty_{true}, offAir_{false};
  Leveler leveler_;

  // sink-thread state
  uint64_t block_ = 0, old_ = 0;
  int pid_ = -1;
  uint64_t blockBase_ = 0;  // the image base block_ was installed into (checked before any teardown)
  uint32_t w_ = 0, lastRpos_ = 0, lastCalls_ = 0, lastTick_ = 0;
  bool baselineValid_ = false;  // lastCalls_/lastTick_ were read together (both readable) and are current
  uint32_t lastOffAirTicks_ = 0;  // MixerState::ticks when offAir_ was entered
  bool behind_ = false;  // another hook in slot 0 calls us
  uint8_t targetMisses_ = 0;  // consecutive 1 s checks without our station in the list (reset in install())
  double nextStats_ = 0, nextSummary_ = 0;
  void meter(const int16_t* s, size_t frames, double now);
  double lvSum_ = 0, lvAvg_ = -999, lvMin_ = 999, lvMax_ = -999, lvNextLog_ = 0;
  size_t lvN_ = 0;
  uint32_t lvJumps_ = 0;
  std::string lastMapWhy_;  // the block mapper's last refusal (logged once)
  uint32_t statTicks_ = 0, statHits_ = 0, statUnder_ = 0, statSil_ = 0, statSw_ = 0;
  double lastRposT_ = 0, drainT_ = 0, nextTry_ = 0, nextCheck_ = 0;
  uint64_t seenFlushGen_ = 0;
  std::vector<int16_t> scratch_;
  const char* lastWhy_ = nullptr;
  bool idleDeferLogged_ = false;  // sink thread: the "engine idle, deferring reuse" note is logged once
};

}  // namespace sr

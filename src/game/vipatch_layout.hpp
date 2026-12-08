#pragma once
// VI-Patch "radio inject" interface, as read from ZiZc3/VI-Patch @ 64766a7 (v1.9.5,
// 2026-12-06): src/radioinject/ri.c, src/radio/player/vi_radio.c, src/vipatch.c.
// Every RVA is specific to that VI-Patch release AND the GTA VI build it targets
// (PPSA38500). Re-check these whenever either one updates.
//
// How it works (VI-Patch side, not ours):
//  * vi-patch.elf hooks slot 0 of the game's wave-player vtable. After the game's
//    GenerateFrame, if the wave player belongs to the target station (the hidden
//    "Thrillbilly" station VI-Patch unlocks as "Custom"), the hook overwrites its
//    channel buffers with 256 frames from a ring in game memory. Car radios,
//    portable radios etc. all draw from the same block, so the game's mixer handles
//    3D placement, ducking and pause.
//  * The hook allocates the ring itself with the game's malloc on its first call.
//  * vi-radio.elf (the player we replace) fills the ring through process-memory
//    writes and owns UDP 127.0.0.1:9118 (a "player running" lock) and :9112
//    (text commands from VI-Patch: next/prev/pause/resume/vol N/stop/status/folder N).
#include <cstddef>
#include <cstdint>

namespace sr::vipatch {

inline constexpr const char* kTitleId = "PPSA38500";
inline constexpr uint64_t kEbootBase = 0x400000;  // fixed on every VI-Patch log

// struct RS in ri.c, at eboot base + kRvaState
inline constexpr uint64_t kRvaState = 0xE7C6E00;
inline constexpr uint32_t kMagic = 0x44415249;  // "IRAD", written by vi-patch.elf once installed
struct RiState {
  uint64_t mallocfn;  // +0x00 vi-patch: game malloc
  uint64_t ring;      // +0x08 hook: kRingHeader bytes + kRingFrames * s16 stereo
  uint32_t wpos;      // +0x10 player (us): frames written, monotonic u32
  uint32_t rpos;      // +0x14 hook: frames played
  uint32_t target;    // +0x18 vi-patch: station sound id
  uint32_t clock;     // +0x1C hook: last mixer tick
  float gain;         // +0x20 player (us): volume/100/32768
  uint32_t have;      // +0x24 unused
  uint32_t lock;      // +0x28 hook
  uint32_t ver;       // +0x2C kMagic
  uint32_t calls, hits, under, allocs;  // +0x30 counters
  uint32_t flushreq;   // +0x40 player (us): ++ = drop queued audio
  uint32_t flushseen;  // +0x44 hook
  uint32_t frames;     // +0x48 hook
  uint32_t lastch;     // +0x4C hook
};
static_assert(sizeof(RiState) == 0x50, "RiState layout");
inline constexpr uint64_t kOffWpos = 0x10;
inline constexpr uint64_t kOffGain = 0x20;
inline constexpr uint64_t kOffFlushReq = 0x40;

inline constexpr uint32_t kRingFrames = 65536;  // power of two
inline constexpr uint64_t kRingHeader = 0xC00;  // hook's float scratch block before the PCM
inline constexpr uint32_t kSampleRate = 48000;  // s16 stereo interleaved
inline constexpr uint32_t kBlockFrames = 256;   // consumed per mixer tick, only if >= 256 queued
inline constexpr uint32_t kHighWater = kSampleRate * 3 / 10;  // vi-radio keeps <= 0.3 s queued

// Song label staging text: VI-Patch shows it under the station on the radio wheel.
// "~n~" = the game's line break. Keep it <= 80 bytes (VI-Patch appends a skip hint
// into a 128-byte label).
inline constexpr uint64_t kRvaTitle = 0xE7C6CC0;
inline constexpr size_t kTitleMax = 80;

// Game clock in ms. Stops in the pause menu and runs at 1/10 speed while the radio
// wheel is open. Used to tell "station not tuned" apart from "game paused".
inline constexpr uint64_t kRvaGameMs = 0xAD9857C;

// Vehicle radio object (VI-Patch D3 notes, 01.002.001): [base+0xDCEC6C0] -> radio;
// +0xF98 player's vehicle (0 on foot), +0xF68 tuned station, +0xF90 playing emitter,
// byte +0x1008 radio on. A station's sound id is the u16 at station +0x8 (what the hook
// matches). RiState counters from +0x30: calls, hits, underruns, allocs (u32 each).
inline constexpr uint64_t kRvaRadioObjPtr = 0xDCEC6C0;
inline constexpr uint64_t kOffRadioVehicle = 0xF98, kOffRadioStation = 0xF68, kOffRadioEmitter = 0xF90, kOffRadioOn = 0x1008;
inline constexpr uint64_t kOffStationSoundId = 0x8;
inline constexpr uint64_t kOffCounters = 0x30;

// ---- Wheel icon (vipatch.c "iconpick v2", ip_* / ic_check_tex / ip_folder_changed) ----
// VI-Patch makes its own 128x128 RGBA UI texture per folder, pins it (+1 refcount at
// grc+0x46) and hands it to the wheel through a hook. To change the picture it simply
// overwrites the texture's pixel memory (grc+0x18, linear RGBA, pitch 512, 64 KiB),
// which "shows at once even with the wheel open". We do the same with the album art,
// after the same validation VI-Patch does.
inline constexpr uint64_t kRvaIpCave = 0xE802D00;
inline constexpr uint64_t kRvaIpCur = kRvaIpCave + 0x88;   // u64 VA of the entry handed out, 0 = off
inline constexpr uint64_t kRvaIpEnt0 = kRvaIpCave + 0xC0;  // entries {u64 grc, u64 img, u64 uitex}
inline constexpr uint64_t kIpEntStride = 0x18;
inline constexpr int kIpMaxEntries = 16;                   // FIC_MAX
inline constexpr uint64_t kRvaUiTexVtable = 0xA3E5C50;     // RI_TEX_VT
inline constexpr uint64_t kGrcPixels = 0x18;               // u64 pixel memory
inline constexpr uint64_t kGrcDims = 0x38;                 // u16 w, u16 h
inline constexpr uint64_t kGrcRefcount = 0x46;             // u16
inline constexpr uint32_t kIconPitch = 512;

inline constexpr uint16_t kLockPort = 9118;
inline constexpr uint16_t kControlPort = 9112;

}  // namespace sr::vipatch

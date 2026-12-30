// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// GTA VI (PPSA38500) signatures: game addresses found by pattern instead of pinned.
// Cut with tools/sigscan against the decrypted eboot; each must match exactly once.
#include <vector>

#include "sig_scan.hpp"

namespace sr::gta6 {

// Names used by the native radio backend. Each has alternatives where the code offers
// them, so one changed function doesn't lose the address.
inline std::vector<Signature> signatures() {
  using K = Signature::Kind;
  // Read-only trackinfo probe: station_current_track's stream selection and ready check.
  constexpr auto streamSelect =
      "41 8B 46 ?? 48 85 C0 74 ?? 49 8B 4E ?? 4C 8B 74 C1 F8 41 8B 96 ?? ?? ?? ?? 83 E2 1F 83 FA 01 75 ?? 41 8B 56 ?? "
      "83 FA 05 74 ?? 83 FA 04 74 ?? 83 C2 FE 83 FA 03 76 ?? 48 FF C8 75 ?? 45 31 F6";
  constexpr auto streamReady =
      "41 0F B7 76 ?? 66 81 FE FF 02 77 ?? 48 8B 15 ?? ?? ?? ?? 0F B7 F6 8B BC F2 ?? ?? ?? ?? F7 D7 F7 C7 FF 7F 00 00 75 ?? "
      "41 80 7E ?? 00 75 ?? EB ?? 8B BA ?? ?? ?? ?? 3B BC F2 ?? ?? ?? ?? 73 ??";
  // Song native: the RIP displacement to the scale (previously pinned low bytes A0 21) is wild;
  // the two inlined copies are accepted when their struct offsets agree (allowAgree).
  constexpr auto songMarker =
      "48 8B 00 4C 89 FF FF 90 ?? ?? ?? ?? 41 8B 87 ?? ?? ?? ?? 48 85 C0 74 ?? C5 FB 59 05 ?? ?? ?? ?? "
      "49 8B 8F ?? ?? ?? ?? C4 E1 FB 2C D0 39 11 77 ?? BE 01 00 00 00";
  constexpr auto streamClock =
      "55 48 89 E5 41 57 41 56 53 50 C5 FB 10 87 ?? ?? ?? ?? C5 F1 57 C9 C5 F9 2E C1 72 ?? 48 8B 47 ?? "
      "0F B7 40 08 48 3D CC 00 00 00 77 ?? 48 8B 0D ?? ?? ?? ?? 48 69 C0 ?? ?? ?? ?? 80 BC 01 ?? ?? ?? ?? "
      "01 75 ?? 48 8D 84 01 ?? ?? ?? ?? C5 FB 10 08 C5 F3 5C C0 C5 FB 58 8F ?? ?? ?? ??";
  constexpr auto streamClockFallback =
      "44 0F B7 B7 ?? ?? ?? ?? 8B 9F ?? ?? ?? ?? 49 89 FF 89 DF 44 89 F6 E8 ?? ?? ?? ?? 48 85 C0 74 ?? "
      "0F B7 80 ?? ?? ?? ?? 25 00 06 00 00 66 3D 00 04 75 ?? 89 DF 44 89 F6 E8 ?? ?? ?? ?? C5 FB 10 80 ?? ?? ?? ?? "
      "C5 FB 59 05 ?? ?? ?? ?? C4 E3 79 0B C0 0B C5 FB 59 05 ?? ?? ?? ?? EB ??";
  constexpr auto soundHandle =
      "48 8B 0D ?? ?? ?? ?? 48 85 C9 74 ?? BA 0B 04 00 00 0F B7 C0 C4 E2 68 F7 D6 66 85 F6 78 ?? 48 69 F2 ?? ?? ?? ?? "
      "48 01 CE 39 BC 86 ?? ?? ?? ?? 75 ?? 48 69 D2 ?? ?? ?? ?? 0F AF 05 ?? ?? ?? ?? 48 03 84 11 ?? ?? ?? ?? C3 "
      "48 69 F2 ?? ?? ?? ?? 48 01 CE 39 BC 86 ?? ?? ?? ?? 75 ?? EB ??";
  // Radio manager object pointer (a global): read all over the radio code.
  // (01.002.001: 0xDCEC6C0)
  std::vector<Signature> s = {
      {"radio_mgr", "48 8B 05 ?? ?? ?? ?? 4C 8B 69 08 48 89 8D 00 FD FF FF", K::Rip, 3, 7, 0, true},
      {"radio_mgr", "48 8B 3D ?? ?? ?? ?? E8 ?? ?? ?? ?? 31 C9 4C 39 F8", K::Rip, 3, 7, 0, true},
      // mov rax,[rip+radio_mgr] ; mov rax,[rax+vehicle] ; test rax,rax ; jz ; mov edi,[rax+0x9C]
      {"radio_mgr", "48 8B 05 ?? ?? ?? ?? 48 8B 80 ?? ?? ?? ?? 48 85 C0 0F 84 ?? ?? ?? ?? 8B B8 9C 00 00 00", K::Rip,
       3, 7, 0, true},
      // ...the same site gives the radio manager's current-vehicle field (01.002.001: 0xF98)
      {"radio_mgr.vehicle", "48 8B 05 ?? ?? ?? ?? 48 8B 80 ?? ?? ?? ?? 48 85 C0 0F 84 ?? ?? ?? ?? 8B B8 9C 00 00 00",
       K::Imm32, 10, 0, 0, true},
      // Tuned station object (+0xF68): read on vehicle change, or saved from the station lookup.
      {"radio_mgr.tuned",
       "48 85 C0 0F 95 C1 48 39 F0 0F 95 C0 20 C8 3C 01 75 ?? 48 8B 83 ?? ?? ?? ?? 48 85 C0 74 ?? 83 3D ?? ?? ?? ?? 00 7E ??",
       K::Imm32, 21, 0, 0, true},
      {"radio_mgr.tuned",
       "48 89 DF 31 F6 E8 ?? ?? ?? ?? 48 89 83 ?? ?? ?? ?? 48 63 05 ?? ?? ?? ?? 48 85 C0 7E ?? 48 8B 35",
       K::Imm32, 13, 0, 0, true},
      // UI texture vtable (lea rdx,[rip+vt] ; vmovups [rax+0x50],xmm0 ; mov [rax],rdx)  (0xA3E5C50)
      {"ui_texture_vtable", "48 8D 15 ?? ?? ?? ?? C5 F8 11 40 50 48 89 10 48 89 C2", K::Rip, 3, 7, 0, true},

      // Station lookup by asset: for (i < [mgr+count]) if ([mgr+list+i*8]->[asset] == x) ...
      //   01.002.001: list +0x40, count +0x840, station->asset +0x368
      {"radio_mgr", "48 85 DB 0F 84 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 63 91 ?? ?? ?? ?? 48 85 D2 0F 8E ?? ?? ?? ?? 31 F6 48 8B 44 F1 ?? 48 85 C0 74 ?? 48 39 98 ?? ?? ?? ??", K::Rip, 12, 16, 0, true},
      {"radio_mgr.count", "48 85 DB 0F 84 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 63 91 ?? ?? ?? ?? 48 85 D2 0F 8E ?? ?? ?? ?? 31 F6 48 8B 44 F1 ?? 48 85 C0 74 ?? 48 39 98 ?? ?? ?? ??", K::Imm32, 19, 0, 0, true},
      {"radio_mgr.list", "48 85 DB 0F 84 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 63 91 ?? ?? ?? ?? 48 85 D2 0F 8E ?? ?? ?? ?? 31 F6 48 8B 44 F1 ?? 48 85 C0 74 ?? 48 39 98 ?? ?? ?? ??", K::Imm8, 38, 0, 0, true},
      {"station.asset", "48 85 DB 0F 84 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 63 91 ?? ?? ?? ?? 48 85 D2 0F 8E ?? ?? ?? ?? 31 F6 48 8B 44 F1 ?? 48 85 C0 74 ?? 48 39 98 ?? ?? ?? ??", K::Imm32, 47, 0, 0, true},
      // Loop over the wheel's stations: cmp r13,[mgr+wheel]  (01.002.001: +0x964)
      {"radio_mgr", "48 8B 05 ?? ?? ?? ?? 8B 35 ?? ?? ?? ?? 49 FF C5 8B 88 ?? ?? ?? ?? 49 39 CD 0F 83", K::Rip, 3, 7, 0, true},
      {"radio_mgr.wheel", "48 8B 05 ?? ?? ?? ?? 8B 35 ?? ?? ?? ?? 49 FF C5 8B 88 ?? ?? ?? ?? 49 39 CD 0F 83", K::Imm32, 18, 0, 0, true},

      // Script station callbacks on the radio manager: the script native that registers one does
      // add rdi,<off> on the manager before calling the registration (01.002.001: +0xD78; the
      // list {u32 capacity, u32 count, u64 entries} is at +0x10 in it). The radio wheel's script
      // registers its callback in the frame the wheel opens and removes it when it closes.
      {"radio_mgr.callbacks", "48 81 C7 ?? ?? ?? ?? 48 8D B0 FF FF 1F 00 48 39 C2 48 89 55 E0 0F 93 C0", K::Imm32, 3, 0, 0,
       true},
      // ...and the vtable of a callback entry, set where the registration builds one:
      //   lea rax,[rip+vt] ; mov [rbx],rax   (01.002.001: 0xA2EE5A8; entry {vt, i32 kind, u32 script
      //   thread, u32 function handle, i32 registration id}). Live 2026-12-08: the radio wheel adds
      //   one entry (kind 1, script thread 7) while open; the weapon wheel adds none.
      {"callback_vtable", "48 89 C3 48 8D 05 ?? ?? ?? ?? 48 89 03 C5 F8 11 43 08", K::Rip, 6, 10, 0, true},

      // Text hash table (Swiss table, key = u32 text hash; e.g. a station's name = its asset hash).
      //   groups: 0x190 B = 16 control bytes (h7 = hash & 0x7F) + 16 slots of 0x18 B {u32 hash, ..,
      //   +0x8 u64 entries, +0x10 u16 count}; group = (hash >> 7) & (groupCount - 1).
      //   An entry {u32 id, u32 mask} applies when (mask & ~textMask) == 0.
      //   (01.002.001: groupCount 0xE76B360, groups 0xE76B368, textMask 0xE76B370; lookup at 0x1F6B340)
      {"text_map.group_count", "8B 15 ?? ?? ?? ?? 85 D2 0F 84 ?? ?? ?? ?? 8B 4D D0 44 8B 25 ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ??", K::Rip, 2, 6, 0, true},
      {"text_map.mask", "8B 15 ?? ?? ?? ?? 85 D2 0F 84 ?? ?? ?? ?? 8B 4D D0 44 8B 25 ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ??", K::Rip, 20, 24, 0, true},
      {"text_map.groups", "8B 15 ?? ?? ?? ?? 85 D2 0F 84 ?? ?? ?? ?? 8B 4D D0 44 8B 25 ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ??", K::Rip, 27, 31, 0, true},

      // Text stores: the per-store lookup (01.002.001: 0x8BE9B30) takes a store handle (low 22 bits =
      // index) and a text hash. index < count, bit set in the bitmap, store = *(pool + index*stride),
      // table = *store: {u32 groupCount, .., +8 groups}; groups 0x110 B = 16 control bytes + 16 slots
      // {u32 hash, .., +8 u64 text object}. Text object = {vtable 0xA3B7D20, const char* string}.
      //   (count 0xE76B244, bitmap 0xE76B258, pool 0xE76B238, stride 0xE76B240)
      {"text_store.count", "89 F8 25 FF FF 3F 00 3D FF FF 3F 00 0F 84 ?? ?? ?? ?? 3B 05 ?? ?? ?? ?? 0F 83 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 89 C2 83 E7 07 C1 EA 03 0F B6 0C 11 0F A3 F9 0F 83 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 85 C9 0F 84 ?? ?? ?? ?? 0F AF 05 ?? ?? ?? ?? 48 8B 04 01", K::Rip, 0x14, 0x18, 0, true},
      {"text_store.bitmap", "89 F8 25 FF FF 3F 00 3D FF FF 3F 00 0F 84 ?? ?? ?? ?? 3B 05 ?? ?? ?? ?? 0F 83 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 89 C2 83 E7 07 C1 EA 03 0F B6 0C 11 0F A3 F9 0F 83 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 85 C9 0F 84 ?? ?? ?? ?? 0F AF 05 ?? ?? ?? ?? 48 8B 04 01", K::Rip, 0x21, 0x25, 0, true},
      {"text_store.pool", "89 F8 25 FF FF 3F 00 3D FF FF 3F 00 0F 84 ?? ?? ?? ?? 3B 05 ?? ?? ?? ?? 0F 83 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 89 C2 83 E7 07 C1 EA 03 0F B6 0C 11 0F A3 F9 0F 83 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 85 C9 0F 84 ?? ?? ?? ?? 0F AF 05 ?? ?? ?? ?? 48 8B 04 01", K::Rip, 0x3D, 0x41, 0, true},
      {"text_store.stride", "89 F8 25 FF FF 3F 00 3D FF FF 3F 00 0F 84 ?? ?? ?? ?? 3B 05 ?? ?? ?? ?? 0F 83 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 89 C2 83 E7 07 C1 EA 03 0F B6 0C 11 0F A3 F9 0F 83 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 85 C9 0F 84 ?? ?? ?? ?? 0F AF 05 ?? ?? ?? ?? 48 8B 04 01", K::Rip, 0x4D, 0x51, 0, true},
      // Text object initializer: lea rax,[rip+vt]; mov [rsi],rax; clear [rsi+8].
      // The two adjacent functions distinguish it from other classes with the same initializer.
      {"text_object_vtable",
       "48 85 F6 74 ?? 48 8D 05 ?? ?? ?? ?? 48 89 06 48 83 66 08 00 C3 "
       "CC CC CC CC CC CC CC CC CC CC CC 48 8B 05 ?? ?? ?? ?? C3 "
       "CC CC CC CC CC CC CC CC 48 8B 3E 48 85 FF 0F 85",
       K::Rip, 8, 12, 0, true},

      // Streaming icon slots: "image from icon key" (0x2402ED0) reads slot = [slots] + (u16 [row+6] << 4)
      //   {+0 texture, +0xC/+0xE in use}, then the texture at +0 (site 0x2402FB0)  (01.002.001: 0xE76F230)
      {"icon_slots", "48 85 C0 74 ?? 0F B7 40 06 48 8B 0D ?? ?? ?? ?? C1 E0 04 8B 54 01 0C 0F B6 74 01 0E 40 38 D6 0F 42 D6 84 D2 74 ?? 48 01 C1 48 8B 31 48 85 F6", K::Rip, 12, 16, 0, true},

      // Radio wave player vtable: slot 0 = GenerateFrame (01.002.001: vtable 0xA395598, slot 0 = 0x6049F0).
      // lea rsi,[rip+vt] ; mov qword [rdi+0x10],2  (the constructor)
      // "Current track of a station" (rdi = station; NULL = no track): walks station+0x14/+0x18 from
      // the end for a music stream (type & 0x1F == 1) that is playing. The wheel's now-playing line
      // comes from it; all 19 callers handle NULL. A twin (0xF5F630) differs only in the tail
      // (xor r14d,r14d here). (01.002.001: 0x1B482B0)
      {"station_current_track",
       "55 48 89 E5 41 56 53 48 83 3D ?? ?? ?? ?? 00 49 89 FE 0F 85 ?? ?? ?? ?? 49 8D 9E ?? ?? ?? ?? 48 89 DF E8 ?? ?? ?? ?? "
       "41 8B 46 ?? 48 85 C0 74 ?? 49 8B 4E ?? 4C 8B 74 C1 F8 41 8B 96 ?? ?? ?? ?? 83 E2 1F 83 FA 01 75 ?? 41 8B 56 ?? "
       "83 FA 05 74 ?? 83 FA 04 74 ?? 83 C2 FE 83 FA 03 76 ?? 48 FF C8 75 ?? 45 31 F6",
       K::Match, 0, 0, 0, true},
      // ...one of its callers: mov r14,[rax+0x1C0] ; ... ; mov rdi,r14 ; call <it> ; test rax,rax ; je
      {"station_current_track",
       "4C 8B B0 C0 01 00 00 4D 85 F6 0F 84 ?? ?? ?? ?? 4C 89 F7 E8 ?? ?? ?? ?? 48 85 C0 0F 85 ?? ?? ?? ?? 4C 89 F7 E8 ?? ?? ?? ?? "
       "48 85 C0 74 ?? 8B 90 F8 00 00 00",
        K::Rip, 37, 41, 0, true},
      {"track_info.stream_count", streamSelect, K::Imm8, 0x3},
      {"track_info.streams", streamSelect, K::Imm8, 0xC},
      {"track_info.stream_kind", streamSelect, K::Imm32, 0x15},
      {"track_info.stream_state", streamSelect, K::Imm8, 0x24},
      {"track_info.ready_slot", streamReady, K::Imm8, 0x4},
      {"track_info.ready_flag", streamReady, K::Imm8, 0x2A},
      {"track_info.ready_entries", streamReady, K::Imm32, 0x39},
      {"track_info.clock_slot", songMarker, K::Imm32, 0x8, 0, 0, true, true},
      {"track_info.marker_count", songMarker, K::Imm32, 0xF, 0, 0, true, true},
      {"track_info.markers", songMarker, K::Imm32, 0x23, 0, 0, true, true},
      {"track_info.stream_vtable",
       "48 8D 05 ?? ?? ?? ?? 48 89 FB 48 89 07 E8 ?? ?? ?? ?? 4C 8D B3 ?? ?? ?? ?? 4C 89 F7 E8 ?? ?? ?? ??",
       K::Rip, 3, 7},
      {"track_info.clock_fn", streamClock, K::Match},
      {"track_info.clock_start", streamClock, K::Imm32, 0xE},
      {"track_info.clock_station", streamClock, K::Imm8, 0x1F},
      {"track_info.clock_stride", streamClock, K::Imm32, 0x36},
      {"track_info.clock_active", streamClock, K::Imm32, 0x3D},
      {"track_info.clock_time", streamClock, K::Imm32, 0x48},
      {"track_info.clock_offset", streamClock, K::Imm32, 0x58},
      {"track_info.handle_ref", streamClockFallback, K::Imm32, 0x4},
      {"track_info.handle_id", streamClockFallback, K::Imm32, 0xA},
      {"track_info.sound_flags", streamClockFallback, K::Imm32, 0x23},
      {"track_info.sound_time", streamClockFallback, K::Imm32, 0x40},
      {"track_info.handle_banks", soundHandle, K::Rip, 0x3, 0x7},
      {"track_info.bank_stride", soundHandle, K::Imm32, 0x21},
      {"track_info.bank_keys", soundHandle, K::Imm32, 0x2B},
      {"track_info.sound_stride", soundHandle, K::Rip, 0x3B, 0x3F},
      {"track_info.bank_sounds", soundHandle, K::Imm32, 0x43},
      {"track_info.bank_other_keys", soundHandle, K::Imm32, 0x55},
      {"wave_player_vtable", "48 8D 35 ?? ?? ?? ?? 48 C7 47 10 02 00 00 00", K::Rip, 3, 7, 0, true},

      // Station icons (album art). The radio manager's UI table: [mgr+ui] entries of 0x18
      // {u32 station hash, u32 text key, u64 icon key, u64}, u16 count at [mgr+ui_count]; a lookup
      // by hash: mov rdi,[rip+mgr] ; mov rax,[rcx+8] ; movzx edx,word [rdi+cnt] ; test ; jz ;
      // mov esi,[rcx] ; mov rcx,[rdi+tab] ; cmp [rcx],esi ; je ; add rcx,0x18  (01.002.001: +0x8 / +0x10)
      {"radio_mgr", "48 8B 3D ?? ?? ?? ?? 48 8B 41 08 0F B7 57 ?? 48 85 D2 74 ?? 8B 31 48 8B 4F ?? 39 31 74 ?? 48 83 C1 18", K::Rip, 3, 7, 0, true},
      {"radio_mgr.ui", "48 8B 3D ?? ?? ?? ?? 48 8B 41 08 0F B7 57 ?? 48 85 D2 74 ?? 8B 31 48 8B 4F ?? 39 31 74 ?? 48 83 C1 18", K::Imm8, 25, 0, 0, true},
      {"radio_mgr.ui_count", "48 8B 3D ?? ?? ?? ?? 48 8B 41 08 0F B7 57 ?? 48 85 D2 74 ?? 8B 31 48 8B 4F ?? 39 31 74 ?? 48 83 C1 18", K::Imm8, 14, 0, 0, true},
      // Icon key -> asset row (game 0x2917FA0): buckets [tab + (key & 0xFFF)*8], u16 counts
      // [cnt + (key & 0xFFF)*2], pages [pages + page*8]  (01.002.001: 0xE379C10 / 0xE377C00 / 0xE376C00)
      {"icon_index.buckets", "80 3D ?? ?? ?? ?? 00 0F 84 ?? ?? ?? ?? 89 F9 48 8D 15 ?? ?? ?? ?? 81 E1 FF 0F 00 00 89 C8 48 8B 04 C2 48 85 C0 0F 84 ?? ?? ?? ?? 48 8D 15 ?? ?? ?? ??", K::Rip, 18, 22, 0, true, true},
      {"icon_index.counts", "80 3D ?? ?? ?? ?? 00 0F 84 ?? ?? ?? ?? 89 F9 48 8D 15 ?? ?? ?? ?? 81 E1 FF 0F 00 00 89 C8 48 8B 04 C2 48 85 C0 0F 84 ?? ?? ?? ?? 48 8D 15 ?? ?? ?? ??", K::Rip, 46, 50, 0, true, true},
      // ...bzhi rcx,rax,41 ; cmp rcx,rdi ; jne ; mov rcx,rax ; lea rdx,[rip+pages] ; shr rax,49 ; shr rcx,41
      {"icon_index.pages", "C4 E2 F0 F5 C8 48 39 F9 0F 85 ?? ?? ?? ?? 48 89 C1 48 8D 15 ?? ?? ?? ?? 48 C1 E8 31 48 C1 E9 29", K::Rip, 20, 24, 0, true},
      // Row -> streaming slot [slots] + (u16 [row+6] << 4) {+0 texture, +0xC / +0xE in use}:
      // movzx ecx,word [r15+6] ; mov rax,[rip+slots] ; shl ecx,4 ; mov edx,[rax+rcx+0xC]  (0xE76F230)
      {"icon_slots", "41 0F B7 4F 06 48 8B 05 ?? ?? ?? ?? C1 E1 04 8B 54 08 0C 0F B6 74 08 0E", K::Rip, 8, 12, 0, true},
      // The streamed icon texture class (its constructor: lea rcx,[rip+vt] ; vxorps ; vmovups [rax+0x1C])  (0xA398C50)
      {"icon_texture_vtable", "48 85 C0 74 42 49 89 C4 48 8D 0D ?? ?? ?? ?? C5 F8 57 C0 C5 FC 11 40 1C", K::Rip, 11, 15, 0, true},

      // Queued-script-event manager (the radio wheel's selections go through it): its dispatcher
      // loads it and takes the lock at +0x10 (test al,al ; je ; mov r15,[rip+mgr] ; mov byte [rip+..],1 ;
      // lea rdi,[r15+0x10])  (01.002.001: 0xE7688E0)
      {"script_events", "84 C0 0F 84 ?? ?? ?? ?? 4C 8B 3D ?? ?? ?? ?? C6 05 ?? ?? ?? ?? 01 49 8D 7F 10", K::Rip, 11, 15, 0, true},
      // Hash-anchored alternatives reaching the same global (01.002.001: 0x2fadc65, 0x51ca6d9,
      // 0x524db24), each strict 1-match.
      {"script_events", "BE B9 DF E5 7E 48 8B 3D ?? ?? ?? ?? 48 89 02 31 C0 89 42 08 89 42 10 E8", K::Rip, 8, 12, 0, true},
      {"script_events", "48 8B 3D ?? ?? ?? ?? BE A2 BD 53 A0 48 C7 02 92 90 95 17", K::Rip, 3, 7, 0, true},
      {"script_events", "48 8B 3D ?? ?? ?? ?? B8 EC 98 82 A2 48 8D 55 ?? BE B9 DF", K::Rip, 3, 7, 0, true},
      // Controllers: all four CPad::Update calls (lea rdi,[rip+pad_i] ; xor esi,esi ; call), then mov rdi,[rip+..]
      //   (01.002.001: pad 0 = 0xE063630, stride 0x5C0)
      {"pad0", "48 8D 3D ?? ?? ?? ?? 31 F6 E8 ?? ?? ?? ?? 48 8D 3D ?? ?? ?? ?? 31 F6 E8 ?? ?? ?? ?? 48 8D 3D ?? ?? ?? ?? 31 F6 E8 ?? ?? ?? ?? 48 8D 3D ?? ?? ?? ?? 31 F6 E8 ?? ?? ?? ?? 48 8B 3D", K::Rip, 3, 7, 0, true},
      {"pad1", "48 8D 3D ?? ?? ?? ?? 31 F6 E8 ?? ?? ?? ?? 48 8D 3D ?? ?? ?? ?? 31 F6 E8 ?? ?? ?? ?? 48 8D 3D ?? ?? ?? ?? 31 F6 E8 ?? ?? ?? ?? 48 8D 3D ?? ?? ?? ?? 31 F6 E8 ?? ?? ?? ?? 48 8B 3D", K::Rip, 17, 21, 0, true},
      // CPad::Update: previous = held ; held = 0   (01.002.001: held +0x30, previous +0x34)
      {"pad.held", "8B 43 ?? C5 F8 57 C0 89 43 ?? 48 B8 00 02 00 02 00 02 00 02 C7 43 ?? 00 00 00 00", K::Imm8, 2, 0, 0, true},
      {"pad.prev", "8B 43 ?? C5 F8 57 C0 89 43 ?? 48 B8 00 02 00 02 00 02 00 02 C7 43 ?? 00 00 00 00", K::Imm8, 9, 0, 0, true},

      // Wave player: the 16-bit station sound id it plays, bounds-checked in GenerateFrame
      //   movzx ecx,word [rdi+id] ; cmp rcx,0xCC ; jbe   (01.002.001: +0x34; a station's id is station +0x8)
      {"wave_player.sound_id", "0F B7 4F ?? 48 81 F9 CC 00 00 00 0F 86", K::Imm8, 3, 0, 0, true},
      // Wave player channel count (+0x78) and buffer id array (+0x8) in GenerateFrame:
      {"wave_player.channels", "0F B7 4F ?? 89 C8 C1 E0 0B 8D 44 88 0F 83 E0 F0", K::Imm8, 3, 0, 0, true},
      {"wave_player.buffers", "31 C0 C5 F8 57 C0 0F B7 54 47 ?? 48 81 FA FF FF 00 00 0F 84 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? C1 E2 0A 48 8B 49 ?? C5 FC 2B 04 11", K::Imm8, 10, 0, 0, true},
      // Mixer buffer pool: GenerateFrame zeroes channel buffer id at [[mixer]+pool] + id*0x400
      //   mov rcx,[rip+mixer] ; shl edx,10 ; mov rcx,[rcx+pool] ; vmovntps [rcx+rdx],ymm0
      //   (01.002.001: 0xDD42B98, +0x28; 256 floats per buffer)
      {"mixer", "48 8B 0D ?? ?? ?? ?? C1 E2 0A 48 8B 49 ?? C5 FC 2B 04 11", K::Rip, 3, 7, 0, true},
      {"mixer.pool", "48 8B 0D ?? ?? ?? ?? C1 E2 0A 48 8B 49 ?? C5 FC 2B 04 11", K::Imm8, 13, 0, 0, true},
      // Audio engine global; [audio+tick] = the mixer tick (256 frames each). The code around
      // most tick reads is duplicated (inlined twice); this site is unique only with its jump
      // distances kept, so expect to re-cut it after a game update.
      //   (01.002.001: 0xE7BB860, tick +0x1548)
      {"audio_engine", "83 F8 FF 0F 84 B0 06 00 00 48 8B 0D ?? ?? ?? ?? 8B 89 ?? ?? ?? ?? 29 C1 3B 0D 1E 60", K::Rip, 12, 16, 0, true},
      {"audio_engine.tick", "83 F8 FF 0F 84 B0 06 00 00 48 8B 0D ?? ?? ?? ?? 8B 89 ?? ?? ?? ?? 29 C1 3B 0D 1E 60", K::Imm32, 18, 0, 0, true},
      // Displacement-free alternatives: two other sites reach the same global / tick field.
      {"audio_engine", streamReady, K::Rip, 0x0F, 0x13, 0, true},
      {"audio_engine", streamClock, K::Rip, 0x2F, 0x33, 0, true},
      {"audio_engine.tick", streamReady, K::Imm32, 0x32, 0, 0, true},

      // Pause -> Settings -> Audio menu injection (data + 2 chained hooks in our own block).
      // Text hash lookup function (esi = u32 hash -> returns text object* or NULL). (0x1F6B340)
      {"settings.text_lookup",
       "55 48 89 E5 41 57 41 56 41 55 41 54 53 48 83 EC 48 49 89 CF 49 89 FE 89 75 D0 48 85 C9 74 40",
       K::Match, 0, 0, 0, true},
      // Settings tab rebuild: stores selected tab hash at [r12 + tab_hash_off]. (+0x22C)
      {"settings.tab_hash_off",
       "49 C7 84 24 ?? ?? ?? ?? 00 00 00 00 45 89 BC 24 ?? ?? ?? ?? 45 85 FF 75 20 49 8B 45 00",
       K::Imm32, 16, 0, 0, true},
      // Settings tab row-population call site (call tab_enum_fn) and callee. (0x52BF070, 0x8C42A40)
      {"settings.tab_populate",
       "48 8D 15 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? 48 89 56 10 48 89 4E 18 E8 ?? ?? ?? ?? 41 8B 94 24 ?? ?? ?? ?? 49 8B BC 24",
       K::Match, 0, 0, 22, true},
      {"settings.tab_enum_fn",
       "48 8D 15 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? 48 89 56 10 48 89 4E 18 E8 ?? ?? ?? ?? 41 8B 94 24 ?? ?? ?? ?? 49 8B BC 24",
       K::Rip, 23, 27, 0, true},
      // Row adder (rdi = adder_ctx, rsi = 0x68-byte row wrapper). (0x52C0010)
      {"settings.add_row",
       "55 48 89 E5 41 57 41 56 41 55 41 54 53 48 83 EC 18 4C 8B 77 18 48 8B 06 49 89 F5 48 89 FB 48 85 C0 74 09 48 8B 40 08 48 8B 38 EB 0D",
       K::Match, 0, 0, 0, true},
      // Settings row pool global pointer ({base, +8 stride 0x90, +0xC cap, +0x10 used}). (0xAFAC7B0)
      {"settings.row_pool",
       "81 38 DD E5 4A B7 74 06 48 8B 40 08 EB ED 8B 40 04 83 F8 FF ?? ?? ?? 64 48 8B 04 25 00 00 00 00 4C 8B 35 ?? ?? ?? ?? "
       "80 B8 30 F5 FF FF 00 0F 84 8E 00 00 00 64 48 8B 04 25 00 00 00 00 BF 30 00 00 00 4C 8B A0 C0 FE FF FF 4C 89 B0 C0 FE FF FF "
       "E8 ?? ?? ?? ?? 49 89 C7 48 85 C0 0F 84 80 00 00 00 89 D8 BA 40 00 00 00 4C 89 F7 49 C7 47 18 00 00 00 00 C1 E0 04 8D 34 C0 "
       "E8 ?? ?? ?? ?? 4C 89 FF 48 89 C6 89 DA B9 90 00 00 00 E8 ?? ?? ?? ?? 64 48 8B 04 25 00 00 00 00 4C 89 3D ?? ?? ?? ??",
       K::Rip, 156, 160, 0, true},
      // Settings value-commit site: return address after property query + NoSave attribute hash. (0x8D4B0BB, 0xE79938C)
      {"settings.commit_ret",
       "55 48 89 E5 41 57 41 56 53 50 48 8B 42 08 48 89 FB 49 89 D6 49 89 F7 48 8B 38 48 85 FF 74 1C 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 0B",
       K::Match, 0, 0, 0x2B, true},
      {"settings.attr_nosave",
       "55 48 89 E5 41 57 41 56 53 50 48 8B 42 08 48 89 FB 49 89 D6 49 89 F7 48 8B 38 48 85 FF 74 1C 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 0B",
       K::Rip, 33, 37, 0, true},
      // Row wrapper vtable stored at wrapper+0x18. (0xA291370)
      {"settings.row_vtable",
       "48 83 3D ?? ?? ?? ?? 00 48 8D 05 ?? ?? ?? ?? 48 89 07 0F 84 18 FC FF FF 55 48 89",
       K::Rip, 11, 15, 0, true},
      // Property attribute hash globals queried on our row property provider:
      // section+sort (0xE79935C), category (0xE799360)
      {"settings.attr_section",
       "48 8B 78 10 48 85 FF 74 14 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 49 89 C7 48 85 C0 75 18 48 8B 03 8B 88 80 00 00 00 "
       "85 C9 7E 08 FF C9 4C 8B 3C C8 EB 03 45 31 FF 48 8B 43 08 8B 48 10 85 C9 7E 08 FF C9 44 8A 24 08 EB 03 45 31 E4 "
       "49 8B 45 00 48 85 C0 74 09 48 8B 40 08 48 8B 38 EB 0D 49 8B 45 08 48 85 C0 74 28 48 8B 78 10 48 85 FF 74 1F "
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 0E 8B 4B 10 39 08 75 13",
       K::Rip, 11, 15, 0, true},
      {"settings.attr_category",
       "48 8B 78 10 48 85 FF 74 14 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 49 89 C7 48 85 C0 75 18 48 8B 03 8B 88 80 00 00 00 "
       "85 C9 7E 08 FF C9 4C 8B 3C C8 EB 03 45 31 FF 48 8B 43 08 8B 48 10 85 C9 7E 08 FF C9 44 8A 24 08 EB 03 45 31 E4 "
       "49 8B 45 00 48 85 C0 74 09 48 8B 40 08 48 8B 38 EB 0D 49 8B 45 08 48 85 C0 74 28 48 8B 78 10 48 85 FF 74 1F "
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 0E 8B 4B 10 39 08 75 13",
       K::Rip, 113, 117, 0, true},
      // title (0xE799380), description (0xE799384), row sort (0xE799358)
      {"settings.attr_title",
       "48 85 FF 74 16 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 05 8B 00 89 43 1C 49 8B 06 48 85 C0 74 09 "
       "48 8B 40 08 48 8B 38 EB 0D 48 8B 43 48 48 85 C0 74 1F 48 8B 78 10 48 85 FF 74 16 8B 35 ?? ?? ?? ?? 48 8B 07 "
       "FF 50 08 48 85 C0 74 05 8B 00 89 43 20 49 8B 06 48 85 C0 74 09 48 8B 40 08 48 8B 38 EB 0D 48 8B 43 48 48 85 C0 "
       "74 1F 48 8B 78 10 48 85 FF 74 16 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 05 8B 00 89 43 18",
       K::Rip, 7, 11, 0, true},
      {"settings.attr_desc",
       "48 85 FF 74 16 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 05 8B 00 89 43 1C 49 8B 06 48 85 C0 74 09 "
       "48 8B 40 08 48 8B 38 EB 0D 48 8B 43 48 48 85 C0 74 1F 48 8B 78 10 48 85 FF 74 16 8B 35 ?? ?? ?? ?? 48 8B 07 "
       "FF 50 08 48 85 C0 74 05 8B 00 89 43 20 49 8B 06 48 85 C0 74 09 48 8B 40 08 48 8B 38 EB 0D 48 8B 43 48 48 85 C0 "
       "74 1F 48 8B 78 10 48 85 FF 74 16 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 05 8B 00 89 43 18",
       K::Rip, 64, 68, 0, true},
      {"settings.attr_sort",
       "48 85 FF 74 16 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 05 8B 00 89 43 1C 49 8B 06 48 85 C0 74 09 "
       "48 8B 40 08 48 8B 38 EB 0D 48 8B 43 48 48 85 C0 74 1F 48 8B 78 10 48 85 FF 74 16 8B 35 ?? ?? ?? ?? 48 8B 07 "
       "FF 50 08 48 85 C0 74 05 8B 00 89 43 20 49 8B 06 48 85 C0 74 09 48 8B 40 08 48 8B 38 EB 0D 48 8B 43 48 48 85 C0 "
       "74 1F 48 8B 78 10 48 85 FF 74 16 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 05 8B 00 89 43 18",
       K::Rip, 121, 125, 0, true},
      // widget type + enumHash (0xE799350)
      {"settings.attr_widget",
       "48 85 FF 74 6F 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 5E 8B 48 04 89 4B 58 0F B6 00 FF C8 83 F8 08 77 4E",
       K::Rip, 7, 11, 0, true},
      // unsigned slider min/max/step (0xE5606E8, 0xE5606F8, 0xE560708)
      {"settings.attr_umin",
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00 EB 02 31 C0 89 43 6C 48 8B 43 40 48 85 C0 74 0E "
       "48 8B 40 08 48 8B 38 48 85 FF 75 19 EB 2C 48 8B 4B 48 B8 FF FF FF FF 48 85 C9 74 23 48 8B 79 10 48 85 FF 74 1A "
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00 EB 05 B8 FF FF FF FF 89 43 70 8B 4B 68 39 C1 0F 47 C1 "
       "2B 43 6C 89 43 7C 48 8B 43 40 48 85 C0 74 0E 48 8B 40 08 48 8B 38 48 85 FF 75 19 EB 2C 48 8B 4B 48 B8 01 00 00 00 "
       "48 85 C9 74 23 48 8B 79 10 48 85 FF 74 1A 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00",
       K::Rip, 2, 6, 0, true},
      {"settings.attr_umax",
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00 EB 02 31 C0 89 43 6C 48 8B 43 40 48 85 C0 74 0E "
       "48 8B 40 08 48 8B 38 48 85 FF 75 19 EB 2C 48 8B 4B 48 B8 FF FF FF FF 48 85 C9 74 23 48 8B 79 10 48 85 FF 74 1A "
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00 EB 05 B8 FF FF FF FF 89 43 70 8B 4B 68 39 C1 0F 47 C1 "
       "2B 43 6C 89 43 7C 48 8B 43 40 48 85 C0 74 0E 48 8B 40 08 48 8B 38 48 85 FF 75 19 EB 2C 48 8B 4B 48 B8 01 00 00 00 "
       "48 85 C9 74 23 48 8B 79 10 48 85 FF 74 1A 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00",
       K::Rip, 74, 78, 0, true},
      {"settings.attr_ustep",
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00 EB 02 31 C0 89 43 6C 48 8B 43 40 48 85 C0 74 0E "
       "48 8B 40 08 48 8B 38 48 85 FF 75 19 EB 2C 48 8B 4B 48 B8 FF FF FF FF 48 85 C9 74 23 48 8B 79 10 48 85 FF 74 1A "
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00 EB 05 B8 FF FF FF FF 89 43 70 8B 4B 68 39 C1 0F 47 C1 "
       "2B 43 6C 89 43 7C 48 8B 43 40 48 85 C0 74 0E 48 8B 40 08 48 8B 38 48 85 FF 75 19 EB 2C 48 8B 4B 48 B8 01 00 00 00 "
       "48 85 C9 74 23 48 8B 79 10 48 85 FF 74 1A 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00",
       K::Rip, 163, 167, 0, true},
      // signed slider & stepper min/max/step (0xE5606C8, 0xE5606D8, 0xE560718)
      {"settings.attr_smin",
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00 EB 05 B8 00 00 00 80 89 43 6C 48 8B 43 40 48 85 C0 74 0E "
       "48 8B 40 08 48 8B 38 48 85 FF 75 19 EB 2C 48 8B 4B 48 B8 FF FF FF 7F 48 85 C9 74 23 48 8B 79 10 48 85 FF 74 1A "
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00 EB 05 B8 FF FF FF 7F 89 43 70 8B 4B 68 39 C1 0F 4F C1 "
       "2B 43 6C 89 43 7C 48 8B 43 40 48 85 C0 74 0E 48 8B 40 08 48 8B 38 48 85 FF 75 19 EB 2C 48 8B 4B 48 B8 01 00 00 00 "
       "48 85 C9 74 23 48 8B 79 10 48 85 FF 74 1A 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04",
       K::Rip, 2, 6, 0, true},
      {"settings.attr_smax",
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00 EB 05 B8 00 00 00 80 89 43 6C 48 8B 43 40 48 85 C0 74 0E "
       "48 8B 40 08 48 8B 38 48 85 FF 75 19 EB 2C 48 8B 4B 48 B8 FF FF FF 7F 48 85 C9 74 23 48 8B 79 10 48 85 FF 74 1A "
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00 EB 05 B8 FF FF FF 7F 89 43 70 8B 4B 68 39 C1 0F 4F C1 "
       "2B 43 6C 89 43 7C 48 8B 43 40 48 85 C0 74 0E 48 8B 40 08 48 8B 38 48 85 FF 75 19 EB 2C 48 8B 4B 48 B8 01 00 00 00 "
       "48 85 C9 74 23 48 8B 79 10 48 85 FF 74 1A 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04",
       K::Rip, 77, 81, 0, true},
      {"settings.attr_sstep",
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00 EB 05 B8 00 00 00 80 89 43 6C 48 8B 43 40 48 85 C0 74 0E "
       "48 8B 40 08 48 8B 38 48 85 FF 75 19 EB 2C 48 8B 4B 48 B8 FF FF FF 7F 48 85 C9 74 23 48 8B 79 10 48 85 FF 74 1A "
       "8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04 8B 00 EB 05 B8 FF FF FF 7F 89 43 70 8B 4B 68 39 C1 0F 4F C1 "
       "2B 43 6C 89 43 7C 48 8B 43 40 48 85 C0 74 0E 48 8B 40 08 48 8B 38 48 85 FF 75 19 EB 2C 48 8B 4B 48 B8 01 00 00 00 "
       "48 85 C9 74 23 48 8B 79 10 48 85 FF 74 1A 8B 35 ?? ?? ?? ?? 48 8B 07 FF 50 08 48 85 C0 74 04",
       K::Rip, 166, 170, 0, true},

      // Radio manager list-dirty flag (+0x978): 01.002.001 0x669FD29.
      {"radio_mgr.list_dirty", "41 80 BF ?? ?? ?? ?? 01 75 2A 49 63 B7 40 08 00 00", K::Imm32, 3, 0, 0, true},
      // Station reception / radio manager field (+0x64C): 01.002.001 0x1715BF2.
      {"station.reception",
       "C4 C1 7A 10 86 ?? ?? ?? ?? C5 F0 57 C9 C5 F8 2E C1 75 ?? 7A ?? EB ?? 81 78 08 26 8C 54 48", K::Imm32, 5, 0, 0,
       true},
      // Vehicle emitter vtable (+0x00..+0x18): 01.002.001 0xA350FA0 at 0x49BB793.
      {"emitter.veh_vtable",
       "48 89 DF E8 ?? ?? ?? ?? 48 8D 05 ?? ?? ?? ?? B9 FF FF FF FF C5 F8 57 C0 C5 FC 11 83 E8", K::Rip, 11, 15, 0, true},
      // Vehicle emitter destructor/evict: 01.002.001 0x1715B40.
      {"emitter.veh_evict",
       "55 48 89 E5 41 57 41 56 53 50 48 85 F6 74 ?? 48 8B 86 68 03 00 00 49 89 F6 B3 01 8B 48 01", K::Match, 0, 0, 0,
       true},
      // Port emitter vtable (+0x00..+0x18): 01.002.001 0xA350D40 at 0x4514DA0.
      {"emitter.port_vtable",
       "55 48 89 E5 53 50 48 8D 05 ?? ?? ?? ?? 48 89 FB 48 89 07 48 8B BF E8 03 00 00 48 85 FF 74 12", K::Rip, 9, 13, 0,
       true},
      // Port emitter destructor/evict: 01.002.001 0x4514E80.
      {"emitter.port_evict",
       "55 48 89 E5 41 56 53 48 85 F6 74 ?? 48 8B 86 68 03 00 00 B3 01 8B 48 01 89 CA 83 E2 0C 83 FA 04", K::Match, 0, 0,
       0, true},
      // Emitter evict slot (+0x20): 01.002.001 0xE43DD8.
      {"emitter.evict_slot",
       "48 8B 03 48 89 DF 4C 89 F6 FF 50 ?? 84 C0 0F 84 ?? ?? ?? ?? BB 01 00 00 00 C5 F8 57 C0", K::Imm8, 11, 0, 0,
       true},
  };
  return s;
}

}  // namespace sr::gta6

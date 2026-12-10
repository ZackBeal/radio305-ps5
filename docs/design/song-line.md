# Design: our song in the wheel's song line

Status: **stages 0 and 1 implemented and host-tested** (2026-12-10).
The new probe and the opt-in payload still need a live test. Default: `song_line=0`.

## Goal

The radio wheel shows a station's name and, under it, the game's "now playing" line (title, artist). On our station that line is empty today: our no-track hook makes `station_current_track` answer NULL for Thrillbilly, and the song goes into the station name text instead ("Spotify / title / artist / hint"). The goal is for the game to draw **our** song in its own song line, the way it does for its stations.

## What we know (all in `docs/gta6-radio-re.md`, task A)

- **Where the song line comes from.** For the tuned station, the game takes the current playback marker of the station's stream and hashes it: joaat(`"<marker id>s"`) is the title, joaat(`"<marker id>a"`) the artist. The wheel draws the text-store entries for those two hashes.
- **The emulation is proven live.** `src/game/track_info.*` matched the wheel 5/5, including a live song change (2026-12-10).
- **Each song is its own stream.** At a song change the station gets a new stream object and its clock restarts.
- **Not every segment has both texts.** A stream can also start with a marker without a song (id 0/1: `NoSong`, e.g. DJ talk over an intro). Talk stations have no title text at all, only the show name.
- **Text objects** are `{vtable, const char*}`. Pointing one at our string is how the station name already works: an 8-byte pointer write, double-buffered strings in our block, the original saved and put back.
- **Writing the UI's cached hash pair directly flickers** (proven). That approach is out.

## The approach: keep the game's stream, change only the two texts it points at

Thrillbilly keeps playing its own (inaudible: our mixer replaces its audio) songs underneath. We stop answering NULL, so the game shows Thrillbilly's current song in the line. Then we point **that song's** two text objects at our title and artist:

1. **Track the marker.** About every 0.25 s, read Thrillbilly's current marker with `readTrackInfo`. That's ~15 small reads plus the stream's marker table, cheap enough for the sink thread.
2. **When the marker changes:**
   - put the previous marker's two text objects back;
   - find the new marker's objects;
   - save their original pointers in our block;
   - point them at our two strings.
3. **Finding the objects quickly.** Song texts live in one text store (the radio texts, 1,703 entries). We remember which store the last song was found in and look there directly: a handful of reads. If the text isn't there, we fall back to the existing sliced lookup across all stores (~2 s, never stalling the audio).
4. **When our song changes** (much more often than Thrillbilly's), only the strings change. They are double-buffered in our block exactly like the name text, so an open wheel never reads a half-written string. Its label is rebuilt with the existing live-label refresh.
5. **The station name** goes back to just the input name plus the button hint ("Spotify" + `[L2] [R2] Skip   Both: Input`). The song is no longer repeated there. See question 1.

### When Thrillbilly's underlying segment has no song

During a `NoSong` marker, or one without title text, the game draws no song line, so there's nothing for us to point at. In those stretches we fall back to today's layout: the song goes into the name text, and the no-track hook keeps the line empty. Thrillbilly is a music station, so these stretches should be short (to be measured first, stage 0).

### Safety

- **Only our station's songs are touched.**
  - A marker or artist can be shared. The implementation restores both pointers on **any** tune-away, by the next 250 ms poll, and checks the tuned station again before publishing. This covers equal markers and shared artists without reading the other station's stream. It also means a return to our station may briefly use the fallback layout while we look its current marker up.
- **Crash.**
  - The two objects keep pointing at our block, which stays mapped and holds the last valid strings, so they show a stale Spotify song for that one Thrillbilly track.
  - The next run loads the journal and restores pointers still on our buffers, even if it starts with `song_line=0`. The off setting checks once at takeover startup and then leaves the song-line area alone. It logs the result only if it found a journal; an incomplete restore leaves the journal available for a later startup. A game restart resets everything anyway.
- **Clean stop, another mod taking over (`release`), the game resetting a text:** all handled like the name text: originals back, re-point after a reset, no writes after standing aside.
- **Off switch:** config `song_line=0|1`, **default 0** until it's proven live, then default 1. With 0 everything works exactly as today.
- **No new kind of write:** the same 8-byte text-object pointer writes and block string writes the name text already uses, proven live since 2026-12-09.

## Block layout additions

| Offset | Size | Use |
|---|---|---|
| +0x30800 | 4 × 0x400 | title buffers A/B, artist buffers A/B |
| +0x38300 | ≤ 0x100 | song-line state (magic, station, current marker, the two text objects and their original pointers, the store index) |

Both ranges are free today (the name buffers end at +0x30800; the takeover state ends at ~+0x382B0, the icon state starts at +0x38400).

### Implementation decisions

- The sink samples at most 16 streams and 128 marker rows per poll. Larger or
  unreadable data uses the fallback layout. A publication after a sliced lookup
  rechecks the stream and marker. The first valid title object determines the
  remembered store; the artist starts there too and can fall back to another
  live store. Full lookups are sliced into at most eight stores and 16 group
  reads per step. `trackinfo` processes marker-row existence checks in slices
  between its samples, and uses the remembered store for subsequent rows.
- A missing title, a `NoSong` marker, or no current input title keeps the
  fallback layout. A missing stock artist still allows the custom title on the
  bottom line, without an artist. The name shows the input and hint only.
- The installed no-track stub already supports a zero-count table. The payload
  changes only the count for its one existing station, after both text pointers
  are ready. On a gap it reenables suppression before restoring the text
  pointers. The stub bytes, its function entry, and its one station pointer do
  not change at a song-line transition.
- Restore only touches a matching class whose pointer still points to one of
  its two buffers. If the game has reset a current text, save that replacement
  original before repointing it. If publication fails, keep the fallback layout
  and roll back any pointer already changed. If restore fails, keep the journal
  for retry. The staged string buffers are not mirrored while the game may
  still be reading them; the existing label refresh is requested on updates,
  repoints, and layout changes.
- With missing track-info signatures, `song_line=1` logs the missing key and
  falls back to the legacy layout. No new signatures are required beyond the
  existing `trackinfo` export.

## Stages

0. **Read-only live check first:** with the normal `song_line=0` setup, tune to
   Thrillbilly and run `trackinfo` with `probe-arg.txt` empty. Expect one
   `marker table: … row(s)` line per observed stream; check its `marker start=… ms
   id=… title=yes/no artist=yes/no` rows and measure any `NoSong` stretches.
1. **Host-verified:** `SongLine` (`src/game/song_line.*`) and the opt-in wiring
   were tested against a fake game:
   - marker changes and the fast/slow lookup;
   - missing title or artist;
   - the other-station guard;
   - a crash and adopting the saved state;
   - undo, release, and the game resetting a text.
   Wire it into `NativeSink` / `StationTakeover` behind `song_line`.
2. **Live test** with `song_line=1`:
   - with `live_label=1`, the name shows only the input and hint, and our title
     and artist appear underneath, when the underlying marker has both texts;
   - skip tracks and switch input with the wheel open: text refreshes without a
     stale or doubled song and audio has no new dropouts;
   - watch a natural Thrillbilly stream change: captured media stays current;
     note any visible transition, especially on a logged `NoSong`/missing-title
     row, when the song should move into the name and the bottom line stay empty;
   - tune away and back, including to another music station: no custom strings
     appear on the other station and our line resumes on return;
   - stop cleanly with song-line mode active: the original pointers return,
     the hook is removed, and the existing wheel-close rule applies to undoing
     the unlock. Confirm `song_line=0` gives the legacy display after restarting.

    Rollback: stop the payload cleanly, then restart with `song_line=0`.
3. **Default on** once it's proven; docs.

## Stage 2 live result (2026-12-10 17:29–17:35): v1 can't refresh the line

- With `song_line=1`, the first song appeared in the game's own line ("song line active" 6 s after start, the name text reduced to "Spotify" + hint).
- **After that the line never changed.** Not with the wheel open on skips (each skip published new strings and queued a label refresh), not after closing and reopening the wheel, not after scrolling away and back. It kept showing the first song.
- **Conclusion:** the game copies the song strings when it first resolves a title/artist hash pair, and doesn't read them again while that pair stays the same. Swapping the text behind unchanged hashes (the core of v1) can't refresh it.
  - miami-ytradio confirms this indirectly: it forces a re-read by making the hashes change, alternating the marker ID (see `docs/research/miami-ytradio.md`).
- **No bug after all (most likely):** the peek showed the text objects on slot 0 ("The Box" / Roddy Ricch) and "Dancing Queen" / ABBA in slot 1. Two consecutive publishes, the last one being the switch back from Local to Spotify, so the pointers were right. The run's log was lost to the restart (the log is truncated at each start), so this can't be confirmed; v2 logs one line per publish / hide.
- **Rollback:**
  - the clean stop restored both originals and cleared the journal (checked with `peek`);
  - the radio runs with `song_line=0` again (the old layout).
- **Next:** v2 (below, question 2): our station's song-text natives return a hash pair that changes with every song of ours.

## Stage 0 result (live, 2026-12-10 17:13–17:24)

- 10 minutes tuned to our station, `song_line=0`, radio-probe `trackinfo`: three Thrillbilly streams ("Freewheel Burning" / JUDAS PRIEST 1440, "Master Of Puppets" / METALLICA 1409, "Payback" / SLAYER 1415).
- Each stream's marker table had **one row**: the song itself at 0 ms, title and artist texts both present.
- **600 of 600 samples were `Song`**: no `NoSong` stretch, no missing text. The changes were seamless.
- So the fallback layout should be rare. Remaining visible moments, both brief and only with the wheel open:
  - the swap at a Thrillbilly song change (~every 4 min);
  - landing on our station (texts re-applied after the tune-away restore).

  The live test decides whether they need the "keep the layout, only blank the line" tweak, or v2.
- Raw log: `<ps5-work>/radio-probe.stage0-20261210.log` (local).

## Questions for the user

1. ~~Layout~~ **Decided (user):** while the song line is ours, the name text is only the input name + the hint ("Spotify" + `[L2] [R2] Skip   Both: Input`); the song isn't repeated.
2. **Gaps:** during Thrillbilly's no-song stretches, fall back to the song in the name text (proposed), or accept an empty song line? **The user's call: decide after the stage-0 measurements.** If the gaps are noticeable, the alternative that removes them is a v2:
   - hook the two song-text natives (0x6AD3D60 / 0x6AD67A0) for our station only, using the no-track hook's technique, so they always return one fixed title/artist pair whose texts are ours;
   - no gaps, no tracking of Thrillbilly's songs;
   - it needs static RE first: how the natives identify the station, and whether anything hides the line before they're called.

   Rejected: rewriting the stream's marker table (game heap objects that are freed and reused at every song change).
3. ~~Who builds stage 1~~ **Decided (user):** the gruntwork goes to the Codex agent: the stage-0 probe extension, `SongLine` + host tests, and the wiring behind `song_line=0`. The main agent reviews everything and runs the live tests with the user. Until questions 1 and 2 are answered, Codex builds the proposed answers (name = input + hint while the song line is ours; fall back to the song in the name text during gaps); both are small to change.

# Brief: song line v2, static RE (for a fresh agent session)

**Read only these, in this order:**
1. `docs/design/song-line.md`, sections "Stage 2 live result" and "Questions for the user" (question 2, the v2 idea).
2. `docs/gta6-radio-re.md`, section "Bottom line: the song and artist natives (task A)".
3. `docs/research/miami-ytradio.md`, the "Name and native song line" row only.

Everything else only when a question needs it.

## Why

Our song should show in the radio wheel's own song line (title, artist).
- **Live result:** the game copies the strings when it first resolves a title/artist hash pair and doesn't re-read them while that pair is unchanged. So swapping the text behind unchanged hashes (v1) shows only the first song.
- **The v2 idea:** the two song-text natives (title 0x6AD3D60, artist 0x6AD67A0) return, **for our station only**, a hash pair that changes with every song of ours. We hook their entries like our no-track hook (`src/game/notrack/notrack.s`, `src/game/no_track.*`): checked entry bytes, a stub in our block, a station table, restore on exit.

## Questions (answer in order; stop early if one blocks v2)

1. **How do the natives identify the station?** Calling convention, arguments, script context, and where the station or stream comes from. Instruction addresses for each claim.
2. **Can a stub at their entries cheaply test "our station" and return our hash**, otherwise falling through to the original? Which registers, what's clobbered, what the replaced prologue bytes are.
3. **Does the UI re-read on every hash change?** Is alternating between **two** pairs enough, or does something cache per hash, so a third song back on pair A would show stale text? Find where the returned hash is resolved and the string copied.
4. **Which hashes can we own without inserting into game tables or hooking the shared lookup?** For example, existing text objects only Thrillbilly uses (its markers' `s`/`a` entries; artist objects can be shared between songs). Say exactly what gets repointed, what other stations could see, and the guard.
5. **Does anything hide the line before the natives run?** For example, our no-track hook returning NULL. Must it stay off for our station while v2 is on?

## Rules

- No console contact, no commits, nothing that writes to the game. Analysis only.
- Stay in your worktree; outside it read-only.
- Mark anything not proven by an instruction as a **hypothesis**.

## Deliverable

- A section "v2 design (proposal)" appended to `docs/design/song-line.md`, **at most ~80 lines**: the answers with addresses, the stub design, the hash choice and its safety, lifecycle (install, standing aside, restore, crash), which v1 code stays, the read-only checks to run live first, and the risks.
- **Report back in at most 15 lines.** The details belong in the document, not the report.

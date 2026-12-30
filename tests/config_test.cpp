// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// updateConfigFile: atomic, comment-preserving config.txt updates. Exercises
// creation + Config::load/set round-trip, in-place rewrites preserving
// comments/blank lines/unknown keys/CRLF, appends past a missing trailing
// newline, duplicate keys, rejection paths, and symlink refusal.
#undef NDEBUG
#include <cassert>

#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "config.hpp"
#include "game/game_memory.hpp"
#include "platform/log.hpp"

using namespace sr;

namespace {

void removeTree(const std::string& path) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0) return;
  if (S_ISDIR(st.st_mode)) {
    DIR* d = ::opendir(path.c_str());
    if (d) {
      while (const dirent* e = ::readdir(d)) {
        const std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        removeTree(path + "/" + name);
      }
      ::closedir(d);
    }
    ::rmdir(path.c_str());
  } else {
    ::unlink(path.c_str());
  }
}

struct TempDirGuard {
  std::string root;
  ~TempDirGuard() { removeTree(root); }
};

void makeDir(const std::string& path) { assert(::mkdir(path.c_str(), 0700) == 0); }

void writeAll(const std::string& path, const std::string& data) {
  FILE* f = std::fopen(path.c_str(), "wb");
  assert(f != nullptr);
  assert(std::fwrite(data.data(), 1, data.size(), f) == data.size());
  assert(std::fclose(f) == 0);
}

std::string readAll(const std::string& path) {
  FILE* f = std::fopen(path.c_str(), "rb");
  assert(f != nullptr);
  std::string out;
  char buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
  assert(std::ferror(f) == 0);
  assert(std::fclose(f) == 0);
  return out;
}

Config loadHere() {
  char prog[] = "config_test";
  char* argv[] = {prog};
  return Config::load(1, argv);
}

// Ground truth for the keys Config::set() and updateConfigFile() must both
// accept. Manually maintained: there is no reflection, so a brand-new key
// added to src/config.cpp alone is not caught here (acknowledged limitation).
// What IS caught: a key in this list that set() rejects, or one set() accepts
// that updateConfigFile rejects (i.e. the private isKnownConfigKey list
// drifted from set()'s branches).
const char* const kAllKeys[] = {
    "source", "sink", "wav", "title", "artist", "cover", "volume", "boost_db", "net_port", "net_bind",
    "soloist_ws", "dns", "music", "spotify", "title_id", "sigs", "sigs_unchecked", "wheel_hint", "wheel_icon",
    "online_covers", "ca_bundle", "cover_source", "live_label", "song_line", "settings_menu",
    "radio_station", "dlna", "dlna_port", "dlna_name", "dlna_bind", "airplay", "airplay_port",
    "airplay_name", "airplay_bind", "airplay_boost_db", "radio_dir", "spotify_folder", "local_name",
    "music_boost_db", "log_level",
};

// A value each key's parsing accepts (numbers for numeric keys, enums for
// enumerated ones, 0/1 for booleans, free text for the rest).
const char* validValueFor(const char* key) {
  const std::string k = key;
  if (k == "volume") return "50";
  if (k == "net_port") return "9204";
  if (k == "dlna_port") return "9205";
  if (k == "airplay_port") return "9206";
  if (k == "boost_db" || k == "music_boost_db" || k == "airplay_boost_db") return "0.0";
  if (k == "cover_source") return "deezer";
  if (k == "live_label") return "watch";
  if (k == "wheel_hint") return "auto";
  if (k == "log_level") return "info";
  if (k == "dns") return "auto";
  if (k == "soloist_ws") return "127.0.0.1:9090";
  if (k == "radio_station") return "thrillbilly";
  if (k == "title_id") return "PPSA38500";
  if (k == "music" || k == "spotify" || k == "sigs_unchecked" || k == "wheel_icon" ||
      k == "online_covers" || k == "song_line" || k == "settings_menu" || k == "dlna" || k == "airplay")
    return "1";
  return "test-value";
}

}  // namespace

int main() {
  char tmpl1[] = "/tmp/opencode/config_test_XXXXXX";
  char* dirC = ::mkdtemp(tmpl1);
  if (!dirC) {
    char tmpl2[] = "/tmp/config_test_XXXXXX";
    dirC = ::mkdtemp(tmpl2);
  }
  assert(dirC != nullptr);
  TempDirGuard guard{dirC};
  const std::string root = dirC;

  char cwdBuf[4096];
  assert(::getcwd(cwdBuf, sizeof cwdBuf) != nullptr);
  const std::string origCwd = cwdBuf;

  std::string err;

  // New file from scratch, round-tripped through Config::load (host
  // kDataDir is ./.radio305, so run load() from the case directory) and set().
  {
    const std::string caseDir = root + "/loadcase";
    makeDir(caseDir);
    makeDir(caseDir + "/.radio305");
    const std::string path = caseDir + "/.radio305/config.txt";
    assert(updateConfigFile(path, {{"volume", "42"}, {"music", "0"}, {"dlna_name", "Radio 305"}}, &err));
    assert(err.empty());
    assert(readAll(path) == "volume=42\nmusic=0\ndlna_name=Radio 305\n");

    assert(::chdir(caseDir.c_str()) == 0);
    const Config c = loadHere();
    assert(c.volume == 42);
    assert(!c.music);
    assert(c.dlnaName == "Radio 305");
    assert(::chdir(origCwd.c_str()) == 0);

    Config direct;
    assert(direct.set("volume", "43"));
    assert(direct.volume == 43);
    assert(direct.set("music", "0"));
    assert(!direct.music);
    assert(direct.spotify);
    assert(direct.set("spotify", "0"));
    assert(!direct.spotify);
    assert(direct.set("spotify", "1"));
    assert(direct.spotify);
    assert(direct.settingsMenu);
    assert(direct.set("settings_menu", "0"));
    assert(!direct.settingsMenu);
    assert(direct.set("settings_menu", "1"));
    assert(direct.settingsMenu);
    // AirPlay defaults: off, port 9206, name "Radio 305", no bind override.
    assert(!direct.airplay);
    assert(direct.airplayPort == 9206);
    assert(direct.airplayName == "Radio 305");
    assert(direct.airplayBind.empty());
    // Valid parse (name is trimmed).
    assert(direct.set("airplay", "1"));
    assert(direct.airplay);
    assert(direct.set("airplay_port", "9207"));
    assert(direct.airplayPort == 9207);
    assert(direct.set("airplay_name", "  Living Room  "));
    assert(direct.airplayName == "Living Room");
    assert(direct.set("airplay_bind", "192.168.1.10"));
    assert(direct.airplayBind == "192.168.1.10");
    // airplay_boost_db: default +6, parses like boost_db/music_boost_db, clamped to [-24, 18].
    assert(direct.airplayBoostDb == 6.0f);
    assert(direct.set("airplay_boost_db", "-3.5"));
    assert(direct.airplayBoostDb == -3.5f);
    assert(direct.set("airplay_boost_db", "-99"));
    direct.clamp();
    assert(direct.airplayBoostDb == -24.0f);
    assert(direct.set("airplay_boost_db", "99"));
    direct.clamp();
    assert(direct.airplayBoostDb == 18.0f);
    assert(direct.set("airplay_boost_db", "6"));
    direct.clamp();
    assert(direct.airplayBoostDb == 6.0f);
    assert(direct.set("airplay", "0"));
    assert(!direct.airplay);
    // Invalid port/bind clamping in clamp().
    assert(direct.set("airplay_port", "0"));
    direct.clamp();
    assert(direct.airplayPort == 9206);
    assert(direct.set("airplay_port", "-5"));
    direct.clamp();
    assert(direct.airplayPort == 1);
    assert(direct.set("airplay_port", "70000"));
    direct.clamp();
    assert(direct.airplayPort == 65535);
    assert(direct.set("airplay_bind", "not-an-ip"));
    direct.clamp();
    assert(direct.airplayBind.empty());
    assert(direct.set("airplay_name", "   "));
    direct.clamp();
    assert(direct.airplayName == "Radio 305");
    assert(!direct.set("bogus_key", "1"));
    // log_level (L5-14): accepted values, junk keeps the current value,
    // clamp() publishes the parsed level to the logger.
    {
      Config lc;
      assert(lc.logLevel == "info");
      assert(lc.set("log_level", "debug"));
      assert(lc.logLevel == "debug");
      lc.clamp();
      assert(gLogLevelAtomic.load() == int(LogLevel::Debug));
      assert(lc.set("log_level", "err"));
      lc.clamp();
      assert(gLogLevelAtomic.load() == int(LogLevel::Err));
      assert(lc.set("log_level", "warn"));
      lc.clamp();
      assert(gLogLevelAtomic.load() == int(LogLevel::Warn));
      assert(lc.set("log_level", "info"));
      lc.clamp();
      assert(gLogLevelAtomic.load() == int(LogLevel::Info));
      // Leave the atomic at a non-default level, then verify a fresh config
      // with a junk log_level resets it back to Info via clamp().
      assert(lc.set("log_level", "debug"));
      lc.clamp();
      assert(gLogLevelAtomic.load() == int(LogLevel::Debug));
      Config bad;
      assert(bad.logLevel == "info");
      bad.set("log_level", "junk");
      assert(bad.logLevel == "info");  // default kept, warn logged
      bad.clamp();
      assert(gLogLevelAtomic.load() == int(LogLevel::Info));
    }
  }

  // wheel_hint: HintMode parsed from the named modes, legacy booleans and
  // trimmed/case-insensitive spellings; invalid values keep the current value.
  {
    Config hc;
    assert(hc.wheelHint == HintMode::Auto);
    assert(hc.set("wheel_hint", "off"));
    assert(hc.wheelHint == HintMode::Off);
    assert(hc.set("wheel_hint", "minimal"));
    assert(hc.wheelHint == HintMode::Minimal);
    assert(hc.set("wheel_hint", "auto"));
    assert(hc.wheelHint == HintMode::Auto);
    assert(hc.set("wheel_hint", "always"));
    assert(hc.wheelHint == HintMode::Always);
    assert(hc.set("wheel_hint", "  ALWAYS  "));
    assert(hc.wheelHint == HintMode::Always);
    assert(hc.set("wheel_hint", "Minimal"));
    assert(hc.wheelHint == HintMode::Minimal);
    // Legacy booleans.
    assert(hc.set("wheel_hint", "0"));
    assert(hc.wheelHint == HintMode::Off);
    assert(hc.set("wheel_hint", "false"));
    assert(hc.wheelHint == HintMode::Off);
    assert(hc.set("wheel_hint", "no"));
    assert(hc.wheelHint == HintMode::Off);
    assert(hc.set("wheel_hint", "1"));
    assert(hc.wheelHint == HintMode::Always);
    assert(hc.set("wheel_hint", "true"));
    assert(hc.wheelHint == HintMode::Always);
    assert(hc.set("wheel_hint", "yes"));
    assert(hc.wheelHint == HintMode::Always);
    assert(hc.set("wheel_hint", "on"));
    assert(hc.wheelHint == HintMode::Always);
    // Invalid values leave the current value unchanged.
    assert(hc.set("wheel_hint", "minimal"));
    hc.set("wheel_hint", "bogus");
    assert(hc.wheelHint == HintMode::Minimal);
    hc.set("wheel_hint", "2");
    assert(hc.wheelHint == HintMode::Minimal);
    hc.set("wheel_hint", "");
    assert(hc.wheelHint == HintMode::Minimal);
  }

  // L5-6: strict float parse for the boost-dB keys. Junk, trailing junk, NaN,
  // Inf and empty values are rejected and keep the current value; surrounding
  // spaces are trimmed; valid numbers (with sign) are accepted. set() still
  // returns true for a known key, so only the value is asserted.
  {
    Config fc;
    const float boost0 = fc.boostDb;
    fc.set("boost_db", "6dB");
    assert(fc.boostDb == boost0);
    fc.set("boost_db", "nan");
    assert(fc.boostDb == boost0);
    fc.set("boost_db", "inf");
    assert(fc.boostDb == boost0);
    fc.set("boost_db", "");
    assert(fc.boostDb == boost0);
    fc.set("boost_db", "   1.5 ");
    assert(fc.boostDb == 1.5f);
    fc.set("boost_db", "-6.0");
    assert(fc.boostDb == -6.0f);
    fc.set("boost_db", "0");
    assert(fc.boostDb == 0.0f);
    fc.set("boost_db", "+12.5");
    assert(fc.boostDb == 12.5f);

    const float airplay0 = fc.airplayBoostDb;
    fc.set("airplay_boost_db", "6dB");
    assert(fc.airplayBoostDb == airplay0);
    fc.set("airplay_boost_db", "nan");
    assert(fc.airplayBoostDb == airplay0);
    fc.set("airplay_boost_db", " -3.5 ");
    assert(fc.airplayBoostDb == -3.5f);

    const float music0 = fc.musicBoostDb;
    fc.set("music_boost_db", "inf");
    assert(fc.musicBoostDb == music0);
    fc.set("music_boost_db", "");
    assert(fc.musicBoostDb == music0);
    fc.set("music_boost_db", "6");
    assert(fc.musicBoostDb == 6.0f);
  }

  // title_id: default empty, empty/"auto" (any case) leaves it empty, a valid
  // known or unknown-valid Title ID is kept, malformed values are ignored.
  {
    Config tc;
    assert(tc.titleId.empty());
    assert(tc.set("title_id", "auto"));
    assert(tc.titleId.empty());
    assert(tc.set("title_id", "AUTO"));
    assert(tc.titleId.empty());
    assert(tc.set("title_id", "  Auto  "));
    assert(tc.titleId.empty());
    assert(tc.set("title_id", "   "));
    assert(tc.titleId.empty());
    assert(tc.set("title_id", "PPSA38500"));
    assert(tc.titleId == "PPSA38500");
    assert(tc.set("title_id", "PPSA01547"));
    assert(tc.titleId == "PPSA01547");
    assert(tc.set("title_id", "PPSA99999"));
    assert(tc.titleId == "PPSA99999");
    assert(tc.set("title_id", " auto "));
    assert(tc.titleId.empty());
    for (const char* bad : {"bad", "ppsa01547", "PPSA1234", "PPSA123456"}) {
      Config ic;
      assert(ic.set("title_id", bad));
      assert(ic.titleId.empty());
    }
    // Helpers used by the parser.
    assert(isValidTitleIdFormat("PPSA38500"));
    assert(isValidTitleIdFormat("PPSA01547"));
    assert(!isValidTitleIdFormat("bad"));
    assert(!isValidTitleIdFormat("ppsa01547"));
    assert(!isValidTitleIdFormat("PPSA1234"));
    assert(!isValidTitleIdFormat("PPSA123456"));
    assert(isKnownGta6TitleId("PPSA38500"));
    assert(isKnownGta6TitleId("PPSA01547"));
    assert(!isKnownGta6TitleId("PPSA99999"));
  }

  // Existing keys rewritten in place; comments, blank lines, unknown keys,
  // odd lines and CRLF endings preserved byte-for-byte. Appends keep CRLF.
  {
    const std::string caseDir = root + "/crlf";
    makeDir(caseDir);
    const std::string path = caseDir + "/config.txt";
    const std::string before =
        "# header comment\r\n"
        "\r\n"
        "volume = 50\r\n"
        "future_key=keepme\r\n"
        "# volume=999 (commented out)\r\n"
        "   # indented comment with = sign\r\n"
        "music=1\r\n"
        "weird line without equals\r\n";
    writeAll(path, before);
    assert(updateConfigFile(path, {{"volume", "80"}, {"music", "0"}, {"wheel_hint", "0"}}, &err));
    assert(err.empty());
    const std::string after =
        "# header comment\r\n"
        "\r\n"
        "volume=80\r\n"
        "future_key=keepme\r\n"
        "# volume=999 (commented out)\r\n"
        "   # indented comment with = sign\r\n"
        "music=0\r\n"
        "weird line without equals\r\n"
        "wheel_hint=0\r\n";
    assert(readAll(path) == after);
  }

  // No trailing newline: appended keys get a separator first, and a later
  // in-place update still preserves the (now terminated) lines.
  {
    const std::string caseDir = root + "/notrail";
    makeDir(caseDir);
    const std::string path = caseDir + "/config.txt";
    writeAll(path, "volume=50");
    assert(updateConfigFile(path, {{"music", "0"}}, &err));
    assert(readAll(path) == "volume=50\nmusic=0\n");
    assert(updateConfigFile(path, {{"volume", "60"}}, &err));
    assert(readAll(path) == "volume=60\nmusic=0\n");
  }

  // A trailing lone CR (no LF) still needs a separator: Config::load splits
  // on '\n' only, so appending straight after the '\r' would glue the new
  // key onto the old line.
  {
    const std::string caseDir = root + "/trailcr";
    makeDir(caseDir);
    const std::string path = caseDir + "/config.txt";
    writeAll(path, "volume=50\r");
    assert(updateConfigFile(path, {{"music", "0"}}, &err));
    assert(readAll(path) == "volume=50\r\nmusic=0\n");
  }

  // Valid numeric/enum values for the validated keys are accepted (the
  // bad ones above are rejected without touching the file).
  {
    const std::string caseDir = root + "/validvalues";
    makeDir(caseDir);
    const std::string path = caseDir + "/config.txt";
    writeAll(path, "volume=50\n");
    assert(updateConfigFile(path,
                            {{"volume", "42"},
                             {"net_port", "9204"},
                             {"dlna_port", "9205"},
                             {"airplay", "1"},
                             {"airplay_port", "9206"},
                             {"boost_db", "-3.5"},
                             {"music_boost_db", "6"},
                             {"airplay_boost_db", "4.5"},
                             {"cover_source", "musicbrainz"},
                             {"live_label", "watch"},
                             {"settings_menu", "0"}},
                            &err));
    assert(readAll(path) ==
           "volume=42\nnet_port=9204\ndlna_port=9205\nairplay=1\nairplay_port=9206\nboost_db=-3.5\nmusic_boost_db=6\n"
           "airplay_boost_db=4.5\n"
           "cover_source=musicbrainz\nlive_label=watch\nsettings_menu=0\n");
    assert(updateConfigFile(path, {{"cover_source", "deezer"}, {"live_label", "0"}, {"settings_menu", "1"}}, &err));
    assert(readAll(path).find("cover_source=deezer\n") != std::string::npos);
    assert(readAll(path).find("live_label=0\n") != std::string::npos);
    assert(readAll(path).find("settings_menu=1\n") != std::string::npos);
    assert(updateConfigFile(path, {{"spotify", "0"}}, &err));
    assert(readAll(path).find("spotify=0\n") != std::string::npos);
    assert(updateConfigFile(path, {{"spotify", "1"}}, &err));
    assert(readAll(path).find("spotify=1\n") != std::string::npos);
    assert(updateConfigFile(path, {{"airplay", "0"}}, &err));
    assert(readAll(path).find("airplay=0\n") != std::string::npos);
    assert(updateConfigFile(path, {{"airplay", "1"}}, &err));
    assert(readAll(path).find("airplay=1\n") != std::string::npos);
  }

  // Duplicate occurrences are all rewritten, so Config::load sees the new
  // value no matter which occurrence wins.
  {
    const std::string caseDir = root + "/dupcase";
    makeDir(caseDir);
    makeDir(caseDir + "/.radio305");
    const std::string path = caseDir + "/.radio305/config.txt";
    writeAll(path, "volume=10\nvolume=20\nmusic=1\n");
    assert(updateConfigFile(path, {{"volume", "77"}}, &err));
    assert(err.empty());
    assert(readAll(path) == "volume=77\nvolume=77\nmusic=1\n");

    assert(::chdir(caseDir.c_str()) == 0);
    const Config c = loadHere();
    assert(c.volume == 77);
    assert(c.music);
    assert(::chdir(origCwd.c_str()) == 0);
  }

  // Unknown keys, bad keys and CR/LF injection are rejected before anything
  // is written: the existing file stays byte-for-byte intact.
  {
    const std::string caseDir = root + "/reject";
    makeDir(caseDir);
    const std::string path = caseDir + "/config.txt";
    const std::string before = "volume=50\nmusic=1\n";
    writeAll(path, before);
    const std::vector<std::vector<std::pair<std::string, std::string>>> bad = {
        {{"bogus_key", "1"}},
        {{"volume", "60"}, {"bogus_key", "1"}},
        {{"volume", "60\r\nmusic=0"}},
        {{"volume", "60\n"}},
        {{"volume", "60\r"}},
        {{"bad key", "1"}},
        {{"", "1"}},
        {{"vol=ume", "1"}},
        {{"volume", "abc"}},
        {{"volume", ""}},
        {{"volume", "42x"}},
        {{"net_port", "http"}},
        {{"dlna_port", "12.5"}},
        {{"airplay_port", "12.5"}},
        {{"airplay_port", "http"}},
        {{"airplay", "2"}},
        {{"airplay", "yes"}},
        {{"airplay", ""}},
        {{"boost_db", "loud"}},
        {{"music_boost_db", ""}},
        {{"airplay_boost_db", "loud"}},
        {{"airplay_boost_db", "nan"}},
        {{"boost_db", "nan"}},
        {{"cover_source", "spotify"}},
        {{"cover_source", ""}},
        {{"live_label", "2"}},
        {{"live_label", "yes"}},
        {{"settings_menu", "2"}},
        {{"settings_menu", "yes"}},
        {{"settings_menu", ""}},
        {{"spotify", "2"}},
        {{"spotify", "yes"}},
        {{"spotify", ""}},
        {{"log_level", "junk"}},
        {{"log_level", ""}},
    };
    for (const auto& updates : bad) {
      err.clear();
      assert(!updateConfigFile(path, updates, &err));
      assert(!err.empty());
      assert(readAll(path) == before);
    }
    // No err pointer at all must also fail cleanly.
    assert(!updateConfigFile(path, {{"bogus_key", "1"}}));
    assert(readAll(path) == before);
  }

  // AirPlay settings saved with updateConfigFile reload through Config::load.
  {
    const std::string caseDir = root + "/airplaycase";
    makeDir(caseDir);
    makeDir(caseDir + "/.radio305");
    const std::string path = caseDir + "/.radio305/config.txt";
    assert(updateConfigFile(path,
                            {{"airplay", "1"},
                             {"airplay_port", "9206"},
                             {"airplay_name", "Radio 305"},
                             {"airplay_bind", "192.168.1.10"}},
                            &err));
    assert(err.empty());
    assert(readAll(path) == "airplay=1\nairplay_port=9206\nairplay_name=Radio 305\nairplay_bind=192.168.1.10\n");

    assert(::chdir(caseDir.c_str()) == 0);
    const Config c = loadHere();
    assert(c.airplay);
    assert(c.airplayPort == 9206);
    assert(c.airplayName == "Radio 305");
    assert(c.airplayBind == "192.168.1.10");
    assert(::chdir(origCwd.c_str()) == 0);
  }

  // wheel_hint accepts the named modes and legacy booleans; invalid values
  // are refused without breaking sibling updates.
  {
    const std::string caseDir = root + "/wheelhintcase";
    makeDir(caseDir);
    const std::string path = caseDir + "/config.txt";
    writeAll(path, "volume=50\n");
    for (const char* v : {"off", "minimal", "auto", "always", "0", "1"}) {
      err.clear();
      assert(updateConfigFile(path, {{"wheel_hint", v}}, &err));
      assert(err.empty());
      assert(readAll(path).find(std::string("wheel_hint=") + v + "\n") != std::string::npos);
    }
    const std::string before = readAll(path);
    for (const char* v : {"bogus", "2"}) {
      err.clear();
      assert(!updateConfigFile(path, {{"volume", "60"}, {"wheel_hint", v}}, &err));
      assert(!err.empty());
      assert(readAll(path) == before);
    }
    assert(updateConfigFile(path, {{"volume", "60"}, {"wheel_hint", "minimal"}}, &err));
    assert(readAll(path).find("volume=60\n") != std::string::npos);
    assert(readAll(path).find("wheel_hint=minimal\n") != std::string::npos);
  }

  // log_level round-trips through updateConfigFile; junk is refused.
  {
    const std::string caseDir = root + "/loglevelcase";
    makeDir(caseDir);
    const std::string path = caseDir + "/config.txt";
    writeAll(path, "volume=50\n");
    assert(updateConfigFile(path, {{"log_level", "debug"}}, &err));
    assert(readAll(path).find("log_level=debug\n") != std::string::npos);
    err.clear();
    assert(!updateConfigFile(path, {{"log_level", "junk"}}, &err));
    assert(!err.empty());
  }

  // Every known key round-trips: Config::set accepts it on a fresh Config and
  // updateConfigFile persists it. Catches drift between set()'s branches and
  // the private isKnownConfigKey list.
  {
    const std::string caseDir = root + "/allkeys";
    makeDir(caseDir);
    const std::string path = caseDir + "/config.txt";
    for (const char* key : kAllKeys) {
      const char* value = validValueFor(key);
      Config c;
      const bool accepted = c.set(key, value);
      if (!accepted) std::fprintf(stderr, "Config::set rejected known key: %s\n", key);
      assert(accepted);
      err.clear();
      const bool written = updateConfigFile(path, {{key, value}}, &err);
      if (!written) std::fprintf(stderr, "updateConfigFile rejected %s=%s: %s\n", key, value, err.c_str());
      assert(written);
    }
  }

  // A symlink target path is refused outright; the link and its target are
  // left alone (rename would otherwise replace the link itself).
  {
    const std::string caseDir = root + "/linkcase";
    makeDir(caseDir);
    const std::string target = caseDir + "/target.txt";
    writeAll(target, "volume=50\n");
    const std::string linkPath = caseDir + "/config.txt";
    assert(::symlink(target.c_str(), linkPath.c_str()) == 0);
    err.clear();
    assert(!updateConfigFile(linkPath, {{"volume", "60"}}, &err));
    assert(!err.empty());
    assert(readAll(target) == "volume=50\n");
    struct stat st {};
    assert(::lstat(linkPath.c_str(), &st) == 0 && S_ISLNK(st.st_mode));

    // A dangling symlink is refused too, and its missing target stays missing.
    const std::string dangling = caseDir + "/dangling.txt";
    assert(::symlink((caseDir + "/missing.txt").c_str(), dangling.c_str()) == 0);
    assert(!updateConfigFile(dangling, {{"volume", "60"}}, &err));
    assert(::access((caseDir + "/missing.txt").c_str(), F_OK) != 0);
  }

  assert(::chdir(origCwd.c_str()) == 0);
  std::printf("config_test: ok\n");
  return 0;
}

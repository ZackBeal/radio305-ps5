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

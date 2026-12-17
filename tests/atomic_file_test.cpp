// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Shared atomic file publish helper (src/platform/atomic_file.*): content and
// mode, embedded NULs, symlinks at the temp and at the target, concurrent
// writers, and the error out-param.
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "platform/atomic_file.hpp"

static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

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
  ~TempDirGuard() {
    if (!root.empty()) removeTree(root);
  }
};

// Try $TMPDIR, then /tmp/opencode (local dev), then /tmp (CI runners
// usually have no /tmp/opencode). Returns empty when all fail.
std::string makeTempDir(const char* prefix) {
  std::vector<std::string> candidates;
  if (const char* env = std::getenv("TMPDIR"); env && *env) candidates.emplace_back(env);
  candidates.emplace_back("/tmp/opencode");
  candidates.emplace_back("/tmp");
  for (std::string base : candidates) {
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    char tmpl[512];
    const int n = std::snprintf(tmpl, sizeof tmpl, "%s/%s_XXXXXX", base.c_str(), prefix);
    if (n < 0 || static_cast<size_t>(n) >= sizeof tmpl) continue;
    if (::mkdtemp(tmpl)) return tmpl;
  }
  return {};
}

std::string readAll(const std::string& path) {
  std::string out;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return out;
  char buf[4096];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
  std::fclose(f);
  return out;
}

}  // namespace

int main() {
  TempDirGuard guard;
  guard.root = makeTempDir("atomic_file_test");
  CHECK(!guard.root.empty());
  if (guard.root.empty()) return 1;
  const std::string dir = guard.root;

  // A stale symlink at the first temp slot (seq 0, this is the process's
  // first write) must not be followed: the helper retries the next slot and
  // publishes, leaving the link untouched. Keep this case first so seq is
  // predictable.
  {
    const std::string path = dir + "/symlink-tmp";
    const std::string tmp0 = path + ".tmp." + std::to_string(::getpid()) + ".0";
    CHECK(::symlink("/dev/null", tmp0.c_str()) == 0);
    std::string err = "stale";
    CHECK(sr::atomic_file::write(path, std::string("beat\n"), &err));
    CHECK(err.empty());
    CHECK(readAll(path) == "beat\n");
    struct stat st {};
    CHECK(::lstat(tmp0.c_str(), &st) == 0 && S_ISLNK(st.st_mode));  // never followed
    const std::string tmp1 = path + ".tmp." + std::to_string(::getpid()) + ".1";
    CHECK(::access(tmp1.c_str(), F_OK) != 0);  // renamed away, no litter
  }

  // Happy path: content verified, mode fixed to 0600.
  {
    const std::string path = dir + "/happy";
    std::string err;
    CHECK(sr::atomic_file::write(path, std::string("hello\n"), &err));
    CHECK(err.empty());
    CHECK(readAll(path) == "hello\n");
    struct stat st {};
    CHECK(::stat(path.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);
  }

  // The (void*, size_t) overload preserves embedded NULs and other bytes.
  {
    const std::string path = dir + "/nul";
    const char payload[] = {'a', '\0', 'b', '\0', 'c'};
    CHECK(sr::atomic_file::write(path, payload, sizeof payload));
    const std::string got = readAll(path);
    CHECK(got.size() == sizeof payload && std::memcmp(got.data(), payload, sizeof payload) == 0);
  }

  // A symlink at the final path is replaced by rename, not followed: the
  // published file is a regular file at `path`.
  {
    const std::string path = dir + "/target-link";
    CHECK(::symlink("/dev/null", path.c_str()) == 0);
    std::string err;
    CHECK(sr::atomic_file::write(path, std::string("published\n"), &err));
    struct stat st {};
    CHECK(::lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode));
    CHECK(readAll(path) == "published\n");
  }

  // Two concurrent writers: both succeed, the final file is exactly one of
  // the two payloads, never a mix or a partial write.
  {
    const std::string path = dir + "/race";
    const std::string a(4096, 'A');
    const std::string b(4096, 'B');
    bool ok1 = false;
    bool ok2 = false;
    std::thread t1([&] { ok1 = sr::atomic_file::write(path, a); });
    std::thread t2([&] { ok2 = sr::atomic_file::write(path, b); });
    t1.join();
    t2.join();
    CHECK(ok1 && ok2);
    const std::string got = readAll(path);
    CHECK(got == a || got == b);
  }

  // Open failure (missing directory): false and a populated err message.
  {
    const std::string path = dir + "/missing-dir/file";
    std::string err = "unchanged";
    CHECK(!sr::atomic_file::write(path, std::string("x"), &err));
    CHECK(!err.empty() && err != "unchanged");
  }

  std::printf("atomic_file (%d failure(s))\n", g_fail);
  return g_fail == 0 ? 0 : 1;
}

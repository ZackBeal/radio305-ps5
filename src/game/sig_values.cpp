#include "sig_values.hpp"

#include <cstdlib>

#include "../platform/platform.hpp"

namespace sr {

bool SigValues::parse(const std::string& text) {
  v_.clear();
  size_t p = 0;
  while (p < text.size()) {
    size_t e = text.find('\n', p);
    if (e == std::string::npos) e = text.size();
    const std::string l = text.substr(p, e - p);
    p = e + 1;
    const size_t eq = l.find('=');
    if (eq == std::string::npos || !eq || l[0] == '#') continue;
    char* end = nullptr;
    const uint64_t v = std::strtoull(l.c_str() + eq + 1, &end, 0);
    if (end == l.c_str() + eq + 1) continue;
    v_[l.substr(0, eq)] = v;
  }
  return !v_.empty();
}

bool SigValues::load(const std::string& path) {
  std::string text;
  return readFile(path, text) && parse(text);
}

bool SigValues::get(const std::string& name, uint64_t& out) const {
  auto it = v_.find(name);
  if (it == v_.end()) return false;
  out = it->second;
  return true;
}

}  // namespace sr

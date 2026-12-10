#pragma once
// Game addresses resolved from signatures on the PC (sigscan EBOOT export -> name=0x.. lines),
// loaded on the console. The game's code is execute-only, so signatures are resolved against
// the decrypted eboot; the payload checks the results against live data before using them.
#include <cstdint>
#include <map>
#include <string>

namespace sr {

class SigValues {
 public:
  bool load(const std::string& path);   // false if the file is missing or empty
  bool parse(const std::string& text);  // the same, from a string (tests)
  bool get(const std::string& name, uint64_t& out) const;
  size_t size() const { return v_.size(); }

 private:
  std::map<std::string, uint64_t> v_;
};

}  // namespace sr

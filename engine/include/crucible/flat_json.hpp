// Minimal parser for flat JSON objects of strings, numbers and booleans:
// exactly what the worker task protocol needs, nothing more.
#pragma once

#include <map>
#include <stdexcept>
#include <string>

namespace crucible {

class FlatJson {
 public:
  static FlatJson parse(const std::string& s);
  bool has(const std::string& k) const { return v_.count(k) > 0; }
  std::string str(const std::string& k, const std::string& def = "") const {
    auto it = v_.find(k);
    return it == v_.end() ? def : it->second;
  }
  long long num(const std::string& k, long long def) const {
    auto it = v_.find(k);
    return it == v_.end() ? def : std::stoll(it->second);
  }
  bool boolean(const std::string& k, bool def) const {
    auto it = v_.find(k);
    return it == v_.end() ? def : (it->second == "true" || it->second == "1");
  }

 private:
  std::map<std::string, std::string> v_;
};

inline FlatJson FlatJson::parse(const std::string& s) {
  FlatJson j;
  size_t i = 0;
  auto ws = [&] { while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i; };
  auto str = [&]() {
    if (s[i] != '"') throw std::runtime_error("json: expected string");
    ++i;
    std::string out;
    while (i < s.size() && s[i] != '"') {
      if (s[i] == '\\' && i + 1 < s.size()) { ++i; out += s[i] == 'n' ? '\n' : s[i]; }
      else out += s[i];
      ++i;
    }
    ++i;
    return out;
  };
  ws();
  if (i >= s.size() || s[i] != '{') throw std::runtime_error("json: expected object");
  ++i;
  for (;;) {
    ws();
    if (i < s.size() && s[i] == '}') break;
    const std::string key = str();
    ws();
    if (s[i] != ':') throw std::runtime_error("json: expected colon");
    ++i;
    ws();
    std::string val;
    if (s[i] == '"') {
      val = str();
    } else {
      while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ' ') val += s[i++];
    }
    j.v_[key] = val;
    ws();
    if (s[i] == ',') { ++i; continue; }
    if (s[i] == '}') break;
    throw std::runtime_error("json: malformed object");
  }
  return j;
}

}  // namespace crucible

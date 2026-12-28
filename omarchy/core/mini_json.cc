// Lightweight standalone RFC 8259 JSON parser and serializer.
#include "mini_json.h"
#include "theme.h"

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace qi {

JsonValue JsonValue::Null() { return JsonValue{}; }
JsonValue JsonValue::Bool(bool v) {
  JsonValue j;
  j.type = Type::Bool;
  j.bool_val = v;
  return j;
}
JsonValue JsonValue::Int(int64_t v) {
  JsonValue j;
  j.type = Type::Number;
  j.int_val = v;
  j.num_val = static_cast<double>(v);
  j.is_int = true;
  return j;
}
JsonValue JsonValue::Number(double v) {
  JsonValue j;
  j.type = Type::Number;
  j.num_val = v;
  if (std::isfinite(v) && v >= -9223372036854775808.0 && v < 9223372036854775808.0) {
    j.int_val = static_cast<int64_t>(v);
  } else {
    j.int_val = 0;
  }
  j.is_int = false;
  return j;
}
JsonValue JsonValue::String(std::string v) {
  JsonValue j;
  j.type = Type::String;
  j.str_val = std::move(v);
  return j;
}
JsonValue JsonValue::Array(std::vector<JsonValue> v) {
  JsonValue j;
  j.type = Type::Array;
  j.arr_val = std::move(v);
  return j;
}
JsonValue JsonValue::Object(std::map<std::string, JsonValue> v) {
  JsonValue j;
  j.type = Type::Object;
  j.obj_val = std::move(v);
  return j;
}

const JsonValue* JsonValue::Find(const std::string& key) const {
  if (type != Type::Object) return nullptr;
  auto it = obj_val.find(key);
  return it == obj_val.end() ? nullptr : &it->second;
}

std::string JsonValue::GetString(const std::string& key, const std::string& fb) const {
  const auto* v = Find(key);
  return (v && v->IsString()) ? v->str_val : fb;
}

bool JsonValue::GetBool(const std::string& key, bool fb) const {
  const auto* v = Find(key);
  return (v && v->IsBool()) ? v->bool_val : fb;
}

int64_t JsonValue::GetInt(const std::string& key, int64_t fb) const {
  const auto* v = Find(key);
  if (!v || !v->IsNumber()) return fb;
  if (v->is_int) return v->int_val;
  if (std::isfinite(v->num_val) && v->num_val >= -9223372036854775808.0 &&
      v->num_val < 9223372036854775808.0) {
    return static_cast<int64_t>(v->num_val);
  }
  return fb;
}

namespace {

void DumpTo(const JsonValue& v, std::ostringstream& out) {
  switch (v.type) {
    case JsonValue::Type::Null:
      out << "null";
      break;
    case JsonValue::Type::Bool:
      out << (v.bool_val ? "true" : "false");
      break;
    case JsonValue::Type::Number:
      if (v.is_int) {
        out << v.int_val;
      } else if (std::isfinite(v.num_val)) {
        out << v.num_val;
      } else {
        out << "null";
      }
      break;
    case JsonValue::Type::String:
      out << '"' << JsonEscape(v.str_val) << '"';
      break;
    case JsonValue::Type::Array:
      out << '[';
      for (size_t i = 0; i < v.arr_val.size(); ++i) {
        if (i) out << ',';
        DumpTo(v.arr_val[i], out);
      }
      out << ']';
      break;
    case JsonValue::Type::Object: {
      out << '{';
      bool first = true;
      for (const auto& [k, val] : v.obj_val) {
        if (!first) out << ',';
        first = false;
        out << '"' << JsonEscape(k) << "\":";
        DumpTo(val, out);
      }
      out << '}';
      break;
    }
  }
}

void AppendUtf8(std::string& out, uint32_t cp) {
  if (cp <= 0x7F) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

class Parser {
 public:
  explicit Parser(const std::string& src) : s_(src) {}

  bool Parse(JsonValue* out, std::string* err) {
    // Strip optional UTF-8 BOM (common in Chromium extension manifest.json / messages.json).
    if (pos_ == 0 && s_.size() >= 3 &&
        static_cast<unsigned char>(s_[0]) == 0xEF &&
        static_cast<unsigned char>(s_[1]) == 0xBB &&
        static_cast<unsigned char>(s_[2]) == 0xBF) {
      pos_ = 3;
    }
    SkipWs();
    if (!ParseValue(out, 0)) {
      if (err) *err = err_;
      return false;
    }
    SkipWs();
    if (pos_ != s_.size()) {
      if (err) *err = "trailing characters after JSON value";
      return false;
    }
    return true;
  }

 private:
  void SkipWs() {
    while (pos_ < s_.size()) {
      char c = s_[pos_];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
      else break;
    }
  }

  bool Fail(const std::string& m) {
    if (err_.empty()) err_ = m;
    return false;
  }

  bool ParseHex4(uint32_t* out) {
    if (pos_ + 4 > s_.size()) return Fail("truncated \\u escape");
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
      char c = s_[pos_++];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
      else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(10 + (c - 'a'));
      else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(10 + (c - 'A'));
      else return Fail("invalid hex digit in \\u escape");
    }
    *out = v;
    return true;
  }

  bool ParseString(std::string* out) {
    if (pos_ >= s_.size() || s_[pos_] != '"') return Fail("expected '\"'");
    ++pos_;
    std::string res;
    while (pos_ < s_.size()) {
      char c = s_[pos_++];
      if (c == '"') {
        *out = std::move(res);
        return true;
      }
      if (c == '\\') {
        if (pos_ >= s_.size()) return Fail("truncated escape");
        char e = s_[pos_++];
        switch (e) {
          case '"': res.push_back('"'); break;
          case '\\': res.push_back('\\'); break;
          case '/': res.push_back('/'); break;
          case 'b': res.push_back('\b'); break;
          case 'f': res.push_back('\f'); break;
          case 'n': res.push_back('\n'); break;
          case 'r': res.push_back('\r'); break;
          case 't': res.push_back('\t'); break;
          case 'u': {
            uint32_t u1 = 0;
            if (!ParseHex4(&u1)) return false;
            if (u1 >= 0xD800 && u1 <= 0xDBFF && pos_ + 2 <= s_.size() &&
                s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
              pos_ += 2;
              uint32_t u2 = 0;
              if (!ParseHex4(&u2)) return false;
              if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                uint32_t cp = 0x10000 + (((u1 - 0xD800) << 10) | (u2 - 0xDC00));
                AppendUtf8(res, cp);
              } else {
                AppendUtf8(res, 0xFFFD);
              }
            } else {
              AppendUtf8(res, u1);
            }
            break;
          }
          default:
            return Fail("unknown escape sequence");
        }
      } else if (static_cast<unsigned char>(c) < 0x20) {
        return Fail("unescaped control character in string");
      } else {
        res.push_back(c);
      }
    }
    return Fail("unterminated string");
  }

  bool ParseNumber(JsonValue* out) {
    size_t start = pos_;
    if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
    if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_])))
      return Fail("invalid number");
    if (s_[pos_] == '0') {
      ++pos_;
    } else {
      while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }
    bool is_float = false;
    if (pos_ < s_.size() && s_[pos_] == '.') {
      is_float = true;
      ++pos_;
      if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_])))
        return Fail("invalid fraction");
      while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }
    if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
      is_float = true;
      ++pos_;
      if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
      if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_])))
        return Fail("invalid exponent");
      while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }
    std::string tok = s_.substr(start, pos_ - start);
    if (!is_float) {
      errno = 0;
      char* end = nullptr;
      long long iv = std::strtoll(tok.c_str(), &end, 10);
      if (errno == 0 && end && *end == '\0') {
        *out = JsonValue::Int(static_cast<int64_t>(iv));
        return true;
      }
    }
    errno = 0;
    char* end = nullptr;
    double dv = std::strtod(tok.c_str(), &end);
    if (errno == ERANGE || !end || *end != '\0' || !std::isfinite(dv)) return Fail("number overflow");
    *out = JsonValue::Number(dv);
    return true;
  }

  bool ParseValue(JsonValue* out, int depth) {
    if (depth > 128) return Fail("nesting too deep");
    SkipWs();
    if (pos_ >= s_.size()) return Fail("unexpected end of input");
    char c = s_[pos_];
    if (c == 'n') {
      if (s_.compare(pos_, 4, "null") == 0) {
        pos_ += 4;
        *out = JsonValue::Null();
        return true;
      }
      return Fail("expected null");
    }
    if (c == 't') {
      if (s_.compare(pos_, 4, "true") == 0) {
        pos_ += 4;
        *out = JsonValue::Bool(true);
        return true;
      }
      return Fail("expected true");
    }
    if (c == 'f') {
      if (s_.compare(pos_, 5, "false") == 0) {
        pos_ += 5;
        *out = JsonValue::Bool(false);
        return true;
      }
      return Fail("expected false");
    }
    if (c == '"') {
      std::string str;
      if (!ParseString(&str)) return false;
      *out = JsonValue::String(std::move(str));
      return true;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      return ParseNumber(out);
    }
    if (c == '[') {
      ++pos_;
      std::vector<JsonValue> arr;
      SkipWs();
      if (pos_ < s_.size() && s_[pos_] == ']') {
        ++pos_;
        *out = JsonValue::Array(std::move(arr));
        return true;
      }
      while (pos_ < s_.size()) {
        JsonValue item;
        if (!ParseValue(&item, depth + 1)) return false;
        arr.push_back(std::move(item));
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == ',') {
          ++pos_;
          continue;
        }
        if (pos_ < s_.size() && s_[pos_] == ']') {
          ++pos_;
          *out = JsonValue::Array(std::move(arr));
          return true;
        }
        return Fail("expected ',' or ']' in array");
      }
      return Fail("unterminated array");
    }
    if (c == '{') {
      ++pos_;
      std::map<std::string, JsonValue> obj;
      SkipWs();
      if (pos_ < s_.size() && s_[pos_] == '}') {
        ++pos_;
        *out = JsonValue::Object(std::move(obj));
        return true;
      }
      while (pos_ < s_.size()) {
        SkipWs();
        std::string key;
        if (!ParseString(&key)) return false;
        SkipWs();
        if (pos_ >= s_.size() || s_[pos_] != ':') return Fail("expected ':' after key");
        ++pos_;
        JsonValue val;
        if (!ParseValue(&val, depth + 1)) return false;
        obj[std::move(key)] = std::move(val);
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == ',') {
          ++pos_;
          continue;
        }
        if (pos_ < s_.size() && s_[pos_] == '}') {
          ++pos_;
          *out = JsonValue::Object(std::move(obj));
          return true;
        }
        return Fail("expected ',' or '}' in object");
      }
      return Fail("unterminated object");
    }
    return Fail("unexpected character");
  }

  const std::string& s_;
  size_t pos_ = 0;
  std::string err_;
};

}  // namespace

std::string JsonValue::Dump() const {
  std::ostringstream out;
  DumpTo(*this, out);
  return out.str();
}

bool ParseJson(const std::string& text, JsonValue* out, std::string* error) {
  if (!out) return false;
  Parser p(text);
  return p.Parse(out, error);
}

}  // namespace qi

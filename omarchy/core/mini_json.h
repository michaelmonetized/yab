// Lightweight standalone RFC 8259 JSON value, parser, and serializer (no CEF dependency).
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace qi {

struct JsonValue {
  enum class Type { Null, Bool, Number, String, Array, Object };

  Type type = Type::Null;
  bool bool_val = false;
  double num_val = 0.0;
  int64_t int_val = 0;
  bool is_int = false;
  std::string str_val;
  std::vector<JsonValue> arr_val;
  std::map<std::string, JsonValue> obj_val;

  static JsonValue Null();
  static JsonValue Bool(bool v);
  static JsonValue Int(int64_t v);
  static JsonValue Number(double v);
  static JsonValue String(std::string v);
  static JsonValue Array(std::vector<JsonValue> v = {});
  static JsonValue Object(std::map<std::string, JsonValue> v = {});

  bool IsNull() const { return type == Type::Null; }
  bool IsBool() const { return type == Type::Bool; }
  bool IsNumber() const { return type == Type::Number; }
  bool IsString() const { return type == Type::String; }
  bool IsArray() const { return type == Type::Array; }
  bool IsObject() const { return type == Type::Object; }

  const JsonValue* Find(const std::string& key) const;
  bool Has(const std::string& key) const { return Find(key) != nullptr; }
  std::string GetString(const std::string& key, const std::string& fb = "") const;
  bool GetBool(const std::string& key, bool fb = false) const;
  int64_t GetInt(const std::string& key, int64_t fb = 0) const;

  std::string Dump() const;
};

bool ParseJson(const std::string& text, JsonValue* out, std::string* error = nullptr);

}  // namespace qi

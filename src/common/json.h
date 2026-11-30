// Minimal JSON (no third-party deps). Supports exactly what config/IPC needs.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace tw {

class Json {
 public:
  enum class Type { Null, Bool, Number, String, Array, Object };
  using Array = std::vector<Json>;
  using Object = std::map<std::string, Json>;

  Json() = default;
  Json(std::nullptr_t) {}
  Json(bool b) : type_(Type::Bool), b_(b) {}
  Json(int v) : type_(Type::Number), n_((double)v) {}
  Json(int64_t v) : type_(Type::Number), n_((double)v) {}
  Json(double v) : type_(Type::Number), n_(v) {}
  Json(const char* s) : type_(Type::String), s_(s ? s : "") {}
  Json(std::string s) : type_(Type::String), s_(std::move(s)) {}

  static Json MakeObject();
  static Json MakeArray();

  Type type() const { return type_; }
  bool IsNull() const { return type_ == Type::Null; }
  bool IsObject() const { return type_ == Type::Object; }
  bool IsArray() const { return type_ == Type::Array; }
  bool IsString() const { return type_ == Type::String; }
  bool IsNumber() const { return type_ == Type::Number; }
  bool IsBool() const { return type_ == Type::Bool; }

  bool AsBool(bool def = false) const;
  double AsDouble(double def = 0.0) const;
  int AsInt(int def = 0) const;
  int64_t AsInt64(int64_t def = 0) const;
  std::string AsString(const std::string& def = std::string()) const;

  size_t Size() const;
  bool Has(const std::string& key) const;
  bool Empty() const { return Size() == 0; }

  const Json& operator[](const std::string& key) const;
  Json& operator[](const std::string& key);
  const Json& operator[](size_t i) const;
  Json& operator[](size_t i);

  void Set(const std::string& key, Json v);
  void Push(Json v);
  void Erase(const std::string& key);
  void Clear();
  const Object& object() const { return o_; }
  const Array& array() const { return a_; }
  const Object* objectPtr() const { return type_ == Type::Object ? &o_ : nullptr; }
  const Array* arrayPtr() const { return type_ == Type::Array ? &a_ : nullptr; }

  std::string Dump(int indent = 2) const;
  static bool Parse(std::string_view text, Json& out, std::string* err = nullptr);

 private:
  void DumpTo(std::string& out, int indent, int depth) const;
  Type type_ = Type::Null;
  bool b_ = false;
  double n_ = 0.0;
  std::string s_;
  Array a_;
  Object o_;
};

}  // namespace tw

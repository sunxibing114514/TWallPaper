#include "json.h"

#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace tw {
namespace {
const Json& Null() {
  static const Json kNull;
  return kNull;
}

void Escape(std::string& out, const std::string& s) {
  out.push_back('"');
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back((char)c);  // UTF-8 passes through untouched
        }
    }
  }
  out.push_back('"');
}

void AppendCodePoint(std::string& out, unsigned cp) {
  if (cp <= 0x7F) {
    out.push_back((char)cp);
  } else if (cp <= 0x7FF) {
    out.push_back((char)(0xC0 | (cp >> 6)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out.push_back((char)(0xE0 | (cp >> 12)));
    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  } else {
    out.push_back((char)(0xF0 | (cp >> 18)));
    out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  }
}

struct Parser {
  // 递归下降解析的嵌套上限：超过即报错，避免恶意/损坏的 JSON（config.json、
  // 剪贴板导入、IPC 帧）把栈打穿导致进程崩溃。
  static constexpr int kMaxDepth = 64;

  std::string_view t;
  size_t i = 0;
  int depth = 0;
  std::string err;

  void Ws() {
    while (i < t.size()) {
      char c = t[i];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
        ++i;
      else
        break;
    }
  }
  bool Fail(const char* m) {
    if (err.empty()) err = std::string(m) + " @" + std::to_string(i);
    return false;
  }
  bool Lit(std::string_view s) {
    if (t.compare(i, s.size(), s) != 0) return Fail("literal");
    i += s.size();
    return true;
  }
  bool Hex4(unsigned& v) {
    if (i + 4 > t.size()) return Fail("\\u truncated");
    v = 0;
    for (int k = 0; k < 4; ++k) {
      char c = t[i + k];
      v <<= 4;
      if (c >= '0' && c <= '9')
        v |= (unsigned)(c - '0');
      else if (c >= 'a' && c <= 'f')
        v |= (unsigned)(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F')
        v |= (unsigned)(c - 'A' + 10);
      else
        return Fail("bad hex");
    }
    i += 4;
    return true;
  }
  bool Str(std::string& out) {
    if (i >= t.size() || t[i] != '"') return Fail("expect string");
    ++i;
    while (i < t.size()) {
      char c = t[i++];
      if (c == '"') return true;
      if ((unsigned char)c < 0x20) return Fail("control char in string");
      if (c != '\\') {
        out.push_back(c);
        continue;
      }
      if (i >= t.size()) return Fail("bad escape");
      char e = t[i++];
      switch (e) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
          unsigned cp = 0;
          if (!Hex4(cp)) return false;
          if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= t.size() && t[i] == '\\' && t[i + 1] == 'u') {
            size_t save = i;
            i += 2;
            unsigned lo = 0;
            if (Hex4(lo) && lo >= 0xDC00 && lo <= 0xDFFF)
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            else
              i = save;
          }
          AppendCodePoint(out, cp);
          break;
        }
        default: return Fail("unknown escape");
      }
    }
    return Fail("unterminated string");
  }
  bool Number(double& out) {
    size_t start = i;
    if (i < t.size() && (t[i] == '-' || t[i] == '+')) ++i;
    while (i < t.size() && ((t[i] >= '0' && t[i] <= '9') || t[i] == '.' || t[i] == 'e' ||
                            t[i] == 'E' || t[i] == '-' || t[i] == '+'))
      ++i;
    if (start == i) return Fail("expect number");
    char buf[64];
    size_t n = i - start;
    if (n >= sizeof(buf)) return Fail("number too long");
    memcpy(buf, t.data() + start, n);
    buf[n] = 0;
    char* endp = nullptr;
    out = strtod(buf, &endp);
    if (endp != buf + n) return Fail("bad number");
    // JSON has no Infinity/NaN. Accepting "1e999" produced inf, which Dump() then wrote out as
    // `inf` — not valid JSON — so the next launch could no longer parse the config it had written
    // (and AsInt() on inf was undefined behaviour).
    if (!std::isfinite(out)) return Fail("number out of range");
    return true;
  }
  bool Value(Json& out) {
    if (depth >= kMaxDepth) return Fail("nesting too deep");
    ++depth;
    const bool ok = ValueInner(out);
    --depth;
    return ok;
  }
  bool ValueInner(Json& out) {
    Ws();
    if (i >= t.size()) return Fail("unexpected end");
    char c = t[i];
    if (c == '{') {
      ++i;
      out = Json::MakeObject();
      Ws();
      if (i < t.size() && t[i] == '}') {
        ++i;
        return true;
      }
      while (true) {
        Ws();
        std::string key;
        if (!Str(key)) return false;
        Ws();
        if (i >= t.size() || t[i] != ':') return Fail("expect ':'");
        ++i;
        Json v;
        if (!Value(v)) return false;
        out.Set(key, std::move(v));
        Ws();
        if (i < t.size() && t[i] == ',') {
          ++i;
          continue;
        }
        if (i < t.size() && t[i] == '}') {
          ++i;
          return true;
        }
        return Fail("expect ',' or '}'");
      }
    }
    if (c == '[') {
      ++i;
      out = Json::MakeArray();
      Ws();
      if (i < t.size() && t[i] == ']') {
        ++i;
        return true;
      }
      while (true) {
        Json v;
        if (!Value(v)) return false;
        out.Push(std::move(v));
        Ws();
        if (i < t.size() && t[i] == ',') {
          ++i;
          continue;
        }
        if (i < t.size() && t[i] == ']') {
          ++i;
          return true;
        }
        return Fail("expect ',' or ']'");
      }
    }
    if (c == '"') {
      std::string s;
      if (!Str(s)) return false;
      out = Json(std::move(s));
      return true;
    }
    if (c == 't') {
      if (!Lit("true")) return false;
      out = Json(true);
      return true;
    }
    if (c == 'f') {
      if (!Lit("false")) return false;
      out = Json(false);
      return true;
    }
    if (c == 'n') {
      if (!Lit("null")) return false;
      out = Json();
      return true;
    }
    double d = 0;
    if (!Number(d)) return false;
    out = Json(d);
    return true;
  }
};

}  // namespace

Json Json::MakeObject() {
  Json j;
  j.type_ = Type::Object;
  return j;
}
Json Json::MakeArray() {
  Json j;
  j.type_ = Type::Array;
  return j;
}

bool Json::AsBool(bool def) const { return type_ == Type::Bool ? b_ : def; }
double Json::AsDouble(double def) const { return type_ == Type::Number ? n_ : def; }
int Json::AsInt(int def) const {
  if (type_ != Type::Number) return def;
  if (n_ >= 2147483648.0) return INT_MAX;
  if (n_ < -2147483648.0) return INT_MIN;
  return (int)n_;
}
int64_t Json::AsInt64(int64_t def) const {
  if (type_ != Type::Number) return def;
  if (n_ >= 9223372036854775808.0) return INT64_MAX;
  if (n_ < -9223372036854775808.0) return INT64_MIN;
  return (int64_t)n_;
}
std::string Json::AsString(const std::string& def) const {
  return type_ == Type::String ? s_ : def;
}

size_t Json::Size() const {
  if (type_ == Type::Array) return a_.size();
  if (type_ == Type::Object) return o_.size();
  return 0;
}

bool Json::Has(const std::string& key) const {
  return type_ == Type::Object && o_.find(key) != o_.end();
}

const Json& Json::operator[](const std::string& key) const {
  if (type_ != Type::Object) return Null();
  auto it = o_.find(key);
  return it == o_.end() ? Null() : it->second;
}

Json& Json::operator[](const std::string& key) {
  if (type_ != Type::Object) {
    type_ = Type::Object;
    o_.clear();
  }
  return o_[key];
}

const Json& Json::operator[](size_t i) const {
  if (type_ != Type::Array || i >= a_.size()) return Null();
  return a_[i];
}

Json& Json::operator[](size_t i) {
  if (type_ != Type::Array) {
    type_ = Type::Array;
    a_.clear();
  }
  if (i >= a_.size()) a_.resize(i + 1);
  return a_[i];
}

void Json::Set(const std::string& key, Json v) { (*this)[key] = std::move(v); }

void Json::Push(Json v) {
  if (type_ != Type::Array) {
    type_ = Type::Array;
    a_.clear();
  }
  a_.push_back(std::move(v));
}

void Json::Erase(const std::string& key) {
  if (type_ == Type::Object) o_.erase(key);
}

void Json::Clear() {
  if (type_ == Type::Array)
    a_.clear();
  else if (type_ == Type::Object)
    o_.clear();
}

std::string Json::Dump(int indent) const {
  std::string out;
  DumpTo(out, indent, 0);
  return out;
}

void Json::DumpTo(std::string& out, int indent, int depth) const {
  const bool pretty = indent > 0;
  switch (type_) {
    case Type::Null: out += "null"; break;
    case Type::Bool: out += b_ ? "true" : "false"; break;
    case Type::Number: {
      if (std::isfinite(n_) && n_ == (double)(int64_t)n_ && std::fabs(n_) < 9e15)
        out += std::to_string((int64_t)n_);
      else {
        char buf[40];
        snprintf(buf, sizeof(buf), "%.6g", n_);
        out += buf;
      }
      break;
    }
    case Type::String: Escape(out, s_); break;
    case Type::Array: {
      if (a_.empty()) {
        out += "[]";
        break;
      }
      out += '[';
      for (size_t k = 0; k < a_.size(); ++k) {
        if (k) out += ',';
        if (pretty) {
          out += '\n';
          out.append((size_t)((depth + 1) * indent), ' ');
        }
        a_[k].DumpTo(out, indent, depth + 1);
      }
      if (pretty) {
        out += '\n';
        out.append((size_t)(depth * indent), ' ');
      }
      out += ']';
      break;
    }
    case Type::Object: {
      if (o_.empty()) {
        out += "{}";
        break;
      }
      out += '{';
      size_t k = 0;
      for (const auto& kv : o_) {
        if (k++) out += ',';
        if (pretty) {
          out += '\n';
          out.append((size_t)((depth + 1) * indent), ' ');
        }
        Escape(out, kv.first);
        out += pretty ? ": " : ":";
        kv.second.DumpTo(out, indent, depth + 1);
      }
      if (pretty) {
        out += '\n';
        out.append((size_t)(depth * indent), ' ');
      }
      out += '}';
      break;
    }
  }
}

bool Json::Parse(std::string_view text, Json& out, std::string* err) {
  Parser p{text};
  Json v;
  if (!p.Value(v)) {
    if (err) *err = p.err;
    return false;
  }
  p.Ws();
  if (p.i != text.size()) {
    if (err) *err = "trailing data @" + std::to_string(p.i);
    return false;
  }
  out = std::move(v);
  return true;
}

}  // namespace tw

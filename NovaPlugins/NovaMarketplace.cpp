#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>
#include <NovaOptions.h>
#include <WeaselIPC.h>
#include <WeaselUtility.h>
#include "NovaPluginStore.h"
#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif
#endif

#include "NovaMarketplace.h"
#include <NovaVersion.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace np = nova_plugins;
namespace fs = std::filesystem;

namespace nova_market {

// MARK: - 流式 SHA-256

namespace {

constexpr uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline uint32_t rotr32(uint32_t x, int n) {
  return (x >> n) | (x << (32 - n));
}

std::string trim_all_ws(const std::string& s) {
  size_t a = 0;
  size_t b = s.size();
  auto is_ws = [](unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  };
  while (a < b && is_ws(static_cast<unsigned char>(s[a])))
    ++a;
  while (b > a && is_ws(static_cast<unsigned char>(s[b - 1])))
    --b;
  return s.substr(a, b - a);
}

std::string bytes_to_hex(const unsigned char* bytes, size_t n) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(n * 2);
  for (size_t i = 0; i < n; ++i) {
    out += kHex[(bytes[i] >> 4) & 0xF];
    out += kHex[bytes[i] & 0xF];
  }
  return out;
}

}  // namespace

Sha256Stream::Sha256Stream() {
  h_[0] = 0x6a09e667u;
  h_[1] = 0xbb67ae85u;
  h_[2] = 0x3c6ef372u;
  h_[3] = 0xa54ff53au;
  h_[4] = 0x510e527fu;
  h_[5] = 0x9b05688cu;
  h_[6] = 0x1f83d9abu;
  h_[7] = 0x5be0cd19u;
  std::memset(buf_, 0, sizeof(buf_));
}

void Sha256Stream::transform(const unsigned char block[64]) {
  uint32_t w[64];
  for (int i = 0; i < 16; ++i) {
    w[i] = (uint32_t(block[4 * i]) << 24) |
           (uint32_t(block[4 * i + 1]) << 16) |
           (uint32_t(block[4 * i + 2]) << 8) |
           uint32_t(block[4 * i + 3]);
  }
  for (int i = 16; i < 64; ++i) {
    const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
  uint32_t e = h_[4], f = h_[5], g = h_[6], hh = h_[7];
  for (int i = 0; i < 64; ++i) {
    const uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
    const uint32_t ch = (e & f) ^ (~e & g);
    const uint32_t t1 = hh + S1 + ch + kSha256K[i] + w[i];
    const uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
    const uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
    const uint32_t t2 = S0 + mj;
    hh = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  h_[0] += a;
  h_[1] += b;
  h_[2] += c;
  h_[3] += d;
  h_[4] += e;
  h_[5] += f;
  h_[6] += g;
  h_[7] += hh;
}

void Sha256Stream::update(const void* data, size_t len) {
  if (finalized_ || len == 0 || !data)
    return;
  const auto* p = static_cast<const unsigned char*>(data);
  total_bytes_ += len;
  if (buf_len_ > 0) {
    const size_t take = std::min<size_t>(64 - buf_len_, len);
    std::memcpy(buf_ + buf_len_, p, take);
    buf_len_ += take;
    p += take;
    len -= take;
    if (buf_len_ == 64) {
      transform(buf_);
      buf_len_ = 0;
    }
  }
  while (len >= 64) {
    transform(p);
    p += 64;
    len -= 64;
  }
  if (len > 0) {
    std::memcpy(buf_, p, len);
    buf_len_ = len;
  }
}

std::string Sha256Stream::final_hex() {
  if (!finalized_) {
    const uint64_t bits = total_bytes_ * 8ULL;
    const unsigned char pad0 = 0x80u;
    const unsigned char zero = 0x00u;
    update(&pad0, 1);
    while (buf_len_ != 56)
      update(&zero, 1);
    unsigned char len_be[8];
    for (int i = 0; i < 8; ++i)
      len_be[i] = static_cast<unsigned char>((bits >> ((7 - i) * 8)) & 0xFFu);
    update(len_be, 8);
    finalized_ = true;
  }
  unsigned char digest[32];
  for (int i = 0; i < 8; ++i) {
    digest[4 * i] = static_cast<unsigned char>((h_[i] >> 24) & 0xFFu);
    digest[4 * i + 1] = static_cast<unsigned char>((h_[i] >> 16) & 0xFFu);
    digest[4 * i + 2] = static_cast<unsigned char>((h_[i] >> 8) & 0xFFu);
    digest[4 * i + 3] = static_cast<unsigned char>(h_[i] & 0xFFu);
  }
  return bytes_to_hex(digest, sizeof(digest));
}

std::string sha256_hex_bytes(const void* data, size_t len) {
  Sha256Stream s;
  s.update(data, len);
  return s.final_hex();
}

bool sha256_hex_file(const fs::path& path, std::string* hex_out) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return false;

#ifdef _WIN32
  BCRYPT_ALG_HANDLE alg = NULL;
  BCRYPT_HASH_HANDLE hash = NULL;
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) == 0) {
    if (BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0) == 0) {
      std::vector<unsigned char> buf(65536);
      bool ok = true;
      while (in) {
        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = in.gcount();
        if (got > 0) {
          if (BCryptHashData(hash, buf.data(), static_cast<ULONG>(got), 0) != 0) {
            ok = false;
            break;
          }
        }
      }
      unsigned char digest[32] = {};
      if (ok && !in.bad() && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
        BCryptDestroyHash(hash);
        BCryptCloseAlgorithmProvider(alg, 0);
        if (hex_out)
          *hex_out = bytes_to_hex(digest, sizeof(digest));
        return true;
      }
      BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    in.clear();
    in.seekg(0, std::ios::beg);
  }
#endif

  Sha256Stream stream;
  std::vector<char> buf(65536);
  while (in) {
    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    const std::streamsize got = in.gcount();
    if (got > 0)
      stream.update(buf.data(), static_cast<size_t>(got));
  }
  if (in.bad())
    return false;
  if (hex_out)
    *hex_out = stream.final_hex();
  return true;
}

bool is_valid_sha256_hex(const std::string& s) {
  if (s.size() != 64)
    return false;
  for (char c : s) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (!ok)
      return false;
  }
  return true;
}

// 规则见 NovaVersion.h：1.1.0-beta.N 早于 1.1.0。
int compare_versions(const std::string& a, const std::string& b) {
  return nova_version::compare(a, b);
}

bool version_less(const std::string& a, const std::string& b) {
  if (b.empty())
    return false;
  return compare_versions(a, b) < 0;
}

// MARK: - UTF-8 JSON 解析实现

namespace {

class JsonParser {
 public:
  explicit JsonParser(const std::string& src) : src_(src) {
    if (np::starts_with(src_, "\xEF\xBB\xBF"))
      pos_ = 3;
  }

  bool parse(JsonValue* out, std::string* err) {
    if (!np::valid_utf8(src_)) {
      if (err)
        *err = u8"JSON 不是有效的 UTF-8 文本";
      return false;
    }
    skip_ws();
    if (!parse_value(out, 0)) {
      if (err)
        *err = err_;
      return false;
    }
    skip_ws();
    if (pos_ != src_.size()) {
      if (err)
        *err = u8"JSON 末尾存在多余内容（偏移 " + std::to_string(pos_) + u8"）";
      return false;
    }
    return true;
  }

 private:
  static constexpr int kMaxDepth = 64;

  void skip_ws() {
    while (pos_ < src_.size()) {
      const char c = src_[pos_];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
        ++pos_;
      else
        break;
    }
  }

  bool fail(const std::string& msg) {
    if (err_.empty())
      err_ = msg + u8"（偏移 " + std::to_string(pos_) + u8"）";
    return false;
  }

  bool parse_value(JsonValue* out, int depth) {
    if (depth > kMaxDepth)
      return fail(u8"JSON 嵌套层级过深");
    skip_ws();
    if (pos_ >= src_.size())
      return fail(u8"JSON 意外结束");
    const char c = src_[pos_];
    if (c == '"') {
      out->type = JsonType::kString;
      return parse_string(&out->str_val);
    }
    if (c == '{')
      return parse_object(out, depth + 1);
    if (c == '[')
      return parse_array(out, depth + 1);
    if (c == 't')
      return parse_literal("true", JsonType::kBool, true, out);
    if (c == 'f')
      return parse_literal("false", JsonType::kBool, false, out);
    if (c == 'n')
      return parse_literal("null", JsonType::kNull, false, out);
    if (c == '-' || (c >= '0' && c <= '9'))
      return parse_number(out);
    return fail(u8"JSON 语法错误，遇到非法字符");
  }

  bool parse_literal(const char* lit, JsonType kind, bool bval, JsonValue* out) {
    const size_t len = std::strlen(lit);
    if (src_.size() - pos_ < len || src_.compare(pos_, len, lit) != 0)
      return fail(std::string(u8"JSON 字面量错误，期望 ") + lit);
    pos_ += len;
    out->type = kind;
    out->bool_val = bval;
    return true;
  }

  bool parse_hex4(uint32_t* out) {
    if (src_.size() - pos_ < 4)
      return fail(u8"\\u 转义不足 4 位十六进制数");
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = src_[pos_++];
      v <<= 4;
      if (c >= '0' && c <= '9')
        v |= uint32_t(c - '0');
      else if (c >= 'a' && c <= 'f')
        v |= uint32_t(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F')
        v |= uint32_t(c - 'A' + 10);
      else
        return fail(u8"\\u 转义包含非十六进制字符");
    }
    *out = v;
    return true;
  }

  bool parse_string(std::string* out) {
    if (pos_ >= src_.size() || src_[pos_] != '"')
      return fail(u8"期望字符串起始引号");
    ++pos_;
    out->clear();
    while (pos_ < src_.size()) {
      const unsigned char uc = static_cast<unsigned char>(src_[pos_]);
      if (uc == '"') {
        ++pos_;
        return true;
      }
      if (uc < 0x20u)
        return fail(u8"JSON 字符串中包含未转义的控制字符");
      if (uc != '\\') {
        *out += static_cast<char>(uc);
        ++pos_;
        continue;
      }
      ++pos_;
      if (pos_ >= src_.size())
        return fail(u8"JSON 字符串转义未闭合");
      const char esc = src_[pos_++];
      switch (esc) {
        case '"':
          *out += '"';
          break;
        case '\\':
          *out += '\\';
          break;
        case '/':
          *out += '/';
          break;
        case 'b':
          *out += '\b';
          break;
        case 'f':
          *out += '\f';
          break;
        case 'n':
          *out += '\n';
          break;
        case 'r':
          *out += '\r';
          break;
        case 't':
          *out += '\t';
          break;
        case 'u': {
          uint32_t u1 = 0;
          if (!parse_hex4(&u1))
            return false;
          if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
            if (src_.size() - pos_ < 2 || src_[pos_] != '\\' || src_[pos_ + 1] != 'u')
              return fail(u8"高代理项后缺少低代理项 \\uXXXX");
            pos_ += 2;
            uint32_t u2 = 0;
            if (!parse_hex4(&u2))
              return false;
            if (u2 < 0xDC00u || u2 > 0xDFFFu)
              return fail(u8"代理对中的低代理项超出有效范围");
            const uint32_t cp = 0x10000u + ((u1 - 0xD800u) << 10) + (u2 - 0xDC00u);
            *out += np::encode(cp);
          } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
            return fail(u8"出现孤立的 UTF-16 低代理项");
          } else {
            *out += np::encode(u1);
          }
          break;
        }
        default:
          return fail(u8"不支持的 JSON 字符串转义序列");
      }
    }
    return fail(u8"JSON 字符串缺少结束引号");
  }

  bool parse_number(JsonValue* out) {
    const size_t start = pos_;
    if (src_[pos_] == '-')
      ++pos_;
    if (pos_ >= src_.size())
      return fail(u8"JSON 数字不完整");
    if (src_[pos_] == '0') {
      ++pos_;
      if (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9')
        return fail(u8"JSON 数字不允许前导零");
    } else if (src_[pos_] >= '1' && src_[pos_] <= '9') {
      while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9')
        ++pos_;
    } else {
      return fail(u8"JSON 数字格式无效");
    }

    bool is_float = false;
    if (pos_ < src_.size() && src_[pos_] == '.') {
      is_float = true;
      ++pos_;
      if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9')
        return fail(u8"JSON 小数点后缺少数字");
      while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9')
        ++pos_;
    }
    if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
      is_float = true;
      ++pos_;
      if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-'))
        ++pos_;
      if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9')
        return fail(u8"JSON 科学计数法指数缺少数字");
      while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9')
        ++pos_;
    }

    const std::string token = src_.substr(start, pos_ - start);
    out->type = JsonType::kNumber;
    out->is_int = false;
    out->int_val = 0;
    if (!is_float) {
      try {
        size_t idx = 0;
        const long long iv = std::stoll(token, &idx, 10);
        if (idx == token.size()) {
          out->is_int = true;
          out->int_val = static_cast<int64_t>(iv);
          out->num_val = static_cast<double>(iv);
          return true;
        }
      } catch (...) {
      }
    }
    try {
      const double dv = std::stod(token);
      if (!std::isfinite(dv))
        return fail(u8"JSON 数字超出有限浮点数范围");
      out->num_val = dv;
      return true;
    } catch (...) {
      return fail(u8"JSON 数字解析失败");
    }
  }

  bool parse_array(JsonValue* out, int depth) {
    ++pos_;  // '['
    out->type = JsonType::kArray;
    out->arr_val.clear();
    skip_ws();
    if (pos_ < src_.size() && src_[pos_] == ']') {
      ++pos_;
      return true;
    }
    for (;;) {
      JsonValue elem;
      if (!parse_value(&elem, depth))
        return false;
      out->arr_val.push_back(std::move(elem));
      skip_ws();
      if (pos_ >= src_.size())
        return fail(u8"JSON 数组缺少闭合 ']'");
      if (src_[pos_] == ']') {
        ++pos_;
        return true;
      }
      if (src_[pos_] != ',')
        return fail(u8"JSON 数组元素之间缺少 ','");
      ++pos_;
    }
  }

  bool parse_object(JsonValue* out, int depth) {
    ++pos_;  // '{'
    out->type = JsonType::kObject;
    out->obj_val.clear();
    skip_ws();
    if (pos_ < src_.size() && src_[pos_] == '}') {
      ++pos_;
      return true;
    }
    for (;;) {
      skip_ws();
      if (pos_ >= src_.size() || src_[pos_] != '"')
        return fail(u8"JSON 对象键必须是双引号字符串");
      std::string key;
      if (!parse_string(&key))
        return false;
      skip_ws();
      if (pos_ >= src_.size() || src_[pos_] != ':')
        return fail(u8"JSON 对象键后缺少 ':'");
      ++pos_;
      JsonValue val;
      if (!parse_value(&val, depth))
        return false;
      out->obj_val[std::move(key)] = std::move(val);
      skip_ws();
      if (pos_ >= src_.size())
        return fail(u8"JSON 对象缺少闭合 '}'");
      if (src_[pos_] == '}') {
        ++pos_;
        return true;
      }
      if (src_[pos_] != ',')
        return fail(u8"JSON 对象成员之间缺少 ','");
      ++pos_;
    }
  }

  const std::string& src_;
  size_t pos_ = 0;
  std::string err_;
};

}  // namespace

bool parse_json(const std::string& utf8, JsonValue* out, std::string* error) {
  if (!out)
    return false;
  *out = JsonValue{};
  JsonParser parser(utf8);
  return parser.parse(out, error);
}

// MARK: - 市场索引与源回退逻辑

std::string MarketEntry::type_name() const {
  if (type == "shuangpin")
    return u8"双拼方案";
  if (type == "table")
    return u8"码表方案";
  if (type == "aux")
    return u8"辅助码";
  if (type == "hook")
    return u8"功能钩子";
  if (type == "dict")
    return u8"词库";
  if (type == "phrase")
    return u8"短语";
  if (type == "algebra")
    return u8"拼写规则";
  if (type == "keymap")
    return u8"按键映射";
  if (type == "model")
    return u8"语言模型";
  if (type == "theme")
    return u8"外观主题";
  return type;
}

bool parse_registry_json(const std::string& utf8,
                         MarketRegistry* out,
                         std::string* error) {
  if (!out)
    return false;
  *out = MarketRegistry{};
  if (utf8.size() > kMaxRegistryBytes) {
    if (error)
      *error = u8"市场索引文件超过 8 MB 限制";
    return false;
  }

  JsonValue root;
  if (!parse_json(utf8, &root, error))
    return false;

  const std::vector<JsonValue>* items = nullptr;
  if (root.is_object()) {
    out->schema_version = static_cast<int>(root.integer("schema_version", 1));
    out->updated_at = root.str("updated_at");
    const JsonValue* arr = root.get("plugins");
    if (!arr || !arr->is_array()) {
      if (error)
        *error = u8"registry.json 缺少有效的 plugins 数组";
      return false;
    }
    items = &arr->arr_val;
  } else if (root.is_array()) {
    items = &root.arr_val;
  } else {
    if (error)
      *error = u8"registry.json 顶层必须是对象或数组";
    return false;
  }

  std::set<std::string> seen_ids;
  for (const auto& item : *items) {
    if (!item.is_object())
      continue;
    const std::string id = trim_all_ws(item.str("id"));
    if (!np::valid_id(id) || id == "quanpin" || seen_ids.count(id))
      continue;
    seen_ids.insert(id);

    MarketEntry e;
    e.id = id;
    e.type = trim_all_ws(item.str("type"));
    e.name = item.str("name", id);
    if (e.name.empty())
      e.name = id;
    e.version = trim_all_ws(item.str("version"));
    e.min_nova_version = trim_all_ws(item.str("min_nova_version"));
    if (e.min_nova_version.empty())
      e.min_nova_version = trim_all_ws(item.str("min_nova"));
    e.replaced_in_nova = trim_all_ws(item.str("replaced_in_nova"));
    e.author = item.str("author");
    e.license = item.str("license");
    e.description = item.str("description");
    e.homepage = trim_all_ws(item.str("homepage"));
    e.package = trim_all_ws(item.str("package"));
    e.download_url = trim_all_ws(item.str("download_url"));
    if (e.download_url.empty())
      e.download_url = trim_all_ws(item.str("url"));
    e.sha256 = np::lower(trim_all_ws(item.str("sha256")));
    e.size = item.integer("size", item.integer("size_bytes", 0));
    e.readme = item.str("readme");
    if (e.readme.empty())
      e.readme = e.description;
    if (const JsonValue* tags = item.get("tags"); tags && tags->is_array()) {
      for (const auto& t : tags->arr_val) {
        if (t.is_string() && !t.str_val.empty())
          e.tags.push_back(t.str_val);
      }
    }
    // 已被本体取代的插件（本机版本 >= 索引的 replaced_in_nova）不列出；已装的不受影响。
    // np::kNovaVersion 是 NOVA_APP_VERSION，本来就只有数字部分。
    if (!e.replaced_in_nova.empty() && !version_less(np::kNovaVersion, e.replaced_in_nova))
      continue;
    out->plugins.push_back(std::move(e));
  }
  return true;
}

namespace {

bool is_http_or_https(const std::string& url) {
  const std::string low = np::lower(url);
  return np::starts_with(low, "https://") || np::starts_with(low, "http://");
}

std::string strip_trailing_slashes(std::string s) {
  while (!s.empty() && s.back() == '/')
    s.pop_back();
  return s;
}

bool has_safe_rel_path(const std::string& rel) {
  if (rel.empty())
    return false;
  std::string norm = rel;
  std::replace(norm.begin(), norm.end(), '\\', '/');
  for (const auto& part : np::split(norm, '/')) {
    if (part == "..")
      return false;
  }
  return true;
}

std::string join_url_path(const std::string& base, const std::string& rel) {
  const std::string b = strip_trailing_slashes(base);
  std::string r = rel;
  std::replace(r.begin(), r.end(), '\\', '/');
  while (!r.empty() && r.front() == '/')
    r.erase(0, 1);
  if (b.empty() || r.empty())
    return "";
  return b + "/" + r;
}

}  // namespace

std::vector<RegistryEndpoint> build_registry_endpoints(
    const std::string& custom_url_utf8,
    const std::string& preferred_base_utf8) {
  std::vector<RegistryEndpoint> out;
  auto add_ep = [&](const std::string& reg_url, const std::string& base_url) {
    if (reg_url.empty() || !is_http_or_https(reg_url))
      return;
    for (const auto& existing : out) {
      if (existing.registry_url == reg_url)
        return;
    }
    out.push_back({reg_url, strip_trailing_slashes(base_url)});
  };

  const std::string custom = trim_all_ws(custom_url_utf8);
  if (!custom.empty() && is_http_or_https(custom)) {
    const size_t qmark = custom.find('?');
    const std::string path_part = (qmark == std::string::npos) ? custom : custom.substr(0, qmark);
    if (np::ends_with(np::lower(path_part), ".json")) {
      const size_t slash = path_part.rfind('/');
      const size_t scheme_end = path_part.find("://");
      std::string parent;
      if (slash != std::string::npos &&
          (scheme_end == std::string::npos || slash > scheme_end + 2)) {
        parent = path_part.substr(0, slash);
      }
      add_ep(custom, parent);
    } else {
      const std::string base = strip_trailing_slashes(custom);
      add_ep(base + "/registry.json", base);
    }
  }

  static constexpr const char* kDefaultBases[] = {
      "https://raw.githubusercontent.com/nova-ime/nova-plugins/main",
      "https://cdn.jsdelivr.net/gh/nova-ime/nova-plugins@main",
      "https://fastly.jsdelivr.net/gh/nova-ime/nova-plugins@main",
  };
  const std::string pref =
      strip_trailing_slashes(trim_all_ws(preferred_base_utf8));
  if (!pref.empty()) {
    for (const char* base : kDefaultBases) {
      if (pref == base) {
        add_ep(pref + "/registry.json", pref);
        break;
      }
    }
  }
  for (const char* base : kDefaultBases) {
    const std::string b(base);
    add_ep(b + "/registry.json", b);
  }
  return out;
}

std::vector<std::string> resolve_download_urls(const MarketEntry& entry,
                                               const std::string& succeeded_base,
                                               const std::string& custom_url_utf8) {
  std::vector<std::string> urls;
  auto add_unique = [&](const std::string& u) {
    if (u.empty() || !is_http_or_https(u))
      return;
    if (std::find(urls.begin(), urls.end(), u) == urls.end())
      urls.push_back(u);
  };

  const std::string dl = trim_all_ws(entry.download_url);
  if (is_http_or_https(dl))
    add_unique(dl);

  std::string rel = trim_all_ws(entry.package);
  if (rel.empty() && !dl.empty() && !is_http_or_https(dl))
    rel = dl;

  if (has_safe_rel_path(rel)) {
    const std::string sb = trim_all_ws(succeeded_base);
    if (!sb.empty() && is_http_or_https(sb))
      add_unique(join_url_path(sb, rel));
    for (const auto& ep : build_registry_endpoints(custom_url_utf8)) {
      if (!ep.base_url.empty())
        add_unique(join_url_path(ep.base_url, rel));
    }
  }
  return urls;
}

#ifdef _WIN32

// MARK: - Windows 注册表源地址与 WinHTTP 网络实现

namespace {

constexpr wchar_t kRegistryUrlValueName[] = L"NovaPluginRegistryUrl";
constexpr wchar_t kRegistryLastBaseValueName[] = L"NovaPluginRegistryLastBase";

void notify_ime_server() {
  weasel::Client client;
  if (client.Connect())
    client.TrayCommand(ID_NOVA_OPTIONS_CHANGED);
}

std::wstring format_bytes_short(uint64_t bytes) {
  wchar_t buf[64] = {};
  if (bytes < 1024ULL) {
    swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(bytes));
  } else if (bytes < 1024ULL * 1024ULL) {
    swprintf_s(buf, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
  } else {
    swprintf_s(buf, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
  }
  return buf;
}

struct WinHttpHandle {
  HINTERNET h = NULL;
  WinHttpHandle() = default;
  explicit WinHttpHandle(HINTERNET handle) : h(handle) {}
  ~WinHttpHandle() {
    if (h)
      WinHttpCloseHandle(h);
  }
  WinHttpHandle(const WinHttpHandle&) = delete;
  WinHttpHandle& operator=(const WinHttpHandle&) = delete;
  operator HINTERNET() const { return h; }
  explicit operator bool() const { return h != NULL; }
};

HINTERNET open_http_session() {
  HINTERNET s = WinHttpOpen(L"NovaPlugins/1.0",
                            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                            WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS,
                            0);
  if (!s) {
    s = WinHttpOpen(L"NovaPlugins/1.0",
                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                    WINHTTP_NO_PROXY_NAME,
                    WINHTTP_NO_PROXY_BYPASS,
                    0);
  }
  if (s)
    WinHttpSetTimeouts(s, 3000, 4000, 8000, 12000);
  return s;
}

using ChunkSink = std::function<bool(const char* data, size_t len, uint64_t downloaded, uint64_t total)>;

bool http_get_stream(HINTERNET session,
                     const std::string& url_utf8,
                     uint64_t max_bytes,
                     const ChunkSink& sink,
                     std::wstring* err_out) {
  const std::wstring wurl = u8tow(url_utf8);
  if (wurl.empty()) {
    if (err_out)
      *err_out = L"无效的 URL";
    return false;
  }

  URL_COMPONENTS uc = {};
  uc.dwStructSize = sizeof(uc);
  uc.dwHostNameLength = static_cast<DWORD>(-1);
  uc.dwUrlPathLength = static_cast<DWORD>(-1);
  uc.dwExtraInfoLength = static_cast<DWORD>(-1);
  if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
    if (err_out)
      *err_out = L"无法解析 URL：" + wurl;
    return false;
  }
  if (uc.nScheme != INTERNET_SCHEME_HTTPS && uc.nScheme != INTERNET_SCHEME_HTTP) {
    if (err_out)
      *err_out = L"仅支持 HTTPS 或 HTTP 协议";
    return false;
  }

  const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
  std::wstring path_and_query;
  if (uc.dwUrlPathLength > 0 && uc.lpszUrlPath)
    path_and_query.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
  if (uc.dwExtraInfoLength > 0 && uc.lpszExtraInfo)
    path_and_query.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
  if (path_and_query.empty())
    path_and_query = L"/";

  WinHttpHandle conn(WinHttpConnect(session, host.c_str(), uc.nPort, 0));
  if (!conn) {
    if (err_out)
      *err_out = L"无法连接服务器 " + host;
    return false;
  }

  const DWORD req_flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
  WinHttpHandle req(WinHttpOpenRequest(conn, L"GET", path_and_query.c_str(), NULL,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       req_flags));
  if (!req) {
    if (err_out)
      *err_out = L"创建 HTTP 请求失败";
    return false;
  }

  DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
  WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

  if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                          WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
      !WinHttpReceiveResponse(req, NULL)) {
    const DWORD gle = GetLastError();
    if (err_out)
      *err_out = L"网络请求失败（" + host + L"，错误码 " + std::to_wstring(gle) + L"）";
    return false;
  }

  DWORD status_code = 0;
  DWORD status_sz = sizeof(status_code);
  if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                           WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_sz,
                           WINHTTP_NO_HEADER_INDEX) ||
      status_code != 200) {
    if (err_out)
      *err_out = L"服务器返回 HTTP " + std::to_wstring(status_code) + L"（" + host + L"）";
    return false;
  }

  uint64_t content_length = 0;
  wchar_t cl_buf[64] = {};
  DWORD cl_sz = sizeof(cl_buf);
  if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH,
                          WINHTTP_HEADER_NAME_BY_INDEX, cl_buf, &cl_sz,
                          WINHTTP_NO_HEADER_INDEX)) {
    try {
      content_length = std::stoull(cl_buf);
    } catch (...) {
      content_length = 0;
    }
    if (content_length > max_bytes) {
      if (err_out)
        *err_out = L"响应体积（" + format_bytes_short(content_length) +
                   L"）超过上限（" + format_bytes_short(max_bytes) + L"）";
      return false;
    }
  }

  std::vector<char> buf(65536);
  uint64_t downloaded = 0;
  for (;;) {
    DWORD avail = 0;
    if (!WinHttpQueryDataAvailable(req, &avail)) {
      if (err_out)
        *err_out = L"读取网络数据中断（" + host + L"）";
      return false;
    }
    if (avail == 0)
      break;
    while (avail > 0) {
      const DWORD to_read = std::min<DWORD>(avail, static_cast<DWORD>(buf.size()));
      DWORD got = 0;
      if (!WinHttpReadData(req, buf.data(), to_read, &got)) {
        if (err_out)
          *err_out = L"读取响应内容失败（" + host + L"）";
        return false;
      }
      if (got == 0) {
        avail = 0;
        break;
      }
      downloaded += got;
      if (downloaded > max_bytes) {
        if (err_out)
          *err_out = L"下载内容超过安全大小上限（" + format_bytes_short(max_bytes) + L"）";
        return false;
      }
      if (!sink(buf.data(), static_cast<size_t>(got), downloaded, content_length)) {
        if (err_out && err_out->empty())
          *err_out = L"写入本地临时文件失败";
        return false;
      }
      avail -= got;
    }
  }
  return true;
}

fs::path make_temp_plugin_file() {
  wchar_t dir[MAX_PATH + 1] = {};
  GetTempPathW(MAX_PATH, dir);
  return fs::path(dir) / fs::u8path("nova-market-" + np::random_suffix() + ".novaplugin");
}

}  // namespace

std::wstring custom_registry_url() {
  return u8tow(trim_all_ws(wtou8(nova::reg_string(kRegistryUrlValueName))));
}

void set_custom_registry_url(const std::wstring& url) {
  const std::string trimmed = trim_all_ws(wtou8(url));
  nova::set_reg_string(kRegistryUrlValueName, u8tow(trimmed));
}

FetchRegistryOutcome FetchRegistry() {
  FetchRegistryOutcome out;
  const std::string custom_u8 = wtou8(custom_registry_url());
  const std::string last_base_u8 =
      trim_all_ws(wtou8(nova::reg_string(kRegistryLastBaseValueName)));
  const auto endpoints = build_registry_endpoints(custom_u8, last_base_u8);
  if (endpoints.empty()) {
    out.error = L"没有可用的插件市场源地址。";
    return out;
  }

  WinHttpHandle session(open_http_session());
  if (!session) {
    out.error = L"无法初始化系统网络组件（WinHTTP）。";
    return out;
  }

  std::vector<std::wstring> failures;
  for (const auto& ep : endpoints) {
    std::string body;
    std::wstring net_err;
    const bool fetched = http_get_stream(
        session, ep.registry_url, kMaxRegistryBytes,
        [&body](const char* data, size_t len, uint64_t, uint64_t) {
          body.append(data, len);
          return true;
        },
        &net_err);
    if (!fetched) {
      failures.push_back(net_err);
      continue;
    }

    MarketRegistry reg;
    std::string parse_err;
    if (!parse_registry_json(body, &reg, &parse_err)) {
      failures.push_back(L"索引解析失败（" + u8tow(ep.registry_url) + L"）：" + u8tow(parse_err));
      continue;
    }

    out.ok = true;
    out.registry = std::move(reg);
    out.succeeded_base = ep.base_url;
    out.used_registry_url = ep.registry_url;
    if (!ep.base_url.empty())
      nova::set_reg_string(kRegistryLastBaseValueName, u8tow(ep.base_url));
    return out;
  }

  out.error = L"无法连接插件市场，已尝试全部候选源：\n";
  for (size_t i = 0; i < failures.size(); ++i) {
    if (i > 0)
      out.error += L"\n";
    out.error += L"· " + failures[i];
  }
  return out;
}

static std::wstring download_package(const MarketEntry& entry,
                                     const std::string& succeeded_base,
                                     const ProgressCallback& on_progress,
                                     const fs::path& temp_zip) {
  if (!is_valid_sha256_hex(entry.sha256)) {
    return L"插件「" + u8tow(entry.name) +
           L"」缺少有效的 SHA-256 校验值，已拒绝下载。";
  }

  const std::string custom_u8 = wtou8(custom_registry_url());
  const auto urls = resolve_download_urls(entry, succeeded_base, custom_u8);
  if (urls.empty()) {
    return L"插件「" + u8tow(entry.name) + L"」没有可用的下载地址。";
  }

  const uint64_t max_bytes = (entry.type == "model") ? kMaxModelBytes : kMaxPluginBytes;
  if (entry.size > 0 && static_cast<uint64_t>(entry.size) > max_bytes) {
    return L"插件包大小超过安全上限。";
  }

  WinHttpHandle session(open_http_session());
  if (!session) {
    return L"无法初始化系统网络组件（WinHTTP）。";
  }

  std::error_code ec;
  bool downloaded_ok = false;
  std::vector<std::wstring> dl_errors;

  for (const auto& url : urls) {
    fs::remove(temp_zip, ec);
    std::ofstream ofs(temp_zip, std::ios::binary | std::ios::trunc);
    if (!ofs) {
      return L"无法在临时目录创建下载文件。";
    }

    auto last_report = std::chrono::steady_clock::now();
    if (on_progress) {
      on_progress(0, entry.size > 0 ? static_cast<uint64_t>(entry.size) : 0,
                  L"正在下载「" + u8tow(entry.name) + L"」…");
    }

    std::wstring net_err;
    const bool ok = http_get_stream(
        session, url, max_bytes,
        [&](const char* data, size_t len, uint64_t done, uint64_t total) {
          ofs.write(data, static_cast<std::streamsize>(len));
          if (!ofs)
            return false;
          if (on_progress) {
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_report).count() >= 100) {
              last_report = now;
              const uint64_t shown_total =
                  total > 0 ? total : (entry.size > 0 ? static_cast<uint64_t>(entry.size) : 0);
              std::wstring txt = L"正在下载「" + u8tow(entry.name) + L"」：" + format_bytes_short(done);
              if (shown_total > 0) {
                const int pct = static_cast<int>(std::min<uint64_t>(100, (done * 100ULL) / shown_total));
                txt += L" / " + format_bytes_short(shown_total) + L"（" + std::to_wstring(pct) + L"%）";
              }
              on_progress(done, shown_total, txt);
            }
          }
          return true;
        },
        &net_err);
    ofs.close();

    if (ok && !ofs.bad()) {
      downloaded_ok = true;
      break;
    }
    dl_errors.push_back(net_err);
  }

  if (!downloaded_ok) {
    fs::remove(temp_zip, ec);
    std::wstring message = L"下载「" + u8tow(entry.name) + L"」失败：\n";
    for (size_t i = 0; i < dl_errors.size(); ++i) {
      if (i > 0)
        message += L"\n";
      message += L"· " + dl_errors[i];
    }
    return message;
  }

  if (on_progress)
    on_progress(0, 0, L"正在校验 SHA-256 与插件内容…");

  std::string actual_sha256;
  if (!sha256_hex_file(temp_zip, &actual_sha256) ||
      np::lower(actual_sha256) != np::lower(entry.sha256)) {
    fs::remove(temp_zip, ec);
    return L"校验失败：「" + u8tow(entry.name) +
           L"」SHA-256 校验值不匹配（期望 " +
           u8tow(entry.sha256.substr(0, 12)) + L"…，实际 " +
           u8tow(actual_sha256.empty() ? "none" : actual_sha256.substr(0, 12)) +
           L"…），已删除临时文件。";
  }
  return {};
}

ThemePreview DownloadThemePreview(const MarketEntry& entry,
                                  const std::string& succeeded_base,
                                  const ProgressCallback& on_progress) {
  ThemePreview out;
  if (entry.type != "theme") {
    out.error = L"只有外观主题支持下载预览。";
    return out;
  }
  const auto temp_zip = make_temp_plugin_file();
  out.error = download_package(entry, succeeded_base, on_progress, temp_zip);
  if (!out.error.empty())
    return out;
  auto preview = nova_store::inspect_plugin(temp_zip);
  std::error_code ec;
  fs::remove(temp_zip, ec);
  if (!preview.is_theme || preview.id != entry.id) {
    out.error = L"无法确认主题包与市场条目一致，已取消预览。";
    return out;
  }
  out.id = entry.id;
  out.sha256 = entry.sha256;
  out.readme = std::move(preview.readme);
  out.png = std::move(preview.preview_png);
  return out;
}

InstallOutcome DownloadAndInstall(const MarketEntry& entry,
                                  const std::string& succeeded_base,
                                  const ProgressCallback& on_progress) {
  InstallOutcome out;
  if (!entry.min_nova_version.empty() &&
      version_less(np::kNovaVersion, entry.min_nova_version)) {
    out.message = L"安装「" + u8tow(entry.name) + L"」需要 Nova " +
                  u8tow(entry.min_nova_version) + L" 或更高版本（当前为 " +
                  u8tow(np::kNovaVersion) + L"）。";
    return out;
  }
  const auto temp_zip = make_temp_plugin_file();
  out.message = download_package(entry, succeeded_base, on_progress, temp_zip);
  if (!out.message.empty())
    return out;
  std::error_code ec;
  std::wstring install_err;
  const bool installed =
      nova_store::install_archive(temp_zip, &out.installed_id, &install_err, &out.plugin);
  fs::remove(temp_zip, ec);
  if (!installed) {
    out.message = L"安装「" + u8tow(entry.name) + L"」未通过校验：\n" + install_err;
    return out;
  }

  // The UI must rescan and register new fonts before notifying the server.
  if (out.plugin.type != "font")
    notify_ime_server();
  out.ok = true;
  std::wstring msg = L"已安装「" + u8tow(out.plugin.name) + L"」v" + u8tow(out.plugin.version) + L"。";
  if (out.plugin.type == "model") {
    msg += L"语言模型默认未启用，切到「已安装」点击启用即可生效。";
  } else if (out.plugin.type == "shuangpin" || out.plugin.type == "table" || out.plugin.type == "aux") {
    msg += L"可在「Nova 星语 设置 → 输入方式」中选用。";
    if (out.plugin.type == "aux" && u8tow(out.plugin.id) == nova::aux() &&
        u8tow(out.plugin.id) != nova::kNativeAux) {
      msg += L"\n当前正在使用该辅助码，请在设置页点击「重新加载设置」更新词库。";
    }
  } else {
    msg += L"已自动启用并通知输入法立即生效。";
  }
  out.message = msg;
  return out;
}

#endif  // _WIN32

}  // namespace nova_market

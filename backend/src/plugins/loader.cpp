#include "matrixrouter/plugins/loader.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

namespace fs = std::filesystem;

bool validPluginId(const std::string& id) {
  if (id.size() < 2 || id.size() > 64) return false;
  auto isOk = [](char c, bool first) {
    if (c >= 'a' && c <= 'z') return true;
    if (c >= '0' && c <= '9') return true;
    if (first) return false;
    return c == '.' || c == '_' || c == '-';
  };
  if (!isOk(id[0], true)) return false;
  for (size_t i = 1; i < id.size(); ++i) {
    if (!isOk(id[i], false)) return false;
  }
  return true;
}

bool isSafeRelativePath(const std::string& rel) {
  if (rel.empty() || rel.size() > 512) return false;
  if (rel[0] == '/' || rel[0] == '\\') return false;
  if (rel.find(':') != std::string::npos) return false; // drive letters
  std::string part;
  for (size_t i = 0; i <= rel.size(); ++i) {
    char c = i < rel.size() ? rel[i] : '/';
    if (c == '/' || c == '\\') {
      if (part == "..") return false;
      part.clear();
    } else {
      part.push_back(c);
    }
  }
  return true;
}

std::string readFileBinary(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) return std::string();
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

constexpr uint64_t kMaxSingleFileBytes = 64ULL * 1024 * 1024;

bool readFileStrict(const fs::path& p, std::string& out) {
  std::error_code ec;
  auto size = fs::file_size(p, ec);
  if (ec || size > kMaxSingleFileBytes) return false;
  std::ifstream in(p, std::ios::binary);
  if (!in) return false;
  out.resize(static_cast<size_t>(size));
  if (size > 0) in.read(&out[0], static_cast<std::streamsize>(size));
  return in.good() || in.gcount() == static_cast<std::streamsize>(size);
}

// Minimal ZIP reader (store + deflate via zlib inflate raw). Only regular file
// entries are exposed; directory entries and unsafe paths are rejected.
struct ZipEntry {
  std::string name;
  uint16_t method = 0;
  uint32_t compSize = 0;
  uint32_t uncompSize = 0;
  uint32_t localOffset = 0;
  uint32_t crc32 = 0;
};

uint16_t rd16(const std::string& d, size_t off) {
  return static_cast<uint16_t>(static_cast<unsigned char>(d[off]) |
                               (static_cast<unsigned char>(d[off + 1]) << 8));
}
uint32_t rd32(const std::string& d, size_t off) {
  return static_cast<uint32_t>(static_cast<unsigned char>(d[off])) |
         (static_cast<uint32_t>(static_cast<unsigned char>(d[off + 1])) << 8) |
         (static_cast<uint32_t>(static_cast<unsigned char>(d[off + 2])) << 16) |
         (static_cast<uint32_t>(static_cast<unsigned char>(d[off + 3])) << 24);
}

uint32_t crc32Of(const std::string& data) {
  static uint32_t table[256];
  static bool initialized = false;
  if (!initialized) {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      table[i] = c;
    }
    initialized = true;
  }
  uint32_t crc = 0xFFFFFFFFu;
  for (unsigned char b : data) crc = table[(crc ^ b) & 0xFFu] ^ (crc >> 8);
  return crc ^ 0xFFFFFFFFu;
}

bool inflateRawLZ(const std::string& input, size_t expectedOut, std::string& output,
                  std::string& err);

bool inflateRaw(const std::string& input, size_t expectedOut, std::string& output) {
  std::string err;
  if (!inflateRawLZ(input, expectedOut, output, err)) return false;
  return output.size() == expectedOut;
}

bool readZipEntries(const std::string& data, std::vector<ZipEntry>& entries, std::string& err) {
  if (data.size() < 22) {
    err = "zip file is too small";
    return false;
  }
  // Locate End Of Central Directory (signature 0x06054b50) scanning backwards.
  size_t eocd = std::string::npos;
  size_t minPos = data.size() > 65557 ? data.size() - 65557 : 0;
  for (size_t i = data.size() - 22;; --i) {
    if (rd32(data, i) == 0x06054b50u) {
      eocd = i;
      break;
    }
    if (i == minPos) break;
  }
  if (eocd == std::string::npos) {
    err = "zip end-of-central-directory not found";
    return false;
  }
  uint16_t totalEntries = rd16(data, eocd + 10);
  uint32_t cdSize = rd32(data, eocd + 12);
  uint32_t cdOffset = rd32(data, eocd + 16);
  if (static_cast<size_t>(cdOffset) + cdSize > data.size()) {
    err = "zip central directory out of bounds";
    return false;
  }
  size_t pos = cdOffset;
  entries.clear();
  for (uint16_t i = 0; i < totalEntries; ++i) {
    if (pos + 46 > data.size() || rd32(data, pos) != 0x02014b50u) {
      err = "zip central directory entry is corrupt";
      return false;
    }
    ZipEntry e;
    e.method = rd16(data, pos + 10);
    e.crc32 = rd32(data, pos + 16);
    e.compSize = rd32(data, pos + 20);
    e.uncompSize = rd32(data, pos + 24);
    uint16_t nameLen = rd16(data, pos + 28);
    uint16_t extraLen = rd16(data, pos + 30);
    uint16_t commentLen = rd16(data, pos + 32);
    e.localOffset = rd32(data, pos + 42);
    if (pos + 46 + nameLen > data.size()) {
      err = "zip entry name out of bounds";
      return false;
    }
    e.name.assign(data.data() + pos + 46, nameLen);
    std::replace(e.name.begin(), e.name.end(), '\\', '/');
    if (!e.name.empty() && e.name.back() == '/') {
      // Directory entry; skip.
    } else {
      entries.push_back(e);
    }
    pos += 46 + nameLen + extraLen + commentLen;
  }
  return true;
}

bool extractZipEntry(const std::string& data, const ZipEntry& e, std::string& out,
                     std::string& err) {
  if (e.uncompSize > 64u * 1024u * 1024u) {
    err = "zip entry too large: " + e.name;
    return false;
  }
  size_t lo = e.localOffset;
  if (lo + 30 > data.size() || rd32(data, lo) != 0x04034b50u) {
    err = "zip local header corrupt: " + e.name;
    return false;
  }
  uint16_t nameLen = rd16(data, lo + 26);
  uint16_t extraLen = rd16(data, lo + 28);
  size_t dataStart = lo + 30 + nameLen + extraLen;
  if (dataStart + e.compSize > data.size()) {
    err = "zip entry data out of bounds: " + e.name;
    return false;
  }
  std::string compressed = data.substr(dataStart, e.compSize);
  if (e.method == 0) {
    out = std::move(compressed);
    return true;
  }
  if (e.method == 8) {
    return inflateRaw(compressed, e.uncompSize, out);
  }
  err = "unsupported zip compression method: " + std::to_string(e.method);
  return false;
}

} // namespace

bool isQuickJsPackagePath(const std::string& path) {
  std::error_code ec;
  if (fs::is_directory(path, ec)) return true;
  std::string lower = toLower(path);
  return endsWith(lower, ".zip") || endsWith(lower, ".js") || endsWith(lower, ".mjs");
}

bool loadPluginPackage(const std::string& path, PluginPackage& out, std::string& errorCode,
                       std::string& errorMessage) {
  out = PluginPackage();
  out.rootPath = path;
  errorCode.clear();
  errorMessage.clear();

  std::error_code ec;
  bool isDir = fs::is_directory(path, ec);
  std::string manifestRaw;
  std::map<std::string, std::string> files;

  if (isDir) {
    fs::path root = fs::weakly_canonical(path, ec);
    if (ec) {
      errorCode = "invalid_package";
      errorMessage = "cannot resolve plugin directory";
      return false;
    }
    fs::path manifestPath = root / "manifest.json";
    if (!readFileStrict(manifestPath, manifestRaw)) {
      errorCode = "manifest_missing";
      errorMessage = "plugin package has no manifest.json";
      return false;
    }
    const size_t kMaxFiles = 4096;
    const size_t kMaxTotalBytes = 64u * 1024u * 1024u;
    size_t totalBytes = 0;
    size_t count = 0;
    for (const auto& entry : fs::recursive_directory_iterator(
             root, fs::directory_options::skip_permission_denied, ec)) {
      if (ec) break;
      if (entry.is_symlink(ec) && entry.is_symlink()) {
        errorCode = "invalid_package";
        errorMessage = "plugin package contains a symbolic link";
        return false;
      }
      if (!entry.is_regular_file()) continue;
      fs::path rel = fs::relative(entry.path(), root, ec);
      if (ec) continue;
      std::string relStr = rel.generic_string();
      if (!isSafeRelativePath(relStr)) {
        errorCode = "invalid_package";
        errorMessage = "plugin package contains an unsafe path";
        return false;
      }
      if (relStr == "manifest.json") continue;
      if (++count > kMaxFiles) {
        errorCode = "invalid_package";
        errorMessage = "plugin package contains too many files";
        return false;
      }
      std::string content;
      if (!readFileStrict(entry.path(), content)) {
        errorCode = "invalid_package";
        errorMessage = "cannot read plugin file: " + relStr;
        return false;
      }
      totalBytes += content.size();
      if (totalBytes > kMaxTotalBytes) {
        errorCode = "invalid_package";
        errorMessage = "plugin package is too large";
        return false;
      }
      files[relStr] = std::move(content);
    }
  } else if (endsWith(toLower(path), ".zip")) {
    std::string data;
    if (!readFileStrict(path, data)) {
      errorCode = "invalid_package";
      errorMessage = "cannot open plugin archive";
      return false;
    }
    std::vector<ZipEntry> entries;
    if (!readZipEntries(data, entries, errorMessage)) {
      errorCode = "invalid_package";
      return false;
    }
    const size_t kMaxZipEntries = 4096;
    const size_t kMaxZipTotalBytes = 64u * 1024u * 1024u;
    size_t zipTotalBytes = 0;
    std::set<std::string> seenNames;
    if (entries.size() > kMaxZipEntries) {
      errorCode = "invalid_package";
      errorMessage = "plugin archive contains too many entries";
      return false;
    }
    for (const auto& e : entries) {
      if (!isSafeRelativePath(e.name)) {
        errorCode = "invalid_package";
        errorMessage = "plugin archive contains an unsafe path";
        return false;
      }
      if (!seenNames.insert(e.name).second) {
        errorCode = "invalid_package";
        errorMessage = "plugin archive contains duplicate entry: " + e.name;
        return false;
      }
      if (zipTotalBytes + e.uncompSize > kMaxZipTotalBytes ||
          zipTotalBytes + e.uncompSize < zipTotalBytes) {
        errorCode = "invalid_package";
        errorMessage = "plugin archive expands beyond the size limit";
        return false;
      }
      std::string content;
      if (!extractZipEntry(data, e, content, errorMessage)) {
        errorCode = "invalid_package";
        return false;
      }
      if (content.size() != e.uncompSize) {
        errorCode = "invalid_package";
        errorMessage = "plugin archive entry size mismatch: " + e.name;
        return false;
      }
      if (crc32Of(content) != e.crc32) {
        errorCode = "invalid_package";
        errorMessage = "plugin archive entry CRC mismatch: " + e.name;
        return false;
      }
      zipTotalBytes += content.size();
      if (e.name == "manifest.json") {
        manifestRaw = std::move(content);
      } else {
        files[e.name] = std::move(content);
      }
    }
    if (manifestRaw.empty()) {
      errorCode = "manifest_missing";
      errorMessage = "plugin archive has no manifest.json";
      return false;
    }
  } else {
    errorCode = "invalid_package";
    errorMessage = "plugin path must be a directory or .zip archive";
    return false;
  }

  Json::Value manifest;
  if (!tryParseJson(manifestRaw, manifest) || !manifest.isObject()) {
    errorCode = "manifest_invalid";
    errorMessage = "manifest.json is not a JSON object";
    return false;
  }
  out.manifest = manifest;
  out.id = manifest.isMember("id") && manifest["id"].isString() ? manifest["id"].asString() : "";
  if (!validPluginId(out.id)) {
    errorCode = "manifest_invalid";
    errorMessage = "manifest id must match [a-z0-9][a-z0-9._-]{1,63}";
    return false;
  }
  out.name = manifest.isMember("name") && manifest["name"].isString() ? manifest["name"].asString()
                                                                      : out.id;
  out.version = manifest.isMember("version") && manifest["version"].isString()
                    ? manifest["version"].asString()
                    : "0.0.0";
  out.entry = manifest.isMember("entry") && manifest["entry"].isString()
                  ? manifest["entry"].asString()
                  : "index.js";
  out.type = manifest.isMember("type") && manifest["type"].isString()
                 ? manifest["type"].asString()
                 : "quickjs";
  if (out.type != "quickjs") {
    errorCode = "manifest_invalid";
    errorMessage = "manifest type must be quickjs for package plugins";
    return false;
  }
  if (!isSafeRelativePath(out.entry)) {
    errorCode = "manifest_invalid";
    errorMessage = "manifest entry must be a relative path inside the package";
    return false;
  }
  if (!files.count(out.entry)) {
    errorCode = "manifest_invalid";
    errorMessage = "manifest entry file is missing from the package";
    return false;
  }
  if (manifest.isMember("fail_policy") && manifest["fail_policy"].isString()) {
    out.failPolicy = manifest["fail_policy"].asString();
    if (!out.failPolicy.empty() && out.failPolicy != "fail_open" &&
        out.failPolicy != "fail_closed") {
      errorCode = "manifest_invalid";
      errorMessage = "manifest fail_policy must be fail_open or fail_closed";
      return false;
    }
  }
  if (manifest.isMember("priority") && manifest["priority"].isNumeric()) {
    out.priority = manifest["priority"].asInt();
    out.hasPriority = true;
  }
  out.requestedCapabilities = ExtensionCapabilitySet();
  if (manifest.isMember("capabilities")) {
    if (!manifest["capabilities"].isArray()) {
      errorCode = "manifest_invalid";
      errorMessage = "manifest capabilities must be an array";
      return false;
    }
    for (const auto& cap : manifest["capabilities"]) {
      if (!cap.isString()) {
        errorCode = "manifest_invalid";
        errorMessage = "manifest capabilities entries must be strings";
        return false;
      }
      auto norm = normalizeCapabilityName(cap.asString());
      if (!norm) {
        errorCode = "manifest_invalid";
        errorMessage = "unknown capability in manifest: " + cap.asString();
        return false;
      }
      ExtensionCapabilitySet single = ExtensionCapabilitySet();
      // Apply the named bit.
      const std::string& n = *norm;
      if (n == "log") out.requestedCapabilities.log = true;
      else if (n == "metrics") out.requestedCapabilities.metrics = true;
      else if (n == "request_kv") out.requestedCapabilities.requestKv = true;
      else if (n == "candidate_select") out.requestedCapabilities.candidateSelect = true;
      else if (n == "request_header_modify") out.requestedCapabilities.requestHeaderModify = true;
      else if (n == "response_observe") out.requestedCapabilities.responseObserve = true;
      else if (n == "middleware_ingress") out.requestedCapabilities.middlewareIngress = true;
      else if (n == "middleware_provider_selected")
        out.requestedCapabilities.middlewareProviderSelected = true;
      else if (n == "middleware_upstream_request")
        out.requestedCapabilities.middlewareUpstreamRequest = true;
      else if (n == "middleware_response_chunk")
        out.requestedCapabilities.middlewareResponseChunk = true;
      else if (n == "middleware_response_complete")
        out.requestedCapabilities.middlewareResponseComplete = true;
      else if (n == "route_register") out.requestedCapabilities.routeRegister = true;
      else if (n == "frontend_assets") out.requestedCapabilities.frontendAssets = true;
      else if (n == "provider_register") out.requestedCapabilities.providerRegister = true;
      else if (n == "provider_custom_protocol")
        out.requestedCapabilities.providerCustomProtocol = true;
      else if (n == "outbound_fetch") out.requestedCapabilities.outboundFetch = true;
      else if (n == "persistent_kv") out.requestedCapabilities.persistentKv = true;
      else if (n == "timers") out.requestedCapabilities.timers = true;
      else if (n == "config_schema") out.requestedCapabilities.configSchema = true;
      else if (n == "secrets") out.requestedCapabilities.secrets = true;
      else if (n == "provider_context") out.requestedCapabilities.providerContext = true;
      else if (n == "user_context") out.requestedCapabilities.userContext = true;
      (void)single;
    }
  }
  if (manifest.isMember("config_schema")) {
    if (manifest["config_schema"].isObject()) out.configSchema = manifest["config_schema"];
  }
  if (manifest.isMember("frontend") && manifest["frontend"].isObject()) {
    out.frontend = manifest["frontend"];
    if (out.frontend.isMember("assetsDir") && out.frontend["assetsDir"].isString()) {
      std::string dir = out.frontend["assetsDir"].asString();
      if (!isSafeRelativePath(dir)) {
        errorCode = "manifest_invalid";
        errorMessage = "manifest frontend.assetsDir must be a relative path";
        return false;
      }
    }
  }
  if (manifest.isMember("secrets") && manifest["secrets"].isArray()) {
    for (const auto& s : manifest["secrets"]) {
      if (s.isString()) out.secrets.push_back(s.asString());
      else if (s.isObject() && s.isMember("name") && s["name"].isString())
        out.secrets.push_back(s["name"].asString());
    }
  }
  if (manifest.isMember("net_allowlist") && manifest["net_allowlist"].isArray()) {
    out.netAllowlist = manifest["net_allowlist"];
  }
  if (manifest.isMember("allow_private") && manifest["allow_private"].isBool()) {
    out.allowPrivate = manifest["allow_private"].asBool();
  }
  if (manifest.isMember("dependencies")) {
    const auto& deps = manifest["dependencies"];
    if (deps.isObject()) {
      for (const auto& id : deps.getMemberNames()) {
        if (!validPluginId(id) || (!deps[id].isString() && !deps[id].isNull())) {
          errorCode = "manifest_invalid";
          errorMessage = "manifest dependencies must map plugin ids to semver strings";
          return false;
        }
        out.dependencies[id] = deps[id].isNull() ? "" : trim(deps[id].asString());
      }
    } else if (deps.isArray()) {
      for (const auto& dep : deps) {
        std::string id;
        std::string constraint;
        if (dep.isString()) {
          id = dep.asString();
        } else if (dep.isObject() && dep.isMember("id") && dep["id"].isString()) {
          id = dep["id"].asString();
          if (dep.isMember("version") && !dep["version"].isNull()) {
            if (!dep["version"].isString()) {
              errorCode = "manifest_invalid";
              errorMessage = "manifest dependency version must be a string";
              return false;
            }
            constraint = trim(dep["version"].asString());
          }
        } else {
          errorCode = "manifest_invalid";
          errorMessage = "manifest dependencies entries must be ids or {id,version} objects";
          return false;
        }
        if (!validPluginId(id) || out.dependencies.count(id)) {
          errorCode = "manifest_invalid";
          errorMessage = "manifest dependency id is invalid or duplicated: " + id;
          return false;
        }
        out.dependencies[id] = std::move(constraint);
      }
    } else {
      errorCode = "manifest_invalid";
      errorMessage = "manifest dependencies must be an object or array";
      return false;
    }
  }

  out.files = std::move(files);
  for (const auto& kv : out.files) out.fileList.push_back(kv.first);
  std::sort(out.fileList.begin(), out.fileList.end());
  out.sha256 = computePackageDigest(out);
  return true;
}

std::string computePackageDigest(const PluginPackage& pkg) {
  // Length-prefixed canonical encoding: (name, content-hash) pairs cannot be
  // shifted across boundaries to produce the same digest for different trees.
  std::string acc;
  auto appendField = [&](const std::string& field) {
    acc += std::to_string(field.size());
    acc += ":";
    acc += field;
    acc += ";";
  };
  appendField(dumpJson(pkg.manifest));
  std::vector<std::string> names(pkg.fileList.begin(), pkg.fileList.end());
  std::sort(names.begin(), names.end());
  for (const auto& name : names) {
    auto it = pkg.files.find(name);
    if (it == pkg.files.end()) continue;
    appendField(name);
    appendField(sha256Hex(it->second));
  }
  return sha256Hex(acc);
}

namespace {

bool typeMatches(const std::string& type, const Json::Value& v) {
  if (type == "object") return v.isObject();
  if (type == "array") return v.isArray();
  if (type == "string") return v.isString();
  if (type == "boolean") return v.isBool();
  if (type == "integer") return v.isInt64() || v.isUInt64();
  if (type == "number") return v.isNumeric();
  if (type == "null") return v.isNull();
  return true;
}

bool validateNode(const Json::Value& schema, const Json::Value& v, const std::string& path,
                  std::string& err, int depth);

bool validateNode(const Json::Value& schema, const Json::Value& v, const std::string& path,
                  std::string& err, int depth) {
  if (depth > 16) {
    err = "config schema too deep";
    return false;
  }
  if (schema.isBool()) {
    if (!schema.asBool()) {
      err = path + " is not allowed";
      return false;
    }
    return true;
  }
  if (!schema.isObject()) return true;
  if (schema.isMember("type") && schema["type"].isString()) {
    const std::string type = schema["type"].asString();
    if (!typeMatches(type, v)) {
      err = path + " must be of type " + type;
      return false;
    }
  }
  if (schema.isMember("enum") && schema["enum"].isArray()) {
    bool found = false;
    for (const auto& e : schema["enum"]) {
      if (e == v) {
        found = true;
        break;
      }
    }
    if (!found) {
      err = path + " must be one of the allowed enum values";
      return false;
    }
  }
  if (v.isNumeric()) {
    double d = v.asDouble();
    if (schema.isMember("minimum") && schema["minimum"].isNumeric() &&
        d < schema["minimum"].asDouble()) {
      err = path + " is below the minimum";
      return false;
    }
    if (schema.isMember("maximum") && schema["maximum"].isNumeric() &&
        d > schema["maximum"].asDouble()) {
      err = path + " exceeds the maximum";
      return false;
    }
  }
  if (v.isString()) {
    if (schema.isMember("minLength") && schema["minLength"].isNumeric() &&
        v.asString().size() < schema["minLength"].asUInt64()) {
      err = path + " is shorter than minLength";
      return false;
    }
    if (schema.isMember("maxLength") && schema["maxLength"].isNumeric() &&
        v.asString().size() > schema["maxLength"].asUInt64()) {
      err = path + " is longer than maxLength";
      return false;
    }
  }
  if (v.isObject()) {
    if (schema.isMember("required") && schema["required"].isArray()) {
      for (const auto& r : schema["required"]) {
        if (r.isString() && !v.isMember(r.asString())) {
          err = path + "." + r.asString() + " is required";
          return false;
        }
      }
    }
    const Json::Value& props = schema["properties"];
    if (props.isObject()) {
      for (const auto& name : props.getMemberNames()) {
        if (v.isMember(name)) {
          if (!validateNode(props[name], v[name], path + "." + name, err, depth + 1)) {
            return false;
          }
        }
      }
    }
    if (schema.isMember("additionalProperties") && schema["additionalProperties"].isBool() &&
        !schema["additionalProperties"].asBool()) {
      for (const auto& name : v.getMemberNames()) {
        if (!props.isObject() || !props.isMember(name)) {
          err = path + "." + name + " is not allowed";
          return false;
        }
      }
    }
  }
  if (v.isArray() && schema.isMember("items")) {
    for (Json::ArrayIndex i = 0; i < v.size(); ++i) {
      if (!validateNode(schema["items"], v[i], path + "[" + std::to_string(i) + "]", err,
                        depth + 1)) {
        return false;
      }
    }
  }
  return true;
}

} // namespace

bool validateConfigSchema(const Json::Value& schema, const Json::Value& config,
                          std::string& errorMessage) {
  errorMessage.clear();
  if (!schema.isObject() || schema.empty()) return true;
  if (!config.isObject()) {
    errorMessage = "config must be a JSON object";
    return false;
  }
  return validateNode(schema, config, "config", errorMessage, 0);
}

namespace {

// Minimal raw-deflate (RFC 1951) decoder for the small `.zip` plugin archives.
// Avoids a hard zlib dependency while keeping archive loading self-contained.
struct BitReader {
  const std::string& data;
  size_t pos = 0;
  uint32_t bitBuf = 0;
  int bitCount = 0;
  bool ok = true;

  explicit BitReader(const std::string& d) : data(d) {}

  uint32_t bits(int n) {
    while (bitCount < n) {
      if (pos >= data.size()) {
        ok = false;
        return 0;
      }
      bitBuf |= static_cast<uint32_t>(static_cast<unsigned char>(data[pos++])) << bitCount;
      bitCount += 8;
    }
    uint32_t v = bitBuf & ((1u << n) - 1u);
    bitBuf >>= n;
    bitCount -= n;
    return v;
  }

  void alignByte() {
    bitBuf = 0;
    bitCount = 0;
  }
};

struct Huffman {
  std::vector<int> count;
  std::vector<int> symbol;

  bool build(const int* lengths, int numSymbols, int maxBits) {
    count.assign(maxBits + 1, 0);
    symbol.assign(numSymbols, 0);
    for (int i = 0; i < numSymbols; ++i) {
      if (lengths[i] < 0 || lengths[i] > maxBits) return false;
      if (lengths[i] > 0) count[lengths[i]]++;
    }
    std::vector<int> offs(maxBits + 1, 0);
    int total = 0;
    for (int bits = 1; bits <= maxBits; ++bits) {
      offs[bits] = total;
      total += count[bits];
    }
    // Validate the code is not over-subscribed.
    int left = 1;
    for (int bits = 1; bits <= maxBits; ++bits) {
      left <<= 1;
      left -= count[bits];
      if (left < 0) return false;
    }
    for (int i = 0; i < numSymbols; ++i) {
      if (lengths[i] > 0) symbol[offs[lengths[i]]++] = i;
    }
    return true;
  }

  int decode(BitReader& br, int maxBits) const {
    int code = 0;
    int first = 0;
    int index = 0;
    for (int len = 1; len <= maxBits; ++len) {
      code |= static_cast<int>(br.bits(1));
      if (!br.ok) return -1;
      int c = count[len];
      if (code - c < first) return symbol[index + (code - first)];
      index += c;
      first += c;
      first <<= 1;
      code <<= 1;
    }
    return -1;
  }
};

bool inflateRawLZ(const std::string& input, size_t expectedOut, std::string& output,
                  std::string& err) {
  static const int kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                   35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
  static const int kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
  static const int kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                                    6145, 8193, 12289, 16385, 24577};
  static const int kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
                                     6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
  BitReader br(input);
  output.clear();
  output.reserve(expectedOut);
  bool finalBlock = false;
  while (!finalBlock) {
    finalBlock = br.bits(1) != 0;
    uint32_t btype = br.bits(2);
    if (!br.ok) {
      err = "zip deflate stream truncated";
      return false;
    }
    if (btype == 0) {
      br.alignByte();
      if (br.pos + 4 > input.size()) {
        err = "zip stored block truncated";
        return false;
      }
      uint16_t len = static_cast<uint16_t>(static_cast<unsigned char>(input[br.pos]) |
                                           (static_cast<unsigned char>(input[br.pos + 1]) << 8));
      br.pos += 4;
      if (br.pos + len > input.size()) {
        err = "zip stored block out of bounds";
        return false;
      }
      output.append(input, br.pos, len);
      br.pos += len;
      continue;
    }
    if (btype == 3) {
      err = "zip invalid deflate block type";
      return false;
    }
    Huffman litTree, distTree;
    if (btype == 1) {
      int litLen[288];
      for (int i = 0; i < 144; ++i) litLen[i] = 8;
      for (int i = 144; i < 256; ++i) litLen[i] = 9;
      for (int i = 256; i < 280; ++i) litLen[i] = 7;
      for (int i = 280; i < 288; ++i) litLen[i] = 8;
      int distLen[32];
      for (int i = 0; i < 32; ++i) distLen[i] = 5;
      if (!litTree.build(litLen, 288, 15) || !distTree.build(distLen, 32, 15)) {
        err = "zip fixed huffman table invalid";
        return false;
      }
    } else {
      static const int kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2,
                                     14, 1, 15};
      int hlit = static_cast<int>(br.bits(5)) + 257;
      int hdist = static_cast<int>(br.bits(5)) + 1;
      int hclen = static_cast<int>(br.bits(4)) + 4;
      if (hlit > 286 || hdist > 30) {
        err = "zip dynamic huffman header invalid";
        return false;
      }
      int clLen[19] = {0};
      for (int i = 0; i < hclen; ++i) clLen[kOrder[i]] = static_cast<int>(br.bits(3));
      Huffman clTree;
      if (!clTree.build(clLen, 19, 7)) {
        err = "zip dynamic huffman code-length table invalid";
        return false;
      }
      std::vector<int> lengths;
      lengths.reserve(static_cast<size_t>(hlit + hdist));
      while (static_cast<int>(lengths.size()) < hlit + hdist) {
        int sym = clTree.decode(br, 7);
        if (sym < 0) {
          err = "zip dynamic huffman decode failed";
          return false;
        }
        if (sym < 16) {
          lengths.push_back(sym);
        } else {
          int repeat = 0;
          int value = 0;
          if (sym == 16) {
            if (lengths.empty()) {
              err = "zip dynamic huffman repeat without previous length";
              return false;
            }
            value = lengths.back();
            repeat = 3 + static_cast<int>(br.bits(2));
          } else if (sym == 17) {
            repeat = 3 + static_cast<int>(br.bits(3));
          } else {
            repeat = 11 + static_cast<int>(br.bits(7));
          }
          for (int i = 0; i < repeat; ++i) lengths.push_back(value);
        }
      }
      if (static_cast<int>(lengths.size()) != hlit + hdist) {
        err = "zip dynamic huffman length mismatch";
        return false;
      }
      std::vector<int> litLen(hlit);
      for (int i = 0; i < hlit; ++i) litLen[i] = lengths[i];
      std::vector<int> distLen(hdist);
      for (int i = 0; i < hdist; ++i) distLen[i] = lengths[hlit + i];
      if (!litTree.build(litLen.data(), hlit, 15) ||
          !distTree.build(distLen.data(), hdist, 15)) {
        err = "zip dynamic huffman tables invalid";
        return false;
      }
    }
    while (true) {
      int sym = litTree.decode(br, 15);
      if (sym < 0) {
        err = "zip deflate symbol decode failed";
        return false;
      }
      if (sym < 256) {
        output.push_back(static_cast<char>(sym));
      } else if (sym == 256) {
        break;
      } else {
        sym -= 257;
        if (sym >= 29) {
          err = "zip deflate length symbol invalid";
          return false;
        }
        int len = kLenBase[sym] + static_cast<int>(br.bits(kLenExtra[sym]));
        int dsym = distTree.decode(br, 15);
        if (dsym < 0 || dsym >= 30) {
          err = "zip deflate distance symbol invalid";
          return false;
        }
        int dist = kDistBase[dsym] + static_cast<int>(br.bits(kDistExtra[dsym]));
        if (dist <= 0 || static_cast<size_t>(dist) > output.size()) {
          err = "zip deflate distance out of range";
          return false;
        }
        for (int i = 0; i < len; ++i) {
          output.push_back(output[output.size() - static_cast<size_t>(dist)]);
        }
      }
      if (output.size() > 64u * 1024u * 1024u) {
        err = "zip deflate output too large";
        return false;
      }
    }
  }
  return true;
}

} // namespace

} // namespace mr

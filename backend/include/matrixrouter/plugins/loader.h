#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <json/json.h>

#include "matrixrouter/plugins/extension.h"

namespace mr {

// A loaded QuickJS plugin package. File contents are held in memory; the
// loader never executes package scripts and rejects path escapes.
struct PluginPackage {
  std::string id;
  std::string name;
  std::string version;
  std::string entry = "index.js";
  std::string type = "quickjs";
  std::string rootPath; // directory or archive path (for diagnostics)
  std::string sha256;   // sha256 of canonical manifest+file listing
  ExtensionCapabilitySet requestedCapabilities;
  Json::Value configSchema = Json::Value(Json::objectValue);
  Json::Value manifest = Json::Value(Json::objectValue);
  std::string failPolicy;
  int priority = 100;
  bool hasPriority = false;
  Json::Value frontend = Json::Value(Json::objectValue);
  std::vector<std::string> secrets;
  Json::Value netAllowlist = Json::Value(Json::arrayValue);
  bool allowPrivate = false;
  // Dependency id -> semver constraint. An empty constraint accepts any version.
  std::map<std::string, std::string> dependencies;
  // Relative path -> content. Entry is always present.
  std::map<std::string, std::string> files;
  // Sorted relative paths for hashing/diagnostics.
  std::vector<std::string> fileList;
};

// Loads a plugin package from a directory or .zip archive and validates it.
// On failure returns false and fills errorCode/errorMessage.
bool loadPluginPackage(const std::string& path, PluginPackage& out, std::string& errorCode,
                       std::string& errorMessage);

// Validates a config JSON object against a supported subset of JSON Schema
// (type, properties, required, enum, minimum/maximum, items, additionalProperties=false).
bool validateConfigSchema(const Json::Value& schema, const Json::Value& config,
                          std::string& errorMessage);

// Computes the sha256 digest of a plugin package (manifest + relative files).
std::string computePackageDigest(const PluginPackage& pkg);

// Returns true when the path extension / structure indicates a QuickJS
// package (directory, .zip). Native libraries are .dll/.so/.dylib.
bool isQuickJsPackagePath(const std::string& path);

} // namespace mr

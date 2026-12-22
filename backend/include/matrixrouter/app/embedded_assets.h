#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace mr {

struct EmbeddedAsset {
  const char* path;
  const char* contentType;
  const unsigned char* data;
  size_t size;
};

const EmbeddedAsset* findEmbeddedAsset(const std::string& path);
std::vector<std::string> listEmbeddedAssets();

} // namespace mr

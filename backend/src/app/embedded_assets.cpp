#include "matrixrouter/app/embedded_assets.h"

#ifndef MR_EMBED_FRONTEND

namespace mr {

const EmbeddedAsset* findEmbeddedAsset(const std::string&) {
  return nullptr;
}

std::vector<std::string> listEmbeddedAssets() {
  return {};
}

} // namespace mr

#endif

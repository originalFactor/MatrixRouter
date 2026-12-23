#include "control/static_routes.h"

#include <string>
#include <vector>

#include <drogon/drogon.h>

#include "matrixrouter/app/embedded_assets.h"

namespace mr {
namespace {

drogon::HttpResponsePtr assetResponse(const EmbeddedAsset& asset, bool cacheable) {
  auto resp = drogon::HttpResponse::newHttpResponse();
  resp->setStatusCode(drogon::k200OK);
  resp->setContentTypeCodeAndCustomString(drogon::CT_CUSTOM, asset.contentType);
  resp->setBody(std::string(reinterpret_cast<const char*>(asset.data), asset.size));
  if (cacheable) {
    resp->addHeader("Cache-Control", "public, max-age=31536000, immutable");
  } else {
    resp->addHeader("Cache-Control", "no-store");
  }
  return resp;
}

void serveIndex(const std::function<void(const drogon::HttpResponsePtr&)>& callback) {
  const EmbeddedAsset* index = findEmbeddedAsset("index.html");
  if (!index) {
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setStatusCode(drogon::k503ServiceUnavailable);
    resp->setContentTypeCodeAndCustomString(drogon::CT_CUSTOM, "text/html; charset=utf-8");
    resp->setBody(
        "<!doctype html><html><body><h1>MatrixRouter</h1>"
        "<p>Admin frontend is not built. Run manage.ps1 build.</p></body></html>");
    callback(resp);
    return;
  }
  callback(assetResponse(*index, false));
}

void registerSpaPath(const std::string& path) {
  drogon::app().registerHandler(
      path,
      [](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        serveIndex(cb);
      },
      {drogon::Get});
}

} // namespace

void registerStaticRoutes() {
  drogon::app().registerHandler(
      "/",
      [](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        cb(drogon::HttpResponse::newRedirectionResponse("/admin/", drogon::k302Found));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/admin",
      [](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        cb(drogon::HttpResponse::newRedirectionResponse("/admin/", drogon::k302Found));
      },
      {drogon::Get});

  const std::vector<std::string> spaPaths = {
      "/admin/",          "/admin/login",      "/admin/invite",   "/admin/account",
      "/admin/users",     "/admin/providers",  "/admin/templates", "/admin/routing",  "/admin/pricing",
      "/admin/requests",  "/admin/sessions",   "/admin/audit",    "/admin/sidecar",
      "/admin/plugins",   "/admin/playground",
  };
  for (const auto& path : spaPaths) registerSpaPath(path);

  drogon::app().registerHandler(
      "/admin/assets/{1}",
      [](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& name) {
        const EmbeddedAsset* asset = findEmbeddedAsset("assets/" + name);
        if (!asset) {
          auto resp = drogon::HttpResponse::newHttpResponse();
          resp->setStatusCode(drogon::k404NotFound);
          resp->setContentTypeCodeAndCustomString(drogon::CT_CUSTOM, "text/plain; charset=utf-8");
          resp->setBody("Not found");
          cb(resp);
          return;
        }
        cb(assetResponse(*asset, true));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/favicon.ico",
      [](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        const EmbeddedAsset* asset = findEmbeddedAsset("favicon.ico");
        if (!asset) {
          auto resp = drogon::HttpResponse::newHttpResponse();
          resp->setStatusCode(drogon::k204NoContent);
          resp->setBody("");
          cb(resp);
          return;
        }
        cb(assetResponse(*asset, true));
      },
      {drogon::Get});
}

} // namespace mr

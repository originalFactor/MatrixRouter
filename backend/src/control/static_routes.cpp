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

void serveNotFound(const std::function<void(const drogon::HttpResponsePtr&)>& callback) {
  auto resp = drogon::HttpResponse::newHttpResponse();
  resp->setStatusCode(drogon::k404NotFound);
  resp->setContentTypeCodeAndCustomString(drogon::CT_CUSTOM, "text/plain; charset=utf-8");
  resp->setBody("Not found");
  callback(resp);
}

void redirectToDashboard(const std::function<void(const drogon::HttpResponsePtr&)>& cb) {
  cb(drogon::HttpResponse::newRedirectionResponse("/admin-dashboard", drogon::k302Found));
}

void redirectInvite(const drogon::HttpRequestPtr& req,
                   const std::function<void(const drogon::HttpResponsePtr&)>& cb) {
  const auto token = req->getParameter("token");
  cb(drogon::HttpResponse::newRedirectionResponse(
      token.empty() ? "/invite" : "/invite?token=" + drogon::utils::urlEncode(token),
      drogon::k302Found));
}

void registerPluginPage() {
  drogon::app().registerHandler(
      "/plugin/{1}",
      [](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         std::string) { serveIndex(cb); },
      {drogon::Get});
}

void registerHomePage() {
  drogon::app().registerHandler(
      "/",
      [](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        serveIndex(cb);
      },
      {drogon::Get});
}

} // namespace

void registerStaticRoutes() {
  // The public homepage lives at `/`; the console lives at `/dashboard` and
  // its sibling paths. Legacy `/admin/*` URLs redirect to the dashboard.
  registerHomePage();

  const std::vector<std::string> legacyRedirects = {
      "/admin",
      "/admin/",
      "/admin/dashboard",
      "/admin/login",
      "/admin/invite",
      "/admin/account",
      "/admin/users",
      "/admin/providers",
      "/admin/templates",
      "/admin/routing",
      "/admin/pricing",
      "/admin/requests",
      "/admin/sessions",
      "/admin/audit",
      "/admin/plugins",
      "/admin/settings",
      "/admin/register",
      "/admin/playground",
  };
  for (const auto& path : legacyRedirects) {
    if (path == "/admin/invite") {
      drogon::app().registerHandler(
          path,
          [](const drogon::HttpRequestPtr& req,
             std::function<void(const drogon::HttpResponsePtr&)>&& cb) { redirectInvite(req, cb); },
          {drogon::Get});
      continue;
    }
    drogon::app().registerHandler(
        path,
        [](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
          redirectToDashboard(cb);
        },
        {drogon::Get});
  }

  const std::vector<std::string> spaPaths = {
      "/dashboard", "/admin-dashboard", "/login", "/register", "/invite",   "/account",  "/users",   "/providers",
      "/templates", "/routing",  "/pricing",  "/requests", "/sessions", "/audit",
      "/plugins",   "/plugin", "/provider-monitor", "/settings", "/playground",
  };
  for (const auto& path : spaPaths) registerSpaPath(path);
  registerPluginPage();

  drogon::app().registerHandler(
      "/assets/{1}",
      [](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& name) {
        const EmbeddedAsset* asset = findEmbeddedAsset("assets/" + name);
        if (!asset) {
          serveNotFound(cb);
          return;
        }
        cb(assetResponse(*asset, true));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/admin/assets/{1}",
      [](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& name) {
        cb(drogon::HttpResponse::newRedirectionResponse("/assets/" + name, drogon::k302Found));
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

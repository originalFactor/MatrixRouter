#pragma once

namespace mr {

// Registers Drogon wildcard handlers that dispatch plugin routes
// (/<ns>/api/...) and plugin frontend assets (/plugins/<id>/...).
void registerPluginRoutes();

} // namespace mr

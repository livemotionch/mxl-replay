#pragma once

#include "app/engine.hpp"
#include "ops/httpserver.hpp"

#include <functional>
#include <string>

namespace replay
{
// `operatorHtml`: the LSM operator screen at /operator (empty: not embedded).
HttpResponse handleApi(Engine& engine, HttpRequest const& request, std::string const& indexHtml, std::string const& operatorHtml = {});
// /api/v2 (SPECIFICATION.md §14.8) but /api/v2/sync and /api/v2/state: the commands and the reads that stay. handleApi
// passes these on.
HttpResponse handleApiV2(Engine& engine, HttpRequest const& request);
// An /api/v2 error: {"error":{"code","message"},"epoch","rev"} at the newest rev.
HttpResponse v2ErrorResponse(Engine& engine, int status, std::string const& code, std::string const& message);
// The upload log lines (1.8.3): `upload_started` when a body of `bytes` starts to arrive, `upload_failed` when
// it is answered with an error (`status`, 0 when dropped) before or after it arrived. `name` is the query's.
void logUploadStarted(HttpRequest const& request, std::uint64_t bytes);
void logUploadFailed(HttpRequest const& request, std::uint64_t bytes, int status, std::string const& reason);
} // namespace replay

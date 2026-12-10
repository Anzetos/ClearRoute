#pragma once

#include "app.hpp"
#include <iosfwd>

namespace cr {
json handle_mcp_request(ClearRouteApp& app, const json& request);
void run_mcp_server(ClearRouteApp& app, std::istream& input, std::ostream& output);
void run_mcp_server(ClearRouteApp& app);
} // namespace cr

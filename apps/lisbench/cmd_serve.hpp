#pragma once

#include <string>
#include <vector>

namespace lisbench::cli {

struct ServeFlags {
    std::string http{"127.0.0.1:8080"};
    std::string captures;                  // data directory: captures, message files, scenarios
    std::string token_file;                // API token, first line
    std::vector<std::string> fetch_allow;  // networks POST /api/fetch may reach
};

int cmd_serve(const ServeFlags& flags);

}  // namespace lisbench::cli

#pragma once
#include "src/control/json_util.h"
#include <map>
namespace illuminator::server {
using control::Json;
struct Reply {
    unsigned status = 200;
    Json body = Json::object();
    std::map<std::string, std::string> headers;
};
Reply problem(unsigned status, const std::string& code,
              const std::string& detail, Json extra = Json::object());
}  // namespace illuminator::server

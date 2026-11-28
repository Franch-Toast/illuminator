#include "src/server/problem.h"
namespace illuminator::server {
Reply problem(unsigned status, const std::string& code,
              const std::string& detail, Json extra) {
    Json body = {{"type", "urn:illuminator:problem:" + code},
                 {"title", code},
                 {"status", status},
                 {"detail", detail}};
    body.update(extra);
    return {status,
            std::move(body),
            {{"Content-Type", "application/problem+json"}}};
}
}  // namespace illuminator::server

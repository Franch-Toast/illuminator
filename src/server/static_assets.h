#pragma once
#include <filesystem>
#include <string>
#include <vector>
namespace illuminator::server {
struct Asset {
    std::string path, body, content_type;
};
const std::vector<Asset>& embedded_assets();
struct WebRootSelection {
    std::string root, message;
};
// An explicit or configured root wins over embedded resources. The local demo
// fallback ($PWD/web/dist) is used only when neither of those is available.
WebRootSelection select_web_root(const std::string& configured_root,
                                 bool has_embedded_assets,
                                 const std::string& fallback = "");
// The local demo fallback, relative to the process working directory.
std::filesystem::path local_web_root();
struct StaticReply {
    unsigned status;
    std::string body, content_type;
};
StaticReply static_asset(const std::string& target, const std::string& root);
}  // namespace illuminator::server

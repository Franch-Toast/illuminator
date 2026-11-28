#include "src/server/static_assets.h"
#include <filesystem>
#include <fstream>
#include <iterator>
namespace illuminator::server {
namespace {
std::string mime(const std::string& path) {
    auto ext = std::filesystem::path(path).extension().string();
    if (ext == ".html")
        return "text/html; charset=utf-8";
    if (ext == ".js")
        return "text/javascript; charset=utf-8";
    if (ext == ".css")
        return "text/css; charset=utf-8";
    if (ext == ".svg")
        return "image/svg+xml";
    if (ext == ".json")
        return "application/json";
    if (ext == ".png")
        return "image/png";
    if (ext == ".ico")
        return "image/x-icon";
    if (ext == ".woff2")
        return "font/woff2";
    return "application/octet-stream";
}
}  // namespace
std::filesystem::path local_web_root() {
    std::error_code error;
    const auto cwd = std::filesystem::current_path(error);
    if (error)
        return std::filesystem::path("web") / "dist";
    return cwd / "web" / "dist";
}

WebRootSelection select_web_root(const std::string& configured_root,
                                 bool has_embedded_assets,
                                 const std::string& fallback) {
    if (!configured_root.empty() || has_embedded_assets)
        return {configured_root, ""};
    std::filesystem::path local = fallback;
    if (local.empty())
        local = local_web_root();
    std::error_code error;
    const auto index = local / "index.html";
    if (std::filesystem::is_regular_file(index, error)) {
        std::ifstream input(index, std::ios::binary);
        if (input)
            return {local.string(),
                    "Web assets are not embedded; using local frontend: " +
                        local.string()};
    }
    return {"",
            "Web assets are unavailable: no embedded resources or readable "
            "index.html in " +
                fallback +
                ". Build //src/cli:illuminator_web or supply --web-root "
                "<web/dist>."};
}
StaticReply static_asset(const std::string& target, const std::string& root) {
    std::string path = target.substr(0, target.find('?'));
    // Static paths are deliberately conservative: percent encodings and dot
    // segments never enter the filesystem, including through SPA fallback.
    if (path.empty() || path[0] != '/' ||
        path.find("..") != std::string::npos ||
        path.find('%') != std::string::npos ||
        path.find('\\') != std::string::npos ||
        path.find('\0') != std::string::npos)
        return {400, "invalid path", "text/plain"};
    if (path == "/")
        path = "/index.html";
    if (!root.empty()) {
        std::error_code ec;
        auto base = std::filesystem::canonical(root, ec);
        if (ec)
            return {404, "web root unavailable", "text/plain"};
        auto load = [&](const std::string& name) -> StaticReply {
            auto full = std::filesystem::canonical(base / name.substr(1), ec);
            if (ec || full.string().rfind(base.string() + "/", 0) != 0 ||
                !std::filesystem::is_regular_file(full))
                return {404, "not found", "text/plain"};
            if (std::filesystem::file_size(full) > 32 * 1024 * 1024)
                return {413, "asset too large", "text/plain"};
            std::ifstream input(full, std::ios::binary);
            return {200, std::string(std::istreambuf_iterator<char>(input), {}),
                    mime(name)};
        };
        auto r = load(path);
        if (r.status == 200)
            return r;
        if (std::filesystem::path(path).extension().empty())
            return load("/index.html");
        return r;
    }
    for (const auto& asset : embedded_assets())
        if (asset.path == path)
            return {200, asset.body, asset.content_type};
    if (std::filesystem::path(path).extension().empty())
        for (const auto& asset : embedded_assets())
            if (asset.path == "/index.html")
                return {200, asset.body, asset.content_type};
    return {404,
            "Web assets are unavailable. Build //src/cli:illuminator_web or "
            "supply --web-root <web/dist>.",
            "text/plain; charset=utf-8"};
}
}  // namespace illuminator::server

#include "src/runtime/config.h"
#include "src/cli/logging.h"
#include <set>
#include <boost/asio/ip/address.hpp>
#include "src/cli/commands.h"
#include "src/runtime/runtime.h"
#include "src/cli/supervisor.h"
#include "src/server/server.h"
#include "src/server/ws/hub.h"
#include "src/server/static_assets.h"
#include <iostream>
#include <thread>
namespace illuminator::cli {
int run(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "illuminator serve|check|ctl|version\n";
        return 2;
    }
    std::string command = argv[1];
    if (command == "version") {
        std::cout << "illuminator 0.1.0 (WS protocol 2)\n";
        return 0;
    }
    if (command == "ctl")
        return ctl(std::vector<std::string>(argv + 2, argv + argc));
    if (command != "serve" && command != "check") {
        std::cerr << "unknown command\n";
        return 2;
    }
    std::string path = "illuminator.yaml", listen, web_root, plugin_dir,
                log_level;
    for (int n = 2; n < argc; ++n) {
        std::string option = argv[n];
        if (option == "--persist") {
            std::cerr << "--persist is unavailable in this release; runtime "
                         "changes are in memory\n";
            return 2;
        }
        if (n + 1 >= argc) {
            std::cerr << "missing option value\n";
            return 2;
        }
        std::string value = argv[++n];
        if (option == "--config")
            path = value;
        else if (option == "--listen")
            listen = value;
        else if (option == "--web-root") {
            if (value.empty()) {
                std::cerr << "--web-root requires a nonempty directory\n";
                return 2;
            }
            web_root = value;
        } else if (option == "--plugin-dir")
            plugin_dir = value;
        else if (option == "--log-level") {
            log_level = value;
        } else {
            std::cerr << "unknown option: " << option << '\n';
            return 2;
        }
    }
    runtime::HostConfig config;
    try {
        config = runtime::parse_config(path);
    } catch (const std::exception& e) {
        std::cerr << "config: " << e.what() << '\n';
        return 2;
    }
    if (!listen.empty())
        config.listen = listen;
    if (!web_root.empty())
        config.web_root = web_root;
    if (!plugin_dir.empty())
        config.plugin_dirs = {plugin_dir};
    if (!log_level.empty())
        config.log_level = log_level;
    try {
        if (!std::set<std::string>{"trace", "debug", "info", "warn", "error",
                                   "critical", "off"}
                 .count(config.log_level))
            throw std::invalid_argument("logging.level: invalid level");
        auto colon = config.listen.rfind(':');
        if (colon == std::string::npos)
            throw std::invalid_argument("listen: expected address:port");
        boost::asio::ip::make_address(config.listen.substr(0, colon));
        size_t used = 0;
        auto port = std::stoul(config.listen.substr(colon + 1), &used);
        if (!port || port > 65535 || used != config.listen.size() - colon - 1)
            throw std::invalid_argument("listen: invalid port");
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 2;
    }
    config.value["listen"] = config.listen;
    config.value["plugin_dirs"] = config.plugin_dirs;
    config.value["logging"]["level"] = config.log_level;
    if (command == "check") {
        std::cout << "configuration valid\n";
        return 0;
    }
    const auto web = server::select_web_root(
        config.web_root, !server::embedded_assets().empty());
    config.web_root = web.root;
    config.value["web_root"] = config.web_root;
    if (!web.message.empty())
        std::cerr << web.message << '\n';
    configure_logging(config);
    install_handlers();
    auto hub = std::make_shared<server::ws::Hub>(server::ws::Hub::Options{
        config.ws_queue_bytes, config.ws_queue_frames});
    runtime::Runtime runtime(config, hub);
    auto error = runtime.start();
    if (!error.empty()) {
        std::cerr << error << '\n';
        return 70;
    }
    server::Server server(runtime, runtime.commands(), hub.get());
    error =
        server.start({config.listen, config.web_root, config.server_threads});
    if (!error.empty()) {
        std::cerr << error << '\n';
        return 70;
    }
    std::cout << "listening " << config.listen << std::endl;
    while (!interrupted() && !runtime.shutting_down())
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    runtime.stop();
    server.stop();
    return 0;
}
}  // namespace illuminator::cli
int main(int argc, char** argv) {
    try {
        return illuminator::cli::run(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 70;
    }
}

#pragma once
#include <string>
#include <vector>
#include <optional>
#include <cstdint>
namespace illuminator::runtime {
class Scanner {
   public:
    Scanner(std::vector<std::string> dirs, std::string glob);
    ~Scanner();
    std::vector<std::string> scan() const;
    bool poll(uint64_t steady_ns);
    uint64_t rescans() const { return rescans_; }

   private:
    std::vector<std::string> dirs_;
    std::string glob_;
    int fd_ = -1;
    std::optional<uint64_t> changed_;
    uint64_t rescans_ = 0;
};
}  // namespace illuminator::runtime

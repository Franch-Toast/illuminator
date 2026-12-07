#include "src/abi/il_plugin.h"

#include <type_traits>

static_assert(std::is_standard_layout<il_plugin_v1>::value,
              "ABI descriptors must be POD-like");

int main() {
    return il_ok().code == IL_OK ? 0 : 1;
}

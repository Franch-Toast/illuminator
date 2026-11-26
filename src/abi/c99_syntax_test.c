#include "src/abi/il_plugin.h"

int main(void) {
  il_status status = il_ok();
  return status.code == IL_OK && IL_ABI_MAJOR == 1u ? 0 : 1;
}

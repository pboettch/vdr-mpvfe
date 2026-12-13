// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"

#include <cstring>

int main(int argc, char **argv)
{
  const char *filter = argc > 1 ? argv[1] : nullptr;
  int failed = 0, run = 0;
  for (auto &c : minitest::registry()) {
    if (filter && !std::strstr(c.name, filter))
      continue;
    run++;
    try {
      c.fn();
      std::printf("[ OK   ] %s\n", c.name);
    } catch (const minitest::Failure &f) {
      failed++;
      std::printf("[ FAIL ] %s\n         %s\n", c.name, f.msg.c_str());
    } catch (const std::exception &e) {
      failed++;
      std::printf("[ FAIL ] %s\n         exception: %s\n", c.name, e.what());
    }
  }
  std::printf("\n%d tests, %d checks, %d failed\n", run, minitest::check_count(), failed);
  return failed ? 1 : 0;
}

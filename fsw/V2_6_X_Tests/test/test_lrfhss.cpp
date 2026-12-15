// Our LR-FHSS encoder (devices/own/LrFhss.cpp) against RadioLib 7.1.2's, step by step. RadioLib's
// copy is lrfhss_oracle.cpp and comes from the fetched deps, so ./build.sh build once first
//   g++ -std=gnu++17 -Wall -Wextra -Itest -I../V2_6_X_Code/src -I../deps/RadioLib-7.1.2/src test/test_lrfhss.cpp test/lrfhss_oracle.cpp ../V2_6_X_Code/src/devices/own/LrFhss.cpp ../deps/RadioLib-7.1.2/src/utils/{FEC,CRC,Utils}.cpp -o /tmp/lrfhss && /tmp/lrfhss
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "devices/own/LrFhss.h"
#include "lrfhss_oracle.h"

static int failures = 0, checks = 0;
static void check(bool ok, const char *what)
{
  ++checks;
  if (!ok) {
    ++failures;
  }
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

// Payloads of every length the packet can have, with bytes that are not all the same
static void fill(uint8_t *payload, size_t length, unsigned seed)
{
  srand(seed);
  for (size_t i = 0; i < length; ++i) {
    payload[i] = static_cast<uint8_t>(rand());
  }
}

static void testWhiten()
{
  bool same = true;
  for (size_t length = 1; length <= 120; ++length) {
    uint8_t payload[120], ours[120], theirs[120];
    fill(payload, length, length);
    ChipSatDevices::LrFhss::whiten(payload, length, ours);
    LrFhssOracle::whiten(payload, length, theirs);
    same = same && memcmp(ours, theirs, length) == 0;
  }
  check(same, "step 1: whitening matches RadioLib for every length 1 to 120");
}

int main()
{
  testWhiten();
  printf("%s: %d checks, %d failed\n", failures == 0 ? "PASSED" : "FAILED", checks, failures);
  return failures == 0 ? 0 : 1;
}

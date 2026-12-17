#include <cstring>
#include <iostream>

#include "ut.h"

int main(int argc, char** argv) {
  const char* filter = argc > 1 ? argv[1] : "";
  int ran = 0, failedTests = 0;
  for (const ut::Test& t : ut::registry()) {
    if (!std::strstr(t.name, filter)) continue;
    int before = ut::failures;
    t.fn();
    ++ran;
    if (ut::failures != before) {
      ++failedTests;
      std::cout << "FAIL  " << t.name << "\n";
    }
  }
  std::cout << ran << " unit tests, " << failedTests << " failed\n";
  return failedTests ? 1 : 0;
}

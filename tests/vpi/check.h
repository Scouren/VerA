/* The self-check of the tests/vpi applications: a failed check prints where and why on
 * stdout (so the golden file shows it) and the run goes on; done() prints the count. */
#ifndef TESTS_VPI_CHECK_H
#define TESTS_VPI_CHECK_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vpi_user.h"

static int checks_run, checks_failed;
#define CHECK(cond)                                                                 \
  do {                                                                              \
    ++checks_run;                                                                   \
    if (!(cond)) {                                                                  \
      ++checks_failed;                                                              \
      s_vpi_error_info e_;                                                          \
      printf("FAIL line %d: %s", __LINE__, #cond);                                  \
      if (vpi_chk_error(&e_)) printf("  [vpi error: %s]", e_.message);              \
      printf("\n");                                                                 \
    }                                                                               \
  } while (0)
#define NO_ERROR() CHECK(vpi_chk_error(NULL) == 0)
#define ERROR() CHECK(vpi_chk_error(NULL) != 0)
static void done(const char *name) {
  printf("%s: %d checks, %d failed\n", name, checks_run, checks_failed);
  fflush(stdout);
}
#endif

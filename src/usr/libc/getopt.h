#pragma once

#ifdef __cplusplus
extern "C" {
#endif

extern char *optarg;
extern int optind;
extern int opterr;
extern int optopt;
/* BSD-compatible reset extension used by dash's optional line editor. */
extern int optreset;

int getopt(int argc, char *const argv[], const char *optstring);

#ifdef __cplusplus
}
#endif

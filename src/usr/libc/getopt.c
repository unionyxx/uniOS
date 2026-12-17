#include "getopt.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

char *optarg;
int optind = 1;
int opterr = 1;
int optopt;
int optreset;

int getopt(int argc, char *const argv[], const char *optstring)
{
    static int option_offset = 1;
    if (optreset || optind == 0) {
        optind = 1;
        option_offset = 1;
        optreset = 0;
    }
    optarg = NULL;
    optopt = 0;
    if (optind >= argc || !argv[optind])
        return -1;

    char *argument = argv[optind];
    if (option_offset == 1) {
        if (argument[0] != '-' || argument[1] == '\0')
            return -1;
        if (strcmp(argument, "--") == 0) {
            optind++;
            return -1;
        }
    }

    const int option = (unsigned char)argument[option_offset++];
    const char *declared = strchr(optstring, option);
    if (option == ':' || !declared) {
        optopt = option;
        if (opterr && optstring[0] != ':')
            fprintf(stderr, "%s: unknown option -- %c\n", argv[0], option);
        if (argument[option_offset] == '\0') {
            optind++;
            option_offset = 1;
        }
        return '?';
    }

    if (declared[1] == ':') {
        if (argument[option_offset] != '\0') {
            optarg = argument + option_offset;
        } else if (optind + 1 < argc) {
            optarg = argv[++optind];
        } else {
            optopt = option;
            if (opterr && optstring[0] != ':')
                fprintf(stderr, "%s: option requires an argument -- %c\n", argv[0], option);
            optind++;
            option_offset = 1;
            return optstring[0] == ':' ? ':' : '?';
        }
        optind++;
        option_offset = 1;
        return option;
    }

    if (argument[option_offset] == '\0') {
        optind++;
        option_offset = 1;
    }
    return option;
}

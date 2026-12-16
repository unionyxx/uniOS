#include <stdlib.h>
#include <string.h>

#include "unistd.h"

int main(int argc, char **argv)
{
    if (argc != 3)
        return 64;
    const long value = strtol(argv[2], NULL, 10);
    if (value < 0 || value > 60000)
        return 64;

    if (strcmp(argv[1], "sleep") == 0) {
        sleep_ms((uint32_t)value);
        return 0;
    }
    if (strcmp(argv[1], "stop") == 0) {
        (void)value;
        if (kill(getpid(), SIGSTOP) != 0)
            return 1;
        return 0;
    }
    return 64;
}

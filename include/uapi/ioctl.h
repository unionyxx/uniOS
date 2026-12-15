#pragma once

#include <stdint.h>

struct winsize
{
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
};

#define TCGETS 0x5401u
#define TCSETS 0x5402u
#define TCSETSW 0x5403u
#define TCSETSF 0x5404u
#define TIOCGPGRP 0x540Fu
#define TIOCSPGRP 0x5410u
#define TIOCGWINSZ 0x5413u
#define TIOCSWINSZ 0x5414u
#define TIOCSCTTY 0x540Eu
#define TIOCGSID 0x5429u

#define TIOCGPTN 0x80045430ULL
#define TIOCSPTLCK 0x40045431ULL
#define TIOCGPTPEER 0x00005441ULL

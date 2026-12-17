#include "ctype.h"

static int ascii(int c)
{
    return (unsigned int)c <= 0x7fu;
}

int isupper(int c)
{
    return ascii(c) && c >= 'A' && c <= 'Z';
}

int islower(int c)
{
    return ascii(c) && c >= 'a' && c <= 'z';
}

int isalpha(int c)
{
    return isupper(c) || islower(c);
}

int isdigit(int c)
{
    return c >= '0' && c <= '9';
}

int isalnum(int c)
{
    return isalpha(c) || isdigit(c);
}

int isblank(int c)
{
    return c == ' ' || c == '\t';
}

int iscntrl(int c)
{
    return ascii(c) && ((c >= 0 && c < 0x20) || c == 0x7f);
}

int isspace(int c)
{
    return c == ' ' || (c >= '\t' && c <= '\r');
}

int isprint(int c)
{
    return ascii(c) && c >= 0x20 && c < 0x7f;
}

int isgraph(int c)
{
    return isprint(c) && c != ' ';
}

int ispunct(int c)
{
    return isgraph(c) && !isalnum(c);
}

int isxdigit(int c)
{
    return isdigit(c) || (ascii(c) && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')));
}

int tolower(int c)
{
    return isupper(c) ? c + ('a' - 'A') : c;
}

int toupper(int c)
{
    return islower(c) ? c - ('a' - 'A') : c;
}

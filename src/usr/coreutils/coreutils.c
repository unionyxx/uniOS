#include "coreutils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COREUTIL_VERSION "1.0"

// The program's own name. "coreutils cat -l" runs a command by its name, and
// a plain "coreutils" lists them.
static const char k_master[] = "coreutils";

// Keep this table sorted by name: tools/coreutils_commands.py reads the names
// from it to stage the program under each one.
static const Coreutil k_commands[] = {
    {"[", "[!] [operand ...]", "evaluate a conditional expression", coreutil_test},
    {"base64", "[-d] [-D] [-w count] [file ...]", "encode and decode base64", coreutil_base64},
    {"basename", "string [suffix]", "strip the directory and an optional suffix from a file name", coreutil_basename},
    {"cat", "[-u] [file ...]", "print files in order", coreutil_cat},
    {"chmod", "[-Rf] mode file ...", "change file modes", coreutil_chmod},
    {"chown", "[-Rh] owner[:group] file ...", "confirm file ownership", coreutil_chown},
    {"clear", "", "clear the terminal screen", coreutil_clear},
    {"cp", "[-Rrpf] source ... target", "copy files and directory trees", coreutil_cp},
    {"cut", "-b list | -c list | -f list [-d delim] [-s] [file ...]", "print selected parts of each line",
     coreutil_cut},
    {"date", "[-u] [+format]", "print the current date and time", coreutil_date},
    {"dd", "[if=file] [of=file] [ibs=n] [obs=n] [bs=n] [count=n] [skip=n] [seek=n] [conv=notrunc] [status=none]",
     "copy blocks between files", coreutil_dd},
    {"df", "[-kP] [file ...]", "report filesystem space", coreutil_df},
    {"dirname", "string ...", "strip the last component from a file name", coreutil_dirname},
    {"du", "[-a] [-s] [-k] [-c] [file ...]", "estimate file space usage", coreutil_du},
    {"echo", "[-n] [string ...]", "print the arguments", coreutil_echo},
    {"env", "[-i] [-u name] [name=value ...] [utility [argument ...]]", "run a program with a modified environment",
     coreutil_env},
    {"false", "", "do nothing unsuccessfully", coreutil_false},
    {"find", "[-H|-L|-P] [path ...] [expression]", "find files in directory trees", coreutil_find},
    {"grep", "[-EFHhLchilnqsvwx] [-e pattern] [-f file] [pattern] [file ...]", "print lines matching a pattern",
     coreutil_grep},
    {"head", "[-n lines | -c bytes] [file ...]", "print the first part of files", coreutil_head},
    {"id", "[-u|-g|-G] [-r] [-n] [user]", "print user and group identity", coreutil_id},
    {"ln", "[-sf] source ... target", "create hard and symbolic links", coreutil_ln},
    {"ls", "[-aAdFlSrt] [file ...]", "list directory contents", coreutil_ls},
    {"mkdir", "[-p] [-m mode] directory ...", "create directories", coreutil_mkdir},
    {"mv", "[-f] source ... target", "move or rename files and directories", coreutil_mv},
    {"pwd", "[-L|-P]", "print the working directory", coreutil_pwd},
    {"rm", "[-f] [-r|-R] file ...", "remove files and directory trees", coreutil_rm},
    {"sed", "[-En] [-e script] [-f script-file] [script] [file ...]", "edit text with a stream script", coreutil_sed},
    {"seq", "[-w] [-s separator] [first [increment]] last", "print a sequence of numbers", coreutil_seq},
    {"sleep", "duration ...", "wait for the given time", coreutil_sleep},
    {"sort", "[-nruf] [-o output] [file ...]", "sort lines of text", coreutil_sort},
    {"tail", "[-f] [-c bytes | -n lines] [file ...]", "print the last part of files", coreutil_tail},
    {"tee", "[-ai] [file ...]", "copy standard input to files and to standard output", coreutil_tee},
    {"test", "[!] [operand ...]", "evaluate a conditional expression", coreutil_test},
    {"touch", "[-acm] [-r reference] [-t time] file ...", "create files and set their times", coreutil_touch},
    {"tr", "[-c|-C] [-d] [-s] string1 [string2]", "translate, delete and squeeze characters", coreutil_tr},
    {"true", "", "do nothing successfully", coreutil_true},
    {"uname", "[-asnrvm]", "print system information", coreutil_uname},
    {"uniq", "[-cdu] [-f fields] [-s chars] [input [output]]", "filter adjacent duplicate lines", coreutil_uniq},
    {"wc", "[-c | -m] [-lw] [file ...]", "count lines, words and bytes", coreutil_wc},
    {"xargs", "[-0prt] [-d delim | -E eof] [-I replace | -L lines | -n max] [utility [argument ...]]",
     "build and run commands from standard input", coreutil_xargs},
};

static const Coreutil *find_command(const char *name)
{
    for (size_t i = 0; i < sizeof(k_commands) / sizeof(k_commands[0]); i++) {
        if (strcmp(k_commands[i].name, name) == 0)
            return &k_commands[i];
    }
    return NULL;
}

static void print_help(const Coreutil *command)
{
    printf("usage: %s%s%s\n\n%s\n", command->name, *command->synopsis ? " " : "", command->synopsis, command->brief);
}

static void list_commands(void)
{
    printf("usage: %s command [argument ...]\n\nCommands:\n", k_master);
    for (size_t i = 0; i < sizeof(k_commands) / sizeof(k_commands[0]); i++)
        printf("  %-10s %s\n", k_commands[i].name, k_commands[i].brief);
}

int main(int argc, char **argv)
{
    const char *invoked = k_master;
    if (argc > 0 && argv[0] && argv[0][0]) {
        const char *slash = strrchr(argv[0], '/');
        invoked = slash ? slash + 1 : argv[0];
    }

    const Coreutil *command = find_command(invoked);
    bool by_argument = false;
    if (!command && strcmp(invoked, k_master) == 0 && argc > 1) {
        command = find_command(argv[1]);
        by_argument = true;
    }
    if (!command) {
        if (strcmp(invoked, k_master) == 0) {
            if (argc == 1) {
                list_commands();
                return 0;
            }
            fprintf(stderr, "%s: unknown command: %s\n", k_master, argv[1]);
        } else {
            fprintf(stderr, "%s: unknown command\n", invoked);
        }
        return 127;
    }

    cu_prog = command->name;
    const int first = by_argument ? 2 : 1;
    if (first < argc && argv[first][0] == '-' && argv[first][1] == '-') {
        if (strcmp(argv[first], "--help") == 0) {
            print_help(command);
            return 0;
        }
        if (strcmp(argv[first], "--version") == 0) {
            printf("%s (uniOS coreutils) %s\n", command->name, COREUTIL_VERSION);
            return 0;
        }
    }

    // Commands read their options from the slice that starts at their own
    // name, wherever the dispatcher found them.
    if (by_argument) {
        argv += 1;
        argc -= 1;
        argv[0] = (char *)command->name;
    }
    return command->run(argc, argv);
}

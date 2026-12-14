// Process startup. crt0 hands over the initial stack the kernel built
// (argc, argv, envp, auxiliary vector); this publishes environ and the
// vector, runs the global constructors and exits with main's value.
#include <elf.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/auxv.h>
#include <unistd.h>

extern int main(int argc, char **argv, char **envp);
extern char __init_array_start[];
extern char __init_array_end[];

char **environ;

static const Elf64_auxv_t *g_auxv;

unsigned long getauxval(unsigned long type)
{
    if (!g_auxv)
        return 0;
    for (const Elf64_auxv_t *entry = g_auxv; entry->a_type != AT_NULL; entry++) {
        if (entry->a_type == type)
            return entry->a_val;
    }
    return 0;
}

_Noreturn void __libc_start(int argc, char **argv, char **envp)
{
    environ = envp;
    size_t count = 0;
    while (envp[count])
        count++;
    // The auxiliary vector follows envp's terminator.
    g_auxv = (const Elf64_auxv_t *)(envp + count + 1);

    for (uintptr_t ctor = (uintptr_t)__init_array_start; ctor < (uintptr_t)__init_array_end;
         ctor += sizeof(void (*)(void))) {
        (*(void (**)(void))ctor)();
    }
    exit(main(argc, argv, envp));
}

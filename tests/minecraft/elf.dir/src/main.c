#include "../../probe.h"
#include <string.h>
#include <sys/wait.h>

struct aux { unsigned long type, value; };
static int equal(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}
static unsigned long value(struct aux *a, unsigned long type, int *found) {
    for (int i = 0; i < 64 && a[i].type; ++i)
        if (a[i].type == type) { *found = 1; return a[i].value; }
    *found = 0; return 0;
}
int main(int argc, char **argv, char **envp) {
    if (argc == 2 && equal(argv[1], "child"))
        return envp[0] && equal(envp[0], "MC_PROBE=present") && !envp[1] ? 0 : 2;
    char **end = envp;
    while (*end) ++end;
    struct aux *a = (void *)(end + 1);
    int found;
    CHECK("elf_argv", argc >= 1 && argv[0] && !argv[argc]);
    CHECK("elf_aux_phdr", value(a, 3, &found) != 0 && found);
    CHECK("elf_aux_phent", value(a, 4, &found) == 56 && found);
    CHECK("elf_aux_phnum", value(a, 5, &found) > 0 && found);
    CHECK("elf_aux_pagesz", value(a, 6, &found) == 4096 && found);
    CHECK("elf_aux_entry", value(a, 9, &found) != 0 && found);
    unsigned long random = value(a, 25, &found);
    unsigned char combined = 0;
    if (found && random) for (int i = 0; i < 16; ++i) combined |= ((unsigned char *)random)[i];
    CHECK("elf_aux_random", found && random && combined);
    unsigned long path = value(a, 31, &found);
    CHECK("elf_aux_execfn", found && path && equal((char *)path, "/sbin/init"));
    CHECK("elf_aux_clktck", value(a, 17, &found) > 0 && found);
    CHECK("elf_aux_secure", value(a, 23, &found) == 0 && found);
    for (int type = 11; type <= 14; ++type) {
        CHECK("elf_aux_identity", value(a, type, &found) == 0 && found);
    }
    value(a, 16, &found);
    CHECK("elf_aux_hwcap_present", found);
    int child = fork(), status = -1;
    if (!child) {
        char *args[] = {"renamed-argv0", "child", 0};
        char *env[] = {"MC_PROBE=present", 0};
        execve("/sbin/init", args, env);
        _exit(127);
    }
    CHECK("elf_exec_argv_envp", child > 0 && wait4(child, &status, 0, 0) == child && status == 0);
    child = fork(); status = -1;
    if (!child) {
        char *args[] = {"/bin/dynamic", "dynamic", 0};
        char *env[] = {0};
        execve(args[0], args, env);
        _exit(127);
    }
    CHECK("elf_dynamic_exec", child > 0 && wait4(child, &status, 0, 0) == child && status == 0);
    DEFER("elf_libjvm_lwjgl_dependencies_and_actual_jre");
    return finish();
}

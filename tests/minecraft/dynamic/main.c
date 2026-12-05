#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static __thread int local = 23;
static int (*next)(void);
static void *worker(void *unused) {
    (void)unused;
    int ok = local == 23 && next() == 18;
    local = 99;
    return (void *)(long)ok;
}
static int check(int ok, const char *label) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", label);
    fflush(stdout);
    return !ok;
}
int main(int argc, char **argv) {
    int failures = check(argc == 2 && !strcmp(argv[1], "dynamic"), "elf_dynamic_argv");
    failures += check(local == 23, "elf_dynamic_main_tls");
    void *library = dlopen("/lib/libmcprobe.so", RTLD_NOW | RTLD_LOCAL);
    failures += check(library != NULL, "elf_dlopen");
    if (!library) { puts(dlerror()); return 1; }
    next = (int (*)(void))dlsym(library, "mc_tls_next");
    failures += check(next != NULL && next() == 18, "elf_dlsym_dynamic_tls");
    if (next) {
        pthread_t thread;
        void *result = 0;
        int error = pthread_create(&thread, NULL, worker, NULL);
        failures += check(!error && !pthread_join(thread, &result) && result == (void *)1 &&
                          local == 23 && next() == 19, "elf_glibc_pthread_tls_isolation");
        if (error) printf("DETAIL elf_glibc_pthread_tls_isolation pthread_create=%d\n", error);
    }
    failures += check(dlclose(library) == 0, "elf_dlclose");
    return failures != 0;
}

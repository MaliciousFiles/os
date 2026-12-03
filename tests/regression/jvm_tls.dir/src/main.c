#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003

static void *worker(void *arg) {
  (void)arg;
  unsigned long fs = 0;
  long r = syscall(SYS_arch_prctl, ARCH_GET_FS, (long)&fs, 0, 0, 0, 0);
  return (r == 0 && fs == (unsigned long)pthread_self()) ? (void *)0 : (void *)1;
}

int main(void) {
    unsigned long fs = 0;
    long r = syscall(SYS_arch_prctl, ARCH_GET_FS, (long)&fs, 0, 0, 0, 0);
    puts(r == 0 && fs == (unsigned long)pthread_self() ? "get_fs main ok" : "get_fs main FAIL");
    r = syscall(SYS_arch_prctl, ARCH_SET_FS, (long)fs, 0, 0, 0, 0);
    puts(r == 0 && (unsigned long)pthread_self() == fs ? "set_fs ok" : "set_fs FAIL");
    r = syscall(SYS_arch_prctl, ARCH_SET_FS, 0xffff800000000000L, 0, 0, 0, 0);
    puts(r == -1 && errno == EPERM ? "noncanonical rejected" : "noncanonical FAIL");
    r = syscall(SYS_arch_prctl, 0x3001, 0, 0, 0, 0, 0);
    puts(r == -1 && errno == EINVAL ? "unknown code EINVAL" : "unknown code FAIL");
    pthread_t th;
    void *res = (void *)7;
    if (pthread_create(&th, worker, 0)) {
        puts("create FAIL");
        return 1;
    }
    pthread_join(th, &res);
    puts(res == 0 ? "get_fs thread ok" : "get_fs thread FAIL");
    return 0;
}
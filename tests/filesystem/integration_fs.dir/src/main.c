#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern long __syscall(long, long, long, long, long, long, long);
#define RAW(n,a,b,c,d,e,f) __syscall(n,(long)(a),(long)(b),(long)(c),(long)(d),(long)(e),(long)(f))
static void check(int ok, const char *label) {
    if (!ok) { puts(label); _exit(1); }
}
static int contains(const char *text, const char *part) {
    size_t n = strlen(part);
    for (; *text; ++text) if (strlen(text) >= n && !memcmp(text, part, n)) return 1;
    return 0;
}

int main(void) {
    int fd = open("/integration-map", O_CREAT | O_RDWR, 0600);
    check(fd >= 0 && RAW(77, fd, 12288, 0, 0, 0, 0) == 0, "file setup FAIL");
    char *maps[3];
    for (int i = 0; i < 3; ++i) {
        maps[i] = mmap((void *)(0x500000000000UL + (uint64_t)i * 0x200000),
                       12288, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        check(maps[i] != MAP_FAILED, "shared mmap FAIL");
    }
    check(mprotect(maps[1] + 4096, 4096, PROT_READ) == 0, "VMA split FAIL");
    maps[0][0] = 'a'; maps[2][4096] = 'b'; maps[1][8192] = 'c';
    check(RAW(74, fd, 0, 0, 0, 0, 0) == 0, "fsync with split shared VMAs FAIL");
    char byte;
    check(RAW(17, fd, &byte, 1, 4096, 0, 0) == 1 && byte == 'b' && maps[0][8192] == 'c',
          "shared mapping coherence FAIL");
    int proc = open("/proc/self/maps", O_RDONLY);
    char text[16384];
    int n = proc < 0 ? -1 : read(proc, text, sizeof(text) - 1);
    check(n > 0, "proc maps read FAIL");
    text[n] = 0;
    check(contains(text, "/integration-map") && contains(text, "rw-s"), "proc maps tree walk FAIL");
    close(proc);
    for (int i = 0; i < 3; ++i) check(munmap(maps[i], 12288) == 0, "shared munmap FAIL");
    puts("shared mmap mprotect fsync proc maps ok");

    unsigned long old[2], limit[2];
    check(RAW(302, 0, 7, 0, old, 0, 0) == 0, "get NOFILE FAIL");
    limit[0] = 4; limit[1] = old[1];
    check(fd == 3 && RAW(302, 0, 7, limit, 0, 0, 0) == 0, "set NOFILE FAIL");
    check(RAW(72, fd, F_DUPFD, 4, 0, 0, 0) == -EINVAL, "F_DUPFD bypasses NOFILE FAIL");
    check(RAW(32, fd, 0, 0, 0, 0, 0) == -24, "dup bypasses full NOFILE FAIL");
    check(RAW(302, 0, 7, old, 0, 0, 0) == 0, "restore NOFILE FAIL");
    int copy = RAW(72, fd, F_DUPFD_CLOEXEC, 32, 0, 0, 0);
    check(copy >= 32 && fcntl(copy, F_GETFD) == FD_CLOEXEC, "F_DUPFD_CLOEXEC FAIL");
    check(fcntl(copy, F_SETFL, O_NONBLOCK) == 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK),
          "duplicate shared status flags FAIL");
    close(copy); close(fd);
    puts("filesystem dup respects shared flags and PR6 limits ok");

    char random[32];
    check(RAW(318, random, sizeof(random), 0, 0, 0, 0) == sizeof(random), "getrandom FAIL");
    int device = open("/dev/urandom", O_RDONLY);
    check(device >= 0 && read(device, random, sizeof(random)) == sizeof(random), "urandom FAIL");
    close(device);
    puts("getrandom and random device dispatch ok");
    return 0;
}

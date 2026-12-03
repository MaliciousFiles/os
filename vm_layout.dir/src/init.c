#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096
#define RW (PROT_READ | PROT_WRITE)
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)
#define CHECK(e) do { if (!(e)) { puts("FAIL " #e); return 1; } } while (0)

static int faults_on_write(volatile char *addr) {
    pid_t child = fork();
    if (child == 0) {
        *addr = 1;
        _exit(0);
    }
    int status;
    return child > 0 && waitpid(child, &status, 0) == child &&
           WIFSIGNALED(status) && WTERMSIG(status) == 11;
}

int main(void) {
    unsigned char vec[3];
    char *heap = sbrk(0);
    CHECK(heap != (void*)-1 && heap != 0);
    CHECK(sbrk(2 * PAGE + 1) == heap);
    heap[2 * PAGE] = 17;
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        if (sbrk(0) != heap + 2 * PAGE + 1 || brk(heap)) _exit(1);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(sbrk(0) == heap + 2 * PAGE + 1 && heap[2 * PAGE] == 17);
    CHECK(sbrk(-1) == heap + 2 * PAGE + 1);
    CHECK(faults_on_write(heap + 2 * PAGE));
    CHECK(brk(heap) == 0);
    CHECK(mmap(heap, PAGE, RW, ANON | MAP_FIXED_NOREPLACE, -1, 0) == heap);
    CHECK(sbrk(PAGE) == (void*)-1 && errno == ENOMEM && sbrk(0) == heap);
    CHECK(munmap(heap, PAGE) == 0);

    char *hint = (char*)0x4000000000ULL;
    char *a = mmap(hint, 3 * PAGE, RW, ANON, -1, 0);
    CHECK(a == hint && mincore(a, 3 * PAGE, vec) == 0);
    CHECK(vec[0] == 0 && vec[1] == 0 && vec[2] == 0);
    a[PAGE] = 42;
    CHECK(mincore(a, 3 * PAGE, vec) == 0);
    CHECK(vec[0] == 0 && vec[1] == 1 && vec[2] == 0);
    char *fallback = mmap(hint, PAGE, RW, ANON, -1, 0);
    CHECK(fallback != MAP_FAILED && fallback != hint);
    CHECK(mmap(a - PAGE, 3 * PAGE, RW, ANON | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED);
    CHECK(errno == EEXIST && a[PAGE] == 42);
    CHECK(mincore(a + 1, PAGE, vec) == -1 && errno == EINVAL);
    CHECK(munmap(a, 3 * PAGE) == 0);
    CHECK(mincore(a, PAGE, vec) == -1 && errno == ENOMEM);

    uintptr_t top = ((uintptr_t)vec + PAGE) & ~(uintptr_t)(PAGE - 1);
    volatile char *bottom = (char*)(top - 8 * 1024 * 1024);
    CHECK(mincore((void*)bottom, PAGE, vec) == 0 && vec[0] == 0);
    *bottom = 7;
    CHECK(mincore((void*)bottom, PAGE, vec) == 0 && vec[0] == 1);
    CHECK(faults_on_write(bottom - 1));
    puts("VM layout passed");
    return 0;
}

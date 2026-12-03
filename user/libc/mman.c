/* Copyright (C) 2026 Ahmed Gheith and contributors.
 *
 * Use restricted to classroom projects.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY
 * SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION
 * OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>

#include "pthread_impl.h"

void *mmap(void *addr, size_t length, int prot, int flags, int fd,
           off_t offset) {
  // a mapping is a user address, never -4095 .. -1
  const long result = __syscall_result(
      __syscall(SYS_mmap, (long)addr, (long)length, prot, flags, fd, offset));
  return result == -1 ? MAP_FAILED : (void *)result;
}

int munmap(void *addr, size_t length) {
  return (int)syscall(SYS_munmap, (long)addr, (long)length, 0, 0, 0, 0);
}

int mincore(void *addr, size_t length, unsigned char *vec) {
  return syscall(SYS_mincore, (long)addr, length, (long)vec, 0, 0, 0);
}

int madvise(void *addr, size_t length, int advice) {
  return (int)syscall(SYS_madvise, (long)addr, (long)length, advice, 0, 0, 0);
}

int brk(void *addr) {
  long actual = __syscall(SYS_brk, (long)addr, 0, 0, 0, 0, 0);
  if ((void*)actual == addr) return 0;
  errno = ENOMEM;
  return -1;
}

void *sbrk(intptr_t increment) {
  intptr_t old = __syscall(SYS_brk, 0, 0, 0, 0, 0, 0);
  intptr_t end;
  if (__builtin_add_overflow(old, increment, &end) || end <= 0) {
    errno = ENOMEM;
    return (void*)-1;
  }
  if (increment && brk((void*)end)) return (void*)-1;
  return (void*)old;
}

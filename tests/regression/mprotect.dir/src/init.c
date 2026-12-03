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

/*
 * mprotect (syscall 10)
 *
 * every case prints PASS or FAIL. things that should crash (writing to a read
 * only page, touching PROT_NONE, running code from a non exec page) are done
 * in a forked child so the parent can check it got killed by SIGSEGV
 *
 * what we check:
 *   - data survives going RW -> R -> RW (pages that were already touched, and
 *     pages that were never touched)
 *   - only the pages we asked for change, the ones next to them dont
 *   - PROT_NONE really blocks reads, and the data is still there afterwards
 *   - a private file mapping still shows the right file bytes after the vma
 *     gets split (offsets), and writing to it doesnt change the file (cow)
 *   - PROT_EXEC turns exec on and off (NX bit)
 *   - shared memory can go R -> RW again
 *   - a child that does mprotect doesnt change the parent (fork + cow)
 *   - bad args: unaligned addr, bad prot bits, unmapped range (nothing changes)
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef DIR_PREFIX
#define DIR_PREFIX "/" // where the test file goes
#endif

#define PG 4096

static int failed = 0;
static int total = 0;

// the child runs one of these, if it comes back the child exits with 0
static volatile char *gp;        // page(s) the child should touch
static volatile int gmode;       // what the child should do

static void report(const char *name, int good) {
  char line[128];
  int n = 0, i;
  const char *tag = good ? "PASS: " : "FAIL: ";
  for (i = 0; tag[i]; i++) line[n++] = tag[i];
  for (i = 0; name[i]; i++) line[n++] = name[i];
  line[n] = 0;
  puts(line);
  total++;
  if (!good) failed++;
}

// puts a pattern in n bytes, seed makes it different per page
static void fill(volatile char *p, int n, int seed) {
  int i;
  for (i = 0; i < n; i++) p[i] = (char)(seed + i * 7);
}

static int check(volatile char *p, int n, int seed) {
  int i;
  for (i = 0; i < n; i++)
    if (p[i] != (char)(seed + i * 7)) return 0;
  return 1;
}

static volatile char *anon(int pages, int prot, int flags) {
  void *p = mmap(0, pages * PG, prot, flags | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return 0;
  return (volatile char *)p;
}

// runs what(gp) in a child. returns the status from wait4, or -1 if fork broke
static int runChild(void (*what)(void)) {
  int status = 0;
  long child = fork();
  if (child < 0) return -1;
  if (child == 0) {
    what();
    _exit(0); // made it through
  }
  if (wait4(child, &status, 0, 0) != child) return -1;
  return status;
}

static int killedBySegv(int status) { return !WIFEXITED(status) && WTERMSIG(status) == 11; }
static int exitedOk(int status) { return WIFEXITED(status) && WEXITSTATUS(status) == 0; }

// ---- things the child can do
static void childWrite(void) { gp[0] = 1; }
static void childRead(void) { volatile char c = gp[0]; (void)c; }
static void childCall(void) { ((void (*)(void))gp)(); }

// child does its own mprotect dance and checks it still sees what it wrote
static void childMprotectDance(void) {
  if (mprotect((void *)gp, PG, PROT_READ) != 0) _exit(1);
  if (mprotect((void *)gp, PG, PROT_READ | PROT_WRITE) != 0) _exit(2);
  gp[0] = 99;
  if (gp[0] != 99) _exit(3);
}

int main(void) {
  volatile char *p;
  int i, status, good;

  // ---------------------------------------------- RW -> R -> RW on touched pages
  p = anon(4, PROT_READ | PROT_WRITE, MAP_PRIVATE);
  for (i = 0; i < 4; i++) fill(p + i * PG, PG, i + 1);

  good = (mprotect((void *)p, 4 * PG, PROT_READ) == 0);
  for (i = 0; i < 4; i++) good = good && check(p + i * PG, PG, i + 1);
  report("rw_to_r_keeps_data", good);

  gp = p;
  report("write_after_r_faults", killedBySegv(runChild(childWrite)));

  good = (mprotect((void *)p, 4 * PG, PROT_READ | PROT_WRITE) == 0);
  p[0] = 42;
  good = good && p[0] == 42 && check(p + PG, PG, 2);
  report("r_to_rw_writable_again", good);
  munmap((void *)p, 4 * PG);

  // ---------------------------------------------- pages that were never touched
  p = anon(2, PROT_READ | PROT_WRITE, MAP_PRIVATE);
  good = (mprotect((void *)p, 2 * PG, PROT_READ) == 0);
  good = good && p[0] == 0 && p[PG] == 0;
  gp = p;
  good = good && killedBySegv(runChild(childWrite));
  good = good && (mprotect((void *)p, 2 * PG, PROT_READ | PROT_WRITE) == 0);
  p[0] = 5;
  p[PG] = 6;
  good = good && p[0] == 5 && p[PG] == 6;
  report("untouched_pages", good);
  munmap((void *)p, 2 * PG);

  // ---------------------------------------------- only the asked pages change
  p = anon(3, PROT_READ | PROT_WRITE, MAP_PRIVATE);
  for (i = 0; i < 3; i++) fill(p + i * PG, PG, i + 10);
  good = (mprotect((void *)(p + PG), PG, PROT_READ) == 0); // just the middle page
  p[0] = 1;                                                // outer pages still writable
  p[2 * PG] = 2;
  good = good && p[0] == 1 && p[2 * PG] == 2;
  gp = p + PG;
  good = good && killedBySegv(runChild(childWrite));        // middle is read only
  gp = p;
  good = good && exitedOk(runChild(childWrite));            // first page is fine
  gp = p + 2 * PG;
  good = good && exitedOk(runChild(childWrite));            // last page is fine
  good = good && check(p + PG, PG, 11);                     // middle data is still there
  report("neighbors_keep_perms", good);
  munmap((void *)p, 3 * PG);

  // ---------------------------------------------- PROT_NONE
  p = anon(2, PROT_READ | PROT_WRITE, MAP_PRIVATE);
  for (i = 0; i < 2; i++) fill(p + i * PG, PG, i + 20);
  good = (mprotect((void *)p, 2 * PG, PROT_NONE) == 0);
  gp = p;
  good = good && killedBySegv(runChild(childRead));
  gp = p + PG;
  good = good && killedBySegv(runChild(childWrite));
  good = good && (mprotect((void *)p, 2 * PG, PROT_READ) == 0);
  good = good && check(p, PG, 20) && check(p + PG, PG, 21); // data came back
  report("prot_none_blocks_then_restores", good);
  munmap((void *)p, 2 * PG);

  // ---------------------------------------------- private file mapping, vma split keeps offsets
  {
    char path[64];
    int fd, n = 0;
    volatile char *m;
    char page[PG];
    for (i = 0; DIR_PREFIX[i]; i++) path[n++] = DIR_PREFIX[i];
    path[n++] = 'm'; path[n++] = 'p'; path[n++] = '_'; path[n++] = 'f'; path[n++] = 0;

    fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    good = fd >= 0;
    for (i = 0; good && i < 4; i++) {
      fill(page, PG, 30 + i);
      if (write(fd, page, PG) != PG) good = 0;
    }
    m = good ? (volatile char *)mmap(0, 4 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0) : 0;
    if (m == (volatile char *)MAP_FAILED) m = 0;
    good = good && m != 0;
    if (good) {
      volatile char touch = m[0]; // bring in page 0 only
      (void)touch;
      good = (mprotect((void *)(m + PG), PG, PROT_READ) == 0); // splits the vma in 3
      for (i = 0; i < 4; i++) good = good && check(m + i * PG, PG, 30 + i);
      gp = m + PG;
      good = good && killedBySegv(runChild(childWrite));
      good = good && (mprotect((void *)(m + PG), PG, PROT_READ | PROT_WRITE) == 0);
      m[PG] = 77;                                              // private write = cow
      good = good && m[PG] == 77;
      lseek(fd, PG, SEEK_SET);                                 // the file itself must not change
      good = good && read(fd, page, PG) == PG && check(page, PG, 31);
      munmap((void *)m, 4 * PG);
    }
    if (fd >= 0) close(fd);
    report("file_backed_split_keeps_offsets", good);
  }

  // ---------------------------------------------- exec on and off
  p = anon(1, PROT_READ | PROT_WRITE, MAP_PRIVATE);
  p[0] = (char)0xC3; // ret
  gp = p;
  good = killedBySegv(runChild(childCall));              // RW only, not executable
  good = good && (mprotect((void *)p, PG, PROT_READ | PROT_EXEC) == 0);
  ((void (*)(void))p)();                                 // now it runs and comes back
  good = good && (mprotect((void *)p, PG, PROT_READ | PROT_WRITE) == 0);
  gp = p;
  good = good && killedBySegv(runChild(childCall));      // exec is gone again
  report("exec_on_and_off", good);
  munmap((void *)p, PG);

  // ---------------------------------------------- shared memory R -> RW
  p = anon(1, PROT_READ | PROT_WRITE, MAP_SHARED);
  p[0] = 1;
  good = (mprotect((void *)p, PG, PROT_READ) == 0);
  good = good && (mprotect((void *)p, PG, PROT_READ | PROT_WRITE) == 0);
  p[0] = 2;
  good = good && p[0] == 2;
  report("shared_r_to_rw", good);
  munmap((void *)p, PG);

  // ---------------------------------------------- fork: child's mprotect doesnt touch the parent
  p = anon(1, PROT_READ | PROT_WRITE, MAP_PRIVATE);
  fill(p, PG, 50);
  gp = p;
  status = runChild(childMprotectDance);                 // child writes 99 into its copy
  good = exitedOk(status) && check(p, PG, 50);           // parent still has the old data
  report("fork_cow_after_mprotect", good);
  munmap((void *)p, PG);

  // ---------------------------------------------- bad arguments
  p = anon(4, PROT_READ | PROT_WRITE, MAP_PRIVATE);
  good = 1;
  errno = 0;
  good = good && mprotect((void *)(p + 1), PG, PROT_READ) == -1 && errno == EINVAL;  // not aligned
  errno = 0;
  good = good && mprotect((void *)p, PG, 0x100) == -1 && errno == EINVAL;            // junk prot bits
  good = good && mprotect((void *)p, 0, PROT_READ) == 0;                             // length 0 is fine
  munmap((void *)(p + 3 * PG), PG);                                                  // make a hole at the end
  errno = 0;
  good = good && mprotect((void *)p, 4 * PG, PROT_READ) == -1 && errno == ENOMEM;    // range has a hole
#ifndef LINUX_PARTIAL
  // our rule: the whole range is checked first, so nothing changed and it is still RW
  // (real linux changes the mapped part before it says ENOMEM, define LINUX_PARTIAL to skip this)
  p[0] = 1;
  p[2 * PG] = 1;
  good = good && p[0] == 1 && p[2 * PG] == 1;
#endif
  report("bad_args_change_nothing", good);
  munmap((void *)p, 3 * PG);

  // ---------------------------------------------- lots of splits and merges
  p = anon(16, PROT_READ | PROT_WRITE, MAP_PRIVATE);
  good = 1;
  for (i = 0; i < 40; i++) {
    int page = i % 16;
    good = good && mprotect((void *)(p + page * PG), PG, PROT_READ) == 0;
    good = good && mprotect((void *)(p + page * PG), PG, PROT_READ | PROT_WRITE) == 0;
  }
  good = good && mprotect((void *)p, 16 * PG, PROT_READ) == 0;
  good = good && mprotect((void *)p, 16 * PG, PROT_READ | PROT_WRITE) == 0;
  for (i = 0; i < 16; i++) p[i * PG] = (char)i;
  for (i = 0; i < 16; i++) good = good && p[i * PG] == (char)i;
  good = good && munmap((void *)p, 16 * PG) == 0;
  report("many_splits_and_merges", good);

  if (failed == 0) {
    puts("*** PASS: mprotect");
    return 0;
  }
  puts("*** FAIL: mprotect");
  return 1;
}

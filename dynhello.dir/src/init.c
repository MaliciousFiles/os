/*
 * dynamic hello world demo
 *
 * init is a normal static program. it starts /bin/hello, which
 * is a real dynamically linked glibc program (not our own libc)
 */

#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
  char path[] = "/bin/hello";
  char *argv[] = {path, 0};
  char *envp[] = {0};
  int status = 0;
  long child;

  puts("running /bin/hello (dynamically linked)");

  child = fork();
  if (child < 0) {
    puts("FAIL: fork");
    return 1;
  }

  if (child == 0) {
    execve(path, argv, envp);
    puts("FAIL: execve came back");  // only get here if exec didnt work
    _exit(127);
  }

  if (wait4(child, &status, 0, 0) != child) {
    puts("FAIL: wait4");
    return 1;
  }

  if (status == 0) {
    puts("PASS: dynamic hello exited with status 0");
    return 0;
  }

  puts("FAIL: dynamic hello did not exit with status 0");
  return 1;
}

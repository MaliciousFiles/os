#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void fail(const char *message) {
  puts(message);
  _exit(1);
}

int main(void) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) fail("FAIL: socket");

  // Bound the network waits. This is the x86-64 timeval layout.
  struct { long seconds, microseconds; } timeout = {5, 0};
  if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0 ||
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
    fail("FAIL: set timeouts");

  struct sockaddr_in server = {
      .sin_family = AF_INET,
      .sin_port = htons(80), // web is port 80
      .sin_addr = {htonl((104u << 24) | (20u << 16) | (23u << 8) | 154u)}, // http://104.20.23.154
  };
  if (connect(fd, (struct sockaddr *)&server, sizeof(server)) < 0)
    fail("FAIL: connect");
  puts("connected to 104.20.23.154:80");

  const char request[] =
      "GET / HTTP/1.1\r\n"
      "Host: example.com\r\n"
      "Connection: close\r\n"
      "\r\n"; // symple HTTP request bytestream
  size_t sent = 0;
  while (sent < sizeof(request) - 1) {
    ssize_t n = send(fd, request + sent, sizeof(request) - 1 - sent, MSG_NOSIGNAL);
    if (n <= 0) fail("FAIL: send");
    sent += n;
  }
  puts("sent GET / with Host: example.com");

  // Any HTTP status (including a redirect/error) demonstrates HTTP transport.
  char buffer[1024];
  if (recv(fd, buffer, 5, MSG_WAITALL) != 5 || memcmp(buffer, "HTTP/", 5) != 0) // make sure we're getting an HTTP response
    fail("FAIL: expected an HTTP response");
  write(2, buffer, 5);
  ssize_t n;
  while ((n = recv(fd, buffer, sizeof(buffer), 0)) > 0) // use the buffer to transport everything to stderr (debug)
    write(2, buffer, n);
  if (n < 0) fail("FAIL: recv");

  close(fd);
  puts("received HTTP response (see http_example.debug)");
  puts("done");
  return 0;
}

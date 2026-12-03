/*
 * Demo: a Minecraft-style LAN game found and joined over our UDP stack.
 *
 * Two processes play the two sides:
 *   - the "server" (parent) opens its world to LAN: it sends the same
 *     announcement Minecraft does, "[MOTD]<name>[/MOTD][AD]<port>[/AD]", to
 *     the multicast group 224.0.2.60:4445
 *   - the "client" (child) joins that group, hears the announcement, learns
 *     the server's address from recvfrom, and sends it a chat message; the
 *     server answers
 *
 * A socketpair tells the server when the client has joined, so the first
 * announcement isn't lost (a real server just announces every 1.5 seconds).
 * Each side prints only after the other side's message arrives, so the
 * output is the same on every run, and the same on Linux.
 */

#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define GROUP 0xE000023C // 224.0.2.60, Minecraft's LAN discovery group
#define LAN_PORT 4445
#define GAME_PORT 25565

#define SA(x) ((struct sockaddr *)&(x))

static void say(const char *a, const char *b, const char *c) {
  char line[256];
  size_t n = 0;
  const char *parts[3] = {a, b, c};
  for (int i = 0; i < 3; i++) {
    if (parts[i] == NULL) continue;
    size_t len = strlen(parts[i]);
    if (len > sizeof(line) - 1 - n) len = sizeof(line) - 1 - n;
    memcpy(line + n, parts[i], len);
    n += len;
  }
  line[n] = '\0';
  puts(line);
}

static void die(const char *what) {
  say("demo: ", what, " failed");
  exit(1);
}

static const char *port_text(unsigned port, char out[8]) {
  char tmp[8];
  int n = 0;
  do {
    tmp[n++] = (char)('0' + port % 10);
    port /= 10;
  } while (port != 0);
  for (int i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
  out[n] = '\0';
  return out;
}

// The text between open and close in s (s has length len), copied into out
static int between(const char *s, size_t len, const char *open, const char *close, char *out, size_t out_size) {
  size_t ol = strlen(open), cl = strlen(close);
  for (size_t i = 0; i + ol <= len; i++) {
    if (memcmp(s + i, open, ol) != 0) continue;
    for (size_t j = i + ol; j + cl <= len; j++) {
      if (memcmp(s + j, close, cl) != 0) continue;
      size_t n = j - (i + ol);
      if (n >= out_size) n = out_size - 1;
      memcpy(out, s + i + ol, n);
      out[n] = '\0';
      return 1;
    }
  }
  return 0;
}

static struct sockaddr_in inet(uint32_t addr, uint16_t port) {
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(addr);
  sa.sin_port = htons(port);
  return sa;
}

static void client(int ready) {
  int one = 1;
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) die("client socket");
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in lan = inet(INADDR_ANY, LAN_PORT);
  if (bind(fd, SA(lan), sizeof(lan)) != 0) die("client bind");
  struct ip_mreq mreq;
  mreq.imr_multiaddr.s_addr = htonl(GROUP);
  mreq.imr_interface.s_addr = htonl(INADDR_ANY);
  if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) != 0) die("IP_ADD_MEMBERSHIP");
  if (write(ready, "r", 1) != 1) die("ready");

  // 1. LAN discovery: wait for the announcement
  char buf[256], motd[64], port[8];
  struct sockaddr_in server;
  socklen_t server_len = sizeof(server);
  ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, SA(server), &server_len);
  if (n < 0) die("client recvfrom");
  if (!between(buf, (size_t)n, "[MOTD]", "[/MOTD]", motd, sizeof(motd)) ||
      !between(buf, (size_t)n, "[AD]", "[/AD]", port, sizeof(port)))
    die("parse announcement");
  say("client: found LAN world \"", motd, "\"");
  say("client: its game port is ", port, "");

  // 2. Send a chat message back to the address the announcement came from
  const char *chat = "<Steve> hello!";
  say("client: sending chat: ", chat, "");
  if (sendto(fd, chat, strlen(chat), 0, SA(server), server_len) != (ssize_t)strlen(chat)) die("client sendto");

  // 3. The server's answer
  n = recv(fd, buf, sizeof(buf) - 1, 0);
  if (n < 0) die("client recv");
  buf[n] = '\0';
  say("client: server replied: ", buf, "");
  close(fd);
}

static void server(int ready) {
  char c;
  if (read(ready, &c, 1) != 1) die("wait for client");

  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) die("server socket");
  struct sockaddr_in me = inet(INADDR_ANY, GAME_PORT);
  if (bind(fd, SA(me), sizeof(me)) != 0) die("server bind");

  // 1. Open to LAN: announce the world to the group
  const char *ad = "[MOTD]Priscilla's World[/MOTD][AD]25565[/AD]";
  struct sockaddr_in group = inet(GROUP, LAN_PORT);
  say("server: open to LAN, announcing to 224.0.2.60:4445", NULL, NULL);
  if (sendto(fd, ad, strlen(ad), 0, SA(group), sizeof(group)) != (ssize_t)strlen(ad)) die("server sendto");

  // 2. A player's chat message arrives
  char buf[256], port[8];
  struct sockaddr_in player;
  socklen_t player_len = sizeof(player);
  ssize_t n = recvfrom(fd, buf, sizeof(buf) - 1, 0, SA(player), &player_len);
  if (n < 0) die("server recvfrom");
  buf[n] = '\0';
  say("server: chat from port ", port_text(ntohs(player.sin_port), port), ":");
  say("server:   ", buf, "");

  // 3. Answer it
  const char *reply = "Welcome to Priscilla's World, Steve!";
  if (sendto(fd, reply, strlen(reply), 0, SA(player), player_len) != (ssize_t)strlen(reply)) die("server reply");
  close(fd);
}

int main(void) {
  int sv[2];
  // creating a socket pair for inter-process communication
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) die("socketpair");
  pid_t pid = fork();
  if (pid < 0) die("fork");
  if (pid == 0) {
    close(sv[0]);
    client(sv[1]); // create the client in the child process
    exit(0);
  }
  close(sv[1]);
  server(sv[0]); // creates the parent process as the server
  int status = 0;
  if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) die("client");
  say("demo: done", NULL, NULL);
  return 0;
}

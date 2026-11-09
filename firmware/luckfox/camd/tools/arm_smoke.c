/* Toolchain smoke test, run on the board: proves a static ARMv7 hard-float binary
 * starts, has a working monotonic clock, and can talk to rkipc's RTSP server. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

int main(void) {
    struct utsname u;
    uname(&u);
    printf("uname: %s %s %s\n", u.sysname, u.release, u.machine);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    printf("monotonic: %ld s\n", (long)ts.tv_sec);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(554) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { perror("connect 127.0.0.1:554"); return 1; }
    const char req[] = "OPTIONS rtsp://127.0.0.1/live/0 RTSP/1.0\r\nCSeq: 1\r\n\r\n";
    if (write(fd, req, sizeof req - 1) != (ssize_t)(sizeof req - 1)) { perror("write"); return 1; }
    char buf[512];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    if (n <= 0) { perror("read"); return 1; }
    buf[n] = '\0';
    printf("rkipc says:\n%s", buf);
    close(fd);
    return strncmp(buf, "RTSP/1.0 200", 12) == 0 ? 0 : 1;
}

// Temporary okphotos-native stand-in binary for launcher-only tests; never built into real apps.
#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static volatile sig_atomic_t stop;
static void terminate(int signum) { (void)signum; stop = 1; }

int main(int argc, char **argv) {
    const char *port_str = NULL;
    const char *state_dir = NULL;
    const char *base = strrchr(argv[0], '/');
    base = base ? base + 1 : argv[0];
    if (strcmp(base, "okphotos-native") != 0) return 2;
    int has_mac_app = 0;
    int cap_fd = -1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) {
            port_str = argv[++i];
        } else if (!strcmp(argv[i], "--state") && i + 1 < argc) {
            state_dir = argv[++i];
        } else if (!strcmp(argv[i], "--cache") && i + 1 < argc) {
            i++;
        } else if (!strcmp(argv[i], "--okdisk-mac-app")) {
            has_mac_app = 1;
        } else if (!strcmp(argv[i], "--okdisk-roots-cap-fd") && i + 1 < argc) {
            cap_fd = atoi(argv[++i]);
        } else {
            return 2;
        }
    }
    if (!has_mac_app || cap_fd < 0) return 2;
    {
        char capbuf[80];
        ssize_t n = read(cap_fd, capbuf, sizeof(capbuf));
        close(cap_fd);
        if (n < 64) return 2;
    }
    if (!port_str || !state_dir) return 2;
    if (mkdir(state_dir, 0700) && errno != EEXIST) return 2;
    struct sigaction act = {0};
    act.sa_handler = terminate;
    sigemptyset(&act.sa_mask);
    sigaction(SIGTERM, &act, NULL);
    signal(SIGPIPE, SIG_IGN);
    int fd = socket(AF_INET, SOCK_STREAM, 0), on = 1;
    struct sockaddr_in addr = { .sin_len = sizeof(addr), .sin_family = AF_INET,
        .sin_port = htons((unsigned short)atoi(port_str)), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) || listen(fd, 4)) return 1;
    while (!stop) {
        int client = accept(fd, NULL, NULL);
        if (client < 0) continue;
        char request[512];
        ssize_t n = read(client, request, sizeof(request) - 1);
        if (n > 0) {
            request[n] = '\0';
            if (strncmp(request, "GET /api/status ", 16) == 0) {
                char body[256], reply[512];
                int blen = snprintf(body, sizeof(body), "{\"app\":\"okphotos\",\"helper\":\"%s\",\"pid\":%ld}", base, (long)getpid());
                int rlen = snprintf(reply, sizeof(reply),
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s",
                    blen, body);
                if (rlen > 0) (void)write(client, reply, (size_t)rlen);
            } else {
                const char reply[] = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                (void)write(client, reply, sizeof(reply) - 1);
            }
        }
        close(client);
    }
    close(fd);
    return 0;
}

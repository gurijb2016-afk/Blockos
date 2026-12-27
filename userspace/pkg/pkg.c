/* pkg: minimal BlockOS package fetcher.
 *
 *   pkg get <ipv4> <port> <path> <dest>
 *
 * Opens a TCP connection to <ipv4>:<port> (the net stack's TCP sockets),
 * sends an HTTP/1.0 GET for <path>, requires a "200" status, and writes the
 * response body to <dest>. Exit status 0 on success, 1 on any failure.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define HDR_MAX 4096
#define RECV_RETRIES 200000

static int recv_some(int fd, char *buf, size_t cap) {
    for (int i = 0; i < RECV_RETRIES; i++) {
        ssize_t n = recv(fd, buf, cap, 0);
        if (n >= 0) return (int)n;          /* 0 == peer closed */
        if (errno != EAGAIN) return -1;
    }
    return -1;
}

static int send_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, 0);
        if (n < 0) {
            if (errno == EAGAIN) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int cmd_get(const char *ip, const char *port_s, const char *path, const char *dest) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)atoi(port_s));
    if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1) {
        fprintf(stderr, "pkg: bad address %s\n", ip);
        return 1;
    }

    /* dest "-" streams the body to stdout instead of a file. */
    int to_stdout = strcmp(dest, "-") == 0;
    int out = to_stdout ? 1 : open(dest, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        fprintf(stderr, "pkg: cannot open %s (errno %d)\n", dest, errno);
        return 1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { fprintf(stderr, "pkg: socket failed (errno %d)\n", errno); close(out); return 1; }
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        fprintf(stderr, "pkg: connect %s:%s failed (errno %d)\n", ip, port_s, errno);
        close(fd);
        close(out);
        return 1;
    }

    char req[512];
    int rl = snprintf(req, sizeof req,
                      "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: pkg/1\r\n\r\n", path, ip);
    if (rl <= 0 || (size_t)rl >= sizeof req || send_all(fd, req, (size_t)rl) != 0) {
        fprintf(stderr, "pkg: send failed\n");
        close(fd);
        return 1;
    }

    /* Collect the header block, check the status line, then stream the body. */
    char hdr[HDR_MAX];
    size_t hlen = 0;
    int have_end = 0;
    size_t body_total = 0;
    static char chunk[2048];

    for (;;) {
        int n = recv_some(fd, chunk, sizeof chunk);
        if (n < 0) { fprintf(stderr, "pkg: receive failed\n"); goto fail; }
        if (n == 0) break;
        const char *p = chunk;
        size_t left = (size_t)n;
        if (!have_end) {
            while (left && hlen < HDR_MAX - 1) {
                hdr[hlen++] = *p++;
                left--;
                if (hlen >= 4 && memcmp(hdr + hlen - 4, "\r\n\r\n", 4) == 0) {
                    have_end = 1;
                    break;
                }
            }
            if (!have_end) {
                if (hlen >= HDR_MAX - 1) { fprintf(stderr, "pkg: header too large\n"); goto fail; }
                continue;
            }
            hdr[hlen] = 0;
            if (strncmp(hdr, "HTTP/1.", 7) != 0 || hdr[8] != ' ' ||
                strncmp(hdr + 9, "200", 3) != 0) {
                fprintf(stderr, "pkg: server returned: %.*s\n", 40, hdr);
                goto fail;
            }
        }
        if (left) {
            ssize_t w = write(out, p, left);
            if (w != (ssize_t)left) { fprintf(stderr, "pkg: write failed (got %d, errno %d)\n", (int)w, errno); goto fail; }
            body_total += left;
        }
    }

    if (!have_end) { fprintf(stderr, "pkg: incomplete response\n"); goto fail; }
    if (!to_stdout) close(out);
    close(fd);
    if (!to_stdout) printf("pkg: installed %s (%u bytes)\n", dest, (unsigned)body_total);
    return 0;

fail:
    if (!to_stdout) close(out);
    close(fd);
    return 1;
}

/* fetch <http://ipv4[:port]/path> <dest>: URL form used by pacman's XferCommand. */
static int cmd_fetch(const char *url, const char *dest) {
    static char ip[32], port[8], path[512];
    const char *p;
    if (strncmp(url, "http://", 7) != 0) {
        fprintf(stderr, "pkg: only http:// URLs are supported\n");
        return 1;
    }
    p = url + 7;
    size_t i = 0;
    while (*p && *p != ':' && *p != '/' && i < sizeof ip - 1) ip[i++] = *p++;
    ip[i] = 0;
    strcpy(port, "80");
    if (*p == ':') {
        p++;
        size_t j = 0;
        while (*p && *p != '/' && j < sizeof port - 1) port[j++] = *p++;
        port[j] = 0;
    }
    if (*p != '/' || strlen(p) >= sizeof path) {
        fprintf(stderr, "pkg: bad URL path\n");
        return 1;
    }
    strcpy(path, p);
    return cmd_get(ip, port, path, dest);
}

int main(int argc, char **argv) {
    if (argc == 6 && strcmp(argv[1], "get") == 0)
        return cmd_get(argv[2], argv[3], argv[4], argv[5]);
    if (argc == 4 && strcmp(argv[1], "fetch") == 0)
        return cmd_fetch(argv[2], argv[3]);
    fprintf(stderr, "usage: pkg get <ipv4> <port> <path> <dest>\n       pkg fetch <http-url> <dest>\n");
    return 1;
}

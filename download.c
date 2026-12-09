#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>

#define FTP_PORT 21
#define MAX 512

typedef struct {
    char user[MAX], pass[MAX], host[MAX], path[MAX], file[MAX], ip[64];
    int port;
} URL;

static int cfd = -1, dfd = -1;
static FILE *out = NULL;
static char outname[MAX];

// Reports the failing phase, cleans up, removes any partial file
static void fail(const char *phase) {
    fprintf(stderr, "Failed at: %s\n", phase);
    if (out) { fclose(out); remove(outname); }
    if (dfd >= 0) close(dfd);
    if (cfd >= 0) close(cfd);
    exit(1);
}

static int copy(char *dst, const char *src, size_t len) {
    if (len >= MAX) return -1;
    memcpy(dst, src, len);
    dst[len] = 0;
    return 0;
}

// ftp://[user[:pass]@]host[:port]/path
int parse_url(const char *in, URL *u) {
    if (strncmp(in, "ftp://", 6)) return -1;
    const char *p = in + 6, *slash = strchr(p, '/');
    if (!slash) return -1;

    strcpy(u->user, "anonymous");
    strcpy(u->pass, "anonymous");
    u->port = FTP_PORT;

    const char *at = memchr(p, '@', slash - p);
    if (at) {
        const char *c = memchr(p, ':', at - p);
        if (copy(u->user, p, (c ? c : at) - p)) return -1;
        if (c) { if (copy(u->pass, c + 1, at - c - 1)) return -1; }
        else u->pass[0] = 0;
        if (!*u->user) strcpy(u->user, "anonymous");
        p = at + 1;
    }

    const char *colon = memchr(p, ':', slash - p);
    if (copy(u->host, p, (colon ? colon : slash) - p)) return -1;
    if (colon) {
        u->port = atoi(colon + 1);
        if (u->port <= 0 || u->port > 65535) return -1;
    }

    if (strlen(slash + 1) >= MAX) return -1;
    strcpy(u->path, slash + 1);
    const char *name = strrchr(u->path, '/');
    strcpy(u->file, name ? name + 1 : u->path);
    if (!*u->host || !*u->file) return -1;

    // getip.c logic
    struct hostent *h = gethostbyname(u->host);
    if (!h) { herror("gethostbyname"); return -1; }
    strcpy(u->ip, inet_ntoa(*(struct in_addr *)h->h_addr));
    return 0;
}

// clientTCP.c logic
int connect_to(const char *ip, int port) {
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = inet_addr(ip);
    addr.sin_port = htons(port);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return -1; }
    struct timeval tv = {10, 0};  // receive timeout: 10 s
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("connect");
        close(fd);
        return -1;
    }
    return fd;
}

// Reads lines until the final one: "xyz " or "xyz\r\n" (3 digits)
int read_reply(FILE *ctrl, char *line) {
    do {
        if (!fgets(line, MAX, ctrl)) return -1;
        printf("< %s", line);
    } while (!(isdigit(line[0]) && isdigit(line[1]) && isdigit(line[2]) &&
               (line[3] == ' ' || line[3] == '\r' || line[3] == '\n')));
    return atoi(line);
}

int cmd(FILE *ctrl, char *reply, const char *c, const char *arg) {
    int n = arg ? dprintf(cfd, "%s %s\r\n", c, arg) : dprintf(cfd, "%s\r\n", c);
    if (n < 0) return -1;
    printf("> %s %s\n", c, arg ? arg : "");
    return read_reply(ctrl, reply);
}

int main(int argc, char **argv) {
    URL u;
    char r[MAX];
    if (argc != 2 || parse_url(argv[1], &u)) {
        fprintf(stderr, "Usage: %s ftp://[user[:pass]@]host[:port]/path\n", argv[0]);
        return 1;
    }
    printf("Host: %s (%s:%d)  File: %s\n", u.host, u.ip, u.port, u.path);

    // 1. Control connection
    cfd = connect_to(u.ip, u.port);
    if (cfd < 0) fail("control connection");
    FILE *ctrl = fdopen(cfd, "r");
    if (!ctrl) fail("control stream");
    if (read_reply(ctrl, r) != 220) fail("welcome");

    // 2. Login
    int code = cmd(ctrl, r, "USER", u.user);
    if (code == 331) code = cmd(ctrl, r, "PASS", u.pass);
    if (code != 230) fail("login");

    // 3. Binary + passive
    if (cmd(ctrl, r, "TYPE", "I") != 200) fail("binary mode");
    if (cmd(ctrl, r, "PASV", NULL) != 227) fail("passive");

    int a[4], p[2];
    char *s = strchr(r, '(');
    if (!s || sscanf(s, "(%d,%d,%d,%d,%d,%d)",
                     &a[0], &a[1], &a[2], &a[3], &p[0], &p[1]) != 6)
        fail("parsing PASV reply");
    char dip[32];
    snprintf(dip, sizeof dip, "%d.%d.%d.%d", a[0], a[1], a[2], a[3]);

    // 4. Data connection
    dfd = connect_to(dip, p[0] * 256 + p[1]);
    if (dfd < 0) fail("data connection");

    // 5. Retrieve
    code = cmd(ctrl, r, "RETR", u.path);
    if (code != 150 && code != 125) fail("RETR");

    strcpy(outname, u.file);
    out = fopen(outname, "wb");
    if (!out) { perror("fopen"); fail("creating local file"); }
    char buf[4096];
    ssize_t n;
    while ((n = read(dfd, buf, sizeof buf)) > 0)
        if (fwrite(buf, 1, n, out) != (size_t)n) fail("writing file");
    if (n < 0) fail("reading data");
    if (fclose(out)) { out = NULL; fail("closing file"); }
    out = NULL;
    close(dfd);
    dfd = -1;

    if (read_reply(ctrl, r) != 226) { remove(outname); fail("transfer"); }

    // 6. Quit
    cmd(ctrl, r, "QUIT", NULL);
    fclose(ctrl);
    printf("Saved '%s'\n", u.file);
    return 0;
}

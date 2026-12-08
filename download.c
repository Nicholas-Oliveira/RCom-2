#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/socket.h>

#define FTP_PORT 21
#define MAX 512

typedef struct {
    char user[MAX], pass[MAX], host[MAX], path[MAX], file[MAX], ip[64];
} URL;

static void fail(const char *phase) {
    fprintf(stderr, "Failed at: %s\n", phase);
    exit(1);
}

// ftp://[user:pass@]host/path  (getip.c logic at the end)
int parse_url(const char *in, URL *u) {
    if (strncmp(in, "ftp://", 6)) return -1;
    const char *p = in + 6, *slash = strchr(p, '/');
    if (!slash) return -1;

    strcpy(u->user, "anonymous");
    strcpy(u->pass, "anonymous");
    const char *at = memchr(p, '@', slash - p);
    if (at) {
        const char *colon = memchr(p, ':', at - p);
        if (!colon) return -1;
        snprintf(u->user, MAX, "%.*s", (int)(colon - p), p);
        snprintf(u->pass, MAX, "%.*s", (int)(at - colon - 1), colon + 1);
        p = at + 1;
    }
    snprintf(u->host, MAX, "%.*s", (int)(slash - p), p);
    snprintf(u->path, MAX, "%s", slash + 1);
    const char *name = strrchr(u->path, '/');
    snprintf(u->file, MAX, "%s", name ? name + 1 : u->path);
    if (!*u->host || !*u->file) return -1;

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
    if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("connect");
        return -1;
    }
    return fd;
}

// Reads lines until the final one: "xyz <text>" (code + space)
int read_reply(FILE *ctrl, char *line) {
    do {
        if (!fgets(line, MAX, ctrl)) return -1;
        printf("< %s", line);
    } while (!(strlen(line) > 3 && isdigit(line[0]) && line[3] == ' '));
    return atoi(line);
}

int cmd(int fd, FILE *ctrl, char *reply, const char *c, const char *arg) {
    if (arg) dprintf(fd, "%s %s\r\n", c, arg);
    else     dprintf(fd, "%s\r\n", c);
    printf("> %s %s\n", c, arg ? arg : "");
    return read_reply(ctrl, reply);
}

int main(int argc, char **argv) {
    URL u;
    char r[MAX];
    if (argc != 2 || parse_url(argv[1], &u)) {
        fprintf(stderr, "Usage: %s ftp://[user:pass@]host/path\n", argv[0]);
        return 1;
    }
    printf("Host: %s (%s)  File: %s\n", u.host, u.ip, u.path);

    // 1. Control connection
    int cfd = connect_to(u.ip, FTP_PORT);
    if (cfd < 0) fail("control connection");
    FILE *ctrl = fdopen(cfd, "r");
    if (read_reply(ctrl, r) != 220) fail("welcome");

    // 2. Login
    int code = cmd(cfd, ctrl, r, "USER", u.user);
    if (code == 331) code = cmd(cfd, ctrl, r, "PASS", u.pass);
    if (code != 230) fail("login");

    // 3. Binary + passive
    if (cmd(cfd, ctrl, r, "TYPE", "I") != 200) fail("binary mode");
    if (cmd(cfd, ctrl, r, "PASV", NULL) != 227) fail("passive");

    int a[4], p[2];
    char *s = strchr(r, '(');
    if (!s || sscanf(s, "(%d,%d,%d,%d,%d,%d)",
                     &a[0], &a[1], &a[2], &a[3], &p[0], &p[1]) != 6)
        fail("parsing PASV reply");
    char dip[32];
    snprintf(dip, sizeof dip, "%d.%d.%d.%d", a[0], a[1], a[2], a[3]);

    // 4. Data connection
    int dfd = connect_to(dip, p[0] * 256 + p[1]);
    if (dfd < 0) fail("data connection");

    // 5. Retrieve
    code = cmd(cfd, ctrl, r, "RETR", u.path);
    if (code != 150 && code != 125) fail("RETR");

    FILE *out = fopen(u.file, "wb");
    if (!out) fail("creating local file");
    char buf[4096];
    ssize_t n;
    while ((n = read(dfd, buf, sizeof buf)) > 0)
        fwrite(buf, 1, n, out);
    fclose(out);
    close(dfd);

    if (read_reply(ctrl, r) != 226) fail("transfer");

    // 6. Quit
    cmd(cfd, ctrl, r, "QUIT", NULL);
    fclose(ctrl);
    printf("Saved '%s'\n", u.file);
    return 0;
}

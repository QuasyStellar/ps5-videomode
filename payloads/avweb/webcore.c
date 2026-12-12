/* avweb webcore: tiny web UI for avseld (127.0.0.1:9094) on HTTP 0.0.0.0:9096. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define PORT        9096
#define AVSELD_IP   "127.0.0.1"
#define AVSELD_PORT 9094
#define MAX_LINE    2048
#define MAX_RESP    8192

static int g_log = -1;
static int g_srv = -1;
static volatile sig_atomic_t g_stop;
static const char *g_log_path;

/* page.c: locale-aware page, rendered once at startup (no per-request alloc). */
void avweb_page_init(void);
const char *avweb_page(size_t *len);
const char *avweb_lang_code(void);

static void wlog(const char *fmt, ...) {
    char b[1024];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof b) n = (int)sizeof b - 1;
    if (g_log >= 0) (void)write(g_log, b, (size_t)n);
}

static int send_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static void http_reply(int fd, const char *ctype, const char *body, size_t blen) {
    char hdr[256];
    int n = snprintf(hdr, sizeof hdr,
        "HTTP/1.0 200 OK\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
        ctype, blen);
    if (n <= 0) return;
    (void)send_all(fd, hdr, (size_t)n);
    (void)send_all(fd, body, blen);
}

static void http_text(int fd, const char *body) {
    http_reply(fd, "text/plain; charset=utf-8", body, strlen(body));
}

static int read_line(int fd, char *buf, int cap) {
    int n = 0;
    while (n < cap - 1) {
        char c;
        ssize_t r = read(fd, &c, 1);
        if (r <= 0) break;
        if (c == '\n') break;
        buf[n++] = c;
    }
    if (n > 0 && buf[n - 1] == '\r') n--;
    buf[n] = '\0';
    return n;
}

/* Minimal decode: '+' -> space, %20 -> space (and other %HH). */
static void url_decode_min(char *s) {
    char *o = s;
    for (char *p = s; *p; p++) {
        if (*p == '+') { *o++ = ' '; }
        else if (*p == '%' && p[1] && p[2]) {
            int hi = p[1], lo = p[2], v = -1, vv = -1;
            if (hi >= '0' && hi <= '9') v = hi - '0';
            else if (hi >= 'A' && hi <= 'F') v = hi - 'A' + 10;
            else if (hi >= 'a' && hi <= 'f') v = hi - 'a' + 10;
            if (lo >= '0' && lo <= '9') vv = lo - '0';
            else if (lo >= 'A' && lo <= 'F') vv = lo - 'A' + 10;
            else if (lo >= 'a' && lo <= 'f') vv = lo - 'a' + 10;
            if (v >= 0 && vv >= 0) { *o++ = (char)((v << 4) | vv); p += 2; }
            else { *o++ = *p; }
        } else { *o++ = *p; }
    }
    *o = '\0';
}

static int proxy_cmd(const char *cmd, char *out, size_t cap) {
    int fd;
    struct sockaddr_in sa;
    struct timeval tv;
    char msg[MAX_LINE];
    size_t off = 0;
    int n;

    out[0] = '\0';
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        snprintf(out, cap, "ERR connect: socket errno=%d\n", errno);
        return -1;
    }
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(AVSELD_PORT);
    if (inet_pton(AF_INET, AVSELD_IP, &sa.sin_addr) != 1) {
        close(fd);
        snprintf(out, cap, "ERR inet_pton\n");
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        snprintf(out, cap, "ERR connect: errno=%d\n", errno);
        close(fd);
        return -1;
    }
    n = snprintf(msg, sizeof msg, "%s\n", cmd);
    if (n <= 0 || send_all(fd, msg, (size_t)n) != 0) {
        close(fd);
        snprintf(out, cap, "ERR send\n");
        return -1;
    }
    /* Read until close/timeout. First read waits up to SO_RCVTIMEO; after data
     * arrives, drain briefly for multi-line replies then return. */
    for (;;) {
        ssize_t r = read(fd, out + off, cap - 1 - off);
        if (r <= 0) break;
        off += (size_t)r;
        if (off >= cap - 1) break;
        {
            struct pollfd pfd = { fd, POLLIN, 0 };
            if (poll(&pfd, 1, 150) <= 0) break;
        }
    }
    out[off] = '\0';
    close(fd);
    if (off == 0) snprintf(out, cap, "ERR empty response\n");
    return 0;
}

/* The page needs these; nothing else is exposed (quit, regs, entry stay local). */
static int cmd_allowed(const char *c) {
    if (!c || !*c) return 0;
    if (strpbrk(c, "\r\n")) return 0;   /* no command injection via %0A */
    if (!strcmp(c, "list") || !strcmp(c, "status") || !strcmp(c, "keep")) return 1;
    if (!strncmp(c, "apply ", 6) && c[6]) return 1;
    if (!strncmp(c, "autoload", 8)) return 1;
    return 0;
}

static void handle_client(int cfd) {
    char line[MAX_LINE];
    char path[MAX_LINE];
    char resp[MAX_RESP];
    const char *cmd = NULL;
    char cmdbuf[MAX_LINE];
    char *sp;

    if (read_line(cfd, line, sizeof line) <= 0) { close(cfd); return; }
    wlog("REQ: %s\n", line);

    /* Parse: GET <path> HTTP/... */
    if (strncmp(line, "GET ", 4) != 0) {
        http_text(cfd, "ERR method\n");
        close(cfd);
        return;
    }
    snprintf(path, sizeof path, "%s", line + 4);
    sp = strchr(path, ' ');
    if (sp) *sp = '\0';

    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        size_t plen = 0;
        const char *page = avweb_page(&plen);

        http_reply(cfd, "text/html; charset=utf-8", page, plen);
        close(cfd);
        return;
    }

    if (strcmp(path, "/api/status") == 0) {
        cmd = "status";
    } else if (strncmp(path, "/api?cmd=", 9) == 0) {
        snprintf(cmdbuf, sizeof cmdbuf, "%s", path + 9);
        url_decode_min(cmdbuf);
        cmd = cmdbuf;
    } else if (strncmp(path, "/api?", 5) == 0) {
        /* tolerate /api?foo=...&cmd=... minimally by looking for cmd= */
        const char *p = strstr(path, "cmd=");
        if (p) {
            const char *v = p + 4;
            size_t i = 0;
            while (v[i] && v[i] != '&' && i + 1 < sizeof cmdbuf) { cmdbuf[i] = v[i]; i++; }
            cmdbuf[i] = '\0';
            url_decode_min(cmdbuf);
            cmd = cmdbuf;
        }
    }

    if (cmd && *cmd) {
        if (!cmd_allowed(cmd)) {
            http_text(cfd, "ERR E_ARG\n");
            close(cfd);
            return;
        }
        wlog("CMD: %s\n", cmd);
        proxy_cmd(cmd, resp, sizeof resp);
        http_text(cfd, resp);
    } else {
        http_text(cfd, "ERR not found\n");
    }
    close(cfd);
}

static void *client_thread(void *p) {
    int fd = (int)(long)p;
    handle_client(fd);
    return 0;
}

static void on_term(int sig) {
    (void)sig;
    g_stop = 1;
}

static void install_signals(void) {
    struct sigaction sa_term;
    signal(SIGPIPE, SIG_IGN);
    memset(&sa_term, 0, sizeof sa_term);
    sa_term.sa_handler = on_term;
    sigemptyset(&sa_term.sa_mask);
    (void)sigaction(SIGTERM, &sa_term, 0);
    (void)sigaction(SIGINT, &sa_term, 0);
}

static int avweb_serve_loop(void) {
    struct sockaddr_in sa;
    int one = 1;

    g_log = open(g_log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (g_log < 0) return 1;

    avweb_page_init();
    wlog("avweb: start pid=%d lang=%s\n", (int)getpid(), avweb_lang_code());

    g_srv = socket(AF_INET, SOCK_STREAM, 0);
    if (g_srv < 0) { wlog("ERR socket\n"); return 1; }
    (void)setsockopt(g_srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port = htons(PORT);
    if (bind(g_srv, (struct sockaddr *)&sa, sizeof sa) != 0) {
        wlog("ERR bind errno=%d\n", errno);
        close(g_srv); g_srv = -1;
        return 1;
    }
    if (listen(g_srv, 16) != 0) {
        wlog("ERR listen errno=%d\n", errno);
        close(g_srv); g_srv = -1;
        return 1;
    }

    wlog("avweb: listen %d\n", PORT);

    while (!g_stop) {
        int c = accept(g_srv, 0, 0);
        if (c < 0) {
            if (errno == EINTR) continue;
            wlog("accept err=%d\n", errno);
            break;
        }
        wlog("accept fd=%d\n", c);
        {
            struct timeval tv = { 5, 0 };
            pthread_t th;

            (void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            if (pthread_create(&th, 0, client_thread, (void *)(long)c) == 0)
                pthread_detach(th);
            else {
                wlog("thread err\n");
                close(c);
            }
        }
    }

    if (g_srv >= 0) { close(g_srv); g_srv = -1; }
    if (g_log >= 0) { close(g_log); g_log = -1; }
    return 0;
}

int avweb_serve(const char *log_path) {
    g_log_path = log_path;
    install_signals();
    return avweb_serve_loop();
}

static void *serve_thread(void *arg) {
    (void)arg;
    signal(SIGPIPE, SIG_IGN);
    avweb_serve_loop();
    return 0;
}

int avweb_start(const char *log_path) {
    pthread_t th;
    g_log_path = log_path;
    signal(SIGPIPE, SIG_IGN);
    if (pthread_create(&th, 0, serve_thread, 0) != 0) return -1;
    pthread_detach(th);
    return 0;
}

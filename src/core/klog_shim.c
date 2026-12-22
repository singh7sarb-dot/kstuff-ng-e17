/* Diagnostic shim v4: klog_printf -> stdout AND per-line TCP to PC:9022.
 * Per-line connect/close makes every line fully ACKed before the next,
 * so kernel-panic loss window shrinks to at most the in-flight line. */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <netinet/in.h>

static int diag_fd = -2;
static int shim_init_done = 0;
static int bulk_fd = -2;
static struct sockaddr_in bulk_dst;

int klog_bulk_write(const void* buf, size_t len)
{
    if(bulk_fd == -2) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        if(getpeername(1, (struct sockaddr*)&peer, &plen) < 0)
            return -1;
        int s = socket(AF_INET, SOCK_STREAM, 0);
        if(s < 0)
            return -1;
        int fl = fcntl(s, F_GETFL, 0);
        fcntl(s, F_SETFL, fl | O_NONBLOCK);
        memset(&bulk_dst, 0, sizeof(bulk_dst));
        bulk_dst.sin_family = AF_INET;
        bulk_dst.sin_port = htons(9023);
        bulk_dst.sin_addr = peer.sin_addr;
        int r = connect(s, (struct sockaddr*)&bulk_dst, sizeof(bulk_dst));
        if(r < 0) {
            struct pollfd p = { .fd = s, .events = POLLOUT };
            if(poll(&p, 1, 3000) <= 0) { close(s); return -1; }
            int err = 0; socklen_t el = sizeof(err);
            getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el);
            if(err) { close(s); return -1; }
        }
        fcntl(s, F_SETFL, fl);
        bulk_fd = s;
    }
    size_t off = 0;
    while(off < len) {
        ssize_t w = write(bulk_fd, (const char*)buf + off, len - off);
        if(w <= 0) { close(bulk_fd); bulk_fd = -2; return -1; }
        off += w;
    }
    return (int)len;
}

static int diag_connect(void)
{
    struct sockaddr_in peer;
    socklen_t len = sizeof(peer);
    if(getpeername(1, (struct sockaddr*)&peer, &len) < 0)
        return -1;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if(s < 0)
        return -1;
    int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, fl | O_NONBLOCK);
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(9022);
    dst.sin_addr = peer.sin_addr;
    int r = connect(s, (struct sockaddr*)&dst, sizeof(dst));
    if(r < 0) {
        struct pollfd p = { .fd = s, .events = POLLOUT };
        if(poll(&p, 1, 2000) <= 0) { close(s); return -1; }
        int err = 0; socklen_t el = sizeof(err);
        getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el);
        if(err) { close(s); return -1; }
    }
    fcntl(s, F_SETFL, fl);
    return s;
}

int klog_printf(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if(r < 0)
        return r;
    if(!shim_init_done) {
        shim_init_done = 1;
        /* loader may close fd1 mid-run (EOF after handoff); a write to the dead
         * socket then raises SIGPIPE and silently kills the payload. Ignore it.
         * Also make fd1/fd2 NON-BLOCKING so a full/dead stdout can never wedge
         * fwrite() — all diag output then flows via the 9022/9023 channels. */
        signal(SIGPIPE, SIG_IGN);
        int fl1 = fcntl(1, F_GETFL);
        if(fl1 >= 0)
            fcntl(1, F_SETFL, fl1 | O_NONBLOCK);
        int fl2 = fcntl(2, F_GETFL);
        if(fl2 >= 0)
            fcntl(2, F_SETFL, fl2 | O_NONBLOCK);
        ssize_t w = write(1, "KSTUFF_DIAG_ALIVE\n", 17);
        (void)w;
    }
    if(r > (int)sizeof(buf) - 1)
        r = (int)sizeof(buf) - 1;
    fwrite(buf, 1, r, stdout);
    fflush(stdout);
    if(r > 0)
        klog_bulk_write(buf, r);
    if(diag_fd == -2) {
        diag_fd = diag_connect();
        if(diag_fd < 0)
            diag_fd = -1;
    }
    if(diag_fd >= 0) {
        ssize_t w = write(diag_fd, buf, r);
        if(w != r) {
            close(diag_fd);
            diag_fd = -1;
        }
    }
    return r;
}
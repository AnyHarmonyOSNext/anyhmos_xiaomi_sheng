// Fast negative responder for Huawei iTrustee CA daemon abstract socket (@tc_ns_socket).
// Adapted from Hm2Cix (https://github.com/ljlVink/Hm2Cix).
//
// SM8850 has no /dev/tc_ns_client, so HMOS teecd is disabled and nothing listens on
// @tc_ns_socket. Without a listener, libteec_vendor retries connect() 50x200ms (~10s)
// on every TEEC_InitializeContext call. Accepting and closing with EOF causes clients
// to fail fast with TEEC_ERROR_GENERIC without stalling boot.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <unistd.h>

static const char kName[] = "tc_ns_socket";

static void label_binder_nodes(void)
{
    static const struct {
        const char *path;
        const char *ctx;
    } nodes[] = {
        {"/dev/hmos_binder", "u:object_r:dev_binder_file:s0"},
        {"/dev/hmos_hwbinder", "u:object_r:dev_hwbinder_file:s0"},
        {"/dev/hmos_vndbinder", "u:object_r:dev_vndbinder_file:s0"},
    };
    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
        (void)setxattr(nodes[i].path, "security.selinux", nodes[i].ctx,
                       strlen(nodes[i].ctx) + 1, 0);
    }
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    label_binder_nodes();
    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) {
        perror("tee_unavailable: socket");
        return 1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path + 1, kName, sizeof(kName) - 1);
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + sizeof(kName) - 1);
    if (bind(srv, (struct sockaddr *)&addr, len) < 0 || listen(srv, 64) < 0) {
        perror("tee_unavailable: bind/listen");
        return 1;
    }
    fprintf(stderr, "tee_unavailable: answering @%s with EOF\n", kName);
    const struct timeval timeout = {1, 0};
    char buf[4112];
    for (;;) {
        int c = accept4(srv, NULL, NULL, SOCK_CLOEXEC);
        if (c < 0) {
            if (errno != EINTR && errno != ECONNABORTED) {
                usleep(10000);
            }
            continue;
        }
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        size_t got = 0;
        while (got < sizeof(buf)) {
            ssize_t n = read(c, buf + got, sizeof(buf) - got);
            if (n > 0) {
                got += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        close(c);
    }
}

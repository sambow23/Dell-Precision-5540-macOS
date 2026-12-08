/*
 * pam_goodix.c
 *
 * OpenPAM authentication module for macOS sudo/su using the Goodix HTK32
 * fingerprint daemon (goodix_daemon).
 *
 * Connects to the root-only Unix domain socket /var/run/goodix_pam.sock
 * (mode 0600, owned by root:wheel), sends "AUTH <user>\n", and waits for
 * "OK\n", "RETRY\n", "FAIL\n", or "BUSY\n".
 *
 * Fails open with PAM_IGNORE on SSH sessions, non-TTY stdin (e.g. sudo -S),
 * daemon unavailable, Ctrl-C, timeout, or rejected touches so sudo always
 * falls back cleanly to the normal password prompt and cannot lock you out.
 *
 * Installed to /usr/local/lib/pam/pam_goodix.so and enabled via
 * /etc/pam.d/sudo_local:
 *   auth       sufficient     /usr/local/lib/pam/pam_goodix.so
 */

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <security/pam_appl.h>
#include <security/pam_modules.h>

#define GOODIX_PAM_SOCKET_PATH "/var/run/goodix_pam.sock"
#define GOODIX_PAM_TIMEOUT_MS  30000

static volatile sig_atomic_t g_sigint_caught = 0;

static void on_sigint(int sig) {
    (void)sig;
    g_sigint_caught = 1;
}

static void print_notice(int flags, const char *msg) {
    if (flags & PAM_SILENT) return;
    if (isatty(STDERR_FILENO)) {
        fprintf(stderr, "%s", msg);
        fflush(stderr);
    }
}

PAM_EXTERN int pam_sm_authenticate(pam_handle_t *pamh, int flags,
                                   int argc, const char **argv) {
    (void)argc;
    (void)argv;

    /* Skip remote SSH sessions and non-interactive stdin (e.g. sudo -S). */
    if (getenv("SSH_CONNECTION") || getenv("SSH_TTY") || getenv("SSH_CLIENT"))
        return PAM_IGNORE;
    if (!isatty(STDIN_FILENO))
        return PAM_IGNORE;

    const char *user = NULL;
    if (pam_get_user(pamh, &user, NULL) != PAM_SUCCESS || !user || !user[0])
        return PAM_IGNORE;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return PAM_IGNORE;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", GOODIX_PAM_SOCKET_PATH);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return PAM_IGNORE;
    }

    char req[128];
    int req_len = snprintf(req, sizeof(req), "AUTH %s\n", user);
    if (req_len <= 0 || (size_t)req_len >= sizeof(req) ||
        write(fd, req, (size_t)req_len) != req_len) {
        close(fd);
        return PAM_IGNORE;
    }

    /* Install a non-restarting SIGINT handler so Ctrl-C cancels fingerprint
     * wait immediately and lets sudo fall back to the password prompt. */
    g_sigint_caught = 0;
    struct sigaction sa_new, sa_old;
    memset(&sa_new, 0, sizeof(sa_new));
    sa_new.sa_handler = on_sigint;
    sigemptyset(&sa_new.sa_mask);
    sa_new.sa_flags = 0;
    int sig_installed = (sigaction(SIGINT, &sa_new, &sa_old) == 0);

    int result = PAM_IGNORE;
    char buf[128];
    size_t used = 0;
    int remaining_ms = GOODIX_PAM_TIMEOUT_MS;

    while (remaining_ms > 0 && !g_sigint_caught) {
        struct pollfd pfd = { fd, POLLIN, 0 };
        int step = remaining_ms < 250 ? remaining_ms : 250;
        int pr = poll(&pfd, 1, step);
        if (pr < 0) {
            if (errno == EINTR) break;
            break;
        }
        if (pr == 0) {
            remaining_ms -= step;
            continue;
        }

        ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
        buf[used] = '\0';

        char *nl;
        int done = 0;
        while ((nl = strchr(buf, '\n')) != NULL) {
            *nl = '\0';
            if (strcmp(buf, "READY") == 0) {
                print_notice(flags, "Touch fingerprint sensor for sudo (Ctrl-C for password)...\n");
            } else if (strcmp(buf, "OK") == 0) {
                result = PAM_SUCCESS;
                done = 1;
                break;
            } else if (strcmp(buf, "RETRY") == 0) {
                print_notice(flags, "Fingerprint not recognised, try again...\n");
            } else {
                /* FAIL or BUSY -> fall back cleanly to password */
                result = PAM_IGNORE;
                done = 1;
                break;
            }
            size_t consumed = (size_t)(nl - buf) + 1;
            used -= consumed;
            memmove(buf, nl + 1, used + 1);
        }
        if (done) break;
    }

    if (g_sigint_caught) {
        print_notice(flags, "\n");
        result = PAM_IGNORE;
    }

    close(fd);
    if (sig_installed) sigaction(SIGINT, &sa_old, NULL);
    return result;
}

PAM_EXTERN int pam_sm_setcred(pam_handle_t *pamh, int flags,
                              int argc, const char **argv) {
    (void)pamh;
    (void)flags;
    (void)argc;
    (void)argv;
    return PAM_SUCCESS;
}

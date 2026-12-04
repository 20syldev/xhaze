#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <security/pam_appl.h>

#include "auth.h"

// Byte the checker writes to the pipe for a successful login; anything else is a failure.
#define VERDICT_OK 0x5a

/**
 * Return the private directory to read the PAM configuration from, if any.
 * Only test builds honour XHAZE_TEST_PAM_DIR, so the test suite can use its own service
 * without touching /etc/pam.d.
 *
 * @returns Pointer into the environment, or NULL to use the system PAM directories, which is
 *     always the case outside test builds
 */
static const char *pam_confdir(void) {
#ifdef XHAZE_TEST
    return getenv("XHAZE_TEST_PAM_DIR");
#else
    return NULL;
#endif
}

/**
 * Check that the PAM service file is there and readable.
 * Without it, PAM falls back to the "other" service, which denies everyone on some
 * distributions: the screen could then never be unlocked.
 *
 * @returns False when no readable XHAZE_PAM_SERVICE file is found in the system PAM
 *     directories, or in the test directory alone when one is set
 */
bool auth_service_ok(void) {
    char path[PATH_MAX];
    const char *dir = pam_confdir();
    if (dir) {
        snprintf(path, sizeof path, "%s/%s", dir, XHAZE_PAM_SERVICE);
        return access(path, R_OK) == 0;
    }
    const char *dirs[] = {"/etc/pam.d", "/usr/lib/pam.d", "/usr/share/pam.d"};
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        snprintf(path, sizeof path, "%s/%s", dirs[i], XHAZE_PAM_SERVICE);
        if (access(path, R_OK) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * Answer the PAM prompts with the password.
 * Hidden prompts get a copy of it and informational messages are skipped. Anything else fails
 * the whole conversation, after wiping the copies already made.
 *
 * @param n - Number of messages, rejected unless between 1 and PAM_MAX_NUM_MSG
 * @param msg - Array of n message pointers, as laid out by Linux-PAM
 * @param resp - Set only on success, to n responses that PAM then owns and frees
 * @param data - NUL-terminated password registered in struct pam_conv, only read
 * @returns PAM_SUCCESS, PAM_BUF_ERR if the responses cannot be allocated, or PAM_CONV_ERR for
 *     a bad count, an unanswerable prompt or a failed password copy
 */
static int conversation(int n, const struct pam_message **msg, struct pam_response **resp,
                        void *data) {
    const char *password = data;
    if (n <= 0 || n > PAM_MAX_NUM_MSG) {
        return PAM_CONV_ERR;
    }
    struct pam_response *r = calloc((size_t)n, sizeof *r);
    if (!r) {
        return PAM_BUF_ERR;
    }
    for (int i = 0; i < n; i++) {
        switch (msg[i]->msg_style) {
        case PAM_PROMPT_ECHO_OFF:
            r[i].resp = strdup(password);
            if (!r[i].resp) {
                goto fail;
            }
            break;
        case PAM_ERROR_MSG:
        case PAM_TEXT_INFO:
            break;

        // A visible prompt (username, OTP, ...) cannot be answered here.
        default:
            goto fail;
        }
    }
    *resp = r;
    return PAM_SUCCESS;

fail:
    for (int i = 0; i < n; i++) {
        if (r[i].resp) {
            explicit_bzero(r[i].resp, strlen(r[i].resp));
            free(r[i].resp);
        }
    }
    free(r);
    return PAM_CONV_ERR;
}

/**
 * Authenticate the real user of the process with PAM.
 *
 * @param password - NUL-terminated, left untouched: wiping it is up to the caller
 * @returns True only if pam_authenticate succeeds, false also when the user has no passwd
 *     entry or PAM cannot start
 */
static bool pam_check(const char *password) {
    struct passwd *pw = getpwuid(getuid());
    if (!pw) {
        return false;
    }
    struct pam_conv conv = {conversation, (void *)password};
    pam_handle_t *ph = NULL;
    const char *dir = pam_confdir();
    int r = dir ? pam_start_confdir(XHAZE_PAM_SERVICE, pw->pw_name, &conv, dir, &ph)
                : pam_start(XHAZE_PAM_SERVICE, pw->pw_name, &conv, &ph);
    if (r != PAM_SUCCESS) {
        return false;
    }
    r = pam_authenticate(ph, 0);
    bool ok = r == PAM_SUCCESS;
    if (ok) {
        // Renew Kerberos tickets and the like; the result does not matter.
        pam_setcred(ph, PAM_REFRESH_CRED);
    }
    pam_end(ph, r);
    return ok;
}

/**
 * Check the password, report the verdict on the pipe and exit.
 * Runs in the forked checker and never returns.
 *
 * @param wfd - Write end of the result pipe, receives a single byte: VERDICT_OK or 0
 * @param password - The child's own copy, locked in memory here if mlock() succeeds and wiped
 *     after the check
 * @param size - Size of that copy in bytes, terminating NUL included
 */
static void child(int wfd, char *password, size_t size) {
    // Ignored signals survive exec(): give helpers such as unix_chkpwd the default actions.
    int sigs[] = {SIGHUP, SIGINT, SIGQUIT, SIGPIPE, SIGTSTP, SIGTTIN, SIGTTOU};
    for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++) {
        signal(sigs[i], SIG_DFL);
    }

    // Memory locks are not inherited across fork(): lock our copy again.
    mlock(password, size);

    unsigned char verdict = pam_check(password) ? VERDICT_OK : 0;
    explicit_bzero(password, size);

    ssize_t n;
    do {
        n = write(wfd, &verdict, 1);
    } while (n < 0 && errno == EINTR);
    _exit(n == 1 ? 0 : 1);
}

/**
 * Fork the process that checks the password.
 * The child gets the password through fork(), so the caller can wipe its own buffer as soon
 * as this returns.
 *
 * @param a - Idle attempt, filled with the checker's pid and pipe; untouched on failure
 * @param password - NUL-terminated, unchanged in the caller: only the child's copy is wiped
 * @param close_fd - Descriptor closed in the child only (the X connection), negative for none
 * @returns 0 once the checker is running, -1 with errno set if the pipe or the fork fails
 */
int auth_start(auth_t *a, const char *password, int close_fd) {
    int p[2];

    // O_CLOEXEC: no program run by PAM keeps the pipe, so EOF means the checker is gone.
    if (pipe2(p, O_CLOEXEC) < 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (pid == 0) {
        close(p[0]);
        if (close_fd >= 0) {
            close(close_fd);
        }

        // Same address as the parent's buffer, but our own copy now.
        size_t size = strlen(password) + 1;
        child(p[1], (char *)password, size);
    }
    close(p[1]);
    a->pid = pid;
    a->fd = p[0];
    return 0;
}

/**
 * Wait for the checker to exit and mark the attempt as idle.
 *
 * @param a - Running attempt: its pipe is closed, fd is set to -1 and pid to 0
 * @param status - Receives the waitpid status, left unchanged if waitpid fails
 */
static void reap(auth_t *a, int *status) {
    while (waitpid(a->pid, status, 0) < 0 && errno == EINTR) {
    }
    close(a->fd);
    a->fd = -1;
    a->pid = 0;
}

/**
 * Read the checker's verdict and reap it.
 * Call it once the pipe is readable or hung up, otherwise the read blocks.
 *
 * @param a - Attempt started by auth_start, idle again on return
 * @returns True only for an explicit VERDICT_OK with no abnormal exit reported by waitpid
 */
bool auth_finish(auth_t *a) {
    unsigned char verdict = 0;
    ssize_t n;
    do {
        n = read(a->fd, &verdict, 1);
    } while (n < 0 && errno == EINTR);

    if (n != 1) {
        // No verdict: the checker may still be alive, kill it so that waiting cannot block.
        kill(a->pid, SIGKILL);
    }
    int status = 0;
    reap(a, &status);
    return n == 1 && verdict == VERDICT_OK && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/**
 * Kill a checker that takes too long and reap it.
 * No verdict is read, so the attempt counts as failed.
 *
 * @param a - Attempt to cancel, nothing happens if it is idle (negative fd)
 */
void auth_abort(auth_t *a) {
    if (a->fd < 0) {
        return;
    }
    kill(a->pid, SIGKILL);
    int status;
    reap(a, &status);
}

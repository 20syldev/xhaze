#pragma once

#include <stdbool.h>
#include <sys/types.h>

// Name of the PAM service file, normally set by the Makefile.
#ifndef XHAZE_PAM_SERVICE
#define XHAZE_PAM_SERVICE "xhaze"
#endif

/**
 * One authentication attempt, run by PAM in a short-lived child process.
 * Whatever happens in there (crash, hang, buggy module), the parent only unlocks on an
 * explicit "yes" written to the pipe, and refuses even that if waitpid reports an unclean exit.
 *
 * pid is the checker and fd the read end of the result pipe. fd is -1 when the attempt is
 * idle, and must be initialised that way.
 */
typedef struct {
    pid_t pid;
    int fd;
} auth_t;

bool auth_service_ok(void);
int auth_start(auth_t *a, const char *password, int close_fd);
bool auth_finish(auth_t *a);
void auth_abort(auth_t *a);

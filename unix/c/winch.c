/* Counts the SIGWINCH it receives and says the count when asked: py/refuse.py's setid-winch and same-user-winch cases
   exec it. It writes "ready RUID EUID" on descriptor 1; then, for each byte it reads on descriptor 0, the count so
   far, one line; at the end of file on descriptor 0 it exits 0. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t got;

static void on_winch(int sig)
{
    (void)sig;
    got++;
}

int main(void)
{
    struct sigaction sa;
    char buf[64], c;
    ssize_t r;
    int n;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_winch;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGWINCH, &sa, NULL) != 0)
        return 2;
    n = snprintf(buf, sizeof buf, "ready %ld %ld\n", (long)getuid(), (long)geteuid());
    if (write(1, buf, (size_t)n) != n)
        return 3;
    for (;;) {
        r = read(0, &c, 1);
        if (r == 0)
            return 0;
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return 4;
        }
        n = snprintf(buf, sizeof buf, "%d\n", (int)got);
        if (write(1, buf, (size_t)n) != n)
            return 5;
    }
}

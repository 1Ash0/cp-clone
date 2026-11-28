#include "diagnose.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>

/* The signals programs actually die of, with the name people know them by.
 * (Numbers differ between Linux and macOS, so match the constants.) */
static const char *common_signal(int sig)
{
    switch (sig)
    {
    case SIGHUP:  return "SIGHUP - Hangup";
    case SIGINT:  return "SIGINT - Interrupted";
    case SIGQUIT: return "SIGQUIT - Quit";
    case SIGILL:  return "SIGILL - Illegal Instruction";
    case SIGABRT: return "SIGABRT - Aborted (abort() or a failed assertion)";
    case SIGBUS:  return "SIGBUS - Bus Error";
    case SIGFPE:  return "SIGFPE - Floating Point Exception";
    case SIGKILL: return "SIGKILL - Killed";
    case SIGSEGV: return "SIGSEGV - Segmentation Fault";
    case SIGPIPE: return "SIGPIPE - Broken Pipe";
    case SIGALRM: return "SIGALRM - Alarm Clock";
    case SIGTERM: return "SIGTERM - Terminated";
    default:      return NULL;
    }
}

const char *signal_describe(int sig, char *buf, size_t cap)
{
    const char *name = common_signal(sig);
    snprintf(buf, cap, "%s", name ? name : strsignal(sig));
    return buf;
}

void diagnose_status(int status, char *out, size_t cap)
{
    if (WIFEXITED(status))
    {
        int code = WEXITSTATUS(status);
        if (code == 127)
            snprintf(out, cap, "Exited with code 127 (command not found)");
        else
            snprintf(out, cap, "Exited with code %d", code);
    }
    else if (WIFSIGNALED(status))
    {
        int sig = WTERMSIG(status);
        char what[96];
        snprintf(out, cap, "Terminated by signal %d (%s)", sig, signal_describe(sig, what, sizeof what));
    }
    else
        snprintf(out, cap, "Ended in a way that is not understood (status 0x%x)", status);
}

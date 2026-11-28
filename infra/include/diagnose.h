#pragma once
/*
 * Saying why a job ended, in words (spec 5E): "Exited with code 127 (command
 * not found)", "Terminated by signal 11 (SIGSEGV - Segmentation Fault)".
 * Reasons the worker knows because it did the killing itself (timeout,
 * cancel) are not decided here.
 */

#include <stddef.h>

/* "SIGSEGV - Segmentation Fault" for the common signals; the system's own
 * text for the rest. The result lives in `buf`. */
const char *signal_describe(int sig, char *buf, size_t cap);

/* One sentence for how a job ended, from a status as filled in by waitpid():
 * a non-zero exit code, or the signal that killed it. */
void diagnose_status(int status, char *out, size_t cap);

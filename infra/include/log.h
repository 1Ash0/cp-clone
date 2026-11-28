#pragma once

/* Single central logging function.
 * Prints "[HH:MM:SS] [TAG] message\n" to stdout, 24-hour local time.
 * tag examples: "SCHEDULER", "WORKER 1001". Thread-safe. */
void log_line(const char *tag, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
#pragma once
/*
 * How busy this machine's CPU is, as a percentage. Workers report it in every
 * heartbeat so the scheduler can prefer the less busy of two workers.
 */

#include <stdint.h>

/* The conversion alone, so it can be tested: a load average over `cores`
 * cores as 0..100 (rounded, capped at 100). Non-positive or NaN load gives 0;
 * fewer than one core is treated as one. */
uint8_t load_percent(double load1, long cores);

/* The 1-minute load average of this machine divided by its core count, as a
 * percentage (getloadavg works on Linux and macOS). It reacts slowly, being a
 * one-minute average. 0 if the system will not say. */
uint8_t cpu_load_now(void);

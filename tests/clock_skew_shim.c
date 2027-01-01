/* SPDX-License-Identifier: MIT */
/*
 * LD_PRELOAD shim: gives a test process a clock with its own rate, as a
 * device with its own crystal has (tests/test_sendspin_interop.py).
 *
 *   LE_CLOCK_SKEW_PPM       rate error against the host, -1000 to 1000
 *   LE_CLOCK_SKEW_START_US  host time, CLOCK_MONOTONIC_RAW, at which the
 *                           player's clock agrees with the host's
 *
 *   CLOCK_MONOTONIC_RAW  start + (t - start) * (1 + ppm / 1e6)
 *   CLOCK_MONOTONIC      the same + MONO_AHEAD_US
 *
 * where t is the host's CLOCK_MONOTONIC_RAW for both. The test server keeps
 * its time on that clock, and NTP changes the rate of the host's
 * CLOCK_MONOTONIC against it, by 16 ppm on the PC this was written on. There a
 * fake DAC meant to be 3 ppm fast would be 19 ppm fast and one meant to be slow
 * 13 ppm fast: the SDK would correct both in the same direction, and their
 * errors would cancel out.
 *
 * All processes of one player get the same two variables, so they agree.
 * Anything the shim cannot serve ends the process: a player that is on the
 * host's clock unnoticed would make the test pass.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#ifndef MONO_AHEAD_US
#error "the test that converts the times back defines MONO_AHEAD_US"
#endif

#define NS_PER_SEC 1000000000LL

static int (*host_gettime)(clockid_t, struct timespec *);
static int (*host_cond_clockwait)(pthread_cond_t *, pthread_mutex_t *, clockid_t,
                                  const struct timespec *);
static double skew;
static int64_t start_ns;

static void refuse(const char *what, const char *value)
{
    fprintf(stderr, "clock_skew_shim: %s: %s\n", what, value ? value : "not set");
    _exit(2);
}

/* Also called from the first clock read: other libraries' constructors may
 * run before this one. */
__attribute__((constructor)) static void shim_init(void)
{
    const char *ppm_text, *start_text;
    char *end;
    double ppm;
    long long start_us;

    if (host_gettime)
        return;
    ppm_text = getenv("LE_CLOCK_SKEW_PPM");
    if (!ppm_text || !*ppm_text)
        refuse("LE_CLOCK_SKEW_PPM", ppm_text);
    ppm = strtod(ppm_text, &end);
    if (end == ppm_text || *end || !(fabs(ppm) <= 1000.0))
        refuse("LE_CLOCK_SKEW_PPM is not a number from -1000 to 1000", ppm_text);
    start_text = getenv("LE_CLOCK_SKEW_START_US");
    if (!start_text || !*start_text)
        refuse("LE_CLOCK_SKEW_START_US", start_text);
    start_us = strtoll(start_text, &end, 10);
    if (end == start_text || *end || start_us < 0 || start_us > INT64_MAX / 2000)
        refuse("LE_CLOCK_SKEW_START_US is not a time in microseconds", start_text);
    skew = ppm * 1e-6;
    start_ns = (int64_t)start_us * 1000;
    *(void **)&host_cond_clockwait = dlsym(RTLD_NEXT, "pthread_cond_clockwait");
    *(void **)&host_gettime = dlsym(RTLD_NEXT, "clock_gettime");
    if (!host_cond_clockwait || !host_gettime)
        refuse("no libc function to build on", dlerror());
}

static int64_t to_ns(const struct timespec *t)
{
    return (int64_t)t->tv_sec * NS_PER_SEC + t->tv_nsec;
}

static struct timespec to_timespec(int64_t ns)
{
    struct timespec t;

    t.tv_sec = (time_t)(ns / NS_PER_SEC);
    t.tv_nsec = (long)(ns % NS_PER_SEC);
    if (t.tv_nsec < 0) {
        t.tv_sec -= 1;
        t.tv_nsec += NS_PER_SEC;
    }
    return t;
}

int clock_gettime(clockid_t clock, struct timespec *out)
{
    int64_t since_start;

    shim_init();
    switch (clock) {
    case CLOCK_MONOTONIC:
    case CLOCK_MONOTONIC_RAW:
        break;
    case CLOCK_MONOTONIC_COARSE:
    case CLOCK_BOOTTIME:
    case CLOCK_BOOTTIME_ALARM:
        refuse("the program reads a clock the shim does not skew",
               clock == CLOCK_MONOTONIC_COARSE ? "CLOCK_MONOTONIC_COARSE" : "CLOCK_BOOTTIME");
        return -1;
    default:
        return host_gettime(clock, out);
    }
    if (host_gettime(CLOCK_MONOTONIC_RAW, out) != 0)
        return -1;
    since_start = to_ns(out) - start_ns;
    *out = to_timespec(start_ns + since_start + (int64_t)((double)since_start * skew) +
                       (clock == CLOCK_MONOTONIC ? MONO_AHEAD_US * 1000LL : 0));
    return 0;
}

/* std::condition_variable waits for a time on the steady clock. The kernel
 * waits on the host's, where the player's deadline is another moment. */
int pthread_cond_clockwait(pthread_cond_t *cond, pthread_mutex_t *mutex, clockid_t clock,
                           const struct timespec *deadline)
{
    struct timespec player, host;

    if (clock != CLOCK_MONOTONIC) {
        shim_init();
        return host_cond_clockwait(cond, mutex, clock, deadline);
    }
    if (clock_gettime(CLOCK_MONOTONIC, &player) != 0 || host_gettime(CLOCK_MONOTONIC, &host) != 0)
        refuse("clock_gettime", "failed");
    host = to_timespec(to_ns(&host) +
                       (int64_t)((double)(to_ns(deadline) - to_ns(&player)) / (1.0 + skew)));
    return host_cond_clockwait(cond, mutex, CLOCK_MONOTONIC, &host);
}

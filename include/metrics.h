/*
 * metrics.h — latency recording.
 *
 * An average latency hides the thing you actually care about. A drive that
 * answers most commands in 500 microseconds and occasionally takes 40
 * milliseconds because a write landed on a garbage collection has a
 * perfectly respectable mean and is horrible to use.
 *
 * So this records every sample and reports percentiles. p99 means: 99% of
 * commands were at least this fast. The gap between p50 and p99 is the part
 * a user notices.
 *
 * Samples here are microseconds of simulated flash time, not wall clock.
 * The point is to measure the device, not how fast the simulator's C runs.
 */

#ifndef MINISSD_METRICS_H
#define MINISSD_METRICS_H

#include <stdint.h>
#include <stdio.h>

typedef struct {
    uint32_t *samples;
    uint64_t  cap;
    uint64_t  count;      /* samples kept */
    uint64_t  seen;       /* samples offered, including any dropped */
    uint64_t  sum;
    uint32_t  min;
    uint32_t  max;
    int       sorted;
} latency_rec;

/* capacity is how many samples to keep. Once full, further samples still
 * count towards the mean, minimum and maximum, but cannot affect the
 * percentiles — so make it larger than the run. */
int  lat_init(latency_rec *rec, uint64_t capacity);
void lat_free(latency_rec *rec);
void lat_reset(latency_rec *rec);

void lat_add(latency_rec *rec, uint32_t microseconds);

/* p is in [0,100]. lat_pct(rec, 99.9) works. Returns 0 if nothing recorded. */
uint32_t lat_pct(latency_rec *rec, double p);
double   lat_mean(const latency_rec *rec);

/* One line: count, mean, p50, p99, p99.9, max. */
void lat_print(latency_rec *rec, const char *label, FILE *out);

#endif /* MINISSD_METRICS_H */

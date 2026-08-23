#include "metrics.h"

#include <stdlib.h>
#include <string.h>

int lat_init(latency_rec *rec, uint64_t capacity)
{
    if (rec == NULL || capacity == 0)
        return 0;
    memset(rec, 0, sizeof(*rec));
    rec->samples = malloc((size_t)capacity * sizeof(uint32_t));
    if (rec->samples == NULL)
        return 0;
    rec->cap = capacity;
    rec->min = UINT32_MAX;
    return 1;
}

void lat_free(latency_rec *rec)
{
    if (rec == NULL)
        return;
    free(rec->samples);
    memset(rec, 0, sizeof(*rec));
}

void lat_reset(latency_rec *rec)
{
    if (rec == NULL)
        return;
    rec->count = 0;
    rec->seen  = 0;
    rec->sum   = 0;
    rec->min   = UINT32_MAX;
    rec->max   = 0;
    rec->sorted = 0;
}

void lat_add(latency_rec *rec, uint32_t us)
{
    if (rec == NULL || rec->samples == NULL)
        return;

    rec->seen++;
    rec->sum += us;
    if (us < rec->min) rec->min = us;
    if (us > rec->max) rec->max = us;

    if (rec->count < rec->cap) {
        rec->samples[rec->count++] = us;
        rec->sorted = 0;
    }
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

uint32_t lat_pct(latency_rec *rec, double p)
{
    if (rec == NULL || rec->count == 0)
        return 0;
    if (!rec->sorted) {
        qsort(rec->samples, (size_t)rec->count, sizeof(uint32_t), cmp_u32);
        rec->sorted = 1;
    }
    if (p < 0.0)   p = 0.0;
    if (p > 100.0) p = 100.0;

    /* Nearest-rank: the smallest sample at or above which p% of the data
     * lies. No interpolation, so the number reported is always a value that
     * actually happened. */
    uint64_t rank = (uint64_t)((p / 100.0) * (double)rec->count);
    if (rank > 0) rank--;
    if (rank >= rec->count) rank = rec->count - 1;
    return rec->samples[rank];
}

double lat_mean(const latency_rec *rec)
{
    if (rec == NULL || rec->seen == 0)
        return 0.0;
    return (double)rec->sum / (double)rec->seen;
}

void lat_print(latency_rec *rec, const char *label, FILE *out)
{
    if (rec == NULL || out == NULL)
        return;
    fprintf(out, "  %-10s n=%-8llu mean=%8.1f  p50=%-8u p99=%-8u "
                 "p99.9=%-8u max=%u us\n",
            label ? label : "latency",
            (unsigned long long)rec->seen, lat_mean(rec),
            lat_pct(rec, 50.0), lat_pct(rec, 99.0),
            lat_pct(rec, 99.9), rec->max);
    if (rec->seen > rec->count)
        fprintf(out, "             (percentiles from the first %llu samples)\n",
                (unsigned long long)rec->count);
}

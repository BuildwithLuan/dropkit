/* SPDX-License-Identifier: Apache-2.0 */
#include "dk_stats.h"
#include <string.h>
#include <stdlib.h>
#include <math.h>

void dk_jitter_init(dk_jitter_t *j) { memset(j, 0, sizeof *j); j->min_ns = INT64_MAX; j->max_ns = INT64_MIN; }

void dk_jitter_add(dk_jitter_t *j, int64_t dev, int64_t exec, int miss)
{
    j->n++;
    if (dev < j->min_ns) j->min_ns = dev;
    if (dev > j->max_ns) j->max_ns = dev;
    int64_t a = dev < 0 ? -dev : dev;
    j->sum_abs_ns += (double)a;
    int64_t us = a / 1000;
    j->hist[us >= DK_HIST_US ? DK_HIST_US : us]++;      /* last bucket: >= DK_HIST_US */
    j->exec_sum_ns += (double)exec;
    if (exec > j->exec_max_ns) j->exec_max_ns = exec;
    if (miss) j->misses++;
}

double dk_jitter_pct_us(const dk_jitter_t *j, double pct)
{
    if (!j->n) return 0;
    uint64_t want = (uint64_t)(pct / 100.0 * (double)j->n), acc = 0;
    for (int i = 0; i <= DK_HIST_US; i++) { acc += j->hist[i]; if (acc > want) return i < DK_HIST_US ? i + 1 : -DK_HIST_US; }
    return -DK_HIST_US;   /* negative: at or above the histogram range */
}

void dk_jitter_print(FILE *f, const dk_jitter_t *j, long period_ns)
{
    if (!j->n) { fprintf(f, "timing: no samples\n"); return; }
    fprintf(f, "timing.period_us        %.1f\n", period_ns / 1000.0);
    fprintf(f, "timing.ticks            %llu\n", (unsigned long long)j->n);
    fprintf(f, "timing.interval_dev_min_us %.1f\n", j->min_ns / 1000.0);
    fprintf(f, "timing.interval_dev_max_us %.1f\n", j->max_ns / 1000.0);
    fprintf(f, "timing.abs_dev_mean_us  %.2f\n", j->sum_abs_ns / (double)j->n / 1000.0);
    for (int k = 0; k < 2; k++) {
        double v = dk_jitter_pct_us(j, k ? 99.9 : 99.0);
        fprintf(f, "timing.abs_dev_%s_us  %s%.0f\n", k ? "p999" : "p99 ", v < 0 ? ">=" : "<=", v < 0 ? -v : v);
    }
    fprintf(f, "timing.late_intervals   %llu (wake-up interval > 1.5 x period; not a completion deadline)\n", (unsigned long long)j->misses);
    fprintf(f, "timing.exec_mean_us     %.2f\n", j->exec_sum_ns / (double)j->n / 1000.0);
    fprintf(f, "timing.exec_max_us      %.1f\n", j->exec_max_ns / 1000.0);
}

void dk_trumpet_init(dk_trumpet_t *t, double r) { memset(t, 0, sizeof *t); t->rate_ul_s = r; }
void dk_trumpet_add(dk_trumpet_t *t, double v) { if (t->n < DK_TRUMPET_MAX) t->per_s[t->n++] = v; }

/* For each observation window W, slide over the run and report the worst
 * positive and negative mean-flow error versus the programmed rate.
 * IEC 60601-2-24 uses 2/5/11/19/31 minute windows over hours; DropKit's demo
 * uses the same window lengths in seconds so a run fits in a few minutes. */
void dk_trumpet_print(FILE *f, const dk_trumpet_t *t, int skip)
{
    static const int W[] = {2, 5, 11, 19, 31};
    double total = 0; int m = t->n - skip;
    for (int i = skip; i < t->n; i++) total += t->per_s[i];
    if (m > 0 && t->rate_ul_s > 0)
        fprintf(f, "accuracy.steady_flow_error_pct %+.3f  (seconds %d..%d)\n",
                100.0 * (total / m - t->rate_ul_s) / t->rate_ul_s, skip, t->n);
    for (unsigned k = 0; k < sizeof W / sizeof W[0]; k++) {
        int w = W[k];
        if (m < w || t->rate_ul_s <= 0) continue;
        double lo = 1e9, hi = -1e9;
        for (int s = skip; s + w <= t->n; s++) {
            double v = 0;
            for (int i = s; i < s + w; i++) v += t->per_s[i];
            double e = 100.0 * (v / w - t->rate_ul_s) / t->rate_ul_s;
            if (e < lo) lo = e;
            if (e > hi) hi = e;
        }
        fprintf(f, "accuracy.trumpet_%02ds    min %+7.3f %%  max %+7.3f %%\n", w, lo, hi);
    }
    /* non-overlapping 30 s blocks (short-term flow fluctuation) */
    if (m >= 30 && t->rate_ul_s > 0) {
        double lo = 1e9, hi = -1e9; int nb = 0;
        for (int s = skip; s + 30 <= t->n; s += 30, nb++) {
            double v = 0;
            for (int i = s; i < s + 30; i++) v += t->per_s[i];
            double e = 100.0 * (v / 30 - t->rate_ul_s) / t->rate_ul_s;
            if (e < lo) lo = e;
            if (e > hi) hi = e;
        }
        fprintf(f, "accuracy.block30s       min %+7.3f %%  max %+7.3f %%  (%d blocks)\n", lo, hi, nb);
    }
}

int dk_trumpet_steady_s(const dk_trumpet_t *t, int win, double tol)
{
    if (t->rate_ul_s <= 0) return -1;
    for (int end = win; end <= t->n; end++) {
        double v = 0;
        for (int i = end - win; i < end; i++) v += t->per_s[i];
        if (fabs(100.0 * (v / win - t->rate_ul_s) / t->rate_ul_s) <= tol) return end;
    }
    return -1;
}

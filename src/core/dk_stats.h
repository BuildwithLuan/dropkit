/* DropKit - timing statistics and IEC 60601-2-24 style "trumpet" accuracy analysis.
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef DK_STATS_H
#define DK_STATS_H
#include <stdint.h>
#include <stdio.h>

#define DK_HIST_US 5000              /* 1 us bins up to 5 ms, plus overflow */

typedef struct {
    uint64_t n, misses;
    int64_t  min_ns, max_ns;         /* deviation of tick interval from the period */
    double   sum_abs_ns;
    uint32_t hist[DK_HIST_US + 1];   /* |deviation| in us */
    double   exec_sum_ns; int64_t exec_max_ns;
} dk_jitter_t;

void dk_jitter_init(dk_jitter_t *j);
void dk_jitter_add(dk_jitter_t *j, int64_t dev_ns, int64_t exec_ns, int miss);
double dk_jitter_pct_us(const dk_jitter_t *j, double pct);   /* percentile of |dev| in us */
void dk_jitter_print(FILE *f, const dk_jitter_t *j, long period_ns);

#define DK_TRUMPET_MAX 7200          /* per-second samples (2 h) */
typedef struct {
    double rate_ul_s;
    int    n;
    double per_s[DK_TRUMPET_MAX];    /* true delivered volume in each 1 s slot */
} dk_trumpet_t;
void dk_trumpet_init(dk_trumpet_t *t, double rate_ul_s);
void dk_trumpet_add(dk_trumpet_t *t, double ul_this_second);
void dk_trumpet_print(FILE *f, const dk_trumpet_t *t, int skip_s);
/* Seconds from motor start until the trailing `win`-second mean flow is within
 * +/- tol_pct of the programmed rate (-1 if never). */
int dk_trumpet_steady_s(const dk_trumpet_t *t, int win, double tol_pct);
#endif

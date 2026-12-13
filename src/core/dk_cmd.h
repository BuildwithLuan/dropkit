/* DropKit - drug library, command validation, self-test.
 * Pure C (no OS calls): unit-tested on host and on the QNX target.
 * SPDX-License-Identifier: Apache-2.0
 * The drug entries are ILLUSTRATIVE DEMO VALUES, not clinical guidance. */
#ifndef DK_CMD_H
#define DK_CMD_H
#include <stdint.h>

#define DK_SW_VERSION       "1.3.3"
#define DK_PROTO_VERSION    4u          /* must match dk_hw_t.version users */

typedef struct {
    const char *name;
    double max_rate_ml_h;      /* hard limit for the programmed rate   */
    double max_bolus_ml;       /* 0 = bolus not allowed                */
    double bolus_rate_ml_h;    /* bolus is delivered at exactly this rate (slow-push cap) */
} dk_drug_t;

extern const dk_drug_t dk_drug_lib[];
extern const unsigned  dk_drug_lib_n;
uint32_t dk_crc32(const void *buf, unsigned len, uint32_t crc);
uint32_t dk_drug_table_crc(const dk_drug_t *tab, unsigned n);
uint32_t dk_drug_lib_crc(void);
/* Release value of dk_drug_lib_crc(): a start-up self-test compares the table in
 * memory with it, as a pump checks its drug library image before use. */
#define DK_DRUG_LIB_CRC 0xA258C16Au
/* Start-up self-test: drug library CRC, hardware protocol and version match.
 * 0 = pass; msg gets a one-line result. */
int dk_selftest(char *msg, unsigned n, const char *hw_version, uint32_t hw_proto);
const dk_drug_t *dk_drug_find(const char *name);

/* Sequenced command envelope: "@<seq> <client_ms> <command...>".
 * client_ms is the sender's CLOCK_MONOTONIC time in ms (same node).
 * Rejects out-of-order (seq <= last accepted), stale (> max_age_ms old, or more
 * than 100 ms ahead of the controller clock) commands, and sequence numbers more
 * than DK_SEQ_AHEAD_MAX above max(last accepted, now in us), so one bad number
 * cannot exhaust the sequence space. Plain commands (no '@') are accepted only
 * when strict == 0.
 * Exception, the safe direction: "stop" is always accepted (counted in
 * safe_accepted), whatever its envelope says.
 * Returns 0 and sets *body, or an errno-style code. */
#define DK_SEQ_AHEAD_MAX 3600000000ull   /* one hour of microsecond sequence numbers */
typedef struct { uint64_t last_seq; int strict; uint32_t max_age_ms; uint64_t rejected_stale, rejected_order, safe_accepted; } dk_seq_t;
int dk_cmd_unwrap(dk_seq_t *s, char *line, uint64_t now_ms, char **body);
int dk_cmd_unwrap_env(dk_seq_t *s, char *line, uint64_t now_ms, char **body);  /* envelope only, no stop exception */

/* Validate a start/bolus request against the selected drug. 0 = allowed, else EPERM-like 1. */
int dk_drug_check_rate(const dk_drug_t *d, double rate_ml_h);
int dk_drug_check_bolus(const dk_drug_t *d, double ml);
#endif

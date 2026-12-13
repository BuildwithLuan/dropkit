/* SPDX-License-Identifier: Apache-2.0 */
#include "dk_cmd.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ILLUSTRATIVE DEMO VALUES - not clinical guidance. They only show that a slow-push
 * drug gets a capped bolus rate while a fast-push entry does not. Rates are kept
 * <= 400 mL/h in total because the simulated catheter (2 mmHg per uL/s) would
 * otherwise reach the 300 mmHg occlusion limit. */
const dk_drug_t dk_drug_lib[] = {
    /* name              max rate  max bolus  bolus rate (mL/h) */
    { "generic",            200.0,    2.0,      200.0 },  /* 1 mL bolus in 18 s            */
    { "slowpush_demo",      100.0,    1.0,       60.0 },  /* 1 mL bolus takes 60 s          */
    { "nobolus_demo",        10.0,    0.0,        0.0 },  /* continuous only                */
};
const unsigned dk_drug_lib_n = sizeof dk_drug_lib / sizeof dk_drug_lib[0];

uint32_t dk_crc32(const void *buf, unsigned len, uint32_t crc)
{
    const uint8_t *p = buf;
    crc = ~crc;
    while (len--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/* CRC over the numeric limits and names (not pointers), so it is stable across builds. */
uint32_t dk_drug_table_crc(const dk_drug_t *tab, unsigned n)
{
    uint32_t c = 0;
    for (unsigned i = 0; i < n; i++) {
        const dk_drug_t *d = &tab[i];
        c = dk_crc32(d->name, (unsigned)strlen(d->name), c);
        int32_t v[3] = { (int32_t)(d->max_rate_ml_h * 1000), (int32_t)(d->max_bolus_ml * 1000), (int32_t)(d->bolus_rate_ml_h * 1000) };
        c = dk_crc32(v, sizeof v, c);
    }
    return c;
}
uint32_t dk_drug_lib_crc(void) { return dk_drug_table_crc(dk_drug_lib, dk_drug_lib_n); }

int dk_selftest(char *msg, unsigned n, const char *hw_version, uint32_t hw_proto)
{
    uint32_t crc = dk_drug_lib_crc();
    if (crc != DK_DRUG_LIB_CRC) { snprintf(msg, n, "drug library CRC 0x%08X != expected 0x%08X", crc, DK_DRUG_LIB_CRC); return 1; }
    if (hw_proto != DK_PROTO_VERSION) { snprintf(msg, n, "hardware protocol %u != %u", hw_proto, DK_PROTO_VERSION); return 2; }
    if (!hw_version || strcmp(hw_version, DK_SW_VERSION) != 0) {
        snprintf(msg, n, "hwsim version '%.15s' != controller %s", hw_version ? hw_version : "", DK_SW_VERSION); return 3;
    }
    snprintf(msg, n, "ok: sw %s, protocol %u, drug library %u entries CRC 0x%08X", DK_SW_VERSION, hw_proto, dk_drug_lib_n, crc);
    return 0;
}

const dk_drug_t *dk_drug_find(const char *name)
{
    for (unsigned i = 0; i < dk_drug_lib_n; i++)
        if (!strcmp(dk_drug_lib[i].name, name)) return &dk_drug_lib[i];
    return NULL;
}

int dk_drug_check_rate(const dk_drug_t *d, double r) { return !(r > 0 && r <= d->max_rate_ml_h); }
int dk_drug_check_bolus(const dk_drug_t *d, double ml) { return !(ml > 0 && d->max_bolus_ml > 0 && ml <= d->max_bolus_ml); }

static int is_stop(const char *b)
{
    while (*b == ' ' || *b == '\t') b++;
    if (strncmp(b, "stop", 4)) return 0;
    b += 4;
    while (*b == ' ' || *b == '\t' || *b == '\r' || *b == '\n') b++;
    return *b == 0;
}

/* the body after "@<field> <field> " without validating the fields (any non-blank text), so
 * that a stop with a malformed envelope ("@-1 x stop") is still recognised as a stop */
static char *raw_body(char *line)
{
    char *p = line + 1;
    for (int f = 0; f < 2; f++) {
        while (*p && *p != ' ' && *p != '\t') p++;
        while (*p == ' ' || *p == '\t') p++;
    }
    return p;
}

int dk_cmd_unwrap(dk_seq_t *s, char *line, uint64_t now_ms, char **body)
{
    while (*line == ' ' || *line == '\t') line++;
    int r = 0;
    char *b = line;
    if (*line != '@') {
        if (s->strict) r = EACCES;
    } else {
        r = dk_cmd_unwrap_env(s, line, now_ms, &b);
        if (r) b = raw_body(line);
    }
    if (r && is_stop(b)) { s->safe_accepted++; r = 0; }   /* stopping is always allowed */
    if (!r) *body = b;
    return r;
}

int dk_cmd_unwrap_env(dk_seq_t *s, char *line, uint64_t now_ms, char **body)
{
    /* "@<seq> <client_ms> <body>": both fields unsigned decimal, no sign, no overflow */
    char *end, *p = line + 1;
    if (*p < '0' || *p > '9') return EINVAL;
    errno = 0;
    uint64_t seq = strtoull(p, &end, 10);
    if (errno || end == p || *end != ' ') return EINVAL;
    p = end + 1;
    while (*p == ' ') p++;
    if (*p < '0' || *p > '9') return EINVAL;
    uint64_t ts = strtoull(p, &end, 10);
    if (errno || end == p || (*end != ' ' && *end != 0)) return EINVAL;
    /* a sequence number is consumed once the envelope is valid, even if the body is
     * later refused (limit/state): a refused command cannot be replayed either */
    if (seq <= s->last_seq) { s->rejected_order++; return EALREADY; }
    /* the ceiling is anchored to the clock, not to the last sequence number, so it cannot be
     * ratcheted up by a series of accepted commands */
    uint64_t base = now_ms * 1000ull;
    if (seq > base && seq - base > DK_SEQ_AHEAD_MAX) { s->rejected_order++; return ERANGE; }
    /* unsigned differences in each direction: no signed overflow for extreme timestamps */
    if (ts > now_ms ? ts - now_ms > 100 : now_ms - ts > s->max_age_ms) { s->rejected_stale++; return ETIMEDOUT; }
    s->last_seq = seq;
    while (*end == ' ') end++;
    *body = end;
    return 0;
}

/*
 * aurora_reader InfluxDB field names (OCUDU), see aurora_reader_names.h.
 */

#include "aurora_reader_names.h"

#include <stdio.h>
#include <string.h>

#define MAX_TOKENS 32
#define MAX_NAME   256

typedef struct {
    const char *measurement;
    const char *layer;
    const char *strip[3]; /* layer words a field may start with, dropped from the KPI part */
} layer_t;

static const layer_t k_layers[] = {
    {"aurora_aerial", "PHY", {"phy"}},
    {"aurora_phy", "PHY", {"phy"}},
    {"aurora_l1_fapi", "FAPI", {"l1", "fapi"}},
    {"aurora_mac", "MAC", {"mac"}},
    {"aurora_ue", "MAC", {NULL}},
    {"aurora_csi", "MAC", {NULL}},
    {"aurora_sched", "MAC", {NULL}},
    {"aurora_du_cell", "MAC", {NULL}},
    {"aurora_cu_du", "CUCP", {"cucp"}}, /* f1c_, pdcp_, gtp_ fields: see aurora_influx_field_name() */
    {"aurora_du_high", "DUHIGH", {"duh"}},
    {"aurora_rlc", "RLC", {"rlc"}},
    {"aurora_rlc_rb", "RLC", {NULL}},
    {"aurora_pdcp", "PDCP", {"pdcp"}},
    {"aurora_pdcp_rb", "PDCP", {NULL}},
    {"aurora_f1u", "F1U", {"f1u"}},
    {"aurora_f1c", "F1AP", {"f1c"}},
    {"aurora_gtp", "GTPU", {"gtp"}},
    {"aurora_gtp_tunnel", "GTPU", {NULL}},
    {"aurora_ngap", "NGAP", {"ngap"}},
    {"aurora_rrc", "RRC", {"rrc"}},
    {"aurora_cucp", "CUCP", {"cucp"}},
    {"aurora_cucp_ue", "CUCP", {NULL}},
    {"aurora_handover", "HO", {"ho"}},
    {"aurora_handover_du", "HO", {"ho"}},
    {"aurora_meas", "MEAS", {"meas"}},
    {"aurora_ue_meas", "MEAS", {"meas"}},
    {"aurora_kpm", "KPM", {NULL}},
    {"aurora_rc", "RC", {NULL}},
    {"aurora_bufpool", "PLATFORM", {NULL}},
    {"aurora_rusage", "PLATFORM", {NULL}},
    {"aurora_infra", "PLATFORM", {"infra"}},
    {"aurora_thread", "PLATFORM", {NULL}},
    {"aurora_flow", "PLATFORM", {NULL}},
};

static const layer_t *layer_of(const char *measurement)
{
    for (size_t i = 0; i < sizeof(k_layers) / sizeof(k_layers[0]); i++)
        if (!strcmp(k_layers[i].measurement, measurement))
            return &k_layers[i];
    return NULL;
}

static int is(const char *t, const char *w) { return !strcmp(t, w); }

static int has(char *const *tok, int n, const char *w)
{
    for (int i = 0; i < n; i++)
        if (is(tok[i], w))
            return 1;
    return 0;
}

static int has_any(char *const *tok, int n, const char *const *words)
{
    for (; *words; words++)
        if (has(tok, n, *words))
            return 1;
    return 0;
}

/* tx / rx, also glued to pdu / sdu (txpdu, rxsdu); 't' or 'r' when found, else 0. */
static char side_of(char *const *tok, int n)
{
    for (int i = 0; i < n; i++) {
        if (is(tok[i], "tx") || !strcmp(tok[i], "txpdu") || !strcmp(tok[i], "txsdu"))
            return 't';
        if (is(tok[i], "rx") || !strcmp(tok[i], "rxpdu") || !strcmp(tok[i], "rxsdu"))
            return 'r';
    }
    return 0;
}

/* Direction of a KPI that names none: "DL", "UL" or NULL. @tok excludes explicit dl / ul tokens. */
static const char *implied_direction(const char *layer, char *const *tok, int n)
{
    static const char *const ul_channels[] = {"pusch", "pucch", "prach", "srs", "ulsch", "bsr", "phr", "ta", "sr",
                                              NULL};
    static const char *const dl_channels[] = {"pdsch", "cqi", "ri", "pmi", "li", "csi", NULL};
    int l1l2 = is(layer, "PHY") || is(layer, "MAC") || is(layer, "FAPI");

    if (l1l2 && has_any(tok, n, ul_channels))
        return "UL";
    if (l1l2 && has_any(tok, n, dl_channels))
        return "DL";
    if (is(layer, "MAC") && n > 0 && (is(tok[0], "sinr") || is(tok[0], "snr")))
        return "UL";
    if (is(layer, "PHY") && has(tok, n, "uplane"))
        return side_of(tok, n) == 't' ? "DL" : "UL";
    if (is(layer, "FAPI")) {
        static const char *const ul_msgs[] = {"crc", "rach", "uci", "rx", NULL};
        if (has_any(tok, n, ul_msgs))
            return "UL";
        if (has(tok, n, "tx"))
            return "DL";
    }
    if (is(layer, "FH") && n > 0 && (is(tok[0], "rx") || is(tok[0], "tx")))
        return is(tok[0], "rx") ? "UL" : "DL";
    if (is(layer, "MAC")) {
        static const char *const ul_events[] = {"crc", "ce", "uci", NULL};
        static const char *const dl_events[] = {"srb0", "srb1", "tx", NULL};
        if (has_any(tok, n, ul_events))
            return "UL";
        if (has_any(tok, n, dl_events))
            return "DL";
    }
    if ((is(layer, "RLC") || is(layer, "PDCP")) && has(tok, n, "lost"))
        return "UL";
    if (is(layer, "RLC")) {
        static const char *const dl_tx[] = {"hol", "retx", "retransmit", "stall", "pull", "txbuf", NULL};
        if (has_any(tok, n, dl_tx))
            return "DL";
        if (has(tok, n, "rxbuf"))
            return "UL";
    }
    char side = side_of(tok, n);
    if (side && (is(layer, "PDCP") || is(layer, "RLC")))
        return side == 't' ? "DL" : "UL";
    if (side && is(layer, "GTPU"))
        return side == 'r' ? "DL" : "UL";
    return NULL;
}

/* KPM names carry the direction as a Dl/Ul suffix (DRB.UEThpDl, RRU.PrbUsedUl), as PDSCH/PUSCH, or as "UL-". */
static const char *kpm_name(const char *field, char *out, size_t out_len)
{
    size_t n = strlen(field);
    if (n > 2 && (!strcmp(field + n - 2, "Dl") || !strcmp(field + n - 2, "Ul"))) {
        snprintf(out, out_len, "KPM_%s_%.*s", field[n - 2] == 'D' ? "DL" : "UL", (int)(n - 2), field);
    } else if (strstr(field, "PDSCH")) {
        snprintf(out, out_len, "KPM_DL_%s", field);
    } else if (strstr(field, "PUSCH") || strstr(field, "UL-")) {
        snprintf(out, out_len, "KPM_UL_%s", field);
    } else {
        snprintf(out, out_len, "KPM_%s", field);
    }
    return out;
}

const char *aurora_influx_field_name(const char *measurement, const char *field, int strip_layer, char *out,
                                     size_t out_len)
{
    const layer_t *l = layer_of(measurement);
    if (!l) {
        snprintf(out, out_len, "%s", field);
        return out;
    }
    if (!strcmp(measurement, "aurora_kpm"))
        return kpm_name(field, out, out_len);

    char  copy[MAX_NAME];
    char *tok[MAX_TOKENS];
    int   n = 0;
    snprintf(copy, sizeof(copy), "%s", field);
    for (char *save = NULL, *t = strtok_r(copy, "_", &save); t && n < MAX_TOKENS; t = strtok_r(NULL, "_", &save))
        tok[n++] = t;

    const char        *layer = l->layer;
    const char *const *strip = l->strip;
    static const char *const none[] = {NULL};
    char                     fapi_l1[] = "l1";
    if (!strcmp(measurement, "aurora_aerial") && n > 0) {
        if (is(tok[0], "fapi")) {
            layer  = "FAPI";
            tok[0] = fapi_l1; /* L1 side of the FAPI boundary: FAPI_..._l1_l1l2_crc_ind */
            strip  = none;
        } else if (is(tok[0], "nic")) {
            layer = "FH";
            memmove(tok, tok + 1, sizeof(tok[0]) * (size_t)--n);
        } else if (is(tok[0], "power") || is(tok[0], "energy")) {
            layer = "PLATFORM";
        }
    }
    if (!strcmp(measurement, "aurora_cu_du") && n > 0) {
        static const struct { const char *word, *layer; } k_cu_du[] = {{"f1c", "F1AP"}, {"pdcp", "PDCP"}, {"gtp", "GTPU"}};
        for (size_t i = 0; i < sizeof(k_cu_du) / sizeof(k_cu_du[0]); i++) {
            if (is(tok[0], k_cu_du[i].word)) {
                layer = k_cu_du[i].layer;
                memmove(tok, tok + 1, sizeof(tok[0]) * (size_t)--n);
                break;
            }
        }
    }

    /* Explicit dl / ul token. */
    const char *dir = NULL;
    int         m   = 0;
    for (int i = 0; i < n; i++) {
        if (is(tok[i], "dl") || is(tok[i], "ul")) {
            if (!dir)
                dir = is(tok[i], "dl") ? "DL" : "UL";
            continue;
        }
        tok[m++] = tok[i];
    }
    n = m;
    if (!dir)
        dir = implied_direction(layer, tok, n);

    /* Layer words the name starts with. */
    int first = 0;
    if (strip_layer) {
        for (int again = 1; again && first < n;) {
            again = 0;
            for (int k = 0; k < 3 && strip[k]; k++) {
                if (is(tok[first], strip[k])) {
                    first++;
                    again = 1;
                    break;
                }
            }
        }
    }

    size_t len = (size_t)snprintf(out, out_len, "%s%s%s", layer, dir ? "_" : "", dir ? dir : "");
    for (int i = first; i < n && len < out_len; i++) {
        const char *t = tok[i];
        /* mbps -> throughput_mbps; brate_kbps / thp_mbps -> throughput_kbps / throughput_mbps. */
        if (is(t, "mbps") && !(i > first && (is(tok[i - 1], "thp") || is(tok[i - 1], "brate"))))
            t = "throughput_mbps";
        else if (is(t, "thp") && i + 1 < n && is(tok[i + 1], "mbps"))
            t = "throughput";
        else if (is(t, "brate") && i + 1 < n && is(tok[i + 1], "kbps"))
            t = "throughput";
        len += (size_t)snprintf(out + len, out_len - len, "_%s", t);
    }
    return out;
}

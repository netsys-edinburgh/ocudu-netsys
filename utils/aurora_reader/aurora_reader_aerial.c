/*
 * aurora_reader NVIDIA Aerial L1 scrape (OCUDU), see aurora_reader_aerial.h.
 *
 * Families kept (exact names, from cuPHY-CP cuphydriver/src/common/metrics.cpp, aerial-fh-driver/lib/metrics.cpp,
 * scfl2adapter/lib/scf_5g_fapi/scf_5g_fapi_metrics.cpp and the l1-metrics power sidecar):
 *   per 'cell'  aerial_cuphy_pdsch_tx_tb[_bytes]_total, aerial_cuphycp_pusch_rx_tb[_bytes|_crc_error]_total,
 *               aerial_cuphycp_slots_total{type}, aerial_cuphy_prach_rx_preambles_total,
 *               aerial_cuphycp_{early,on_time,late}_uplane_rx_packets_total[_srs],
 *               aerial_cuphycp_uplane_lost_prb_total{channel}, aerial_cuphycp_{cplane_tx,uplane_tx,uplane_rx}_
 *               {packets,bytes}_total, aerial_cuphycp_slot_processing_duration_us{channel} and
 *               aerial_cuphycp_nrofuesperslot{channel} (histograms: _sum and _count only)
 *   per 'nic'   aerial_cuphycp_net_{rx_dropped,rx_failed,rx_nombuf,tx_failed}_packets_total,
 *               aerial_cuphycp_net_tx_accu_sched_*_errors_total, aerial_cuphycp_net_tx_accu_sched_clock_queue_
 *               {jitter,wander}_ns
 *   FAPI        aerial_cuphycp_fapi_{rx,tx}_packets_total{msg_type} (summed over 'cell')
 *   power       netsys_node_power_watts{sensor,socket}, netsys_gpu_power_watts{sensor,gpu}
 */

#include "aurora_reader_aerial.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* ---------------------------------------------------------------- family table */

typedef enum { SCOPE_CELL, SCOPE_NODE } scope_t;
typedef enum { AGG_SUM, AGG_MAX } agg_t;

typedef struct {
    const char *name;   /* exact sample name */
    const char *lkey;   /* label that must match lval, NULL for none */
    const char *lval;
    scope_t     scope;  /* SCOPE_CELL: matched against --aerial-cells through the 'cell' label */
    int         slot;   /* AERIAL_RAW_* */
    agg_t       agg;    /* over the samples of one slot */
} family_t;

/* L2 to L1 (received by the L1) and L1 to L2 (sent by the L1) msg_type label values, in column order. The two
 * interference/noise names keep the stray ')' of the Aerial source. */
static const char *const k_fapi_l2l1[10] = {"PARAM.request",  "CONFIG.request", "START.request",   "STOP.request",
                                            "DL_TTI.request", "UL_TTI.request", "UL_DCI.request",  "TX_Data.request",
                                            "DLBFW_CVI.request", "ULBFW_CVI.request"};
static const char *const k_fapi_l1l2[12] = {"PARAM.response",
                                            "CONFIG.response",
                                            "STOP.indication",
                                            "ERROR.indication",
                                            "SLOT.indication",
                                            "RX_Data.indication",
                                            "CRC.indication",
                                            "UCI.indication",
                                            "SRS.indication",
                                            "RACH.indication",
                                            "SCF_FAPI_RX_PE_NOISE_VARIANCE_INDICATION)",
                                            "SCF_FAPI_RX_PF_234_INTEFERNCE_INDICATION)"};

#define C(name, k, v, slot) {name, k, v, SCOPE_CELL, slot, AGG_SUM}
#define N(name, k, v, slot, agg) {name, k, v, SCOPE_NODE, slot, agg}
static const family_t k_families[] = {
    C("aerial_cuphy_pdsch_tx_tb_total", NULL, NULL, AERIAL_RAW_PDSCH_TB),
    C("aerial_cuphy_pdsch_tx_tb_bytes_total", NULL, NULL, AERIAL_RAW_PDSCH_TB_BYTES),
    C("aerial_cuphycp_pusch_rx_tb_total", NULL, NULL, AERIAL_RAW_PUSCH_TB),
    C("aerial_cuphycp_pusch_rx_tb_bytes_total", NULL, NULL, AERIAL_RAW_PUSCH_TB_BYTES),
    C("aerial_cuphycp_pusch_rx_tb_crc_error_total", NULL, NULL, AERIAL_RAW_PUSCH_TB_CRC_ERR),
    C("aerial_cuphycp_slots_total", "type", "DL", AERIAL_RAW_DL_SLOTS),
    C("aerial_cuphycp_slots_total", "type", "UL", AERIAL_RAW_UL_SLOTS),
    C("aerial_cuphy_prach_rx_preambles_total", NULL, NULL, AERIAL_RAW_PRACH_PREAMBLES),
    C("aerial_cuphycp_early_uplane_rx_packets_total", NULL, NULL, AERIAL_RAW_UL_UPLANE_EARLY),
    C("aerial_cuphycp_on_time_uplane_rx_packets_total", NULL, NULL, AERIAL_RAW_UL_UPLANE_ONTIME),
    C("aerial_cuphycp_late_uplane_rx_packets_total", NULL, NULL, AERIAL_RAW_UL_UPLANE_LATE),
    C("aerial_cuphycp_early_uplane_rx_packets_total_srs", NULL, NULL, AERIAL_RAW_SRS_UPLANE_EARLY),
    C("aerial_cuphycp_on_time_uplane_rx_packets_total_srs", NULL, NULL, AERIAL_RAW_SRS_UPLANE_ONTIME),
    C("aerial_cuphycp_late_uplane_rx_packets_total_srs", NULL, NULL, AERIAL_RAW_SRS_UPLANE_LATE),
    C("aerial_cuphycp_uplane_lost_prb_total", "channel", "pusch", AERIAL_RAW_PUSCH_LOST_PRBS),
    C("aerial_cuphycp_uplane_lost_prb_total", "channel", "prach", AERIAL_RAW_PRACH_LOST_PRBS),
    C("aerial_cuphycp_uplane_lost_prb_total", "channel", "srs", AERIAL_RAW_SRS_LOST_PRBS),
    C("aerial_cuphycp_cplane_tx_packets_total", NULL, NULL, AERIAL_RAW_CPLANE_TX_PKTS),
    C("aerial_cuphycp_cplane_tx_bytes_total", NULL, NULL, AERIAL_RAW_CPLANE_TX_BYTES),
    C("aerial_cuphycp_uplane_tx_packets_total", NULL, NULL, AERIAL_RAW_UPLANE_TX_PKTS),
    C("aerial_cuphycp_uplane_tx_bytes_total", NULL, NULL, AERIAL_RAW_UPLANE_TX_BYTES),
    C("aerial_cuphycp_uplane_rx_packets_total", NULL, NULL, AERIAL_RAW_UPLANE_RX_PKTS),
    C("aerial_cuphycp_uplane_rx_bytes_total", NULL, NULL, AERIAL_RAW_UPLANE_RX_BYTES),
    C("aerial_cuphycp_slot_processing_duration_us_sum", "channel", "pdsch", AERIAL_RAW_PDSCH_PROC_SUM),
    C("aerial_cuphycp_slot_processing_duration_us_sum", "channel", "pusch", AERIAL_RAW_PUSCH_PROC_SUM),
    C("aerial_cuphycp_slot_processing_duration_us_sum", "channel", "pucch", AERIAL_RAW_PUCCH_PROC_SUM),
    C("aerial_cuphycp_slot_processing_duration_us_sum", "channel", "prach", AERIAL_RAW_PRACH_PROC_SUM),
    C("aerial_cuphycp_slot_processing_duration_us_count", "channel", "pdsch", AERIAL_RAW_PDSCH_PROC_CNT),
    C("aerial_cuphycp_slot_processing_duration_us_count", "channel", "pusch", AERIAL_RAW_PUSCH_PROC_CNT),
    C("aerial_cuphycp_slot_processing_duration_us_count", "channel", "pucch", AERIAL_RAW_PUCCH_PROC_CNT),
    C("aerial_cuphycp_slot_processing_duration_us_count", "channel", "prach", AERIAL_RAW_PRACH_PROC_CNT),
    C("aerial_cuphycp_nrofuesperslot_sum", "channel", "pdsch", AERIAL_RAW_PDSCH_UES_SUM),
    C("aerial_cuphycp_nrofuesperslot_sum", "channel", "pusch", AERIAL_RAW_PUSCH_UES_SUM),
    C("aerial_cuphycp_nrofuesperslot_count", "channel", "pdsch", AERIAL_RAW_PDSCH_UES_CNT),
    C("aerial_cuphycp_nrofuesperslot_count", "channel", "pusch", AERIAL_RAW_PUSCH_UES_CNT),
    N("aerial_cuphycp_net_rx_dropped_packets_total", NULL, NULL, AERIAL_RAW_NIC_RX_DROPPED, AGG_SUM),
    N("aerial_cuphycp_net_rx_failed_packets_total", NULL, NULL, AERIAL_RAW_NIC_RX_FAILED, AGG_SUM),
    N("aerial_cuphycp_net_rx_nombuf_packets_total", NULL, NULL, AERIAL_RAW_NIC_RX_NOMBUF, AGG_SUM),
    N("aerial_cuphycp_net_tx_failed_packets_total", NULL, NULL, AERIAL_RAW_NIC_TX_FAILED, AGG_SUM),
    N("aerial_cuphycp_net_tx_accu_sched_missed_interrupt_errors_total", NULL, NULL, AERIAL_RAW_NIC_TX_SCHED_MISSED_IRQ,
      AGG_SUM),
    N("aerial_cuphycp_net_tx_accu_sched_rearm_queue_errors_total", NULL, NULL, AERIAL_RAW_NIC_TX_SCHED_REARM_Q, AGG_SUM),
    N("aerial_cuphycp_net_tx_accu_sched_clock_queue_errors_total", NULL, NULL, AERIAL_RAW_NIC_TX_SCHED_CLOCK_Q, AGG_SUM),
    N("aerial_cuphycp_net_tx_accu_sched_timestamp_past_errors_total", NULL, NULL, AERIAL_RAW_NIC_TX_SCHED_TS_PAST,
      AGG_SUM),
    N("aerial_cuphycp_net_tx_accu_sched_timestamp_future_errors_total", NULL, NULL, AERIAL_RAW_NIC_TX_SCHED_TS_FUTURE,
      AGG_SUM),
    N("aerial_cuphycp_net_tx_accu_sched_clock_queue_jitter_ns", NULL, NULL, AERIAL_RAW_NIC_TX_SCHED_JITTER_NS, AGG_MAX),
    N("aerial_cuphycp_net_tx_accu_sched_clock_queue_wander_ns", NULL, NULL, AERIAL_RAW_NIC_TX_SCHED_WANDER_NS, AGG_MAX),
    N("netsys_node_power_watts", "sensor", "module", AERIAL_RAW_POWER_MODULE_W, AGG_SUM),
    N("netsys_node_power_watts", "sensor", "grace", AERIAL_RAW_POWER_GRACE_W, AGG_SUM),
    N("netsys_node_power_watts", "sensor", "cpu", AERIAL_RAW_POWER_CPU_W, AGG_SUM),
    N("netsys_node_power_watts", "sensor", "sysio", AERIAL_RAW_POWER_SYSIO_W, AGG_SUM),
    N("netsys_gpu_power_watts", "sensor", "gpu", AERIAL_RAW_POWER_GPU_W, AGG_SUM),
    N("netsys_gpu_power_watts", "sensor", "gpu_module", AERIAL_RAW_POWER_GPU_MODULE_W, AGG_SUM),
};
#undef C
#undef N

/* Raw node slots that are gauges (kept as read, never turned into deltas). */
static int node_is_gauge(int slot)
{
    return slot == AERIAL_RAW_NIC_TX_SCHED_JITTER_NS || slot == AERIAL_RAW_NIC_TX_SCHED_WANDER_NS ||
           slot >= AERIAL_RAW_POWER_MODULE_W;
}

/* ---------------------------------------------------------------- output columns */

/* Per-cell output columns (aerial_c<L>_<name>), AURORA_AERIAL_CELL_COLS entries. */
enum {
    COL_PDSCH_TB,
    COL_PDSCH_TB_BYTES,
    COL_DL_MBPS,
    COL_PUSCH_TB,
    COL_PUSCH_TB_BYTES,
    COL_UL_MBPS,
    COL_PUSCH_TB_CRC_ERR,
    COL_PUSCH_BLER,
    COL_DL_SLOTS,
    COL_UL_SLOTS,
    COL_PRACH_PREAMBLES,
    COL_UL_UPLANE_EARLY,
    COL_UL_UPLANE_ONTIME,
    COL_UL_UPLANE_LATE,
    COL_UL_UPLANE_LATE_PCT,
    COL_SRS_UPLANE_EARLY,
    COL_SRS_UPLANE_ONTIME,
    COL_SRS_UPLANE_LATE,
    COL_PUSCH_LOST_PRBS,
    COL_PRACH_LOST_PRBS,
    COL_SRS_LOST_PRBS,
    COL_CPLANE_TX_PKTS,
    COL_CPLANE_TX_BYTES,
    COL_UPLANE_TX_PKTS,
    COL_UPLANE_TX_BYTES,
    COL_UPLANE_RX_PKTS,
    COL_UPLANE_RX_BYTES,
    COL_PDSCH_PROC_AVG_US,
    COL_PUSCH_PROC_AVG_US,
    COL_PUCCH_PROC_AVG_US,
    COL_PRACH_PROC_AVG_US,
    COL_PDSCH_UES_PER_SLOT_AVG,
    COL_PUSCH_UES_PER_SLOT_AVG,
    COL_CELL_N
};
_Static_assert(COL_CELL_N == AURORA_AERIAL_CELL_COLS, "per-cell column count");

static const struct {
    const char *name;
    int         raw; /* plain counter delta of this raw slot, -1 for a derived column */
} k_cell_cols[COL_CELL_N] = {
    {"pdsch_tb", AERIAL_RAW_PDSCH_TB},
    {"pdsch_tb_bytes", AERIAL_RAW_PDSCH_TB_BYTES},
    {"dl_mbps", -1},
    {"pusch_tb", AERIAL_RAW_PUSCH_TB},
    {"pusch_tb_bytes", AERIAL_RAW_PUSCH_TB_BYTES},
    {"ul_mbps", -1},
    {"pusch_tb_crc_err", AERIAL_RAW_PUSCH_TB_CRC_ERR},
    {"pusch_bler", -1},
    {"dl_slots", AERIAL_RAW_DL_SLOTS},
    {"ul_slots", AERIAL_RAW_UL_SLOTS},
    {"prach_preambles", AERIAL_RAW_PRACH_PREAMBLES},
    {"ul_uplane_early", AERIAL_RAW_UL_UPLANE_EARLY},
    {"ul_uplane_ontime", AERIAL_RAW_UL_UPLANE_ONTIME},
    {"ul_uplane_late", AERIAL_RAW_UL_UPLANE_LATE},
    {"ul_uplane_late_pct", -1},
    {"srs_uplane_early", AERIAL_RAW_SRS_UPLANE_EARLY},
    {"srs_uplane_ontime", AERIAL_RAW_SRS_UPLANE_ONTIME},
    {"srs_uplane_late", AERIAL_RAW_SRS_UPLANE_LATE},
    {"pusch_lost_prbs", AERIAL_RAW_PUSCH_LOST_PRBS},
    {"prach_lost_prbs", AERIAL_RAW_PRACH_LOST_PRBS},
    {"srs_lost_prbs", AERIAL_RAW_SRS_LOST_PRBS},
    {"cplane_tx_pkts", AERIAL_RAW_CPLANE_TX_PKTS},
    {"cplane_tx_bytes", AERIAL_RAW_CPLANE_TX_BYTES},
    {"uplane_tx_pkts", AERIAL_RAW_UPLANE_TX_PKTS},
    {"uplane_tx_bytes", AERIAL_RAW_UPLANE_TX_BYTES},
    {"uplane_rx_pkts", AERIAL_RAW_UPLANE_RX_PKTS},
    {"uplane_rx_bytes", AERIAL_RAW_UPLANE_RX_BYTES},
    {"pdsch_proc_avg_us", -1},
    {"pusch_proc_avg_us", -1},
    {"pucch_proc_avg_us", -1},
    {"prach_proc_avg_us", -1},
    {"pdsch_ues_per_slot_avg", -1},
    {"pusch_ues_per_slot_avg", -1},
};

/* Node output columns (aerial_<name>), AURORA_AERIAL_NODE_COLS entries. */
enum {
    NCOL_SCRAPE_OK,
    NCOL_SCRAPE_MS,
    NCOL_DT_MS,
    NCOL_NIC_FIRST, /* AERIAL_RAW_NIC_RX_DROPPED .. AERIAL_RAW_NIC_TX_SCHED_WANDER_NS */
    NCOL_FAPI_FIRST    = NCOL_NIC_FIRST + (AERIAL_RAW_FAPI_L2L1_FIRST - AERIAL_RAW_NIC_RX_DROPPED),
    NCOL_POWER_FIRST   = NCOL_FAPI_FIRST + 22,
    NCOL_PHY_MBPS      = NCOL_POWER_FIRST + (AERIAL_RAW_NODE_N - AERIAL_RAW_POWER_MODULE_W),
    NCOL_ENERGY_PER_MBIT_MJ,
    NCOL_GPU_ENERGY_PER_MBIT_MJ,
    NCOL_NODE_N
};
_Static_assert(NCOL_NODE_N == AURORA_AERIAL_NODE_COLS, "node column count");
/* The node columns from NCOL_NIC_FIRST to NCOL_PHY_MBPS map one to one onto the raw node slots. */
_Static_assert(NCOL_PHY_MBPS - NCOL_NIC_FIRST == AERIAL_RAW_NODE_N, "node columns follow the raw node slots");

static const char *const k_nic_cols[] = {"nic_rx_dropped",         "nic_rx_failed",          "nic_rx_nombuf",
                                         "nic_tx_failed",          "nic_tx_sched_missed_irq", "nic_tx_sched_rearm_q",
                                         "nic_tx_sched_clock_q",   "nic_tx_sched_ts_past",   "nic_tx_sched_ts_future",
                                         "nic_tx_sched_jitter_ns", "nic_tx_sched_wander_ns"};
_Static_assert(sizeof(k_nic_cols) / sizeof(k_nic_cols[0]) == AERIAL_RAW_FAPI_L2L1_FIRST, "NIC column names");
static const char *const k_fapi_l2l1_cols[10] = {"param_req",  "config_req", "start_req",  "stop_req",  "dl_tti_req",
                                                 "ul_tti_req", "ul_dci_req", "tx_data_req", "dl_bfw_req", "ul_bfw_req"};
static const char *const k_fapi_l1l2_cols[12] = {"param_resp", "config_resp", "stop_ind", "error_ind",
                                                 "slot_ind",   "rx_data_ind", "crc_ind",  "uci_ind",
                                                 "srs_ind",    "rach_ind",    "pe_noise_ind", "pf234_interf_ind"};
static const char *const k_power_cols[] = {"power_module_w", "power_grace_w", "power_cpu_w",
                                           "power_sysio_w",  "power_gpu_w",   "power_gpu_module_w"};
_Static_assert(sizeof(k_power_cols) / sizeof(k_power_cols[0]) == AERIAL_RAW_NODE_N - AERIAL_RAW_POWER_MODULE_W,
               "power column names");

/* ---------------------------------------------------------------- configuration parsing */

int aurora_aerial_parse_cells(const char *list, char cells[][AURORA_AERIAL_CELL_LABEL_LEN], int max_cells)
{
    if (!list || !*list)
        return -1;
    int         n = 0;
    const char *p = list;
    while (*p) {
        const char *e = p;
        while (*e && *e != ',') e++;
        size_t len = (size_t)(e - p);
        if (len == 0 || len >= AURORA_AERIAL_CELL_LABEL_LEN || n >= max_cells)
            return -1;
        for (size_t i = 0; i < len; i++) {
            char c = p[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
                return -1;
        }
        memcpy(cells[n], p, len);
        cells[n][len] = '\0';
        n++;
        p = *e ? e + 1 : e;
    }
    return n;
}

int aurora_aerial_parse_url(const char *url, char *host, size_t host_len, char *port, size_t port_len, char *path,
                            size_t path_len)
{
    static const char scheme[] = "http://";
    if (!url || strncmp(url, scheme, sizeof(scheme) - 1) != 0)
        return -1;
    const char *h     = url + sizeof(scheme) - 1;
    const char *slash = strchr(h, '/');
    const char *end   = slash ? slash : h + strlen(h);
    const char *colon = NULL;
    for (const char *c = h; c < end; c++)
        if (*c == ':') colon = c;
    const char *hend = colon ? colon : end;
    if (hend == h || (size_t)(hend - h) >= host_len)
        return -1;
    memcpy(host, h, (size_t)(hend - h));
    host[hend - h] = '\0';
    if (colon) {
        size_t plen = (size_t)(end - colon - 1);
        if (plen == 0 || plen >= port_len)
            return -1;
        for (const char *c = colon + 1; c < end; c++)
            if (*c < '0' || *c > '9') return -1;
        memcpy(port, colon + 1, plen);
        port[plen] = '\0';
    } else {
        snprintf(port, port_len, "80");
    }
    const char *pth = slash ? slash : "/metrics";
    if (strlen(pth) >= path_len)
        return -1;
    snprintf(path, path_len, "%s", pth);
    return 0;
}

/* ---------------------------------------------------------------- HTTP response */

static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

/* Case-insensitive search of @needle in [s, end). */
static const char *find_ci(const char *s, const char *end, const char *needle)
{
    size_t n = strlen(needle);
    for (; s + n <= end; s++) {
        size_t i = 0;
        while (i < n && lower((unsigned char)s[i]) == lower((unsigned char)needle[i])) i++;
        if (i == n)
            return s;
    }
    return NULL;
}

/* Value of header @name ("\r\nname:") in the header block [hdr, end), or NULL. */
static const char *header_value(const char *hdr, const char *end, const char *name)
{
    char key[64];
    snprintf(key, sizeof(key), "\r\n%s:", name);
    const char *p = find_ci(hdr, end, key);
    if (!p)
        return NULL;
    p += strlen(key);
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    return p;
}

/* De-chunks [b, b + len) in place. Returns the body length, or -1 when malformed. */
static long dechunk(char *b, size_t len)
{
    size_t in = 0, out = 0;
    for (;;) {
        char  *e  = NULL;
        size_t at = in;
        while (at < len && b[at] != '\n') at++;
        if (at >= len)
            return -1;
        b[at]           = '\0';
        unsigned long n = strtoul(b + in, &e, 16);
        if (e == b + in)
            return -1;
        in = at + 1;
        if (n == 0)
            return (long)out;
        if (n > len - in)
            return -1;
        memmove(b + out, b + in, n);
        out += n;
        in += n;
        /* CRLF after the chunk data. */
        if (in < len && b[in] == '\r') in++;
        if (in < len && b[in] == '\n') in++;
    }
}

int aurora_aerial_http_body(char *resp, size_t len, char **body, size_t *body_len)
{
    if (len < 12 || strncmp(resp, "HTTP/1.", 7) != 0)
        return -1;
    int status = atoi(resp + 9);
    if (status < 100 || status > 999)
        return -1;
    const char *hend = NULL;
    for (size_t i = 0; i + 3 < len; i++) {
        if (resp[i] == '\r' && resp[i + 1] == '\n' && resp[i + 2] == '\r' && resp[i + 3] == '\n') {
            hend = resp + i;
            break;
        }
    }
    if (!hend)
        return -1;
    if (status != 200)
        return status;
    char  *b    = (char *)hend + 4;
    size_t blen = len - (size_t)(b - resp);
    /* Search the header block including its final CRLF so that the last header matches "\r\nname:". */
    const char *te = header_value(resp, hend + 2, "transfer-encoding");
    if (te && find_ci(te, hend + 2, "chunked")) {
        long n = dechunk(b, blen);
        if (n < 0)
            return -1;
        blen = (size_t)n;
    } else {
        const char *cl = header_value(resp, hend + 2, "content-length");
        if (cl) {
            unsigned long n = strtoul(cl, NULL, 10);
            if (n > blen)
                return -1; /* truncated */
            blen = n;
        }
    }
    *body     = b;
    *body_len = blen;
    return status;
}

/* ---------------------------------------------------------------- Prometheus text parser */

#define MAX_LABELS 8
#define MAX_LABEL_LEN 96

typedef struct {
    char key[MAX_LABEL_LEN];
    char val[MAX_LABEL_LEN];
} label_t;

static const char *label_get(const label_t *l, int n, const char *key)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(l[i].key, key)) return l[i].val;
    return NULL;
}

/* Parses the labels of "{k="v",...}" starting after '{'. Returns the position after '}', or NULL when malformed.
 * Labels beyond MAX_LABELS or longer than MAX_LABEL_LEN are truncated, which never matters for the kept ones. */
static const char *parse_labels(const char *p, const char *end, label_t *l, int *nl)
{
    *nl = 0;
    for (;;) {
        while (p < end && (*p == ' ' || *p == ',')) p++;
        if (p >= end)
            return NULL;
        if (*p == '}')
            return p + 1;
        label_t  tmp;
        label_t *dst = *nl < MAX_LABELS ? &l[*nl] : &tmp;
        size_t   k   = 0;
        while (p < end && *p != '=' && *p != ' ') {
            if (k + 1 < MAX_LABEL_LEN) dst->key[k++] = *p;
            p++;
        }
        dst->key[k] = '\0';
        while (p < end && *p == ' ') p++;
        if (p >= end || *p != '=')
            return NULL;
        p++;
        while (p < end && *p == ' ') p++;
        if (p >= end || *p != '"')
            return NULL;
        p++;
        size_t v = 0;
        while (p < end && *p != '"') {
            char c = *p++;
            if (c == '\\' && p < end) {
                c = *p++;
                if (c == 'n') c = '\n';
            }
            if (v + 1 < MAX_LABEL_LEN) dst->val[v++] = c;
        }
        if (p >= end)
            return NULL;
        p++; /* closing quote */
        dst->val[v] = '\0';
        if (*nl < MAX_LABELS) (*nl)++;
    }
}

static void raw_put(double *slot, unsigned char *present, double v, agg_t agg)
{
    if (!*present) {
        *slot    = v;
        *present = 1;
    } else if (agg == AGG_SUM) {
        *slot += v;
    } else if (v > *slot) {
        *slot = v;
    }
}

/* Handles one sample. Returns 1 when kept. */
static int keep_sample(const char *name, const label_t *l, int nl, double v,
                       const char cells[][AURORA_AERIAL_CELL_LABEL_LEN], int nof_cells, aurora_aerial_raw_t *raw)
{
    int rx = !strcmp(name, "aerial_cuphycp_fapi_rx_packets_total");
    if (rx || !strcmp(name, "aerial_cuphycp_fapi_tx_packets_total")) {
        const char *const *names = rx ? k_fapi_l2l1 : k_fapi_l1l2;
        int                n     = rx ? 10 : 12;
        int                first = rx ? AERIAL_RAW_FAPI_L2L1_FIRST : AERIAL_RAW_FAPI_L1L2_FIRST;
        const char        *mt    = label_get(l, nl, "msg_type");
        if (!mt)
            return 0;
        for (int k = 0; k < n; k++) {
            if (!strcmp(mt, names[k])) {
                raw_put(&raw->node[first + k], &raw->node_present[first + k], v, AGG_SUM);
                return 1;
            }
        }
        return 0;
    }
    for (size_t i = 0; i < sizeof(k_families) / sizeof(k_families[0]); i++) {
        const family_t *f = &k_families[i];
        if (strcmp(name, f->name) != 0)
            continue;
        if (f->lkey) {
            const char *lv = label_get(l, nl, f->lkey);
            if (!lv || strcmp(lv, f->lval) != 0)
                continue;
        }
        if (f->scope == SCOPE_NODE) {
            raw_put(&raw->node[f->slot], &raw->node_present[f->slot], v, f->agg);
            return 1;
        }
        const char *cell = label_get(l, nl, "cell");
        if (!cell)
            return 0;
        for (int c = 0; c < nof_cells; c++) {
            if (!strcmp(cell, cells[c])) {
                raw_put(&raw->cell[c][f->slot], &raw->cell_present[c][f->slot], v, f->agg);
                return 1;
            }
        }
        return 0;
    }
    return 0;
}

int aurora_aerial_parse(const char *text, size_t len, const char cells[][AURORA_AERIAL_CELL_LABEL_LEN], int nof_cells,
                        aurora_aerial_raw_t *raw)
{
    memset(raw, 0, sizeof(*raw));
    if (nof_cells > AURORA_AERIAL_MAX_CELLS)
        nof_cells = AURORA_AERIAL_MAX_CELLS;
    int         kept = 0;
    const char *p    = text;
    const char *end  = text + len;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        if (!eol) eol = end;
        const char *q = p;
        p             = eol + 1;
        while (q < eol && (*q == ' ' || *q == '\t')) q++;
        if (q >= eol || *q == '#')
            continue;
        char   name[128];
        size_t n = 0;
        while (q < eol && *q != '{' && *q != ' ' && *q != '\t') {
            if (n + 1 < sizeof(name)) name[n++] = *q;
            q++;
        }
        name[n] = '\0';
        label_t l[MAX_LABELS];
        int     nl = 0;
        if (q < eol && *q == '{') {
            q = parse_labels(q + 1, eol, l, &nl);
            if (!q)
                continue;
        }
        while (q < eol && (*q == ' ' || *q == '\t')) q++;
        if (q >= eol)
            continue;
        char   num[64];
        size_t k = 0;
        while (q < eol && *q != ' ' && *q != '\t' && *q != '\r' && k + 1 < sizeof(num)) num[k++] = *q++;
        num[k]    = '\0';
        char  *e  = NULL;
        double v  = strtod(num, &e);
        if (e == num || *e != '\0' || !isfinite(v))
            continue;
        kept += keep_sample(name, l, nl, v, cells, nof_cells, raw);
    }
    return kept;
}

/* ---------------------------------------------------------------- deltas and derived columns */

/* Delta of a counter: 1 and *d when both scrapes have it and it did not go back. */
static int delta(const double *prev_v, const unsigned char *prev_p, const double *cur_v, const unsigned char *cur_p,
                 int slot, double *d)
{
    if (!prev_v || !prev_p[slot] || !cur_p[slot] || cur_v[slot] < prev_v[slot])
        return 0;
    *d = cur_v[slot] - prev_v[slot];
    return 1;
}

static void set(double *v, unsigned char *p, int col, double x)
{
    v[col] = x;
    p[col] = 1;
}

void aurora_aerial_failed(double scrape_ms, aurora_aerial_values_t *out)
{
    uint64_t seq = out->seq;
    memset(out, 0, sizeof(*out));
    out->seq = seq;
    set(out->node, out->node_present, NCOL_SCRAPE_OK, 0);
    set(out->node, out->node_present, NCOL_SCRAPE_MS, scrape_ms);
}

void aurora_aerial_compute(const aurora_aerial_raw_t *prev, const aurora_aerial_raw_t *cur, double dt_ms,
                           double scrape_ms, int nof_cells, double infra_gpu_mw, aurora_aerial_values_t *out)
{
    uint64_t seq = out->seq;
    memset(out, 0, sizeof(*out));
    out->seq = seq;
    if (nof_cells > AURORA_AERIAL_MAX_CELLS)
        nof_cells = AURORA_AERIAL_MAX_CELLS;
    double *nv = out->node;
    unsigned char *np = out->node_present;
    set(nv, np, NCOL_SCRAPE_OK, 1);
    set(nv, np, NCOL_SCRAPE_MS, scrape_ms);
    if (prev && dt_ms > 0)
        set(nv, np, NCOL_DT_MS, dt_ms);

    double phy_mbps     = 0;
    int    phy_mbps_set = 0;
    for (int c = 0; c < nof_cells; c++) {
        const double        *pv = prev ? prev->cell[c] : NULL;
        const unsigned char *pp = prev ? prev->cell_present[c] : NULL;
        const double        *cv = cur->cell[c];
        const unsigned char *cp = cur->cell_present[c];
        double              *ov = out->cell[c];
        unsigned char       *op = out->cell_present[c];
        double               d[AERIAL_RAW_CELL_N];
        unsigned char        h[AERIAL_RAW_CELL_N];
        for (int s = 0; s < AERIAL_RAW_CELL_N; s++) h[s] = (unsigned char)delta(pv, pp, cv, cp, s, &d[s]);
        for (int k = 0; k < COL_CELL_N; k++)
            if (k_cell_cols[k].raw >= 0 && h[k_cell_cols[k].raw]) set(ov, op, k, d[k_cell_cols[k].raw]);
        if (dt_ms > 0) {
            if (h[AERIAL_RAW_PDSCH_TB_BYTES]) {
                set(ov, op, COL_DL_MBPS, 8.0 * d[AERIAL_RAW_PDSCH_TB_BYTES] / dt_ms / 1000.0);
                phy_mbps += ov[COL_DL_MBPS];
                phy_mbps_set = 1;
            }
            if (h[AERIAL_RAW_PUSCH_TB_BYTES]) {
                set(ov, op, COL_UL_MBPS, 8.0 * d[AERIAL_RAW_PUSCH_TB_BYTES] / dt_ms / 1000.0);
                phy_mbps += ov[COL_UL_MBPS];
                phy_mbps_set = 1;
            }
        }
        if (h[AERIAL_RAW_PUSCH_TB] && h[AERIAL_RAW_PUSCH_TB_CRC_ERR] && d[AERIAL_RAW_PUSCH_TB] > 0)
            set(ov, op, COL_PUSCH_BLER, d[AERIAL_RAW_PUSCH_TB_CRC_ERR] / d[AERIAL_RAW_PUSCH_TB]);
        if (h[AERIAL_RAW_UL_UPLANE_EARLY] && h[AERIAL_RAW_UL_UPLANE_ONTIME] && h[AERIAL_RAW_UL_UPLANE_LATE]) {
            double sum = d[AERIAL_RAW_UL_UPLANE_EARLY] + d[AERIAL_RAW_UL_UPLANE_ONTIME] + d[AERIAL_RAW_UL_UPLANE_LATE];
            if (sum > 0)
                set(ov, op, COL_UL_UPLANE_LATE_PCT, 100.0 * d[AERIAL_RAW_UL_UPLANE_LATE] / sum);
        }
        static const int avg[6][3] = {
            {COL_PDSCH_PROC_AVG_US, AERIAL_RAW_PDSCH_PROC_SUM, AERIAL_RAW_PDSCH_PROC_CNT},
            {COL_PUSCH_PROC_AVG_US, AERIAL_RAW_PUSCH_PROC_SUM, AERIAL_RAW_PUSCH_PROC_CNT},
            {COL_PUCCH_PROC_AVG_US, AERIAL_RAW_PUCCH_PROC_SUM, AERIAL_RAW_PUCCH_PROC_CNT},
            {COL_PRACH_PROC_AVG_US, AERIAL_RAW_PRACH_PROC_SUM, AERIAL_RAW_PRACH_PROC_CNT},
            {COL_PDSCH_UES_PER_SLOT_AVG, AERIAL_RAW_PDSCH_UES_SUM, AERIAL_RAW_PDSCH_UES_CNT},
            {COL_PUSCH_UES_PER_SLOT_AVG, AERIAL_RAW_PUSCH_UES_SUM, AERIAL_RAW_PUSCH_UES_CNT},
        };
        for (int k = 0; k < 6; k++)
            if (h[avg[k][1]] && h[avg[k][2]] && d[avg[k][2]] > 0)
                set(ov, op, avg[k][0], d[avg[k][1]] / d[avg[k][2]]);
    }

    for (int s = 0; s < AERIAL_RAW_NODE_N; s++) {
        int col = NCOL_NIC_FIRST + s;
        if (node_is_gauge(s)) {
            if (cur->node_present[s]) set(nv, np, col, cur->node[s]);
        } else {
            double d;
            if (delta(prev ? prev->node : NULL, prev ? prev->node_present : NULL, cur->node, cur->node_present, s, &d))
                set(nv, np, col, d);
        }
    }

    if (phy_mbps_set) {
        set(nv, np, NCOL_PHY_MBPS, phy_mbps);
        if (phy_mbps >= 1.0) {
            /* W / Mbps = J / Mbit. */
            if (cur->node_present[AERIAL_RAW_POWER_MODULE_W])
                set(nv, np, NCOL_ENERGY_PER_MBIT_MJ, 1000.0 * cur->node[AERIAL_RAW_POWER_MODULE_W] / phy_mbps);
            else if (infra_gpu_mw >= 0)
                /* mW / Mbps = mJ / Mbit: GPU only. */
                set(nv, np, NCOL_GPU_ENERGY_PER_MBIT_MJ, infra_gpu_mw / phy_mbps);
        }
    }
}

/* ---------------------------------------------------------------- CSV */

static void node_col_name(int col, char *out, size_t len)
{
    if (col == NCOL_SCRAPE_OK) snprintf(out, len, "scrape_ok");
    else if (col == NCOL_SCRAPE_MS) snprintf(out, len, "scrape_ms");
    else if (col == NCOL_DT_MS) snprintf(out, len, "dt_ms");
    else if (col < NCOL_FAPI_FIRST) snprintf(out, len, "%s", k_nic_cols[col - NCOL_NIC_FIRST]);
    else if (col < NCOL_FAPI_FIRST + 10) snprintf(out, len, "fapi_l2l1_%s", k_fapi_l2l1_cols[col - NCOL_FAPI_FIRST]);
    else if (col < NCOL_POWER_FIRST) snprintf(out, len, "fapi_l1l2_%s", k_fapi_l1l2_cols[col - NCOL_FAPI_FIRST - 10]);
    else if (col < NCOL_PHY_MBPS) snprintf(out, len, "%s", k_power_cols[col - NCOL_POWER_FIRST]);
    else if (col == NCOL_PHY_MBPS) snprintf(out, len, "phy_mbps");
    else if (col == NCOL_ENERGY_PER_MBIT_MJ) snprintf(out, len, "energy_per_mbit_mj");
    else snprintf(out, len, "gpu_energy_per_mbit_mj");
}

void aurora_aerial_write_header(FILE *fp, const char cells[][AURORA_AERIAL_CELL_LABEL_LEN], int nof_cells)
{
    char name[64];
    for (int k = 0; k < NCOL_NODE_N; k++) {
        node_col_name(k, name, sizeof(name));
        fprintf(fp, ",aerial_%s", name);
    }
    for (int c = 0; c < nof_cells && c < AURORA_AERIAL_MAX_CELLS; c++)
        for (int k = 0; k < COL_CELL_N; k++) fprintf(fp, ",aerial_c%s_%s", cells[c], k_cell_cols[k].name);
}

static void write_value(FILE *fp, double v, int present)
{
    if (!present) {
        fputc(',', fp);
    } else if (v == floor(v) && fabs(v) < 1e15) {
        fprintf(fp, ",%.0f", v);
    } else {
        fprintf(fp, ",%.3f", v);
    }
}

void aurora_aerial_write_row(FILE *fp, const aurora_aerial_values_t *v, int nof_cells)
{
    for (int k = 0; k < NCOL_NODE_N; k++) write_value(fp, v ? v->node[k] : 0, v ? v->node_present[k] : 0);
    for (int c = 0; c < nof_cells && c < AURORA_AERIAL_MAX_CELLS; c++)
        for (int k = 0; k < COL_CELL_N; k++)
            write_value(fp, v ? v->cell[c][k] : 0, v ? v->cell_present[c][k] : 0);
}

/* ---------------------------------------------------------------- HTTP client */

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* Waits for @events on @fd until @deadline_ms. Returns 1 when ready, 0 on timeout or error. */
static int wait_fd(int fd, short events, double deadline_ms)
{
    for (;;) {
        double left = deadline_ms - now_ms();
        if (left <= 0)
            return 0;
        struct pollfd pfd = {fd, events, 0};
        int           r   = poll(&pfd, 1, (int)ceil(left));
        if (r > 0)
            return (pfd.revents & (events | POLLHUP)) ? 1 : 0;
        if (r == 0)
            return 0;
        if (errno != EINTR)
            return 0;
    }
}

typedef struct {
    char             host[256], port[16], path[512];
    struct addrinfo *ai;
    char            *buf;
    size_t           cap;
} http_client_t;

/* GET of the configured URL. Returns the response length in c->buf, or -1. */
static long http_get(http_client_t *c, unsigned timeout_ms)
{
    double deadline = now_ms() + timeout_ms;
    if (!c->ai) {
        struct addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family   = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(c->host, c->port, &hints, &c->ai) != 0) {
            c->ai = NULL;
            return -1;
        }
    }
    int fd = socket(c->ai->ai_family, c->ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, c->ai->ai_protocol);
    if (fd < 0)
        return -1;
    long ret = -1;
    if (connect(fd, c->ai->ai_addr, c->ai->ai_addrlen) != 0) {
        if (errno != EINPROGRESS || !wait_fd(fd, POLLOUT, deadline))
            goto out;
        int       err = 0;
        socklen_t el  = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) != 0 || err != 0)
            goto out;
    }
    char req[1024];
    int  rn = snprintf(req, sizeof(req),
                       "GET %s HTTP/1.1\r\nHost: %s:%s\r\nAccept: text/plain\r\nConnection: close\r\n\r\n", c->path,
                       c->host, c->port);
    if (rn < 0 || (size_t)rn >= sizeof(req))
        goto out;
    for (int sent = 0; sent < rn;) {
        ssize_t w = send(fd, req + sent, (size_t)(rn - sent), MSG_NOSIGNAL);
        if (w > 0) {
            sent += (int)w;
        } else if (w < 0 && (errno == EAGAIN || errno == EINTR)) {
            if (!wait_fd(fd, POLLOUT, deadline)) goto out;
        } else {
            goto out;
        }
    }
    size_t len = 0;
    for (;;) {
        if (len + 1 >= c->cap) {
            if (c->cap >= AURORA_AERIAL_MAX_RESPONSE)
                goto out;
            size_t ncap = c->cap ? c->cap * 2 : 256 * 1024;
            if (ncap > AURORA_AERIAL_MAX_RESPONSE) ncap = AURORA_AERIAL_MAX_RESPONSE;
            char *nb = realloc(c->buf, ncap);
            if (!nb)
                goto out;
            c->buf = nb;
            c->cap = ncap;
        }
        ssize_t r = recv(fd, c->buf + len, c->cap - 1 - len, 0);
        if (r > 0) {
            len += (size_t)r;
        } else if (r == 0) {
            break;
        } else if (errno == EAGAIN || errno == EINTR) {
            if (!wait_fd(fd, POLLIN, deadline)) goto out;
        } else {
            goto out;
        }
    }
    c->buf[len] = '\0';
    ret         = (long)len;
out:
    close(fd);
    if (ret < 0 && c->ai) {
        /* Resolve again next time: the endpoint may have moved. */
        freeaddrinfo(c->ai);
        c->ai = NULL;
    }
    return ret;
}

/* ---------------------------------------------------------------- scraper thread */

static struct {
    int                    running;
    pthread_t              thread;
    pthread_mutex_t        mutex;
    pthread_cond_t         cond;
    int                    stop;
    unsigned               interval_ms, timeout_ms;
    char                   cells[AURORA_AERIAL_MAX_CELLS][AURORA_AERIAL_CELL_LABEL_LEN];
    int                    nof_cells;
    http_client_t          http;
    aurora_aerial_values_t latest;      /* under mutex */
    uint64_t               last_row_seq;
    double                 infra_gpu_mw; /* under mutex */
} g_aerial = {.mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .infra_gpu_mw = -1};

static void *scraper_main(void *arg)
{
    (void)arg;
    aurora_aerial_raw_t *raw[2]  = {calloc(1, sizeof(aurora_aerial_raw_t)), calloc(1, sizeof(aurora_aerial_raw_t))};
    aurora_aerial_values_t *vals = calloc(1, sizeof(aurora_aerial_values_t));
    if (!raw[0] || !raw[1] || !vals) {
        fprintf(stderr, "aurora_reader: aerial scrape out of memory\n");
        free(raw[0]);
        free(raw[1]);
        free(vals);
        return NULL;
    }
    int      cur = 0, have_prev = 0;
    double   prev_ms = 0;
    uint64_t seq     = 0, failures = 0;
    double   next    = now_ms();
    for (;;) {
        double t0  = now_ms();
        long   len = http_get(&g_aerial.http, g_aerial.timeout_ms);
        double t1  = now_ms();
        char  *body = NULL;
        size_t blen = 0;
        int    status = len >= 0 ? aurora_aerial_http_body(g_aerial.http.buf, (size_t)len, &body, &blen) : -1;
        pthread_mutex_lock(&g_aerial.mutex);
        double gpu_mw = g_aerial.infra_gpu_mw;
        pthread_mutex_unlock(&g_aerial.mutex);
        vals->seq = ++seq;
        if (status == 200) {
            aurora_aerial_parse(body, blen, (const char(*)[AURORA_AERIAL_CELL_LABEL_LEN])g_aerial.cells,
                                g_aerial.nof_cells, raw[cur]);
            aurora_aerial_compute(have_prev ? raw[cur ^ 1] : NULL, raw[cur], have_prev ? t0 - prev_ms : 0, t1 - t0,
                                  g_aerial.nof_cells, gpu_mw, vals);
            have_prev = 1;
            prev_ms   = t0;
            cur ^= 1;
        } else {
            aurora_aerial_failed(t1 - t0, vals);
            if (failures++ % 60 == 0)
                fprintf(stderr, "aurora_reader: aerial scrape of http://%s:%s%s failed (%s %d)\n", g_aerial.http.host,
                        g_aerial.http.port, g_aerial.http.path, len < 0 ? "no response" : "status", status);
        }
        pthread_mutex_lock(&g_aerial.mutex);
        g_aerial.latest = *vals;
        next += g_aerial.interval_ms;
        double now = now_ms();
        if (next < now) next = now + g_aerial.interval_ms; /* do not catch up after a stall */
        while (!g_aerial.stop) {
            double left = next - now_ms();
            if (left <= 0) break;
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            long long ns = (long long)ts.tv_nsec + (long long)(left * 1e6);
            ts.tv_sec += (time_t)(ns / 1000000000LL);
            ts.tv_nsec = (long)(ns % 1000000000LL);
            pthread_cond_timedwait(&g_aerial.cond, &g_aerial.mutex, &ts);
        }
        int stop = g_aerial.stop;
        pthread_mutex_unlock(&g_aerial.mutex);
        if (stop) break;
    }
    free(raw[0]);
    free(raw[1]);
    free(vals);
    return NULL;
}

int aurora_aerial_start(const aurora_aerial_cfg_t *cfg)
{
    if (g_aerial.running || !cfg || !cfg->url)
        return -1;
    http_client_t *h = &g_aerial.http;
    if (aurora_aerial_parse_url(cfg->url, h->host, sizeof(h->host), h->port, sizeof(h->port), h->path,
                                sizeof(h->path)) != 0) {
        fprintf(stderr, "aurora_reader: invalid --aerial-metrics-url '%s' (http://host:port/path)\n", cfg->url);
        return -1;
    }
    g_aerial.nof_cells = aurora_aerial_parse_cells(cfg->cells ? cfg->cells : "1", g_aerial.cells,
                                                   AURORA_AERIAL_MAX_CELLS);
    if (g_aerial.nof_cells <= 0) {
        fprintf(stderr, "aurora_reader: invalid --aerial-cells '%s'\n", cfg->cells);
        return -1;
    }
    g_aerial.interval_ms = cfg->interval_ms ? cfg->interval_ms : 1000;
    g_aerial.timeout_ms  = cfg->timeout_ms ? cfg->timeout_ms : 300;
    g_aerial.stop        = 0;
    memset(&g_aerial.latest, 0, sizeof(g_aerial.latest));
    g_aerial.last_row_seq = 0;
    if (pthread_create(&g_aerial.thread, NULL, scraper_main, NULL) != 0) {
        perror("aurora_reader: aerial scrape thread");
        return -1;
    }
    g_aerial.running = 1;
    fprintf(stderr, "aurora_reader: aerial scrape of http://%s:%s%s every %u ms (timeout %u ms), %d cell(s)\n",
            h->host, h->port, h->path, g_aerial.interval_ms, g_aerial.timeout_ms, g_aerial.nof_cells);
    return 0;
}

int aurora_aerial_enabled(void) { return g_aerial.running; }

void aurora_aerial_set_infra_gpu_power(double mw)
{
    pthread_mutex_lock(&g_aerial.mutex);
    g_aerial.infra_gpu_mw = mw;
    pthread_mutex_unlock(&g_aerial.mutex);
}

void aurora_aerial_csv_header(FILE *fp)
{
    if (g_aerial.running)
        aurora_aerial_write_header(fp, (const char(*)[AURORA_AERIAL_CELL_LABEL_LEN])g_aerial.cells, g_aerial.nof_cells);
}

int aurora_aerial_take(aurora_aerial_values_t *out)
{
    if (!g_aerial.running)
        return 0;
    pthread_mutex_lock(&g_aerial.mutex);
    int fresh = g_aerial.latest.seq != 0 && g_aerial.latest.seq != g_aerial.last_row_seq;
    if (fresh) {
        *out                  = g_aerial.latest;
        g_aerial.last_row_seq = out->seq;
    }
    pthread_mutex_unlock(&g_aerial.mutex);
    return fresh;
}

void aurora_aerial_csv_row(FILE *fp, const aurora_aerial_values_t *v)
{
    if (g_aerial.running)
        aurora_aerial_write_row(fp, v, g_aerial.nof_cells);
}

void aurora_aerial_stop(void)
{
    if (!g_aerial.running)
        return;
    pthread_mutex_lock(&g_aerial.mutex);
    g_aerial.stop = 1;
    pthread_cond_signal(&g_aerial.cond);
    pthread_mutex_unlock(&g_aerial.mutex);
    pthread_join(g_aerial.thread, NULL);
    g_aerial.running = 0;
    if (g_aerial.http.ai) {
        freeaddrinfo(g_aerial.http.ai);
        g_aerial.http.ai = NULL;
    }
    free(g_aerial.http.buf);
    g_aerial.http.buf = NULL;
    g_aerial.http.cap = 0;
}

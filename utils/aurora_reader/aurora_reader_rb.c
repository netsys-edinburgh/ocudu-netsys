/*
 * aurora_reader per-bearer output (OCUDU), see aurora_reader_rb.h.
 */

#include "aurora_reader_rb.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* Field set writer: appends "k=v" items separated by ','. A full buffer sets overflow and stops writing. */
typedef struct {
    char  *buf;
    size_t len, cap;
    int    overflow;
} fields_t;

static void put(fields_t *f, const char *key, const char *fmt, ...)
{
    if (f->overflow)
        return;
    int n = snprintf(f->buf + f->len, f->cap - f->len, "%s%s=", f->len ? "," : "", key);
    if (n < 0 || (size_t)n >= f->cap - f->len) {
        f->overflow = 1;
        return;
    }
    f->len += (size_t)n;
    va_list ap;
    va_start(ap, fmt);
    n = vsnprintf(f->buf + f->len, f->cap - f->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= f->cap - f->len) {
        f->overflow = 1;
        return;
    }
    f->len += (size_t)n;
}

static void put_u(fields_t *f, const char *key, uint64_t v)
{
    put(f, key, "%lu", (unsigned long)v);
}

/* bytes / pkts, left out when pkts == 0. */
static void put_mean(fields_t *f, const char *key, uint64_t bytes, uint64_t pkts)
{
    if (pkts != 0)
        put(f, key, "%.2f", (double)bytes / (double)pkts);
}

static void put_mbps(fields_t *f, const char *key, uint64_t bytes, uint32_t interval_ms)
{
    if (interval_ms != 0)
        put(f, key, "%.4f", (double)bytes * 8.0 / ((double)interval_ms * 1000.0));
}

/* <prefix>_nof, and <prefix>_avg_<unit> / <prefix>_max_<unit> when nof != 0. */
static void put_lat(fields_t *f, const char *prefix, const char *unit, uint32_t nof, double avg, uint32_t max)
{
    char key[48];
    snprintf(key, sizeof(key), "%s_nof", prefix);
    put_u(f, key, nof);
    if (nof == 0)
        return;
    snprintf(key, sizeof(key), "%s_avg_%s", prefix, unit);
    put(f, key, "%.2f", avg);
    snprintf(key, sizeof(key), "%s_max_%s", prefix, unit);
    put_u(f, key, max);
}

static int format_tags(char *tagset, size_t len, uint16_t ue_slot, uint32_t rnti, uint8_t rb, uint8_t rbid,
                       const char *mode)
{
    int n = snprintf(tagset, len, "ue_slot=%u,rnti=%u,rb=%s,rbid=%u,mode=%s", ue_slot, rnti, rb < 4 ? "srb" : "drb",
                     rbid, mode);
    return (n < 0 || (size_t)n >= len) ? -1 : 0;
}

static int ext_has(const struct aurora_metrics_ext *x, size_t end_offset)
{
    return x->version >= 5 && x->size >= end_offset;
}

int aurora_rb_collect_rlc(const struct aurora_metrics *m, aurora_rlc_rb_rec_t *recs)
{
    const struct aurora_metrics_ext *x = &m->ext;
    const int has_ext = ext_has(x, offsetof(struct aurora_metrics_ext, rlc_rb_ext) + sizeof(x->rlc_rb_ext));
    int       n       = 0;
    for (int i = 0; i < MAX_NO_UEs; i++) {
        for (int rb = 0; rb < MAX_RBS_PER_UE; rb++) {
            const aurora_rlc_radio_bearer_stats_t *r = &m->rlc_rb_stats[i][rb];
            if (r->rnti == 0)
                continue;
            aurora_rlc_rb_rec_t *rec = &recs[n++];
            memset(rec, 0, sizeof(*rec));
            rec->ue_slot = (uint16_t)i;
            rec->rb      = (uint8_t)rb;
            rec->stats   = *r;
            if (has_ext && x->rlc_rb_ext[i][rb].rnti == r->rnti) {
                rec->has_ext = 1;
                rec->ext     = x->rlc_rb_ext[i][rb];
            }
        }
    }
    return n;
}

int aurora_rb_collect_pdcp(const struct aurora_metrics *m, aurora_pdcp_rb_rec_t *recs)
{
    const struct aurora_metrics_ext *x = &m->ext;
    const int has_ext = ext_has(x, offsetof(struct aurora_metrics_ext, pdcp_rb_ext) + sizeof(x->pdcp_rb_ext));
    int       n       = 0;
    for (int i = 0; i < MAX_NO_UEs; i++) {
        for (int rb = 0; rb < MAX_RBS_PER_UE; rb++) {
            const aurora_pdcp_radio_bearer_stats_t *p = &m->pdcp_rb_stats[i][rb];
            if (p->rnti == 0)
                continue;
            aurora_pdcp_rb_rec_t *rec = &recs[n++];
            memset(rec, 0, sizeof(*rec));
            rec->ue_slot = (uint16_t)i;
            rec->rb      = (uint8_t)rb;
            rec->stats   = *p;
            if (has_ext && x->pdcp_rb_ext[i][rb].rnti == p->rnti) {
                rec->has_ext = 1;
                rec->ext     = x->pdcp_rb_ext[i][rb];
            }
        }
    }
    return n;
}

int aurora_rb_format_rlc_point(const aurora_rlc_rb_rec_t *rec, uint32_t interval_ms, char *tagset, size_t tagset_len,
                               char *fieldset, size_t fieldset_len)
{
    static const char *const modes[3] = {"am", "um", "tm"};
    const aurora_rlc_radio_bearer_stats_t *r = &rec->stats;
    if (format_tags(tagset, tagset_len, rec->ue_slot, r->rnti, rec->rb, r->rbid, r->mode < 3 ? modes[r->mode] : "um"))
        return -1;
    fields_t f = {fieldset, 0, fieldset_len, fieldset_len == 0};
    if (fieldset_len)
        fieldset[0] = '\0';
    put_u(&f, "txpdu_pkts", r->txpdu_pkts);
    put_u(&f, "txpdu_bytes", r->txpdu_bytes);
    put_u(&f, "txsdu_pkts", r->txsdu_pkts);
    put_u(&f, "txsdu_bytes", r->txsdu_bytes);
    put_u(&f, "rxpdu_pkts", r->rxpdu_pkts);
    put_u(&f, "rxpdu_bytes", r->rxpdu_bytes);
    put_u(&f, "rxsdu_pkts", r->rxsdu_pkts);
    put_u(&f, "rxsdu_bytes", r->rxsdu_bytes);
    put_u(&f, "rxpdu_lost_pkts", r->rxpdu_lost_pkts);
    put_u(&f, "rxpdu_dd_pkts", r->rxpdu_dd_pkts);
    put_u(&f, "rxpdu_ow_pkts", r->rxpdu_ow_pkts);
    put_u(&f, "txpdu_retx_pkts", r->txpdu_retx_pkts);
    put_u(&f, "txpdu_retx_bytes", r->txpdu_retx_bytes);
    put_u(&f, "txpdu_dd_pkts", r->txpdu_dd_pkts);
    put_u(&f, "txpdu_segmented", r->txpdu_segmented);
    put_u(&f, "txsdu_wt_us", r->txsdu_wt_us);
    put_u(&f, "rxsdu_wt_us", r->rxsdu_wt_us);
    put_u(&f, "txbuf_occ_bytes", r->txbuf_occ_bytes);
    put_u(&f, "rxbuf_occ_bytes", r->rxbuf_occ_bytes);
    put_u(&f, "retransmit_list_depth", r->retransmit_list_depth);
    put_u(&f, "tx_window_stall_events", r->tx_window_stall_events);
    put_u(&f, "dl_q_depth", r->pdcp_rlc_q_depth);
    put_u(&f, "ul_q_depth", r->rlc_pdcp_q_depth);
    put_mbps(&f, "thp_dl_mbps", r->txsdu_bytes, interval_ms);
    put_mbps(&f, "thp_ul_mbps", r->rxsdu_bytes, interval_ms);
    put_mean(&f, "avg_tx_sdu_bytes", r->txsdu_bytes, r->txsdu_pkts);
    put_mean(&f, "avg_tx_pdu_bytes", r->txpdu_bytes, r->txpdu_pkts);
    put_mean(&f, "avg_rx_sdu_bytes", r->rxsdu_bytes, r->rxsdu_pkts);
    put_mean(&f, "avg_rx_pdu_bytes", r->rxpdu_bytes, r->rxpdu_pkts);
    if (rec->has_ext) {
        const aurora_rlc_rb_ext_t *e = &rec->ext;
        put_u(&f, "tx_sdu_dropped", e->tx_sdu_dropped);
        put_u(&f, "tx_sdu_discarded", e->tx_sdu_discarded);
        put_u(&f, "tx_sdu_discard_failures", e->tx_sdu_discard_failures);
        put_u(&f, "rx_pdu_malformed", e->rx_pdu_malformed);
        put_lat(&f, "tx_sdu_lat", "us", e->tx_sdu_lat_nof, e->tx_sdu_lat_avg_us, e->tx_sdu_lat_max_us);
        put_lat(&f, "pull_lat", "ns", e->tx_pull_lat_nof, e->tx_pull_lat_avg_ns, e->tx_pull_lat_max_ns);
        put_lat(&f, "rx_sdu_lat", "us", e->rx_sdu_lat_nof, e->rx_sdu_lat_avg_us, e->rx_sdu_lat_max_us);
    }
    return f.overflow ? -1 : 0;
}

int aurora_rb_format_pdcp_point(const aurora_pdcp_rb_rec_t *rec, uint32_t interval_ms, char *tagset,
                                size_t tagset_len, char *fieldset, size_t fieldset_len)
{
    const aurora_pdcp_radio_bearer_stats_t *p = &rec->stats;
    if (format_tags(tagset, tagset_len, rec->ue_slot, p->rnti, rec->rb, p->rbid, p->mode == 0 ? "am" : "um"))
        return -1;
    fields_t f = {fieldset, 0, fieldset_len, fieldset_len == 0};
    if (fieldset_len)
        fieldset[0] = '\0';
    put_u(&f, "txpdu_pkts", p->txpdu_pkts);
    put_u(&f, "txpdu_bytes", p->txpdu_bytes);
    put_u(&f, "txsdu_pkts", p->txsdu_pkts);
    put_u(&f, "txsdu_bytes", p->txsdu_bytes);
    put_u(&f, "rxpdu_pkts", p->rxpdu_pkts);
    put_u(&f, "rxpdu_bytes", p->rxpdu_bytes);
    put_u(&f, "rxsdu_pkts", p->rxsdu_pkts);
    put_u(&f, "rxsdu_bytes", p->rxsdu_bytes);
    put_u(&f, "rxpdu_lost_pkts", p->rxpdu_lost_pkts);
    put_u(&f, "rxpdu_dd_pkts", p->rxpdu_dd_pkts);
    put_u(&f, "rxpdu_oo_pkts", p->rxpdu_oo_pkts);
    put_u(&f, "tx_proc_latency_us", p->tx_proc_latency_us);
    put_u(&f, "txsdu_wt_us", p->txsdu_wt_us);
    put_mbps(&f, "dl_mbps", p->txsdu_bytes, interval_ms);
    put_mbps(&f, "ul_mbps", p->rxsdu_bytes, interval_ms);
    if (rec->has_ext) {
        const aurora_pdcp_rb_ext_t *e = &rec->ext;
        put(&f, "tx_cpu_pct", "%.4f", (double)e->tx_cpu_pct);
        put(&f, "rx_cpu_pct", "%.4f", (double)e->rx_cpu_pct);
        put_u(&f, "tx_proc_nof", e->tx_proc_nof);
        if (e->tx_proc_nof)
            put(&f, "tx_proc_avg_ns", "%.1f", (double)e->tx_proc_avg_ns);
        put_u(&f, "rx_proc_nof", e->rx_proc_nof);
        if (e->rx_proc_nof)
            put(&f, "rx_proc_avg_ns", "%.1f", (double)e->rx_proc_avg_ns);
        put_lat(&f, "tx_sdu_lat", "us", e->tx_sdu_lat_nof, e->tx_sdu_lat_avg_us, e->tx_sdu_lat_max_us);
        put_lat(&f, "rx_sdu_lat", "us", e->rx_sdu_lat_nof, e->rx_sdu_lat_avg_us, e->rx_sdu_lat_max_us);
        put_u(&f, "rx_integrity_failed", e->rx_integrity_failed);
    }
    return f.overflow ? -1 : 0;
}

int aurora_rb_collect_gtp(const struct aurora_metrics *m, aurora_gtp_rec_t *recs)
{
    int n = 0;
    for (int i = 0; i < MAX_NO_UEs; i++) {
        for (int t = 0; t < MAX_RBS_PER_UE; t++) {
            const aurora_gtp_tunnel_stats_t *g = &m->gtp_tunnel_stats[i][t];
            if (g->rnti == 0)
                continue;
            aurora_gtp_rec_t *rec = &recs[n++];
            rec->ue_slot          = (uint16_t)i;
            rec->tunnel           = (uint8_t)t;
            rec->stats            = *g;
        }
    }
    return n;
}

int aurora_rb_format_gtp_point(const aurora_gtp_rec_t *rec, uint32_t interval_ms, char *tagset, size_t tagset_len,
                               char *fieldset, size_t fieldset_len)
{
    const aurora_gtp_tunnel_stats_t *g = &rec->stats;
    int n = snprintf(tagset, tagset_len, "ue_slot=%u,rnti=%u,tunnel=%u,qfi=%u", rec->ue_slot, g->rnti, rec->tunnel,
                     g->qfi);
    if (n < 0 || (size_t)n >= tagset_len)
        return -1;
    fields_t f = {fieldset, 0, fieldset_len, fieldset_len == 0};
    if (fieldset_len)
        fieldset[0] = '\0';
    put_u(&f, "teidgnb", g->teidgnb);
    put_u(&f, "teidupf", g->teidupf);
    put_u(&f, "tx_pkts", g->tx_pkts);
    put_u(&f, "tx_bytes", g->tx_bytes);
    put_u(&f, "tx_gpdupkts", g->tx_gpdupkts);
    put_u(&f, "tx_err_pkts", g->tx_err_pkts);
    put_u(&f, "rx_pkts", g->rx_pkts);
    put_u(&f, "rx_bytes", g->rx_bytes);
    put_u(&f, "rx_gpdupkts", g->rx_gpdupkts);
    put_u(&f, "rx_err_pkts", g->rx_err_pkts);
    put_u(&f, "rx_unkwn_teid_pkts", g->rx_unkwn_teid_pkts);
    put_u(&f, "tx_proc_latency_us", g->tx_proc_latency_us);
    put(&f, "tx_loss_rate", "%.6f", (double)g->tx_loss_rate);
    put(&f, "rx_loss_rate", "%.6f", (double)g->rx_loss_rate);
    /* The tunnel is the N3 tunnel of the CU-UP: RX is DL (from the UPF), TX is UL (towards the UPF). */
    put_mbps(&f, "dl_mbps", g->rx_bytes, interval_ms);
    put_mbps(&f, "ul_mbps", g->tx_bytes, interval_ms);
    return f.overflow ? -1 : 0;
}

/* Per-bearer CSV columns: the tags, then every field key of the RLC, PDCP and GTP-U points. */
static const char *const k_rb_csv_cols[] = {
    /* tags */
    "ue_slot", "rnti", "rb", "rbid", "mode", "tunnel", "qfi",
    /* RLC and PDCP common counters */
    "txpdu_pkts", "txpdu_bytes", "txsdu_pkts", "txsdu_bytes", "rxpdu_pkts", "rxpdu_bytes", "rxsdu_pkts",
    "rxsdu_bytes", "rxpdu_lost_pkts", "rxpdu_dd_pkts",
    /* RLC */
    "rxpdu_ow_pkts", "txpdu_retx_pkts", "txpdu_retx_bytes", "txpdu_dd_pkts", "txpdu_segmented", "txsdu_wt_us",
    "rxsdu_wt_us", "txbuf_occ_bytes", "rxbuf_occ_bytes", "retransmit_list_depth", "tx_window_stall_events",
    "dl_q_depth", "ul_q_depth", "thp_dl_mbps", "thp_ul_mbps", "avg_tx_sdu_bytes", "avg_tx_pdu_bytes",
    "avg_rx_sdu_bytes", "avg_rx_pdu_bytes", "tx_sdu_dropped", "tx_sdu_discarded", "tx_sdu_discard_failures",
    "rx_pdu_malformed", "tx_sdu_lat_nof", "tx_sdu_lat_avg_us", "tx_sdu_lat_max_us", "pull_lat_nof",
    "pull_lat_avg_ns", "pull_lat_max_ns", "rx_sdu_lat_nof", "rx_sdu_lat_avg_us", "rx_sdu_lat_max_us",
    /* PDCP */
    "rxpdu_oo_pkts", "tx_proc_latency_us", "dl_mbps", "ul_mbps", "tx_cpu_pct", "rx_cpu_pct", "tx_proc_nof",
    "tx_proc_avg_ns", "rx_proc_nof", "rx_proc_avg_ns", "rx_integrity_failed",
    /* GTP-U */
    "teidgnb", "teidupf", "tx_pkts", "tx_bytes", "tx_gpdupkts", "tx_err_pkts", "rx_pkts", "rx_bytes", "rx_gpdupkts",
    "rx_err_pkts", "rx_unkwn_teid_pkts", "tx_loss_rate", "rx_loss_rate"};

#define RB_CSV_NOF_COLS ((int)(sizeof(k_rb_csv_cols) / sizeof(k_rb_csv_cols[0])))

const char *const *aurora_rb_csv_columns(int *nof_cols)
{
    if (nof_cols)
        *nof_cols = RB_CSV_NOF_COLS;
    return k_rb_csv_cols;
}

void aurora_rb_write_csv_header(FILE *fp)
{
    fprintf(fp, "timestamp_us,kind");
    for (int i = 0; i < RB_CSV_NOF_COLS; i++)
        fprintf(fp, ",%s", k_rb_csv_cols[i]);
    fprintf(fp, "\n");
}

/* Stores the value of every "k=v" item of @list in the column of k. Values point into @copy. */
static void map_items(char *copy, const char **values)
{
    char *save = NULL;
    for (char *item = strtok_r(copy, ",", &save); item; item = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(item, '=');
        if (!eq)
            continue;
        *eq = '\0';
        for (int c = 0; c < RB_CSV_NOF_COLS; c++) {
            if (!strcmp(k_rb_csv_cols[c], item)) {
                values[c] = eq + 1;
                break;
            }
        }
    }
}

void aurora_rb_write_csv_row(FILE *fp, uint64_t timestamp_us, const char *kind, const char *tagset,
                             const char *fieldset)
{
    /* Tag and field values hold no ',': the formatters write numbers and fixed words only. */
    char        tags[256], fields[4096];
    const char *values[RB_CSV_NOF_COLS] = {0};
    snprintf(tags, sizeof(tags), "%s", tagset ? tagset : "");
    snprintf(fields, sizeof(fields), "%s", fieldset ? fieldset : "");
    map_items(tags, values);
    map_items(fields, values);
    fprintf(fp, "%lu,%s", (unsigned long)timestamp_us, kind);
    for (int c = 0; c < RB_CSV_NOF_COLS; c++)
        fprintf(fp, ",%s", values[c] ? values[c] : "");
    fprintf(fp, "\n");
}

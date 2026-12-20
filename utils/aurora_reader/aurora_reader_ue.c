/*
 * aurora_reader per-UE output (OCUDU), see aurora_reader_ue.h.
 */

#include "aurora_reader_ue.h"

#include <stdarg.h>
#include <stddef.h>
#include <string.h>

static const char *const k_delay_names[AURORA_SCHED_DELAY_KINDS] = {
    "ce_delay",       "crc_delay",      "pusch_harq_delay", "pucch_harq_delay", "sr_to_pusch_delay",
    "pdsch_distance", "pusch_distance", "srb0_flush_delay", "srb1_flush_delay"};

/* Fixed part of the field list; the scheduler delays follow as <delay>_nof, <delay>_avg_ms, <delay>_max_ms. */
static const char *const k_fixed_fields[] = {
    /* mac_ue_stats */
    "dl_mcs", "ul_mcs", "dl_brate_kbps", "ul_brate_kbps", "dl_prbs", "ul_prbs", "bsr", "phr", "wb_cqi", "ri",
    "pusch_snr", "pucch_snr", "dl_bler", "ul_bler", "dl_harq_round0", "dl_harq_round1", "dl_harq_round2",
    "dl_harq_round3", "ul_harq_round0", "ul_harq_round1", "ul_harq_round2", "ul_harq_round3", "ul_failure",
    /* ext.csi */
    "csi_reports", "csi_invalid_reports",
    /* ext.ul_phy (extension version 3), interval average in dBFS */
    "pusch_rsrp", "pusch_rssi", "pucch_rsrp", "pucch_rssi",
    /* ext.sched_ue (extension version 4) */
    "dl_harq_ack", "dl_harq_nack", "ul_crc_ok", "ul_crc_nok", "ta_tc", "srs_ta_tc", "pucch_ta_tc", "dl_bo_bytes",
    "dl_bo_srb_bytes"};

/* Appended after the scheduler delays, so that the earlier columns of the per-UE CSV keep their position. */
static const char *const k_tail_fields[] = {
    /* mac_ue_stats: MCS tables, interval volumes, HARQ rounds 4..7 and errors, UL DTX */
    "dl_mcs_table", "ul_mcs_table", "dl_max_mcs", "dl_tbs_bytes", "ul_tbs_bytes", "dl_sdu_bytes", "ul_sdu_bytes",
    "dl_retx_prbs", "ul_retx_prbs", "dl_harq_round4", "dl_harq_round5", "dl_harq_round6", "dl_harq_round7",
    "ul_harq_round4", "ul_harq_round5", "ul_harq_round6", "ul_harq_round7", "dl_harq_errors", "ul_harq_errors",
    "ulsch_dtx", "pusch_consec_dtx", "pucch_consec_dtx",
    /* fapi_ue_metrics: last scheduled PDU of the interval */
    "fapi_dl_mcs", "fapi_dl_prb", "fapi_dl_tbs", "fapi_ul_mcs", "fapi_ul_prb", "fapi_ul_tbs",
    /* ext.csi: content of the last CSI report */
    "csi_ri", "csi_li", "csi_wb_cqi_tb1", "csi_wb_cqi_tb2", "csi_sb_cqi_diff_avg", "csi_pmi_type", "csi_pmi_i11",
    "csi_pmi_i2", "csi_l1_rsrp_best_dbm",
    /* ext.ul_phy: report counts and extremes, invalid UCI decodes */
    "pusch_rsrp_nof", "pusch_rsrp_min", "pusch_rsrp_max", "pusch_rssi_nof", "pusch_rssi_min", "pusch_rssi_max",
    "pucch_rsrp_nof", "pucch_rsrp_min", "pucch_rsrp_max", "pucch_rssi_nof", "pucch_rssi_min", "pucch_rssi_max",
    "invalid_harq_pucch_f0f1", "invalid_harq_pucch_f2f3f4", "invalid_harq_pusch", "invalid_csi_pucch_f2f3f4",
    "invalid_csi_pusch",
    /* ext.ue_ext (extension version 9) */
    "dl_harq_dtx"};

#define NOF_FIXED_FIELDS ((int)(sizeof(k_fixed_fields) / sizeof(k_fixed_fields[0])))
#define NOF_TAIL_FIELDS  ((int)(sizeof(k_tail_fields) / sizeof(k_tail_fields[0])))
#define NOF_DELAY_FIELDS (3 * AURORA_SCHED_DELAY_KINDS)
#define NOF_FIELDS       (NOF_FIXED_FIELDS + NOF_DELAY_FIELDS + NOF_TAIL_FIELDS)

_Static_assert(NOF_FIELDS <= AURORA_UE_MAX_FIELDS, "AURORA_UE_MAX_FIELDS too small");

static char  g_delay_field_names[3 * AURORA_SCHED_DELAY_KINDS][40];
static const char *g_field_names[NOF_FIELDS];

const char *const *aurora_ue_field_names(int *nof_fields)
{
    if (!g_field_names[0]) {
        for (int i = 0; i < NOF_FIXED_FIELDS; i++)
            g_field_names[i] = k_fixed_fields[i];
        for (int k = 0; k < AURORA_SCHED_DELAY_KINDS; k++) {
            static const char *const suffix[3] = {"nof", "avg_ms", "max_ms"};
            for (int s = 0; s < 3; s++) {
                char *n = g_delay_field_names[3 * k + s];
                snprintf(n, sizeof(g_delay_field_names[0]), "%s_%s", k_delay_names[k], suffix[s]);
                g_field_names[NOF_FIXED_FIELDS + 3 * k + s] = n;
            }
        }
        for (int i = 0; i < NOF_TAIL_FIELDS; i++)
            g_field_names[NOF_FIXED_FIELDS + NOF_DELAY_FIELDS + i] = k_tail_fields[i];
    }
    if (nof_fields)
        *nof_fields = NOF_FIELDS;
    return g_field_names;
}

/* Row writer: appends one value per call, in field order. */
typedef struct {
    aurora_ue_row_t *row;
    int              n;
} row_writer_t;

static void put_u(row_writer_t *w, uint64_t v)
{
    snprintf(w->row->values[w->n++], AURORA_UE_VALUE_LEN, "%lu", (unsigned long)v);
}
static void put_i(row_writer_t *w, int64_t v)
{
    snprintf(w->row->values[w->n++], AURORA_UE_VALUE_LEN, "%ld", (long)v);
}
static void put_f(row_writer_t *w, double v, int decimals)
{
    snprintf(w->row->values[w->n++], AURORA_UE_VALUE_LEN, "%.*f", decimals, v);
}
static void put_none(row_writer_t *w, int count)
{
    for (int i = 0; i < count; i++)
        w->row->values[w->n++][0] = '\0';
}

static int ext_has(const struct aurora_metrics_ext *x, uint32_t version, size_t end_offset)
{
    return x->version >= version && x->size >= end_offset;
}

int aurora_ue_collect(const struct aurora_metrics *m, aurora_ue_row_t *rows)
{
    aurora_ue_field_names(NULL);
    const struct aurora_metrics_ext *x = &m->ext;
    const int has_csi    = ext_has(x, 1, offsetof(struct aurora_metrics_ext, csi) + sizeof(x->csi));
    const int has_ul_phy = ext_has(x, 3, offsetof(struct aurora_metrics_ext, ul_phy) + sizeof(x->ul_phy));
    const int has_sched  = ext_has(x, 4, offsetof(struct aurora_metrics_ext, sched_ue) + sizeof(x->sched_ue));
    const int has_ue_ext = ext_has(x, 9, offsetof(struct aurora_metrics_ext, ue_ext) + sizeof(x->ue_ext));
    const double interval_ms = m->collection_interval_ms != 0 ? (double)m->collection_interval_ms : 0.0;

    int nof_rows = 0;
    for (uint32_t i = 0; i < MAX_NO_UEs; i++) {
        const aurora_mac_ue_stats_t *u = &m->mac_ue_stats[i];
        if (u->rnti == 0)
            continue;
        aurora_ue_row_t *row = &rows[nof_rows++];
        row_writer_t     w   = {row, 0};
        row->ue_slot         = i;
        row->rnti            = u->rnti;

        put_u(&w, u->dl_mcs1);
        put_u(&w, u->ul_mcs1);
        /* Bytes per ms times 8 is kbit/s. */
        if (interval_ms > 0) {
            put_f(&w, (double)u->dl_aggr_tbs * 8.0 / interval_ms, 2);
            put_f(&w, (double)u->ul_aggr_tbs * 8.0 / interval_ms, 2);
        } else {
            put_none(&w, 2);
        }
        put_u(&w, u->dl_aggr_prb);
        put_u(&w, u->ul_aggr_prb);
        put_u(&w, u->bsr);
        put_i(&w, u->phr);
        put_u(&w, u->wb_cqi);
        put_u(&w, u->ri);
        put_f(&w, u->pusch_snr, 2);
        put_f(&w, u->pucch_snr, 2);
        put_f(&w, u->dl_bler, 4);
        put_f(&w, u->ul_bler, 4);
        for (int r = 0; r < 4; r++)
            put_u(&w, u->dl_harq_rounds[r]);
        for (int r = 0; r < 4; r++)
            put_u(&w, u->ul_harq_rounds[r]);
        put_u(&w, u->ul_failure);

        const aurora_csi_ue_stats_t *c = &x->csi[i];
        if (has_csi && c->rnti == u->rnti) {
            put_u(&w, c->nof_reports);
            put_u(&w, c->nof_invalid_reports);
        } else {
            put_none(&w, 2);
        }

        const aurora_ul_phy_ue_stats_t *p = &x->ul_phy[i];
        if (has_ul_phy && p->rnti == u->rnti) {
            const aurora_ul_power_t *pw[4] = {&p->pusch_rsrp, &p->pusch_rssi, &p->pucch_rsrp, &p->pucch_rssi};
            for (int k = 0; k < 4; k++) {
                if (pw[k]->nof != 0)
                    put_f(&w, pw[k]->avg, 2);
                else
                    put_none(&w, 1);
            }
        } else {
            put_none(&w, 4);
        }

        const aurora_sched_ue_stats_t *s = &x->sched_ue[i];
        if (has_sched && s->rnti == u->rnti) {
            put_u(&w, s->dl_harq_ack);
            put_u(&w, s->dl_harq_nack);
            put_u(&w, s->ul_crc_ok);
            put_u(&w, s->ul_crc_nok);
            put_i(&w, s->ta_tc);
            put_i(&w, s->srs_ta_tc);
            put_i(&w, s->pucch_ta_tc);
            put_u(&w, s->dl_bo_bytes);
            put_u(&w, s->dl_bo_srb_bytes);
            for (int k = 0; k < AURORA_SCHED_DELAY_KINDS; k++) {
                const aurora_delay_t *d = &s->delay[k];
                put_u(&w, d->nof);
                if (d->nof != 0) {
                    put_f(&w, d->avg_ms, 3);
                    put_f(&w, d->max_ms, 3);
                } else {
                    put_none(&w, 2);
                }
            }
        } else {
            put_none(&w, 9 + 3 * AURORA_SCHED_DELAY_KINDS);
        }

        put_u(&w, u->dl_mcs2);
        put_u(&w, u->ul_mcs2);
        put_u(&w, u->dl_max_mcs);
        put_u(&w, u->dl_aggr_tbs);
        put_u(&w, u->ul_aggr_tbs);
        put_u(&w, u->dl_aggr_bytes_sdus);
        put_u(&w, u->ul_aggr_bytes_sdus);
        put_u(&w, u->dl_aggr_retx_prb);
        put_u(&w, u->ul_aggr_retx_prb);
        for (int r = 4; r < 8; r++)
            put_u(&w, u->dl_harq_rounds[r]);
        for (int r = 4; r < 8; r++)
            put_u(&w, u->ul_harq_rounds[r]);
        put_u(&w, u->dl_harq_errors);
        put_u(&w, u->ul_harq_errors);
        put_u(&w, u->ulsch_dtx);
        put_u(&w, u->pusch_consec_dtx);
        put_u(&w, u->pucch_consec_dtx);

        /* Set only for the UEs granted in the interval; the DL or UL half stays 0 without a grant in that
         * direction. */
        const aurora_fapi_ue_metrics_t *fu = &m->fapi_ue_metrics[i];
        if (fu->rnti != 0) {
            put_u(&w, fu->dl_mcs);
            put_u(&w, fu->dl_prb);
            put_u(&w, fu->dl_tbs);
            put_u(&w, fu->ul_mcs);
            put_u(&w, fu->ul_prb);
            put_u(&w, fu->ul_tbs);
        } else {
            put_none(&w, 6);
        }

        if (has_csi && c->rnti == u->rnti) {
            const uint8_t q[4] = {c->ri, c->li, c->wb_cqi_tb1, c->wb_cqi_tb2};
            for (int k = 0; k < 4; k++) {
                if (q[k] != AURORA_CSI_NOT_REPORTED)
                    put_u(&w, q[k]);
                else
                    put_none(&w, 1);
            }
            const int nof_sb = c->nof_subbands_tb1 < AURORA_CSI_MAX_SUBBANDS ? c->nof_subbands_tb1
                                                                             : AURORA_CSI_MAX_SUBBANDS;
            if (nof_sb > 0) {
                unsigned sum = 0;
                for (int k = 0; k < nof_sb; k++)
                    sum += c->sb_cqi_diff_tb1[k];
                put_f(&w, (double)sum / nof_sb, 3);
            } else {
                put_none(&w, 1);
            }
            put_u(&w, c->pmi_type);
            const int has_pmi = c->pmi_type == AURORA_PMI_TYPEI_SP || c->pmi_type == AURORA_PMI_TYPEII;
            if (has_pmi && c->pmi_i11 != AURORA_CSI_NOT_REPORTED)
                put_u(&w, c->pmi_i11);
            else
                put_none(&w, 1);
            if (c->pmi_type == AURORA_PMI_TYPEI_SP && c->pmi_i2 != AURORA_CSI_NOT_REPORTED)
                put_u(&w, c->pmi_i2);
            else
                put_none(&w, 1);
            if (c->nof_rs != 0)
                put_i(&w, c->l1_rsrp_best_dbm);
            else
                put_none(&w, 1);
        } else {
            put_none(&w, 9);
        }

        if (has_ul_phy && p->rnti == u->rnti) {
            const aurora_ul_power_t *pw[4] = {&p->pusch_rsrp, &p->pusch_rssi, &p->pucch_rsrp, &p->pucch_rssi};
            for (int k = 0; k < 4; k++) {
                put_u(&w, pw[k]->nof);
                if (pw[k]->nof != 0) {
                    put_f(&w, pw[k]->min, 2);
                    put_f(&w, pw[k]->max, 2);
                } else {
                    put_none(&w, 2);
                }
            }
            const aurora_invalid_uci_t *inv = &p->invalid_uci;
            put_u(&w, inv->pucch_f0f1_harq);
            put_u(&w, inv->pucch_f2f3f4_harq);
            put_u(&w, inv->pusch_harq);
            put_u(&w, inv->pucch_f2f3f4_csi);
            put_u(&w, inv->pusch_csi);
        } else {
            put_none(&w, 17);
        }

        const aurora_ue_ext_t *ux = &x->ue_ext[i];
        if (has_ue_ext && ux->rnti == u->rnti)
            put_u(&w, ux->dl_harq_dtx);
        else
            put_none(&w, 1);
    }
    return nof_rows;
}

void aurora_ue_write_csv_header(FILE *fp)
{
    int                n     = 0;
    const char *const *names = aurora_ue_field_names(&n);
    fprintf(fp, "timestamp_us,ue_slot,rnti");
    for (int i = 0; i < n; i++)
        fprintf(fp, ",%s", names[i]);
    fprintf(fp, "\n");
}

void aurora_ue_write_csv_row(FILE *fp, uint64_t timestamp_us, const aurora_ue_row_t *row)
{
    fprintf(fp, "%lu,%u,%u", (unsigned long)timestamp_us, row->ue_slot, row->rnti);
    for (int i = 0; i < NOF_FIELDS; i++)
        fprintf(fp, ",%s", row->values[i]);
    fprintf(fp, "\n");
}

int aurora_ue_format_point(const aurora_ue_row_t *row, char *tagset, size_t tagset_len, char *fieldset,
                           size_t fieldset_len)
{
    int n = snprintf(tagset, tagset_len, "rnti=%u,ue_slot=%u", row->rnti, row->ue_slot);
    if (n < 0 || (size_t)n >= tagset_len)
        return -1;
    const char *const *names = aurora_ue_field_names(NULL);
    size_t             len   = 0;
    fieldset[0]              = '\0';
    for (int i = 0; i < NOF_FIELDS; i++) {
        if (row->values[i][0] == '\0')
            continue;
        n = snprintf(fieldset + len, fieldset_len - len, "%s%s=%s", len ? "," : "", names[i], row->values[i]);
        if (n < 0 || (size_t)n >= fieldset_len - len)
            return -1;
        len += (size_t)n;
    }
    return 0;
}

/* Field set writer: appends "k=v" items separated by ','. A full buffer sets overflow and stops writing. */
typedef struct {
    char  *buf;
    size_t len, cap;
    int    overflow;
} fields_t;

static void fput(fields_t *f, const char *key, const char *fmt, ...)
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

static fields_t fields_init(char *buf, size_t cap)
{
    fields_t f = {buf, 0, cap, cap == 0};
    if (cap)
        buf[0] = '\0';
    return f;
}

static int fields_done(const fields_t *f, int tags_n, size_t tags_len)
{
    if (f->overflow || tags_n < 0 || (size_t)tags_n >= tags_len)
        return -1;
    return 1;
}

int aurora_ue_has_cucp(const struct aurora_metrics *m)
{
    const struct aurora_metrics_ext *x = &m->ext;
    return ext_has(x, 6, offsetof(struct aurora_metrics_ext, ngap_amf) + sizeof(x->ngap_amf));
}

/* Writes the reported quantities of @c as <prefix>_rsrp_dbm, <prefix>_rsrq_db and <prefix>_sinr_db. */
static void put_meas_cell(fields_t *f, const char *prefix, const aurora_meas_cell_t *c)
{
    char key[40];
    if (c->valid & AURORA_MEAS_RSRP) {
        snprintf(key, sizeof(key), "%s_rsrp_dbm", prefix);
        fput(f, key, "%.2f", (double)c->rsrp_dbm);
    }
    if (c->valid & AURORA_MEAS_RSRQ) {
        snprintf(key, sizeof(key), "%s_rsrq_db", prefix);
        fput(f, key, "%.2f", (double)c->rsrq_db);
    }
    if (c->valid & AURORA_MEAS_SINR) {
        snprintf(key, sizeof(key), "%s_sinr_db", prefix);
        fput(f, key, "%.2f", (double)c->sinr_db);
    }
}

int aurora_ue_format_meas_point(const aurora_ue_meas_t *u, uint32_t ue_slot, char *tagset, size_t tagset_len,
                                char *fieldset, size_t fieldset_len)
{
    if (!u->valid)
        return 0;
    int n = snprintf(tagset, tagset_len, "ue_slot=%u,cu_cp_ue_index=%u,rnti=%u,serving_pci=%u", ue_slot,
                     u->cu_cp_ue_index, u->rnti, u->serving_pci);
    fields_t f = fields_init(fieldset, fieldset_len);
    fput(&f, "nof_reports", "%u", u->nof_reports);
    put_meas_cell(&f, "serving", &u->serving);
    const unsigned nof_neigh = u->nof_neigh < AURORA_MAX_MEAS_NEIGH ? u->nof_neigh : AURORA_MAX_MEAS_NEIGH;
    fput(&f, "nof_neigh", "%u", nof_neigh);
    int best = -1;
    for (unsigned k = 0; k < nof_neigh; k++) {
        const aurora_meas_cell_t *c = &u->neigh[k];
        char prefix[16];
        snprintf(prefix, sizeof(prefix), "neigh%u", k);
        char key[24];
        snprintf(key, sizeof(key), "%s_pci", prefix);
        fput(&f, key, "%u", c->pci);
        put_meas_cell(&f, prefix, c);
        if ((c->valid & AURORA_MEAS_RSRP) && (best < 0 || c->rsrp_dbm > u->neigh[best].rsrp_dbm))
            best = (int)k;
    }
    if (best >= 0) {
        fput(&f, "best_neigh_pci", "%u", u->neigh[best].pci);
        fput(&f, "best_neigh_rsrp_dbm", "%.2f", (double)u->neigh[best].rsrp_dbm);
        if (u->serving.valid & AURORA_MEAS_RSRP)
            fput(&f, "ho_margin_rsrp_db", "%.2f", (double)(u->neigh[best].rsrp_dbm - u->serving.rsrp_dbm));
    }
    return fields_done(&f, n, tagset_len);
}

int aurora_ue_format_cucp_point(const aurora_cucp_ue_t *u, char *tagset, size_t tagset_len, char *fieldset,
                                size_t fieldset_len)
{
    if (!u->valid)
        return 0;
    int n = snprintf(tagset, tagset_len, "cu_cp_ue_index=%u,rnti=%u,pci=%u,gnb_du_id=%lu", u->cu_cp_ue_index,
                     u->rnti, u->pci, (unsigned long)u->gnb_du_id);
    fields_t f = fields_init(fieldset, fieldset_len);
    fput(&f, "rrc_state", "%u", u->rrc_state);
    fput(&f, "connected", "%u", u->rrc_state == AURORA_RRC_STATE_CONNECTED ? 1U : 0U);
    fput(&f, "inactive", "%u", u->rrc_state == AURORA_RRC_STATE_INACTIVE ? 1U : 0U);
    /* String field: a 15-16 digit IMEISV does not fit the 53-bit mantissa of a float field. */
    if (u->has_imeisv)
        fput(&f, "masked_imeisv", "\"%lu\"", (unsigned long)u->masked_imeisv);
    return fields_done(&f, n, tagset_len);
}

int aurora_ho_du_format_point(const aurora_du_ho_stats_t *d, char *tagset, size_t tagset_len, char *fieldset,
                              size_t fieldset_len)
{
    if (!d->valid)
        return 0;
    int      n = snprintf(tagset, tagset_len, "gnb_du_id=%lu", (unsigned long)d->gnb_du_id);
    fields_t f = fields_init(fieldset, fieldset_len);
    fput(&f, "exec_attempts", "%u", d->exec_attempts);
    fput(&f, "exec_success", "%u", d->exec_success);
    fput(&f, "exec_attempts_total", "%u", d->exec_attempts_total);
    fput(&f, "exec_success_total", "%u", d->exec_success_total);
    fput(&f, "exec_success_rate", "%.4f", d->exec_success_rate);
    return fields_done(&f, n, tagset_len);
}

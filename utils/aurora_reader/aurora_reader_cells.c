/*
 * aurora_reader per-cell (DU) and per-DU (CU) InfluxDB points (OCUDU), see aurora_reader_cells.h.
 */

#include "aurora_reader_cells.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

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

static void put_u(fields_t *f, const char *key, uint64_t v) { put(f, key, "%lu", (unsigned long)v); }

static void put_mbps(fields_t *f, const char *key, uint64_t bytes, unsigned interval_ms)
{
    if (interval_ms != 0)
        put(f, key, "%.4f", (double)bytes * 8.0 / ((double)interval_ms * 1000.0));
}

/* Returns the cu_du entry of @gnb_du_id, adding it. */
static aurora_cu_du_t *cu_du(aurora_cells_t *c, uint64_t gnb_du_id)
{
    for (uint32_t i = 0; i < c->nof_cu_dus; i++)
        if (c->cu_du[i].gnb_du_id == gnb_du_id)
            return &c->cu_du[i];
    if (c->nof_cu_dus >= AURORA_CELLS_MAX_CU_DUS)
        return NULL;
    aurora_cu_du_t *d = &c->cu_du[c->nof_cu_dus++];
    memset(d, 0, sizeof(*d));
    d->gnb_du_id = gnb_du_id;
    d->pci       = -1;
    return d;
}

void aurora_cells_collect(const struct aurora_metrics *m, aurora_cells_t *out)
{
    const struct aurora_metrics_ext *x = &m->ext;
    memset(out, 0, sizeof(*out));
    out->present = x->version >= 10 && x->size >= offsetof(struct aurora_metrics_ext, f1c_du) + sizeof(x->f1c_du);
    if (!out->present)
        return;

    /* DU. */
    out->nof_du_cells = x->du_cell_count < AURORA_MAX_DU_CELLS ? x->du_cell_count : AURORA_MAX_DU_CELLS;
    memcpy(out->du_cell, x->du_cell, sizeof(out->du_cell));
    memcpy(out->ue_pci, x->ue_pci, sizeof(out->ue_pci));

    /* CU: DUs from the F1-C associations and from the served cells, UEs and traffic per DU. */
    const uint32_t nof_f1c = x->f1c_du_count < AURORA_MAX_F1C_DUS ? x->f1c_du_count : AURORA_MAX_F1C_DUS;
    for (uint32_t i = 0; i < nof_f1c; i++) {
        if (!x->f1c_du[i].valid)
            continue;
        aurora_cu_du_t *d = cu_du(out, x->f1c_du[i].gnb_du_id);
        if (d) {
            d->has_f1c = 1;
            d->f1c     = x->f1c_du[i];
        }
    }
    const int has_cucp = x->version >= 6;
    if (!has_cucp)
        return;
    uint32_t nof_cells_per[AURORA_CELLS_MAX_CU_DUS] = {0};
    const uint32_t nof_cells = x->cucp_cell_count < AURORA_MAX_CUCP_CELLS ? x->cucp_cell_count : AURORA_MAX_CUCP_CELLS;
    for (uint32_t k = 0; k < nof_cells; k++) {
        const aurora_cucp_cell_t *cell = &x->cucp_cell[k];
        if (!cell->valid)
            continue;
        aurora_cu_du_t *d = cu_du(out, cell->gnb_du_id);
        if (!d)
            continue;
        uint32_t i = (uint32_t)(d - out->cu_du);
        d->pci     = nof_cells_per[i]++ == 0 ? (int)cell->pci : -1;
    }
    const uint32_t nof_ues = x->cucp_ue_count < MAX_NO_UEs ? x->cucp_ue_count : MAX_NO_UEs;
    for (uint32_t u = 0; u < nof_ues; u++) {
        if (!x->cucp_ue[u].valid)
            continue;
        aurora_cu_du_t *d = cu_du(out, x->cucp_ue[u].gnb_du_id);
        if (d)
            d->nof_ues++;
    }
    for (int s = 0; s < MAX_NO_UEs; s++) {
        uint32_t cucp = x->cu_up_ue_cucp_index[s];
        if (cucp == 0)
            continue;
        const aurora_cucp_ue_t *cu = NULL;
        for (uint32_t k = 0; k < nof_ues && !cu; k++)
            if (x->cucp_ue[k].valid && x->cucp_ue[k].cu_cp_ue_index == cucp - 1)
                cu = &x->cucp_ue[k];
        if (!cu)
            continue;
        aurora_cu_du_t *d = cu_du(out, cu->gnb_du_id);
        if (!d)
            continue;
        d->nof_cu_up_ues++;
        for (int rb = 0; rb < MAX_RBS_PER_UE; rb++) {
            const aurora_pdcp_radio_bearer_stats_t *p = &m->pdcp_rb_stats[s][rb];
            if (p->rnti != 0) {
                d->pdcp_dl_bytes += p->txsdu_bytes;
                d->pdcp_ul_bytes += p->rxsdu_bytes;
            }
            const aurora_gtp_tunnel_stats_t *g = &m->gtp_tunnel_stats[s][rb];
            if (g->rnti != 0) {
                d->gtp_dl_bytes += g->rx_bytes;
                d->gtp_ul_bytes += g->tx_bytes;
            }
        }
    }
}

int aurora_cells_du_serving_pci(const aurora_cells_t *c)
{
    return c->present && c->nof_du_cells == 1 && c->du_cell[0].valid ? (int)c->du_cell[0].pci : -1;
}

int aurora_cells_ue_pci(const aurora_cells_t *c, uint32_t ue_slot)
{
    if (!c->present || ue_slot >= MAX_NO_UEs || c->ue_pci[ue_slot] == AURORA_UE_PCI_UNKNOWN)
        return -1;
    return (int)c->ue_pci[ue_slot];
}

int aurora_cells_format_du_cell(const aurora_cells_t *c, uint32_t i, unsigned interval_ms, char *tagset,
                                size_t tagset_len, char *fieldset, size_t fieldset_len)
{
    if (i >= c->nof_du_cells || !c->du_cell[i].valid)
        return -1;
    const aurora_du_cell_t *o = &c->du_cell[i];
    int n = snprintf(tagset, tagset_len, "pci=%u", o->pci);
    if (n < 0 || (size_t)n >= tagset_len)
        return -1;
    fields_t f = {fieldset, 0, fieldset_len, fieldset_len == 0};
    if (fieldset_len)
        fieldset[0] = '\0';
    put_u(&f, "nof_dl_prbs", o->nof_dl_prbs);
    put_u(&f, "nof_ul_prbs", o->nof_ul_prbs);
    put_u(&f, "nof_ues", o->nof_ues);
    put_u(&f, "sched_slots", o->sched_slots);
    put_u(&f, "dl_slots", o->dl_slots);
    put_u(&f, "ul_slots", o->ul_slots);
    put(&f, "sched_latency_avg_us", "%.2f", (double)o->sched_latency_avg_us);
    put_u(&f, "sched_latency_max_us", o->sched_latency_max_us);
    put_u(&f, "dl_grants", o->dl_grants);
    put_u(&f, "ul_grants", o->ul_grants);
    put_u(&f, "dl_retx_grants", o->dl_retx_grants);
    put_u(&f, "ul_retx_grants", o->ul_retx_grants);
    put_u(&f, "dl_prbs", o->dl_prbs);
    put_u(&f, "ul_prbs", o->ul_prbs);
    put_u(&f, "dl_tbs_bytes", o->dl_tbs_bytes);
    put_u(&f, "ul_tbs_bytes", o->ul_tbs_bytes);
    put_mbps(&f, "dl_mbps", o->dl_tbs_bytes, interval_ms);
    put_mbps(&f, "ul_mbps", o->ul_tbs_bytes, interval_ms);
    put(&f, "dl_mcs_avg", "%.2f", (double)o->dl_mcs_avg);
    put(&f, "ul_mcs_avg", "%.2f", (double)o->ul_mcs_avg);
    put(&f, "dl_prb_util_pct", "%.2f", (double)o->dl_prb_util_pct);
    put(&f, "ul_prb_util_pct", "%.2f", (double)o->ul_prb_util_pct);
    return f.overflow ? -1 : 0;
}

int aurora_cells_format_cu_du(const aurora_cells_t *c, uint32_t i, unsigned interval_ms, char *tagset,
                              size_t tagset_len, char *fieldset, size_t fieldset_len)
{
    if (i >= c->nof_cu_dus)
        return -1;
    const aurora_cu_du_t *d = &c->cu_du[i];
    int n = d->pci >= 0 ? snprintf(tagset, tagset_len, "gnb_du_id=%lu,pci=%d", (unsigned long)d->gnb_du_id, d->pci)
                        : snprintf(tagset, tagset_len, "gnb_du_id=%lu", (unsigned long)d->gnb_du_id);
    if (n < 0 || (size_t)n >= tagset_len)
        return -1;
    fields_t f = {fieldset, 0, fieldset_len, fieldset_len == 0};
    if (fieldset_len)
        fieldset[0] = '\0';
    put_u(&f, "cucp_ues", d->nof_ues);
    put_u(&f, "cu_up_ues", d->nof_cu_up_ues);
    if (d->has_f1c) {
        put_u(&f, "f1c_links_up", d->f1c.links_up);
        put_u(&f, "f1c_dl_msgs", d->f1c.dl_msgs);
        put_u(&f, "f1c_ul_msgs", d->f1c.ul_msgs);
        put_u(&f, "f1c_dl_bytes", d->f1c.dl_bytes);
        put_u(&f, "f1c_ul_bytes", d->f1c.ul_bytes);
        put_u(&f, "f1c_dl_rrc_msgs", d->f1c.dl_rrc_msgs);
        put_u(&f, "f1c_ul_rrc_msgs", d->f1c.ul_rrc_msgs);
    }
    put_u(&f, "pdcp_dl_bytes", d->pdcp_dl_bytes);
    put_u(&f, "pdcp_ul_bytes", d->pdcp_ul_bytes);
    put_mbps(&f, "pdcp_dl_mbps", d->pdcp_dl_bytes, interval_ms);
    put_mbps(&f, "pdcp_ul_mbps", d->pdcp_ul_bytes, interval_ms);
    put_u(&f, "gtp_dl_bytes", d->gtp_dl_bytes);
    put_u(&f, "gtp_ul_bytes", d->gtp_ul_bytes);
    put_mbps(&f, "gtp_dl_mbps", d->gtp_dl_bytes, interval_ms);
    put_mbps(&f, "gtp_ul_mbps", d->gtp_ul_bytes, interval_ms);
    return f.overflow ? -1 : 0;
}

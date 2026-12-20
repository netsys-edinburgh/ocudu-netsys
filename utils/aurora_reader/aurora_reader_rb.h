/*
 * aurora_reader per-bearer output (OCUDU).
 *
 * One InfluxDB point per active RLC bearer (measurement aurora_rlc_rb) and per active PDCP bearer (aurora_pdcp_rb)
 * and collection interval, built from rlc_rb_stats / pdcp_rb_stats and, from extension version 5, ext.rlc_rb_ext /
 * ext.pdcp_rb_ext. The main CSV only carries the min/max/avg or the sum over the bearers. RLC and PDCP are separate
 * measurements: the DU and the CU-UP are separate processes, and their UE keys differ (C-RNTI or DU UE index + 1 for
 * RLC, CU UE index + 1 for PDCP).
 *
 * Tags: ue_slot, rnti (the UE key of the layer), rb (srb|drb), rbid, mode (am|um|tm).
 *
 * GTP-U tunnels (gtp_tunnel_stats) go to aurora_gtp_tunnel (tags ue_slot, rnti, tunnel, qfi). The same records can
 * be written to a long-format CSV (aurora_rb_write_csv_header / _row).
 */

#ifndef AURORA_READER_RB_H
#define AURORA_READER_RB_H

#include "aurora_shm.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One active RLC bearer of one interval. */
typedef struct {
    uint16_t                        ue_slot;
    uint8_t                         rb;       /* slot index: 0..3 SRB, 4.. DRB */
    uint8_t                         has_ext;  /* ext holds the extension version 5 row of the bearer */
    aurora_rlc_radio_bearer_stats_t stats;
    aurora_rlc_rb_ext_t             ext;
} aurora_rlc_rb_rec_t;

/* One active PDCP bearer of one interval. */
typedef struct {
    uint16_t                         ue_slot;
    uint8_t                          rb;
    uint8_t                          has_ext;
    aurora_pdcp_radio_bearer_stats_t stats;
    aurora_pdcp_rb_ext_t             ext;
} aurora_pdcp_rb_rec_t;

#define AURORA_RB_MAX_RECS (MAX_NO_UEs * MAX_RBS_PER_UE)

/* Copies every bearer with rnti != 0 into @recs (AURORA_RB_MAX_RECS entries). Returns the number of records. */
int aurora_rb_collect_rlc(const struct aurora_metrics *m, aurora_rlc_rb_rec_t *recs);
int aurora_rb_collect_pdcp(const struct aurora_metrics *m, aurora_pdcp_rb_rec_t *recs);

/* Writes the InfluxDB tag set and field set ("k=v,...") of one record. Throughput (Mbps) needs @interval_ms; mean
 * SDU/PDU sizes and latency averages are left out when their count is 0. Returns 0, or -1 when a buffer is too
 * small. */
int aurora_rb_format_rlc_point(const aurora_rlc_rb_rec_t *rec, uint32_t interval_ms, char *tagset, size_t tagset_len,
                               char *fieldset, size_t fieldset_len);
int aurora_rb_format_pdcp_point(const aurora_pdcp_rb_rec_t *rec, uint32_t interval_ms, char *tagset,
                                size_t tagset_len, char *fieldset, size_t fieldset_len);

/* One active GTP-U tunnel of one interval (gtp_tunnel_stats, CU-UP). rnti is the CU-UP UE index + 1. */
typedef struct {
    uint16_t                  ue_slot;
    uint8_t                   tunnel;  /* slot index of the tunnel in gtp_tunnel_stats[ue_slot][] */
    aurora_gtp_tunnel_stats_t stats;
} aurora_gtp_rec_t;

/* Copies every tunnel with rnti != 0 into @recs (AURORA_RB_MAX_RECS entries). Returns the number of records. */
int aurora_rb_collect_gtp(const struct aurora_metrics *m, aurora_gtp_rec_t *recs);

/* InfluxDB measurement aurora_gtp_tunnel. Tags: ue_slot, rnti, tunnel, qfi. */
int aurora_rb_format_gtp_point(const aurora_gtp_rec_t *rec, uint32_t interval_ms, char *tagset, size_t tagset_len,
                               char *fieldset, size_t fieldset_len);

/* Per-bearer long-format CSV (--rb-output): one row per active RLC bearer, PDCP bearer and GTP-U tunnel and interval.
 * Columns: timestamp_us, kind (rlc|pdcp|gtp), the tags of the InfluxDB point (ue_slot, rnti, rb, rbid, mode, tunnel,
 * qfi) and the union of the fields of the three kinds, in a fixed order. A column that does not apply to the kind of
 * the row, or that the point left out, is empty. */
void aurora_rb_write_csv_header(FILE *fp);

/* Writes one row from the tag set and field set of a formatted point. Keys that have no column are ignored. */
void aurora_rb_write_csv_row(FILE *fp, uint64_t timestamp_us, const char *kind, const char *tagset,
                             const char *fieldset);

/* Column names after timestamp_us and kind (tags then fields). Sets @nof_cols. */
const char *const *aurora_rb_csv_columns(int *nof_cols);

#ifdef __cplusplus
}
#endif

#endif /* AURORA_READER_RB_H */

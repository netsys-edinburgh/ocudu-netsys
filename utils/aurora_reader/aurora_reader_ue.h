/*
 * aurora_reader per-UE output (OCUDU).
 *
 * One row per active UE slot and collection interval, built from the per-UE arrays of the shared memory
 * (mac_ue_stats, fapi_ue_metrics, ext.ul_phy, ext.csi, ext.sched_ue, ext.ue_ext). The main CSV only carries min/max/avg over the UEs; these rows
 * keep the value of each UE. They go to a long-format CSV (--ue-output) and to the InfluxDB measurement aurora_ue,
 * tagged with rnti and ue_slot.
 */

#ifndef AURORA_READER_UE_H
#define AURORA_READER_UE_H

#include "aurora_shm.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Upper bound of the number of fields of a UE row and of the text length of one value. */
#define AURORA_UE_MAX_FIELDS 128
#define AURORA_UE_VALUE_LEN  24

/* One UE of one interval. A value is the empty string when the producer does not publish the quantity (older
 * extension version, or no report in the interval). */
typedef struct {
    uint32_t ue_slot;
    uint32_t rnti;
    char     values[AURORA_UE_MAX_FIELDS][AURORA_UE_VALUE_LEN];
} aurora_ue_row_t;

/* Field names, in row order. Sets @nof_fields. */
const char *const *aurora_ue_field_names(int *nof_fields);

/* Fills @rows (MAX_NO_UEs entries) with every UE slot whose mac_ue_stats rnti is set. Returns the number of rows. */
int aurora_ue_collect(const struct aurora_metrics *m, aurora_ue_row_t *rows);

/* Long-format CSV: "timestamp_us,ue_slot,rnti,<fields>". */
void aurora_ue_write_csv_header(FILE *fp);
void aurora_ue_write_csv_row(FILE *fp, uint64_t timestamp_us, const aurora_ue_row_t *row);

/* Writes the InfluxDB tag set "rnti=<rnti>,ue_slot=<slot>" and the field set "k=v,..." (empty values left out) of
 * @row. Returns 0, or -1 when a buffer is too small. */
int aurora_ue_format_point(const aurora_ue_row_t *row, char *tagset, size_t tagset_len, char *fieldset,
                           size_t fieldset_len);

/* CU-CP per UE and per source DU (extension version 6 / ext.ho_du), sent to InfluxDB only:
 *   aurora_ue_meas      last RRC measurement report of a CU-CP UE; tags ue_slot, cu_cp_ue_index, rnti, serving_pci
 *   aurora_cucp_ue      CU-CP UE; tags cu_cp_ue_index, rnti, pci, gnb_du_id
 *   aurora_handover_du  HO executions of one source DU; tag gnb_du_id (every ho_du[] entry, no CSV cap)
 * The CU-CP C-RNTI is the one of the PCell DU; ue_slot is the CU-CP UE index modulo MAX_NO_UEs, not the DU slot. */

/* 1 when @m publishes the CU-CP UE tables (extension version 6). */
int aurora_ue_has_cucp(const struct aurora_metrics *m);

/* Each formatter returns 1 when the entry is valid and was written, 0 when it is unused, -1 when a buffer is too
 * small. */
int aurora_ue_format_meas_point(const aurora_ue_meas_t *u, uint32_t ue_slot, char *tagset, size_t tagset_len,
                                char *fieldset, size_t fieldset_len);
int aurora_ue_format_cucp_point(const aurora_cucp_ue_t *u, char *tagset, size_t tagset_len, char *fieldset,
                                size_t fieldset_len);
int aurora_ho_du_format_point(const aurora_du_ho_stats_t *d, char *tagset, size_t tagset_len, char *fieldset,
                              size_t fieldset_len);

#ifdef __cplusplus
}
#endif

#endif /* AURORA_READER_UE_H */

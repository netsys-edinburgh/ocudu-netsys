/*
 * aurora_reader per-cell (DU) and per-DU (CU) InfluxDB points (OCUDU), from the Version 10 extension.
 *
 *   aurora_du_cell  one point per cell the DU schedules; tag pci. Scheduler grants, PRB use and MCS of the cell, and
 *                   the MAC UEs whose PCell it is.
 *   aurora_cu_du    one point per DU connected to the CU-CP; tag gnb_du_id, and pci when the DU serves one cell. F1-C
 *                   traffic of the DU association, CU-CP UEs of the DU, and the PDCP and GTP-U traffic of those UEs
 *                   (CU-UP UEs linked to CU-CP UEs through the E1AP IDs, when CU-CP and CU-UP share the process).
 * The per-UE points (aurora_ue) of a DU also get the tag pci of the UE's PCell.
 */
#ifndef AURORA_READER_CELLS_H
#define AURORA_READER_CELLS_H

#include "aurora_shm.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t gnb_du_id;
    int      pci;            /* PCI of the DU's only served cell, -1 when it serves none or several */
    int      has_f1c;        /* an F1-C association reported this DU */
    aurora_f1c_du_t f1c;
    uint32_t nof_ues;        /* CU-CP UEs of the DU */
    uint32_t nof_cu_up_ues;  /* CU-UP UEs linked to a CU-CP UE of the DU */
    uint64_t pdcp_dl_bytes, pdcp_ul_bytes; /* PDCP SDU bytes (tx: DL, rx: UL) */
    uint64_t gtp_dl_bytes, gtp_ul_bytes;   /* N3 GTP-U bytes (rx: DL, tx: UL) */
} aurora_cu_du_t;

#define AURORA_CELLS_MAX_CU_DUS (AURORA_MAX_F1C_DUS + AURORA_MAX_CUCP_CELLS)

typedef struct {
    int              present;    /* the producer publishes the Version 10 extension */
    uint32_t         nof_du_cells;
    aurora_du_cell_t du_cell[AURORA_MAX_DU_CELLS];
    uint32_t         ue_pci[MAX_NO_UEs];
    uint32_t         nof_cu_dus;
    aurora_cu_du_t   cu_du[AURORA_CELLS_MAX_CU_DUS];
} aurora_cells_t;

/* Fills @out from the shared memory; call between aurora_seq_read_begin() and aurora_seq_read_retry(). */
void aurora_cells_collect(const struct aurora_metrics *m, aurora_cells_t *out);

/* PCI of the only cell the DU schedules, -1 when it schedules none or several (or the extension is missing). */
int aurora_cells_du_serving_pci(const aurora_cells_t *c);

/* PCI of the PCell of MAC UE slot @ue_slot, -1 when unknown. */
int aurora_cells_ue_pci(const aurora_cells_t *c, uint32_t ue_slot);

/* Writes the tag set and field set of DU cell @i / CU DU @i (Mbps over @interval_ms). Return 0, -1 on overflow. */
int aurora_cells_format_du_cell(const aurora_cells_t *c, uint32_t i, unsigned interval_ms, char *tagset,
                                size_t tagset_len, char *fieldset, size_t fieldset_len);
int aurora_cells_format_cu_du(const aurora_cells_t *c, uint32_t i, unsigned interval_ms, char *tagset,
                              size_t tagset_len, char *fieldset, size_t fieldset_len);

#ifdef __cplusplus
}
#endif

#endif /* AURORA_READER_CELLS_H */

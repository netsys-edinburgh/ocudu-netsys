/*
 * aurora_reader InfluxDB field names (OCUDU).
 *
 * Every InfluxDB field the reader writes is named <LAYER>[_<DIR>]_<kpi>:
 *   LAYER  RAN layer or source of the KPI: PHY, FH, FAPI, MAC, DUHIGH, RLC, PDCP, F1U, F1AP, GTPU, NGAP, RRC, CUCP,
 *          HO, MEAS, KPM, RC, or PLATFORM for node, container, process, thread and flow KPIs.
 *   DIR    DL or UL when the KPI measures one link direction, from an explicit dl/ul in the CSV name or from the
 *          channel or side it is measured on (PDSCH, CQI, RI, PMI: DL; PUSCH, PUCCH, PRACH, SRS, BSR, PHR, TA: UL;
 *          PDCP and RLC tx: DL, rx: UL; GTP-U on N3 rx: DL, tx: UL; fronthaul NIC tx: DL, rx: UL). Left out when the
 *          KPI has no direction.
 *   kpi    the rest of the CSV name, without the layer word it starts with; "mbps" reads "throughput_mbps".
 * E.g. aurora_mac mac_dl_mcs_avg -> MAC_DL_mcs_avg, aurora_aerial dl_mbps -> PHY_DL_throughput_mbps,
 * aurora_pdcp pdcp_dl_mbps -> PDCP_DL_throughput_mbps, aurora_kpm DRB.UEThpDl -> KPM_DL_DRB.UEThp. aurora_du_cell
 * fields are MAC; aurora_cu_du fields take the layer of their f1c_ / pdcp_ / gtp_ word (F1AP, PDCP, GTPU), else CUCP.
 * The CSV output keeps the original column names.
 */
#ifndef AURORA_READER_NAMES_H
#define AURORA_READER_NAMES_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Writes the InfluxDB field name of CSV column or field @field of @measurement to @out. With @strip_layer 0 the layer
 * word the name starts with stays in the KPI part: for a measurement that has a field both with and without it
 * (aurora_mac bsr_avg and mac_bsr_avg). Fields of measurements without a layer (aurora_anomaly) are copied as they
 * are. Returns @out.
 */
const char *aurora_influx_field_name(const char *measurement, const char *field, int strip_layer, char *out,
                                     size_t out_len);

#ifdef __cplusplus
}
#endif

#endif /* AURORA_READER_NAMES_H */

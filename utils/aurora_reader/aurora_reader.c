/*
 * Licensed to the OpenAirInterface (OAI) Software Alliance under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.
 * The OpenAirInterface Software Alliance licenses this file to You under
 * the OAI Public License, Version 1.1  (the "License"); you may not use this file
 * except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.openairinterface.org/?page_id=698
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *-------------------------------------------------------------------------------
 * For more information about the OpenAirInterface (OAI) Software Alliance:
 *      contact@openairinterface.org
 */

/*
 * aurora_reader — continuous shared-memory reader with CSV export.
 *
 * Modes:
 *   Default  : poll shared memory every <interval> ms, buffer 100 samples,
 *              flush one CSV row per sample to <output_file> every 100 samples.
 *   --once   : read once, print formatted summary, exit (legacy behaviour).
 *
 * OCUDU: --output-mode csv|influx|both selects the CSV file, InfluxDB line protocol sent to a local Telegraf
 * (--influx-url, see aurora_reader_influx.h) or both. Both outputs carry the same columns and values.
 *
 * CSV layout:
 *   - One row per sample (one collection interval).
 *   - timestamp_us is the index column.
 *   - Per-UE metrics (MAC / RLC / PDCP / GTP) are pre-aggregated across all
 *     active UEs / bearers / tunnels into _min, _max, _avg triplets so that
 *     each metric group contributes exactly three columns.
 *   - Per-cell RC metrics are likewise reduced to scalar aggregates.
 */

#include "aurora_shm.h"
#include "aurora_infra.h"
#include "aurora_reader_influx.h"
#include "aurora_reader_ue.h"
#include "aurora_reader_rb.h"
#include "aurora_reader_cells.h"
#include "aurora_reader_aerial.h"
#include <ctype.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <math.h>
#include <stdbool.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>

/* =========================================================
 * Histogram statistics engine (Procedure-1 and Procedure-2)
 * ========================================================= */

static const uint32_t HIST_BIN_LOWER[AURORA_HIST_BINS] = {
    0, 64, 128, 256, 512, 1024, 2048, 4096,
    8192, 16384, 32768, 65536, 131072, 262144, 524288, 1048576
};
static const uint32_t HIST_BIN_UPPER[AURORA_HIST_BINS] = {
    63, 127, 255, 511, 1023, 2047, 4095, 8191,
    16383, 32767, 65535, 131071, 262143, 524287, 1048575, 2097151
};

/* Procedure-1: exact mean, tracked alongside the histogram (aurora_hist_t.sum).
 * A bin-midpoint mean derived from bins[] alone can fall outside
 * [min_val, max_val] when few samples land in a wide high-numbered bin,
 * since every sample in a bin is represented by that bin's midpoint
 * regardless of where within the bin it actually falls. Exact sum/count
 * avoids that. */
static double hist_mean_exp(const aurora_hist_t *hist) {
    return hist->count > 0 ? (double)hist->sum / (double)hist->count : 0.0;
}

/* Procedure-1: full statistical variants (min/max/range/IQR/variance/
 * std_dev/skewness/kurtosis/outliers) derived from an exponential
 * packet-size histogram. See AURORA.md "Statistical Variants". */
typedef struct {
    double   min, max, mean, range, iqr, variance, std_dev, skewness, kurtosis;
    uint32_t outliers;
} hist_stats_t;

static double hist_percentile_exp(const uint32_t *bins, uint32_t count, double pct) {
    if (count == 0) return 0.0;
    double target = pct * (double)count;
    uint32_t cum = 0;
    for (int i = 0; i < AURORA_HIST_BINS; i++) {
        if (bins[i] == 0) continue;
        uint32_t next_cum = cum + bins[i];
        if ((double)next_cum >= target) {
            double lo = (double)HIST_BIN_LOWER[i];
            double hi = (double)HIST_BIN_UPPER[i];
            double frac = (target - cum) / (double)bins[i];
            return lo + frac * (hi - lo);
        }
        cum = next_cum;
    }
    return (double)HIST_BIN_UPPER[AURORA_HIST_BINS - 1];
}

static void hist_stats_exp(const aurora_hist_t *hist, hist_stats_t *st) {
    memset(st, 0, sizeof(*st));
    if (hist->count == 0) return;

    double mean = hist_mean_exp(hist);
    st->min   = (double)hist->min_val;
    st->max   = (double)hist->max_val;
    st->mean  = mean;
    st->range = st->max - st->min;

    double m2 = 0.0, m3 = 0.0, m4 = 0.0;
    for (int i = 0; i < AURORA_HIST_BINS; i++) {
        if (hist->bins[i] == 0) continue;
        double mid  = ((double)HIST_BIN_LOWER[i] + (double)HIST_BIN_UPPER[i]) / 2.0;
        double dev  = mid - mean;
        double dev2 = dev * dev;
        m2 += hist->bins[i] * dev2;
        m3 += hist->bins[i] * dev2 * dev;
        m4 += hist->bins[i] * dev2 * dev2;
    }
    st->variance = m2 / (double)hist->count;
    st->std_dev  = sqrt(st->variance);

    double sigma3 = st->std_dev * st->std_dev * st->std_dev;
    double sigma4 = sigma3 * st->std_dev;
    st->skewness = (sigma3 > 0.0) ? (m3 / (double)hist->count) / sigma3 : 0.0;
    st->kurtosis = (sigma4 > 0.0) ? (m4 / (double)hist->count) / sigma4 - 3.0 : 0.0;

    double q1 = hist_percentile_exp(hist->bins, hist->count, 0.25);
    double q3 = hist_percentile_exp(hist->bins, hist->count, 0.75);
    st->iqr = q3 - q1;

    double lo_bound = mean - 2.0 * st->std_dev;
    double hi_bound = mean + 2.0 * st->std_dev;
    for (int i = 0; i < AURORA_HIST_BINS; i++) {
        if (hist->bins[i] == 0) continue;
        double mid = ((double)HIST_BIN_LOWER[i] + (double)HIST_BIN_UPPER[i]) / 2.0;
        if (mid < lo_bound || mid > hi_bound)
            st->outliers += hist->bins[i];
    }
}

/* =========================================================
 * Per-UE aggregate helper
 * ========================================================= */

typedef struct { double min, max, sum; int n; } agg_t;

/* F1-C (F1AP) and F1-U (NR-U) interface columns, in CSV order. DL = CU-CP/CU-UP -> DU, UL = DU -> CU. */
#define F1C_FIELDS(X)                                                                                                  \
    X(f1c_dl_msgs) X(f1c_ul_msgs) X(f1c_dl_bytes) X(f1c_ul_bytes) X(f1c_dl_bytes_max) X(f1c_ul_bytes_max)             \
    X(f1c_dl_rrc_msgs) X(f1c_ul_rrc_msgs) X(f1c_dl_rrc_bytes) X(f1c_ul_rrc_bytes) X(f1c_decode_errors)                \
    X(f1c_init_ul_rrc) X(f1c_paging) X(f1c_ue_ctx_release_req) X(f1c_resets) X(f1c_error_indications)                 \
    X(f1c_proc_timeouts) X(f1c_links_up)
#define F1U_FIELDS(X)                                                                                                  \
    X(f1u_dl_pdus) X(f1u_ul_pdus) X(f1u_dl_dropped) X(f1u_ul_dropped) X(f1u_dl_discards) X(f1u_dds) X(f1u_dds_failures)
#define F1C_NOF_PROCS 4
static const char *const f1c_proc_names[F1C_NOF_PROCS] = {"f1c_f1_setup", "f1c_ue_ctx_setup", "f1c_ue_ctx_mod",
                                                          "f1c_ue_ctx_release"};

typedef struct {
#define F1_FIELD(name) uint64_t name;
    F1C_FIELDS(F1_FIELD)
    F1U_FIELDS(F1_FIELD)
#undef F1_FIELD
    aurora_f1c_proc_stats_t f1c_procs[F1C_NOF_PROCS]; /* F1 Setup, UE Context Setup / Modification / Release */
} f1_snap_t;

/* OCUDU extension, reduced over active UEs / DUs (see struct aurora_metrics_ext). */
#define EXT_CSV_HO_DUS 4
#define EXT_CSV_CUCP_CELLS 4
/* Per-DU handover and per-cell CU-CP column blocks of the CSV (--csv-ho-dus, --csv-cucp-cells). The defaults keep
 * the column positions of earlier CSV files. */
static int g_csv_ho_dus     = EXT_CSV_HO_DUS;
static int g_csv_cucp_cells = EXT_CSV_CUCP_CELLS;
typedef struct {
    int      present;                          /* producer published an extension */
    uint64_t csi_reports, csi_invalid_reports;
    agg_t    csi_ri, csi_li, csi_cqi_tb1, csi_cqi_tb2, csi_sb_cqi_diff;
    agg_t    csi_pmi_i11, csi_pmi_i2;
    uint32_t pmi_type_ues[4];                  /* UEs whose last report used AURORA_PMI_{NONE,TWO_PORT,TYPEI_SP,TYPEII} */
    uint32_t ul_failure_ues;
    agg_t    ul_failure_timer_ms;
    uint32_t ho_prep_attempts, ho_prep_success, ho_prep_attempts_total, ho_prep_success_total;
    uint32_t ho_du_count;
    aurora_du_ho_stats_t ho_du[AURORA_MAX_HO_DUS];
    int      anomaly_present;                  /* producer publishes the anomaly label (extension version >= 2) */
    char     anomaly_label[AURORA_ANOMALY_LABEL_LEN];
    /* Extension version >= 3: UL L1 measurements pooled over all UEs (FAPI CRC.indication / UCI.indication). */
    aurora_ul_power_t    ul_phy_pusch_rsrp, ul_phy_pusch_rssi, ul_phy_pucch_rsrp, ul_phy_pucch_rssi;
    aurora_invalid_uci_t ul_phy_invalid_uci;
    uint32_t             ul_phy_ues;           /* UEs with at least one UL power report this interval */
    /* Scheduler decision latency (top-level sched_loop_*, every version). */
    float                sched_latency_avg_us;
    uint64_t             sched_latency_max_us;
    /* Extension version >= 4: scheduler and DU-high metrics (zero when the producer is older). */
    uint32_t              sched_latency_hist[AURORA_SCHED_LAT_BINS];
    aurora_sched_failed_t sched_failed;
    uint32_t              sched_ue_reconf;
    aurora_fapi_err_ind_t sched_err_ind;
    aurora_delay_t        sched_delay[AURORA_SCHED_DELAY_KINDS];
    aurora_lat_t          duh_lat[8];          /* wall, dequeue, sched, dl_tti, tx_data, ul_tti, slot_ind_gap, rlc_pull */
    uint32_t              duh_slots, duh_vol_ctxsw, duh_invol_ctxsw, duh_ul_pdus;
    float                 duh_cpu_pct;
    aurora_lat_t          duh_ul_decode;
    /* RLC and PDCP cell totals from the per-bearer arrays (every version). */
    uint32_t              interval_ms;         /* producer collection interval */
    uint64_t              rlc_txsdu_pkts, rlc_rxsdu_pkts, rlc_txpdu_pkts, rlc_rxpdu_pkts;
    uint64_t              rlc_drb_txsdu_bytes, rlc_drb_rxsdu_bytes;
    uint64_t              pdcp_drb_txsdu_bytes, pdcp_drb_rxsdu_bytes;
    /* Extension version >= 5: RLC and PDCP counters, latencies and CPU use. */
    int                   rlc_pdcp_present;
    uint64_t              rlc_tx_sdu_dropped, rlc_tx_sdu_discarded, rlc_tx_discard_failures, rlc_rx_pdu_malformed;
    uint64_t              rlc_tx_sdu_lat_nof, rlc_rx_sdu_lat_nof;
    double                rlc_tx_sdu_lat_sum_us, rlc_rx_sdu_lat_sum_us; /* sum of avg x nof over the bearers */
    uint32_t              rlc_tx_sdu_lat_max_us, rlc_rx_sdu_lat_max_us;
    uint32_t              rlc_pull_lat_hist[AURORA_RLC_PULL_LAT_BINS];
    uint32_t              rlc_pull_lat_nof, rlc_pull_lat_avg_ns, rlc_pull_lat_max_ns;
    float                 pdcp_tx_cpu_pct, pdcp_rx_cpu_pct, pdcp_cpu_pct;
    uint32_t              pdcp_dl_lat_nof, pdcp_ul_lat_nof;
    float                 pdcp_dl_lat_avg_us, pdcp_ul_lat_avg_us;
    uint64_t              pdcp_rx_integrity_failed;
    /* Extension version >= 6: CU-CP RRC, measurement reports, UEs, served cells and AMFs. */
    int                   cucp_present;
    aurora_rrc_stats_t    rrc;
    uint32_t              meas_reports, meas_ues, meas_neigh_reports, meas_neigh_best_nof, meas_ho_margin_nof;
    aurora_ul_power_t     meas_serving_rsrp, meas_serving_rsrq, meas_serving_sinr;
    float                 meas_neigh_best_rsrp_avg, meas_ho_margin_rsrp_avg;
    uint32_t              cucp_ues, cucp_ues_connected, cucp_ues_inactive, cucp_dus_with_ues, cucp_active_imeisvs;
    uint32_t              cucp_cell_count;
    aurora_cucp_cell_t    cucp_cell[AURORA_MAX_CUCP_CELLS];
    uint32_t              ngap_amfs, ngap_amfs_connected, ngap_amf_up_events, ngap_amf_down_events;
    uint64_t              ngap_pdu_requested, ngap_pdu_setup, ngap_pdu_failed;
    uint64_t              ngap_pdu_requested_total, ngap_pdu_setup_total, ngap_pdu_failed_total;
    uint64_t              ngap_pdu_failed_cause[5]; /* radio network, transport, NAS, protocol, misc (interval) */
    uint64_t              ngap_cn_paging;
    /* Extension version >= 7: L1 FAPI P7 boundary pooled over the valid sectors. Counts are summed, averages
     * weighted by their sample counts, min/max taken over the sectors. */
    int                     l1_fapi_present;
    uint32_t                l1_fapi_sectors;
    aurora_l1_fapi_sector_t l1_fapi;
    /* Extension version >= 8: byte_buffer segment pool gauges (segments). */
    int                     bufpool_present;
    uint64_t                bufpool_capacity, bufpool_free, bufpool_central, bufpool_central_min;
    /* Extension version >= 9: HO execution attempts of source DUs beyond AURORA_MAX_HO_DUS (cumulative). */
    int                     ho_du_overflow_present;
    uint32_t                ho_du_overflow;
} ext_snap_t;

/* =========================================================
 * Thread CSV layout — built once at write_csv_header time.
 * Maps each CSV column slot to a thread slot index + name.
 * ========================================================= */

typedef struct {
    uint64_t total_events;
    uint64_t max_runtime_ns;
    double   total_runtime_ns;
    double   mean_ns;
    double   range_ns;
    double   std_deviation_ns;
    double   skewness;
    double   kurtosis;
    uint64_t outliers_low;
    uint64_t outliers_high;
    uint64_t irq_count;
    uint64_t voluntary_ctxsw;
    uint64_t involuntary_ctxsw;
    uint64_t cpu_migrations;
    int      cpu_id;
} thread_snap_t;

typedef struct {
    int  slot_idx;                           /* index in thread_stats.threads[] */
    char name[AURORA_THREAD_NAME_LEN];       /* original thread name */
    char safe_name[AURORA_THREAD_NAME_LEN + 16];  /* sanitised (+ "_<tid>" when duplicated) for CSV column names */
} thread_csv_col_t;

static thread_csv_col_t g_thread_cols[AURORA_MAX_MONITORED_THREADS];
static int               g_thread_ncols = 0;

/* Infrastructure metrics (Option B — separate SHM) */
static aurora_infra_metrics_t *g_infra_metrics = NULL;
static aurora_infra_config_t   g_infra_cfg;

/* Replace any character that is not alphanumeric or '_' with '_'. */
static void sanitise_thread_name(const char *src, char *dst, size_t len)
{
    size_t i;
    for (i = 0; i < len - 1 && src[i] != '\0'; i++)
        dst[i] = (src[i] >= 'a' && src[i] <= 'z') ||
                 (src[i] >= 'A' && src[i] <= 'Z') ||
                 (src[i] >= '0' && src[i] <= '9') ? src[i] : '_';
    dst[i] = '\0';
}

static void agg_add(agg_t *a, double v) {
    if (a->n == 0 || v < a->min) a->min = v;
    if (a->n == 0 || v > a->max) a->max = v;
    a->sum += v;
    a->n++;
}
static double agg_avg(const agg_t *a) { return a->n > 0 ? a->sum / a->n : 0.0; }

/* =========================================================
 * Snapshot — all metrics for one collection interval,
 * with per-UE metrics pre-aggregated to min/max/avg.
 * ========================================================= */

typedef struct {
    /* Index */
    uint64_t timestamp_us;
    ran_type_t ran_type;  /* carried through for write_csv_row's column gating --
                            * must match write_csv_header's gating on the same role */

    /* Group 1 — Traffic flows: bytes, packet count, mean packet size,
     * plus full Procedure-1 statistical variants per flow. */
    uint64_t bhtx_in_bytes;   uint32_t bhtx_in_pkts;   double bhtx_in_pkt_mean;   hist_stats_t bhtx_in_stats;
    uint64_t bhtx_out_bytes;  uint32_t bhtx_out_pkts;  double bhtx_out_pkt_mean;  hist_stats_t bhtx_out_stats;
    uint64_t bhrx_in_bytes;   uint32_t bhrx_in_pkts;   double bhrx_in_pkt_mean;   hist_stats_t bhrx_in_stats;
    uint64_t bhrx_out_bytes;  uint32_t bhrx_out_pkts;  double bhrx_out_pkt_mean;  hist_stats_t bhrx_out_stats;
    uint64_t mhtx_in_bytes;   uint32_t mhtx_in_pkts;   double mhtx_in_pkt_mean;   hist_stats_t mhtx_in_stats;
    uint64_t mhtx_out_bytes;  uint32_t mhtx_out_pkts;  double mhtx_out_pkt_mean;  hist_stats_t mhtx_out_stats;
    uint64_t mhrx_in_bytes;   uint32_t mhrx_in_pkts;   double mhrx_in_pkt_mean;   hist_stats_t mhrx_in_stats;
    uint64_t mhrx_out_bytes;  uint32_t mhrx_out_pkts;  double mhrx_out_pkt_mean;  hist_stats_t mhrx_out_stats;
    uint64_t f1u_rlc_bytes;   uint32_t f1u_rlc_pkts;   double f1u_rlc_pkt_mean;   hist_stats_t f1u_rlc_stats;
    uint64_t rlc_f1_bytes;    uint32_t rlc_f1_pkts;    double rlc_f1_pkt_mean;    hist_stats_t rlc_f1_stats;
    uint64_t rlc_mac_bytes;   uint32_t rlc_mac_pkts;   double rlc_mac_pkt_mean;   hist_stats_t rlc_mac_stats;
    uint64_t mac_rlc_bytes;   uint32_t mac_rlc_pkts;   double mac_rlc_pkt_mean;   hist_stats_t mac_rlc_stats;
    uint64_t mac_dl_bo;       uint32_t mac_dl_bo_smpl; double mac_dl_bo_mean;     hist_stats_t mac_dl_bo_stats;

    /* Group 2 — HARQ (DL) */
    uint64_t dl_harq_ack;
    uint64_t dl_harq_nack;
    uint64_t dl_harq_total;
    double   dl_harq_loss_rate;
    uint32_t dl_harq_max_cons;

    /* Group 3 — CRC (UL) */
    uint64_t ul_crc_loss;
    uint64_t ul_crc_total;
    double   ul_crc_loss_rate;

    /* Group 4 — SINR / CSI / RI / TA / BSR aggregates */
    float    sinr_min, sinr_max, sinr_avg;
    uint8_t  cqi_min,  cqi_max;
    float    cqi_avg;
    uint8_t  ri_min,   ri_max;
    float    ri_avg;
    int16_t  ta_min,   ta_max;       /* UL timing advance command (units of Tc) */
    float    ta_avg;
    int16_t  srs_ta_min, srs_ta_max; /* SRS-based TA (Tc) */
    float    srs_ta_avg;
    int16_t  pucch_ta_min, pucch_ta_max; /* PUCCH-based TA (Tc) */
    float    pucch_ta_avg;
    uint32_t bsr_min,  bsr_max;
    float    bsr_avg;

    /* Group 5 — FAPI DL */
    uint32_t fapi_dl_pdsch_count;
    float    fapi_dl_avg_pdsch;
    uint8_t  dl_fapi_mcs_max, dl_fapi_mcs_min;
    float    dl_fapi_mcs_avg;
    uint32_t dl_fapi_prb_max, dl_fapi_prb_min;
    float    dl_fapi_prb_avg;
    uint32_t dl_fapi_tbs_max, dl_fapi_tbs_min;

    /* Group 6 — FAPI UL */
    uint32_t fapi_ul_pusch_count;
    float    fapi_ul_avg_pusch;
    uint8_t  ul_fapi_mcs_max, ul_fapi_mcs_min;
    float    ul_fapi_mcs_avg;
    uint32_t ul_fapi_prb_max, ul_fapi_prb_min;
    float    ul_fapi_prb_avg;
    uint32_t ul_fapi_tbs_max, ul_fapi_tbs_min;

    /* FAPI UE count */
    uint32_t fapi_ue_count;

    /* Group 7 — Per-UE FAPI metrics (aggregated across active UEs) */
    double fapi_ue_dl_mcs_min, fapi_ue_dl_mcs_max, fapi_ue_dl_mcs_avg;
    double fapi_ue_dl_prb_min, fapi_ue_dl_prb_max, fapi_ue_dl_prb_avg;
    double fapi_ue_dl_tbs_min, fapi_ue_dl_tbs_max, fapi_ue_dl_tbs_avg;
    double fapi_ue_ul_mcs_min, fapi_ue_ul_mcs_max, fapi_ue_ul_mcs_avg;
    double fapi_ue_ul_prb_min, fapi_ue_ul_prb_max, fapi_ue_ul_prb_avg;
    double fapi_ue_ul_tbs_min, fapi_ue_ul_tbs_max, fapi_ue_ul_tbs_avg;

    /* Group 8 — KPM (12 standard O-RAN + 4 locally-defined cell-level measurements) */
    double kpm[16];  /* index matches measurement_id - 1 */

    /* Group 12 — Per-UE MAC (aggregated across active UEs) */
    int    mac_active_ues;
    /* TBS bytes and PRBs summed over all of a UE's grants in the interval, then min/max/avg across UEs. */
    double mac_dl_tbs_sums_min, mac_dl_tbs_sums_max, mac_dl_tbs_sums_avg;
    double mac_ul_tbs_sums_min, mac_ul_tbs_sums_max, mac_ul_tbs_sums_avg;
    double mac_dl_prb_sums_min, mac_dl_prb_sums_max, mac_dl_prb_sums_avg;
    double mac_ul_prb_sums_min, mac_ul_prb_sums_max, mac_ul_prb_sums_avg;
    double mac_dl_mcs_min,    mac_dl_mcs_max,    mac_dl_mcs_avg;
    double mac_ul_mcs_min,    mac_ul_mcs_max,    mac_ul_mcs_avg;
    double mac_pusch_snr_min, mac_pusch_snr_max, mac_pusch_snr_avg;
    double mac_pucch_snr_min, mac_pucch_snr_max, mac_pucch_snr_avg;
    double mac_dl_bler_min,   mac_dl_bler_max,   mac_dl_bler_avg;
    double mac_ul_bler_min,   mac_ul_bler_max,   mac_ul_bler_avg;
    double mac_cqi_min,       mac_cqi_max,       mac_cqi_avg;
    double mac_phr_min,       mac_phr_max,       mac_phr_avg;
    double mac_bsr_min,       mac_bsr_max,       mac_bsr_avg;

    /* Group 13 — Per-UE RLC (aggregated across active bearers) */
    int    rlc_active_bearers;
    double rlc_txpdu_bytes_min, rlc_txpdu_bytes_max, rlc_txpdu_bytes_avg;
    double rlc_rxpdu_bytes_min, rlc_rxpdu_bytes_max, rlc_rxpdu_bytes_avg;
    double rlc_txsdu_bytes_min, rlc_txsdu_bytes_max, rlc_txsdu_bytes_avg;
    double rlc_rxsdu_bytes_min, rlc_rxsdu_bytes_max, rlc_rxsdu_bytes_avg;
    double rlc_lost_pkts_min,   rlc_lost_pkts_max,   rlc_lost_pkts_avg;
    double rlc_hol_us_min,      rlc_hol_us_max,      rlc_hol_us_avg;
    double rlc_rx_hol_us_min,   rlc_rx_hol_us_max,   rlc_rx_hol_us_avg;
    double rlc_retx_depth_min,  rlc_retx_depth_max,  rlc_retx_depth_avg;
    double rlc_stall_events_min, rlc_stall_events_max, rlc_stall_events_avg;
    /* PDCP<->RLC interface queue depth (SDUs): DL = RLC TX SDU queue, UL = RLC RX reassembly. */
    double rlc_dl_q_depth_min, rlc_dl_q_depth_max, rlc_dl_q_depth_avg;
    double rlc_ul_q_depth_min, rlc_ul_q_depth_max, rlc_ul_q_depth_avg;

    /* Group 14 — Per-UE PDCP (aggregated across active bearers) */
    int    pdcp_active_bearers;
    double pdcp_txpdu_bytes_min, pdcp_txpdu_bytes_max, pdcp_txpdu_bytes_avg;
    double pdcp_rxpdu_bytes_min, pdcp_rxpdu_bytes_max, pdcp_rxpdu_bytes_avg;
    double pdcp_txsdu_bytes_min, pdcp_txsdu_bytes_max, pdcp_txsdu_bytes_avg;
    double pdcp_rxsdu_bytes_min, pdcp_rxsdu_bytes_max, pdcp_rxsdu_bytes_avg;
    double pdcp_lost_pkts_min,   pdcp_lost_pkts_max,   pdcp_lost_pkts_avg;
    double pdcp_tx_proc_latency_us_min, pdcp_tx_proc_latency_us_max, pdcp_tx_proc_latency_us_avg;

    /* Group 15 — Per-UE GTP (aggregated across active tunnels) */
    int    gtp_active_tunnels;
    double gtp_tx_bytes_min, gtp_tx_bytes_max, gtp_tx_bytes_avg;
    double gtp_rx_bytes_min, gtp_rx_bytes_max, gtp_rx_bytes_avg;
    double gtp_tx_err_min,   gtp_tx_err_max,   gtp_tx_err_avg;
    double gtp_rx_err_min,   gtp_rx_err_max,   gtp_rx_err_avg;
    double gtp_tx_proc_latency_us_min, gtp_tx_proc_latency_us_max, gtp_tx_proc_latency_us_avg;

    /* Group 11 — RC cell (cell 0 = primary serving cell) */
    int      rc_cell_count;
    int      rc0_cell_id;        /* PCI of the DU's (last configured) cell; -1 without an RC cell */
    double   rc0_sinr_avg;
    uint32_t rc0_cell_load_pct;
    uint32_t rc0_interference_lvl;
    uint32_t rc0_ho_attempts;
    uint32_t rc0_ho_success;
    double   rc0_ho_success_rate;

    /* UE churn (deltas per interval): metrics->ue_attach_count/ue_detach_count
     * are reset every interval by aurora_reset_thread, so a poller must read
     * every interval to observe attach/detach events -- a skipped interval's
     * counts are lost rather than accumulated into the next one. */
    uint32_t ue_attach_count;
    uint32_t ue_detach_count;

    /* CU-side: number of DUs currently connected (gauge, not a per-interval
     * delta -- mirrors RRC's own rrc->num_dus, updated at rrc_add_du()/
     * rrc_rm_du() via aurora_update_du_count(), not touched by
     * aurora_reset_thread). */
    uint32_t du_count;

    /* Group 16 — Process resource usage (deltas per interval) */
    uint64_t ru_utime_us;
    uint64_t ru_stime_us;
    uint64_t ru_maxrss_kb;
    uint64_t ru_minflt;
    uint64_t ru_majflt;
    uint64_t ru_inblock;
    uint64_t ru_oublock;
    uint64_t ru_nvcsw;
    uint64_t ru_nivcsw;

    /* Group 17 — Per-thread runtime metrics (indexed by g_thread_cols layout) */
    thread_snap_t thread_snaps[AURORA_MAX_MONITORED_THREADS];

    /* F1-C / F1-U interface */
    f1_snap_t f1;

    /* OCUDU extension (struct aurora_metrics_ext) */
    ext_snap_t ext;

    /* Aerial L1 scrape taken with this sample (only with --aerial-metrics-url); empty fields unless aerial_fresh. */
    aurora_aerial_values_t aerial;
    int                    aerial_fresh;

    /* Infra sample taken with this row (only when g_infra_metrics is set). */
    aurora_infra_metrics_t infra;
} snapshot_t;

/* =========================================================
 * fill_snapshot — extract one snapshot from shared memory.
 * Per-UE arrays are reduced to min/max/avg in-place.
 * ========================================================= */

static void fill_f1_snapshot(f1_snap_t *f, const struct aurora_metrics *m)
{
#define F1_COPY(name) f->name = (uint64_t)m->name;
    F1C_FIELDS(F1_COPY)
    F1U_FIELDS(F1_COPY)
#undef F1_COPY
    f->f1c_procs[0] = m->f1c_f1_setup;
    f->f1c_procs[1] = m->f1c_ue_ctx_setup;
    f->f1c_procs[2] = m->f1c_ue_ctx_mod;
    f->f1c_procs[3] = m->f1c_ue_ctx_release;
}

static void fill_ext_snapshot(ext_snap_t *e, const struct aurora_metrics *m)
{
    const struct aurora_metrics_ext *x = &m->ext;
    /* Version 1 producers end before anomaly_label. */
    if (x->version < 1 || x->size < offsetof(struct aurora_metrics_ext, anomaly_label))
        return;
    e->present = 1;
    if (x->version >= 2 && x->size >= offsetof(struct aurora_metrics_ext, anomaly_label) + sizeof(x->anomaly_label)) {
        e->anomaly_present = 1;
        memcpy(e->anomaly_label, x->anomaly_label, sizeof(e->anomaly_label));
        e->anomaly_label[sizeof(e->anomaly_label) - 1] = '\0';
    }
    for (int i = 0; i < MAX_NO_UEs; i++) {
        const aurora_mac_ue_stats_t *u = &m->mac_ue_stats[i];
        const aurora_csi_ue_stats_t *c = &x->csi[i];
        if (u->rnti == 0)
            continue;
        if (u->ul_failure) {
            e->ul_failure_ues++;
            agg_add(&e->ul_failure_timer_ms, u->ul_failure_timer);
        }
        if (c->rnti == 0)
            continue;
        e->csi_reports += c->nof_reports;
        e->csi_invalid_reports += c->nof_invalid_reports;
        if (c->ri != AURORA_CSI_NOT_REPORTED) agg_add(&e->csi_ri, c->ri);
        if (c->li != AURORA_CSI_NOT_REPORTED) agg_add(&e->csi_li, c->li);
        if (c->wb_cqi_tb1 != AURORA_CSI_NOT_REPORTED) agg_add(&e->csi_cqi_tb1, c->wb_cqi_tb1);
        if (c->wb_cqi_tb2 != AURORA_CSI_NOT_REPORTED) agg_add(&e->csi_cqi_tb2, c->wb_cqi_tb2);
        if (c->nof_subbands_tb1 > 0) {
            double sum = 0;
            for (int k = 0; k < c->nof_subbands_tb1 && k < AURORA_CSI_MAX_SUBBANDS; k++) sum += c->sb_cqi_diff_tb1[k];
            agg_add(&e->csi_sb_cqi_diff, sum / c->nof_subbands_tb1);
        }
        if (c->pmi_i11 != AURORA_CSI_NOT_REPORTED) agg_add(&e->csi_pmi_i11, c->pmi_i11);
        if (c->pmi_i2 != AURORA_CSI_NOT_REPORTED) agg_add(&e->csi_pmi_i2, c->pmi_i2);
        if (c->pmi_type < 4) e->pmi_type_ues[c->pmi_type]++;
    }
    if (x->version >= 3 && x->size >= offsetof(struct aurora_metrics_ext, ul_phy_invalid_uci) + sizeof(x->ul_phy_invalid_uci)) {
        e->ul_phy_pusch_rsrp  = x->ul_phy_pusch_rsrp;
        e->ul_phy_pusch_rssi  = x->ul_phy_pusch_rssi;
        e->ul_phy_pucch_rsrp  = x->ul_phy_pucch_rsrp;
        e->ul_phy_pucch_rssi  = x->ul_phy_pucch_rssi;
        e->ul_phy_invalid_uci = x->ul_phy_invalid_uci;
        for (int i = 0; i < MAX_NO_UEs; i++) {
            const aurora_ul_phy_ue_stats_t *p = &x->ul_phy[i];
            if (p->rnti != 0 && (p->pusch_rsrp.nof || p->pusch_rssi.nof || p->pucch_rsrp.nof || p->pucch_rssi.nof))
                e->ul_phy_ues++;
        }
    }
    if (x->version >= 4 && x->size >= offsetof(struct aurora_metrics_ext, duh_ul_decode) + sizeof(x->duh_ul_decode)) {
        memcpy(e->sched_latency_hist, x->sched_latency_hist, sizeof(e->sched_latency_hist));
        e->sched_failed    = x->sched_failed;
        e->sched_ue_reconf = x->sched_ue_reconf;
        e->sched_err_ind   = x->sched_err_ind;
        memcpy(e->sched_delay, x->sched_delay, sizeof(e->sched_delay));
        const aurora_lat_t *lat[8] = {&x->duh_wall,   &x->duh_dequeue, &x->duh_sched,        &x->duh_dl_tti,
                                      &x->duh_tx_data, &x->duh_ul_tti, &x->duh_slot_ind_gap, &x->duh_rlc_pull};
        for (int k = 0; k < 8; k++) e->duh_lat[k] = *lat[k];
        e->duh_slots       = x->duh_slots;
        e->duh_vol_ctxsw   = x->duh_vol_ctxsw;
        e->duh_invol_ctxsw = x->duh_invol_ctxsw;
        e->duh_cpu_pct     = x->duh_cpu_pct;
        e->duh_ul_pdus     = x->duh_ul_pdus;
        e->duh_ul_decode   = x->duh_ul_decode;
    }
    e->ho_prep_attempts       = x->ho_prep_attempts;
    e->ho_prep_success        = x->ho_prep_success;
    e->ho_prep_attempts_total = x->ho_prep_attempts_total;
    e->ho_prep_success_total  = x->ho_prep_success_total;
    e->ho_du_count            = x->ho_du_count;
    for (int k = 0; k < (int)x->ho_du_count && k < AURORA_MAX_HO_DUS; k++)
        e->ho_du[k] = x->ho_du[k];
}

/* L1 FAPI P7 boundary (extension version 7), pooled over the valid sectors. */
static void pool_ul_power(aurora_ul_power_t *o, const aurora_ul_power_t *p)
{
    if (p->nof == 0)
        return;
    if (o->nof == 0) {
        o->min = p->min;
        o->max = p->max;
    } else {
        if (p->min < o->min) o->min = p->min;
        if (p->max > o->max) o->max = p->max;
    }
    o->avg = (float)(((double)o->avg * o->nof + (double)p->avg * p->nof) / (double)(o->nof + p->nof));
    o->nof += p->nof;
}

static float weighted(float acc, uint32_t acc_n, float v, uint32_t n)
{
    return acc_n + n == 0 ? 0.0F : (float)(((double)acc * acc_n + (double)v * n) / (double)(acc_n + n));
}

static void fill_l1_fapi_snapshot(ext_snap_t *e, const struct aurora_metrics *m)
{
    const struct aurora_metrics_ext *x = &m->ext;
    if (x->version < 7 || x->size < offsetof(struct aurora_metrics_ext, l1_fapi) + sizeof(x->l1_fapi))
        return;
    e->l1_fapi_present = 1;
    aurora_l1_fapi_sector_t *o = &e->l1_fapi;
    uint32_t n = x->l1_fapi_nof_sectors < AURORA_MAX_RC_CELLS ? x->l1_fapi_nof_sectors : AURORA_MAX_RC_CELLS;
    uint32_t ta_n = 0;
    for (uint32_t i = 0; i < n; i++) {
        const aurora_l1_fapi_sector_t *s = &x->l1_fapi[i];
        if (!s->valid)
            continue;
        e->l1_fapi_sectors++;
        o->valid = 1;
        /* Interval samples are one fewer than SLOT.indications; slot_ind is close enough as a weight. */
        if (s->slot_ind) {
            if (o->slot_ind == 0 || s->slot_interval_min_ns < o->slot_interval_min_ns)
                o->slot_interval_min_ns = s->slot_interval_min_ns;
            if (s->slot_interval_max_ns > o->slot_interval_max_ns) o->slot_interval_max_ns = s->slot_interval_max_ns;
            if (s->slot_jitter_max_ns > o->slot_jitter_max_ns) o->slot_jitter_max_ns = s->slot_jitter_max_ns;
            o->slot_interval_avg_ns = weighted(o->slot_interval_avg_ns, o->slot_ind, s->slot_interval_avg_ns, s->slot_ind);
            o->slot_jitter_avg_ns   = weighted(o->slot_jitter_avg_ns, o->slot_ind, s->slot_jitter_avg_ns, s->slot_ind);
        }
        o->slot_ind += s->slot_ind;
        o->slot_missed += s->slot_missed;
        o->slot_non_advancing += s->slot_non_advancing;
        o->dl_tti_req += s->dl_tti_req;
        o->ul_tti_req += s->ul_tti_req;
        o->ul_dci_req += s->ul_dci_req;
        o->tx_data_req += s->tx_data_req;
        for (int k = 0; k < AURORA_L1_FAPI_DL_PDU_TYPES; k++) o->dl_pdus[k] += s->dl_pdus[k];
        for (int k = 0; k < AURORA_L1_FAPI_UL_PDU_TYPES; k++) o->ul_pdus[k] += s->ul_pdus[k];
        o->ul_dci_pdcch += s->ul_dci_pdcch;
        o->tx_data_pdus += s->tx_data_pdus;
        o->tx_data_bytes += s->tx_data_bytes;
        o->rx_data_ind += s->rx_data_ind;
        o->rx_data_empty += s->rx_data_empty;
        o->rx_data_bytes += s->rx_data_bytes;
        o->crc_ind += s->crc_ind;
        o->crc_ko += s->crc_ko;
        for (int k = 0; k < AURORA_L1_FAPI_UCI_KINDS; k++) o->uci_ind[k] += s->uci_ind[k];
        o->srs_ind += s->srs_ind;
        o->rach_ind += s->rach_ind;
        pool_ul_power(&o->prach_pwr, &s->prach_pwr);
        pool_ul_power(&o->prach_rssi, &s->prach_rssi);
        pool_ul_power(&o->prach_snr, &s->prach_snr);
        /* The TA sample count is not published: weight by the preambles. */
        o->prach_ta_avg_tc = weighted(o->prach_ta_avg_tc, ta_n, s->prach_ta_avg_tc, s->prach_preambles);
        ta_n += s->prach_preambles;
        o->prach_preambles += s->prach_preambles;
        if (s->prach_ta_max_tc > o->prach_ta_max_tc) o->prach_ta_max_tc = s->prach_ta_max_tc;
        o->ul_lag_avg_slots = weighted(o->ul_lag_avg_slots, o->ul_lag_nof, s->ul_lag_avg_slots, s->ul_lag_nof);
        o->ul_lag_nof += s->ul_lag_nof;
        if (s->ul_lag_max_slots > o->ul_lag_max_slots) o->ul_lag_max_slots = s->ul_lag_max_slots;
        o->err_ind += s->err_ind;
    }
}

/* CU-CP part of the extension (version 6), reduced to one CSV row. */
static void fill_cucp_snapshot(ext_snap_t *e, const struct aurora_metrics *m)
{
    const struct aurora_metrics_ext *x = &m->ext;
    e->cucp_present = x->version >= 6 && x->size >= offsetof(struct aurora_metrics_ext, ngap_amf) + sizeof(x->ngap_amf);
    if (!e->cucp_present)
        return;
    e->rrc                      = x->rrc;
    e->meas_reports             = x->meas_reports;
    e->meas_neigh_reports       = x->meas_neigh_reports;
    e->meas_serving_rsrp        = x->meas_serving_rsrp;
    e->meas_serving_rsrq        = x->meas_serving_rsrq;
    e->meas_serving_sinr        = x->meas_serving_sinr;
    e->meas_neigh_best_nof      = x->meas_neigh_best_nof;
    e->meas_neigh_best_rsrp_avg = x->meas_neigh_best_rsrp_avg;
    e->meas_ho_margin_nof       = x->meas_ho_margin_nof;
    e->meas_ho_margin_rsrp_avg  = x->meas_ho_margin_rsrp_avg;
    for (int i = 0; i < MAX_NO_UEs; i++)
        if (x->ue_meas[i].valid && x->ue_meas[i].nof_reports)
            e->meas_ues++;

    uint64_t dus[MAX_NO_UEs];
    uint32_t nof_dus = 0;
    for (int i = 0; i < MAX_NO_UEs && i < (int)x->cucp_ue_count; i++) {
        const aurora_cucp_ue_t *u = &x->cucp_ue[i];
        if (!u->valid)
            continue;
        e->cucp_ues++;
        if (u->rrc_state == AURORA_RRC_STATE_CONNECTED) e->cucp_ues_connected++;
        if (u->rrc_state == AURORA_RRC_STATE_INACTIVE) e->cucp_ues_inactive++;
        uint32_t k = 0;
        while (k < nof_dus && dus[k] != u->gnb_du_id) k++;
        if (k == nof_dus) dus[nof_dus++] = u->gnb_du_id;
    }
    e->cucp_dus_with_ues   = nof_dus;
    e->cucp_active_imeisvs = x->cucp_imeisv_count;
    e->cucp_cell_count     = x->cucp_cell_count < AURORA_MAX_CUCP_CELLS ? x->cucp_cell_count : AURORA_MAX_CUCP_CELLS;
    memcpy(e->cucp_cell, x->cucp_cell, sizeof(e->cucp_cell));

    static const int cause_start[6] = {AURORA_NGAP_CAUSE_RADIO_NETWORK, AURORA_NGAP_CAUSE_TRANSPORT,
                                       AURORA_NGAP_CAUSE_NAS,           AURORA_NGAP_CAUSE_PROTOCOL,
                                       AURORA_NGAP_CAUSE_MISC,          AURORA_NGAP_NOF_CAUSES};
    for (int i = 0; i < AURORA_MAX_AMFS && i < (int)x->ngap_amf_count; i++) {
        const aurora_ngap_amf_t *a = &x->ngap_amf[i];
        if (!a->valid)
            continue;
        e->ngap_amfs++;
        e->ngap_amfs_connected      += a->connected ? 1 : 0;
        e->ngap_amf_up_events       += a->up_events;
        e->ngap_amf_down_events     += a->down_events;
        e->ngap_pdu_requested       += a->pdu_requested;
        e->ngap_pdu_setup           += a->pdu_setup;
        e->ngap_pdu_failed          += a->pdu_failed;
        e->ngap_pdu_requested_total += a->pdu_requested_total;
        e->ngap_pdu_setup_total     += a->pdu_setup_total;
        e->ngap_pdu_failed_total    += a->pdu_failed_total;
        e->ngap_cn_paging           += a->cn_paging;
        for (int g = 0; g < 5; g++)
            for (int k = cause_start[g]; k < cause_start[g + 1]; k++)
                e->ngap_pdu_failed_cause[g] += a->pdu_failed_by_cause[k];
    }
}

/* RLC and PDCP cell totals over the active bearers; the extension version 5 part only when the producer publishes it.
 * DRB byte counts skip the SRB slots (rb < 4). */
static void fill_rlc_pdcp_snapshot(ext_snap_t *e, const struct aurora_metrics *m)
{
    const struct aurora_metrics_ext *x = &m->ext;
    e->interval_ms       = m->collection_interval_ms;
    e->rlc_pdcp_present = x->version >= 5 &&
                          x->size >= offsetof(struct aurora_metrics_ext, pdcp_ul_lat_max_us) + sizeof(x->pdcp_ul_lat_max_us);
    for (int i = 0; i < MAX_NO_UEs; i++) {
        for (int rb = 0; rb < MAX_RBS_PER_UE; rb++) {
            const aurora_rlc_radio_bearer_stats_t *r = &m->rlc_rb_stats[i][rb];
            if (r->rnti != 0) {
                e->rlc_txsdu_pkts += r->txsdu_pkts;
                e->rlc_rxsdu_pkts += r->rxsdu_pkts;
                e->rlc_txpdu_pkts += r->txpdu_pkts;
                e->rlc_rxpdu_pkts += r->rxpdu_pkts;
                if (rb >= 4) {
                    e->rlc_drb_txsdu_bytes += r->txsdu_bytes;
                    e->rlc_drb_rxsdu_bytes += r->rxsdu_bytes;
                }
                const aurora_rlc_rb_ext_t *re = &x->rlc_rb_ext[i][rb];
                if (e->rlc_pdcp_present && re->rnti == r->rnti) {
                    e->rlc_tx_sdu_dropped      += re->tx_sdu_dropped;
                    e->rlc_tx_sdu_discarded    += re->tx_sdu_discarded;
                    e->rlc_tx_discard_failures += re->tx_sdu_discard_failures;
                    e->rlc_rx_pdu_malformed    += re->rx_pdu_malformed;
                    e->rlc_tx_sdu_lat_nof      += re->tx_sdu_lat_nof;
                    e->rlc_tx_sdu_lat_sum_us   += (double)re->tx_sdu_lat_avg_us * re->tx_sdu_lat_nof;
                    e->rlc_rx_sdu_lat_nof      += re->rx_sdu_lat_nof;
                    e->rlc_rx_sdu_lat_sum_us   += (double)re->rx_sdu_lat_avg_us * re->rx_sdu_lat_nof;
                    if (re->tx_sdu_lat_max_us > e->rlc_tx_sdu_lat_max_us) e->rlc_tx_sdu_lat_max_us = re->tx_sdu_lat_max_us;
                    if (re->rx_sdu_lat_max_us > e->rlc_rx_sdu_lat_max_us) e->rlc_rx_sdu_lat_max_us = re->rx_sdu_lat_max_us;
                }
            }
            const aurora_pdcp_radio_bearer_stats_t *p = &m->pdcp_rb_stats[i][rb];
            if (p->rnti != 0) {
                if (rb >= 4) {
                    e->pdcp_drb_txsdu_bytes += p->txsdu_bytes;
                    e->pdcp_drb_rxsdu_bytes += p->rxsdu_bytes;
                }
                const aurora_pdcp_rb_ext_t *pe = &x->pdcp_rb_ext[i][rb];
                if (e->rlc_pdcp_present && pe->rnti == p->rnti)
                    e->pdcp_rx_integrity_failed += pe->rx_integrity_failed;
            }
        }
    }
    if (!e->rlc_pdcp_present)
        return;
    memcpy(e->rlc_pull_lat_hist, x->rlc_pull_lat_hist, sizeof(e->rlc_pull_lat_hist));
    e->rlc_pull_lat_nof    = x->rlc_pull_lat_nof;
    e->rlc_pull_lat_avg_ns = x->rlc_pull_lat_avg_ns;
    e->rlc_pull_lat_max_ns = x->rlc_pull_lat_max_ns;
    e->pdcp_tx_cpu_pct     = x->pdcp_tx_cpu_pct;
    e->pdcp_rx_cpu_pct     = x->pdcp_rx_cpu_pct;
    e->pdcp_cpu_pct        = x->pdcp_cpu_pct;
    e->pdcp_dl_lat_nof     = x->pdcp_dl_lat_nof;
    e->pdcp_dl_lat_avg_us  = x->pdcp_dl_lat_avg_us;
    e->pdcp_ul_lat_nof     = x->pdcp_ul_lat_nof;
    e->pdcp_ul_lat_avg_us  = x->pdcp_ul_lat_avg_us;
}

static void fill_bufpool_snapshot(ext_snap_t *e, const struct aurora_metrics *m)
{
    const struct aurora_metrics_ext *x = &m->ext;
    if (x->version < 8 || x->size < offsetof(struct aurora_metrics_ext, bufpool_central_cache_min_segments) +
                                        sizeof(x->bufpool_central_cache_min_segments))
        return;
    e->bufpool_present     = 1;
    e->bufpool_capacity    = x->bufpool_capacity_segments;
    e->bufpool_free        = x->bufpool_free_segments_approx;
    e->bufpool_central     = x->bufpool_central_cache_segments;
    e->bufpool_central_min = x->bufpool_central_cache_min_segments;
}

static void fill_v9_snapshot(ext_snap_t *e, const struct aurora_metrics *m)
{
    const struct aurora_metrics_ext *x = &m->ext;
    if (x->version < 9 || x->size < offsetof(struct aurora_metrics_ext, ho_du_overflow) + sizeof(x->ho_du_overflow))
        return;
    e->ho_du_overflow_present = 1;
    e->ho_du_overflow         = x->ho_du_overflow;
}

static void fill_snapshot(snapshot_t *s, const struct aurora_metrics *m)
{
    memset(s, 0, sizeof(*s));
    fill_ext_snapshot(&s->ext, m);
    fill_rlc_pdcp_snapshot(&s->ext, m);
    fill_cucp_snapshot(&s->ext, m);
    fill_l1_fapi_snapshot(&s->ext, m);
    fill_bufpool_snapshot(&s->ext, m);
    fill_v9_snapshot(&s->ext, m);
    s->ext.sched_latency_avg_us = m->sched_loop_avg_us;
    s->ext.sched_latency_max_us = m->sched_loop_max_us;
    fill_f1_snapshot(&s->f1, m);
    s->timestamp_us = m->timestamp_us;
    s->ran_type = m->ran_type;

    /* --- Group 1: traffic flows --- */
#define FILL_FLOW(field, hist_field) \
    s->field##_bytes    = m->field##_size; \
    s->field##_pkts     = m->hist_field.count; \
    s->field##_pkt_mean = hist_mean_exp(&m->hist_field); \
    hist_stats_exp(&m->hist_field, &s->field##_stats)

    FILL_FLOW(bhtx_in,  hist_bhtx_in);
    FILL_FLOW(bhtx_out, hist_bhtx_out);
    FILL_FLOW(bhrx_in,  hist_bhrx_in);
    FILL_FLOW(bhrx_out, hist_bhrx_out);
    FILL_FLOW(mhtx_in,  hist_mhtx_in);
    FILL_FLOW(mhtx_out, hist_mhtx_out);
    FILL_FLOW(mhrx_in,  hist_mhrx_in);
    FILL_FLOW(mhrx_out, hist_mhrx_out);
    FILL_FLOW(f1u_rlc,  hist_f1u_rlc);
    FILL_FLOW(rlc_f1,   hist_rlc_f1);
    FILL_FLOW(rlc_mac,  hist_rlc_mac);
    FILL_FLOW(mac_rlc,  hist_mac_rlc);
#undef FILL_FLOW

    s->mac_dl_bo      = m->mac_dl_bo;
    s->mac_dl_bo_smpl = m->hist_mac_dl_bo.count;
    s->mac_dl_bo_mean = hist_mean_exp(&m->hist_mac_dl_bo);
    hist_stats_exp(&m->hist_mac_dl_bo, &s->mac_dl_bo_stats);

    /* --- Group 2: HARQ --- */
    s->dl_harq_ack       = m->dl_harq_ack;
    s->dl_harq_nack      = m->dl_harq_nack;
    s->dl_harq_total     = m->dl_harq_total;
    s->dl_harq_loss_rate = m->dl_harq_loss_rate;
    s->dl_harq_max_cons  = m->dl_harq_max_cons;

    /* --- Group 3: CRC --- */
    s->ul_crc_loss      = m->ul_crc_loss;
    s->ul_crc_total     = m->ul_crc_total;
    s->ul_crc_loss_rate = m->ul_crc_loss_rate;

    /* --- Group 4: SINR/CSI/BSR --- */
    s->sinr_min = m->sinr_min;
    s->sinr_max = m->sinr_max;
    s->sinr_avg = m->sinr_avg;
    s->cqi_min  = m->csi_min;
    s->cqi_max  = m->csi_max;
    s->cqi_avg  = m->csi_avg;
    s->ri_min   = m->ri_min;
    s->ri_max   = m->ri_max;
    s->ri_avg   = m->ri_avg;
    s->ta_min   = m->ta_min;
    s->ta_max   = m->ta_max;
    s->ta_avg   = m->ta_avg;
    s->srs_ta_min = m->srs_ta_min;
    s->srs_ta_max = m->srs_ta_max;
    s->srs_ta_avg = m->srs_ta_avg;
    s->pucch_ta_min = m->pucch_ta_min;
    s->pucch_ta_max = m->pucch_ta_max;
    s->pucch_ta_avg = m->pucch_ta_avg;
    s->bsr_min  = m->bsr_min;
    s->bsr_max  = m->bsr_max;
    s->bsr_avg  = m->bsr_avg;

    /* --- Group 5: FAPI DL --- */
    s->fapi_dl_pdsch_count = m->fapi_dl_total_pdsch_count;
    s->fapi_dl_avg_pdsch   = m->fapi_dl_avg_pdsch;
    s->dl_fapi_mcs_max     = m->dl_fapi_mcs_max;
    s->dl_fapi_mcs_min     = (m->dl_fapi_mcs_min == 0xFF) ? 0 : m->dl_fapi_mcs_min;
    s->dl_fapi_mcs_avg     = m->dl_fapi_mcs_avg;
    s->dl_fapi_prb_max     = m->dl_fapi_prb_max;
    s->dl_fapi_prb_min     = (m->dl_fapi_prb_min == 0xFFFFFFFF) ? 0 : m->dl_fapi_prb_min;
    s->dl_fapi_prb_avg     = m->dl_fapi_prb_avg;
    s->dl_fapi_tbs_max     = m->dl_fapi_tbs_max;
    s->dl_fapi_tbs_min     = (m->dl_fapi_tbs_min == 0xFFFFFFFF) ? 0 : m->dl_fapi_tbs_min;

    /* --- Group 6: FAPI UL --- */
    s->fapi_ul_pusch_count = m->fapi_ul_total_pusch_count;
    s->fapi_ul_avg_pusch   = m->fapi_ul_avg_pusch;
    s->ul_fapi_mcs_max     = m->ul_fapi_mcs_max;
    s->ul_fapi_mcs_min     = (m->ul_fapi_mcs_min == 0xFF) ? 0 : m->ul_fapi_mcs_min;
    s->ul_fapi_mcs_avg     = m->ul_fapi_mcs_avg;
    s->ul_fapi_prb_max     = m->ul_fapi_prb_max;
    s->ul_fapi_prb_min     = (m->ul_fapi_prb_min == 0xFFFFFFFF) ? 0 : m->ul_fapi_prb_min;
    s->ul_fapi_prb_avg     = m->ul_fapi_prb_avg;
    s->ul_fapi_tbs_max     = m->ul_fapi_tbs_max;
    s->ul_fapi_tbs_min     = (m->ul_fapi_tbs_min == 0xFFFFFFFF) ? 0 : m->ul_fapi_tbs_min;
    s->fapi_ue_count       = m->fapi_ue_count;

    /* --- Group 7: Per-UE FAPI metrics → aggregate across active UEs --- */
    {
        agg_t dl_mcs={0}, dl_prb={0}, dl_tbs={0};
        agg_t ul_mcs={0}, ul_prb={0}, ul_tbs={0};

        for (int i = 0; i < MAX_NO_UEs; i++) {
            const aurora_fapi_ue_metrics_t *u = &m->fapi_ue_metrics[i];
            if (u->rnti == 0) continue;
            agg_add(&dl_mcs, (double)u->dl_mcs);
            agg_add(&dl_prb, (double)u->dl_prb);
            agg_add(&dl_tbs, (double)u->dl_tbs);
            agg_add(&ul_mcs, (double)u->ul_mcs);
            agg_add(&ul_prb, (double)u->ul_prb);
            agg_add(&ul_tbs, (double)u->ul_tbs);
        }
#define EXPAND_AGG3(prefix, a) \
        s->prefix##_min = (a).n > 0 ? (a).min : 0.0; \
        s->prefix##_max = (a).n > 0 ? (a).max : 0.0; \
        s->prefix##_avg = agg_avg(&(a))

        EXPAND_AGG3(fapi_ue_dl_mcs, dl_mcs);
        EXPAND_AGG3(fapi_ue_dl_prb, dl_prb);
        EXPAND_AGG3(fapi_ue_dl_tbs, dl_tbs);
        EXPAND_AGG3(fapi_ue_ul_mcs, ul_mcs);
        EXPAND_AGG3(fapi_ue_ul_prb, ul_prb);
        EXPAND_AGG3(fapi_ue_ul_tbs, ul_tbs);
#undef EXPAND_AGG3
    }

    /* --- Group 8: KPM --- */
    for (uint32_t k = 0; k < m->kpm_metric_count && k < AURORA_MAX_KPM_METRICS; k++) {
        const aurora_kpm_metric_t *km = &m->kpm_metrics[k];
        uint32_t idx = km->measurement_id - 1;
        if (idx < 16)
            s->kpm[idx] = (km->value_type == 0) ? (double)km->value : km->value_real;
    }

    /* --- Group 12: Per-UE MAC → aggregate across active UEs --- */
    {
        agg_t dl_tbs={0}, ul_tbs={0}, dl_prb={0}, ul_prb={0};
        agg_t dl_mcs={0}, ul_mcs={0};
        agg_t pusch_snr={0}, pucch_snr={0};
        agg_t dl_bler={0}, ul_bler={0};
        agg_t cqi={0}, phr={0}, bsr={0};

        for (int i = 0; i < MAX_NO_UEs; i++) {
            const aurora_mac_ue_stats_t *u = &m->mac_ue_stats[i];
            if (u->rnti == 0) continue;
            s->mac_active_ues++;
            agg_add(&dl_tbs,    (double)u->dl_curr_tbs);
            agg_add(&ul_tbs,    (double)u->ul_curr_tbs);
            agg_add(&dl_prb,    (double)u->dl_aggr_prb);
            agg_add(&ul_prb,    (double)u->ul_aggr_prb);
            agg_add(&dl_mcs,    (double)u->dl_mcs1);
            agg_add(&ul_mcs,    (double)u->ul_mcs1);
            agg_add(&pusch_snr, (double)u->pusch_snr);
            agg_add(&pucch_snr, (double)u->pucch_snr);
            agg_add(&dl_bler,   (double)u->dl_bler);
            agg_add(&ul_bler,   (double)u->ul_bler);
            agg_add(&cqi,       (double)u->wb_cqi);
            agg_add(&phr,       (double)u->phr);
            agg_add(&bsr,       (double)u->bsr);
        }
#define EXPAND_AGG3(prefix, a) \
        s->prefix##_min = (a).n > 0 ? (a).min : 0.0; \
        s->prefix##_max = (a).n > 0 ? (a).max : 0.0; \
        s->prefix##_avg = agg_avg(&(a))

        EXPAND_AGG3(mac_dl_tbs_sums, dl_tbs);
        EXPAND_AGG3(mac_ul_tbs_sums, ul_tbs);
        EXPAND_AGG3(mac_dl_prb_sums, dl_prb);
        EXPAND_AGG3(mac_ul_prb_sums, ul_prb);
        EXPAND_AGG3(mac_dl_mcs,    dl_mcs);
        EXPAND_AGG3(mac_ul_mcs,    ul_mcs);
        EXPAND_AGG3(mac_pusch_snr, pusch_snr);
        EXPAND_AGG3(mac_pucch_snr, pucch_snr);
        EXPAND_AGG3(mac_dl_bler,   dl_bler);
        EXPAND_AGG3(mac_ul_bler,   ul_bler);
        EXPAND_AGG3(mac_cqi,       cqi);
        EXPAND_AGG3(mac_phr,       phr);
        EXPAND_AGG3(mac_bsr,       bsr);
    }

    /* --- Group 13: Per-UE RLC → aggregate across active bearers --- */
    {
        agg_t txpdu_b={0}, rxpdu_b={0}, txsdu_b={0}, rxsdu_b={0};
        agg_t lost={0}, hol={0}, rx_hol={0}, retx_depth={0}, stall={0};
        agg_t dl_q={0}, ul_q={0};

        for (int i = 0; i < MAX_NO_UEs; i++) {
            for (int rb = 0; rb < MAX_RBS_PER_UE; rb++) {
                const aurora_rlc_radio_bearer_stats_t *r = &m->rlc_rb_stats[i][rb];
                if (r->rnti == 0) continue;
                s->rlc_active_bearers++;
                agg_add(&txpdu_b,    (double)r->txpdu_bytes);
                agg_add(&rxpdu_b,    (double)r->rxpdu_bytes);
                agg_add(&txsdu_b,    (double)r->txsdu_bytes);
                agg_add(&rxsdu_b,    (double)r->rxsdu_bytes);
                agg_add(&lost,       (double)r->rxpdu_lost_pkts);
                agg_add(&hol,        (double)r->txsdu_wt_us);
                agg_add(&rx_hol,     (double)r->rxsdu_wt_us);
                agg_add(&retx_depth, (double)r->retransmit_list_depth);
                agg_add(&stall,      (double)r->tx_window_stall_events);
                agg_add(&dl_q,       (double)r->pdcp_rlc_q_depth);
                agg_add(&ul_q,       (double)r->rlc_pdcp_q_depth);
            }
        }
        EXPAND_AGG3(rlc_txpdu_bytes, txpdu_b);
        EXPAND_AGG3(rlc_rxpdu_bytes, rxpdu_b);
        EXPAND_AGG3(rlc_txsdu_bytes, txsdu_b);
        EXPAND_AGG3(rlc_rxsdu_bytes, rxsdu_b);
        EXPAND_AGG3(rlc_lost_pkts,   lost);
        EXPAND_AGG3(rlc_hol_us,      hol);
        EXPAND_AGG3(rlc_rx_hol_us,   rx_hol);
        EXPAND_AGG3(rlc_retx_depth,  retx_depth);
        EXPAND_AGG3(rlc_stall_events, stall);
        EXPAND_AGG3(rlc_dl_q_depth,  dl_q);
        EXPAND_AGG3(rlc_ul_q_depth,  ul_q);
    }

    /* --- Group 14: Per-UE PDCP → aggregate across active bearers --- */
    {
        agg_t txpdu_b={0}, rxpdu_b={0}, txsdu_b={0}, rxsdu_b={0}, lost={0}, tx_lat={0};

        for (int i = 0; i < MAX_NO_UEs; i++) {
            for (int rb = 0; rb < MAX_RBS_PER_UE; rb++) {
                const aurora_pdcp_radio_bearer_stats_t *p = &m->pdcp_rb_stats[i][rb];
                if (p->rnti == 0) continue;
                s->pdcp_active_bearers++;
                agg_add(&txpdu_b, (double)p->txpdu_bytes);
                agg_add(&rxpdu_b, (double)p->rxpdu_bytes);
                agg_add(&txsdu_b, (double)p->txsdu_bytes);
                agg_add(&rxsdu_b, (double)p->rxsdu_bytes);
                agg_add(&lost,    (double)p->rxpdu_lost_pkts);
                agg_add(&tx_lat,  (double)p->tx_proc_latency_us);
            }
        }
        EXPAND_AGG3(pdcp_txpdu_bytes, txpdu_b);
        EXPAND_AGG3(pdcp_rxpdu_bytes, rxpdu_b);
        EXPAND_AGG3(pdcp_txsdu_bytes, txsdu_b);
        EXPAND_AGG3(pdcp_rxsdu_bytes, rxsdu_b);
        EXPAND_AGG3(pdcp_lost_pkts,   lost);
        EXPAND_AGG3(pdcp_tx_proc_latency_us, tx_lat);
    }

    /* --- Group 15: Per-UE GTP → aggregate across active tunnels --- */
    {
        agg_t tx_b={0}, rx_b={0}, tx_err={0}, rx_err={0}, tx_lat={0};

        for (int i = 0; i < MAX_NO_UEs; i++) {
            for (int t = 0; t < MAX_RBS_PER_UE; t++) {
                const aurora_gtp_tunnel_stats_t *g = &m->gtp_tunnel_stats[i][t];
                if (g->rnti == 0) continue;
                s->gtp_active_tunnels++;
                agg_add(&tx_b,   (double)g->tx_bytes);
                agg_add(&rx_b,   (double)g->rx_bytes);
                agg_add(&tx_err, (double)g->tx_err_pkts);
                agg_add(&rx_err, (double)g->rx_err_pkts);
                agg_add(&tx_lat, (double)g->tx_proc_latency_us);
            }
        }
        EXPAND_AGG3(gtp_tx_bytes, tx_b);
        EXPAND_AGG3(gtp_rx_bytes, rx_b);
        EXPAND_AGG3(gtp_tx_err,   tx_err);
        EXPAND_AGG3(gtp_rx_err,   rx_err);
        EXPAND_AGG3(gtp_tx_proc_latency_us, tx_lat);
    }

#undef EXPAND_AGG3

    /* --- Group 11: RC cell (cell 0 = primary) --- */
    s->rc_cell_count = (int)m->rc_cell_count;
    s->rc0_cell_id   = -1;
    if (m->rc_cell_count > 0) {
        const aurora_rc_stats_t *rc = &m->rc_metrics[0];
        s->rc0_cell_id         = (int)rc->cell_id;
        s->rc0_sinr_avg        = rc->sinr_avg;
        s->rc0_cell_load_pct   = rc->cell_load_percent;
        s->rc0_interference_lvl = rc->interference_level;
        s->rc0_ho_attempts     = rc->handover_attempts;
        s->rc0_ho_success      = rc->handover_success;
        s->rc0_ho_success_rate = rc->handover_success_rate;
    }

    /* --- UE churn --- */
    s->ue_attach_count = m->ue_attach_count;
    s->ue_detach_count = m->ue_detach_count;

    /* --- CU-side DU connection count --- */
    s->du_count = m->du_count;

    /* --- Group 16: process resource usage --- */
    s->ru_utime_us  = m->ru_utime_us;
    s->ru_stime_us  = m->ru_stime_us;
    s->ru_maxrss_kb = m->ru_maxrss_kb;
    s->ru_minflt    = m->ru_minflt;
    s->ru_majflt    = m->ru_majflt;
    s->ru_inblock   = m->ru_inblock;
    s->ru_oublock   = m->ru_oublock;
    s->ru_nvcsw     = m->ru_nvcsw;
    s->ru_nivcsw    = m->ru_nivcsw;

    /* --- Group 17: Per-thread runtime metrics (mapped by layout) --- */
    for (int i = 0; i < g_thread_ncols; i++) {
        int slot = g_thread_cols[i].slot_idx;
        const aurora_thread_metrics_t *tm = &m->thread_stats.threads[slot];
        thread_snap_t *ts = &s->thread_snaps[i];
        if (tm->valid &&
            strncmp(tm->thread_name, g_thread_cols[i].name, AURORA_THREAD_NAME_LEN) == 0) {
            ts->total_events      = tm->total_events;
            ts->max_runtime_ns    = tm->max_runtime_ns;
            ts->total_runtime_ns  = tm->total_runtime_ns;
            ts->mean_ns           = tm->mean_ns;
            ts->range_ns          = tm->range_ns;
            ts->std_deviation_ns  = tm->std_deviation_ns;
            ts->skewness          = tm->skewness;
            ts->kurtosis          = tm->kurtosis;
            ts->outliers_low      = tm->outliers_low;
            ts->outliers_high     = tm->outliers_high;
            ts->irq_count         = tm->irq_count;
            ts->voluntary_ctxsw   = tm->voluntary_ctxsw;
            ts->involuntary_ctxsw = tm->involuntary_ctxsw;
            ts->cpu_migrations    = tm->cpu_migrations;
            ts->cpu_id            = tm->cpu_id;
        } else {
            memset(ts, 0, sizeof(*ts));
        }
    }
}

/* Seqlock-consistent read: retries fill_snapshot() until the writer did not run concurrently with it (see
 * the seqlock comment on `struct aurora_metrics::seq` in aurora_shm.h). Without this, a reader sampling
 * mid-write could silently mix fields from two consecutive intervals -- fill_snapshot() alone can't detect
 * that, it just copies whatever is there right now. */
static void fill_snapshot_consistent(snapshot_t *s, const struct aurora_metrics *m)
{
    for (;;) {
        uint32_t seq = aurora_seq_read_begin(m);
        fill_snapshot(s, m);
        if (!aurora_seq_read_retry(m, seq))
            return;
        /* Writer ran while we copied -- discard and retry. Its critical section is a handful of
         * microseconds (see aurora_publish.cpp), so this does not spin for long. */
    }
}

/* =========================================================
 * CSV header and row writers
 * ========================================================= */

/* =========================================================
 * Per-role column gating.
 *
 * The fixed CSV schema (one column set for every ran_type) means every
 * role's CSV carries columns it structurally can never populate -- e.g.
 * a CU (no MAC scheduler) always reports zero for every HARQ/CRC/FAPI
 * column. That's harmless (correctly zero, not wrong) but adds ~700
 * always-zero columns per role. Gate column groups by which roles can
 * ever produce real data for them, verified against the actual producer
 * guard clauses in aurora.c/aurora_rlc.c/aurora_pdcp.c and the call-site
 * files for functions with no guard of their own (aurora_gtp.c's guard
 * is permissive/degenerate -- it accepts all 5 valid ran_types -- so GTP
 * is gated by its real call site, nr_pdcp_timer_thread.c, which per
 * AURORA.md only exists on GNB/CU/CU-UP builds).
 *
 * write_csv_header() and write_csv_row() MUST derive gates from this same
 * function -- never duplicate the boolean logic -- so a role's column
 * set can never drift out of lockstep between the two.
 * ========================================================= */
typedef struct {
    bool bh_mh_tx;    /* bhtx_*, bhrx_*, mhtx_* (Group 1, CU-side of the split) */
    bool mhrx;        /* mhrx_* (Group 1) -- bh_mh_tx roles plus DU (DU only reads F1, never writes it) */
    bool mac;         /* f1u_rlc/rlc_f1/rlc_mac/mac_rlc/mac_dl_bo (Group 1), HARQ (2), CRC (3),
                        * SINR/CSI/BSR (4), FAPI DL/UL (5,6), per-UE FAPI (7), per-UE MAC (12),
                        * per-UE RLC (13), and the aggregator-derived half of KPM (8) + RC cell
                        * quality (11) -- everything driven by aurora_recompute_ue_aggregates(),
                        * whose own guard is GNB/DU only (aurora.c) */
    bool kpm_pdcp_bitrate; /* KPM items 9/10 (DRB.PdcpSduBitrateDl/Ul, kbit/s) at their OAI position, gNB
                        * only. OCUDU computes them on every role with user-plane PDCP (publish_pdcp ->
                        * publish_aggregates), so the CU and CU-UP get the same two columns at the end of
                        * the row (kpm_pdcp_bitrate_split); the OAI aggregator had them on the gNB only. */
    bool pdcp;        /* per-UE PDCP (Group 14) -- aurora_pdcp.c guard: GNB, CU, CU-UP, CU-CP */
    bool gtp;         /* per-UE GTP (Group 15) -- no GTP-U on DU or CU-CP (AURORA.md) */
    bool handover;    /* rc0_ho_* (Group 11) -- aurora_update_rc_handover() has no guard of its
                        * own; gated by its real call site, rrc_gNB_mobility.c (RRC, CU-side) */
    bool rc_cell_count; /* rc_cell_count -- set by either the aggregator (mac) or first handover
                        * event (handover), so applies whenever either does */
    bool f1c;         /* F1-C (F1AP): roles with a DU or a CU-CP */
    bool f1u;         /* F1-U (NR-U): roles with a DU or a CU-UP */
    bool kpm_pdcp_bitrate_split; /* KPM items 9/10 on the CU / CU-UP of a split deployment, appended after the
                        * extension columns so that the earlier columns of these roles keep their position */
    bool cucp;        /* CU-CP RRC, measurement report, UE, cell and NGAP columns (extension version 6) */
} csv_gates_t;

/* --serving-cell-pci / AURORA_SERVING_CELL_PCI; -1 when not set. */
static int g_serving_cell_pci = -1;

/*
 * Returns the serving cell PCI of a sample for the serving_cell_pci InfluxDB tag: the configured value, else the
 * PCI of the cell a DU (or gNB) schedules (RC cell 0), else the PCI of the only cell served to a CU-CP. -1 when
 * unknown or when a CU-CP serves several cells (its per-UE points carry the UE's PCell as tag pci).
 */
static int sample_serving_cell_pci(const snapshot_t *s)
{
    if (g_serving_cell_pci >= 0)
        return g_serving_cell_pci;
    if ((s->ran_type == RAN_DU || s->ran_type == RAN_GNB) && s->rc_cell_count > 0)
        return s->rc0_cell_id;
    if (s->ext.cucp_present && s->ext.cucp_cell_count == 1 && s->ext.cucp_cell[0].valid)
        return (int)s->ext.cucp_cell[0].pci;
    return -1;
}

static csv_gates_t compute_csv_gates(ran_type_t rt)
{
    csv_gates_t g;
    g.bh_mh_tx = (rt == RAN_GNB || rt == RAN_CU || rt == RAN_CU_UP);
    g.mhrx     = g.bh_mh_tx || (rt == RAN_DU);
    g.mac      = (rt == RAN_GNB || rt == RAN_DU);
    g.kpm_pdcp_bitrate = (rt == RAN_GNB);
    g.pdcp     = (rt == RAN_GNB || rt == RAN_CU || rt == RAN_CU_UP || rt == RAN_CU_CP);
    g.gtp      = (rt == RAN_GNB || rt == RAN_CU || rt == RAN_CU_UP);
    g.handover = (rt == RAN_GNB || rt == RAN_CU || rt == RAN_CU_CP);
    g.rc_cell_count = g.mac || g.handover;
    g.f1c      = (rt == RAN_GNB || rt == RAN_DU || rt == RAN_CU || rt == RAN_CU_CP);
    g.f1u      = (rt == RAN_GNB || rt == RAN_DU || rt == RAN_CU || rt == RAN_CU_UP);
    g.kpm_pdcp_bitrate_split = (rt == RAN_CU || rt == RAN_CU_UP);
    g.cucp     = (rt == RAN_GNB || rt == RAN_CU || rt == RAN_CU_CP);
    return g;
}

static void write_f1_csv_header(FILE *fp, const csv_gates_t *g)
{
#define F1_NAME(name) fprintf(fp, "," #name);
    if (g->f1c) {
        F1C_FIELDS(F1_NAME)
        for (int i = 0; i < F1C_NOF_PROCS; i++)
            fprintf(fp, ",%s_attempts,%s_success,%s_failure,%s_latency_avg_us,%s_latency_max_us", f1c_proc_names[i],
                    f1c_proc_names[i], f1c_proc_names[i], f1c_proc_names[i], f1c_proc_names[i]);
    }
    if (g->f1u) {
        F1U_FIELDS(F1_NAME)
    }
#undef F1_NAME
}

static void write_f1_csv_row(FILE *fp, const csv_gates_t *g, const f1_snap_t *f)
{
#define F1_VALUE(name) fprintf(fp, ",%lu", (unsigned long)f->name);
    if (g->f1c) {
        F1C_FIELDS(F1_VALUE)
        for (int i = 0; i < F1C_NOF_PROCS; i++) {
            const aurora_f1c_proc_stats_t *p = &f->f1c_procs[i];
            fprintf(fp, ",%u,%u,%u,%.2f,%u", p->attempts, p->success, p->failure, (double)p->latency_avg_us,
                    p->latency_max_us);
        }
    }
    if (g->f1u) {
        F1U_FIELDS(F1_VALUE)
    }
#undef F1_VALUE
}

/* sched_<name>_* delay columns, indexed by AURORA_SCHED_DELAY_*. */
static const char *const k_sched_delay_cols[AURORA_SCHED_DELAY_KINDS] = {
    "ce_delay", "crc_delay", "pusch_harq_delay", "pucch_harq_delay", "sr_to_pusch_delay", "pdsch_distance",
    "pusch_distance", "srb0_flush_delay", "srb1_flush_delay"};
/* duh_<name>_* latency columns, in ext_snap_t.duh_lat order. */
static const char *const k_duh_stage_cols[8] = {"wall",    "dequeue", "sched",        "dl_tti",
                                                "tx_data", "ul_tti",  "slot_ind_gap", "rlc_pull"};
/* sched_err_ind_<name> columns: the SCF error codes a P7 request can trigger; "other" sums every other code. */
#define SCHED_ERR_CODE_COLS 6
static const struct { const char *name; int code; } k_sched_err_code_cols[SCHED_ERR_CODE_COLS] = {
    {"out_of_sync", 3}, {"slot_err", 4}, {"invalid_sfn", 6}, {"ul_dci_err", 7}, {"tx_err", 8}, {"other", -1}};

/* OCUDU extension columns, appended after every OAI column so existing column positions never move. */
#define AGG3(f) f "_min," f "_max," f "_avg"
static void write_ext_csv_header(FILE *fp, const csv_gates_t *g)
{
    if (g->mac) {
        fprintf(fp,
            ",csi_reports,csi_invalid_reports"
            "," AGG3("csi_ri") "," AGG3("csi_li") "," AGG3("csi_cqi_tb1") "," AGG3("csi_cqi_tb2")
            /* No csi_nof_rs / csi_l1_rsrp_best_dbm: OCUDU never configures L1-RSRP CSI reports
             * (see kpm_L1M.DL-rsrpAvg). */
            "," AGG3("csi_sb_cqi_diff")
            "," AGG3("csi_pmi_i11") "," AGG3("csi_pmi_i2")
            ",csi_pmi_none_ues,csi_pmi_two_port_ues,csi_pmi_typeI_ues,csi_pmi_typeII_ues"
            ",ul_failure_ues," AGG3("ul_failure_timer_ms"));
        /* UL L1 measurements (dBFS), pooled over every report of the interval. */
        static const char *const pw[] = {"pusch_rsrp", "pusch_rssi", "pucch_rsrp", "pucch_rssi"};
        fprintf(fp, ",ul_phy_ues");
        for (int k = 0; k < 4; k++)
            fprintf(fp, ",ul_phy_%s_nof,ul_phy_%s_avg,ul_phy_%s_min,ul_phy_%s_max", pw[k], pw[k], pw[k], pw[k]);
        fprintf(fp, ",ul_phy_invalid_harq_pucch_f0f1,ul_phy_invalid_harq_pucch_f2f3f4,ul_phy_invalid_harq_pusch"
                    ",ul_phy_invalid_csi_pucch_f2f3f4,ul_phy_invalid_csi_pusch");
    }
    if (g->handover) {
        fprintf(fp, ",ho_prep_attempts,ho_prep_success,ho_prep_attempts_total,ho_prep_success_total,ho_du_count");
        for (int k = 0; k < g_csv_ho_dus; k++)
            fprintf(fp, ",ho_du%d_id,ho_du%d_attempts,ho_du%d_success,ho_du%d_attempts_total,ho_du%d_success_total,"
                        "ho_du%d_success_rate", k, k, k, k, k, k);
    }
    if (g->mac) {
        /* Scheduler (sched_) and DU-high MAC slot processing (duh_). */
        fprintf(fp, ",sched_latency_avg_us,sched_latency_max_us");
        for (int k = 0; k < AURORA_SCHED_LAT_BINS; k++) fprintf(fp, ",sched_latency_hist_%d", k);
        fprintf(fp, ",sched_failed_dl_pdcch,sched_failed_ul_pdcch,sched_failed_common_dl_pdcch"
                    ",sched_failed_common_ul_pdcch,sched_failed_uci_allocs,sched_failed_fallback_uci"
                    ",sched_ue_reconf_count");
        fprintf(fp, ",sched_err_ind_total");
        for (int k = 0; k < SCHED_ERR_CODE_COLS; k++) fprintf(fp, ",sched_err_ind_%s", k_sched_err_code_cols[k].name);
        fprintf(fp, ",sched_err_ind_dl_tti,sched_err_ind_ul_tti,sched_err_ind_ul_dci,sched_err_ind_tx_data"
                    ",sched_err_ind_other_msg");
        for (int k = 0; k < AURORA_SCHED_DELAY_KINDS; k++)
            fprintf(fp, ",sched_%s_nof,sched_%s_avg_ms,sched_%s_max_ms", k_sched_delay_cols[k], k_sched_delay_cols[k],
                    k_sched_delay_cols[k]);
        for (int k = 0; k < 8; k++)
            fprintf(fp, ",duh_%s_nof,duh_%s_avg_us,duh_%s_min_us,duh_%s_max_us", k_duh_stage_cols[k],
                    k_duh_stage_cols[k], k_duh_stage_cols[k], k_duh_stage_cols[k]);
        fprintf(fp, ",duh_slots,duh_vol_ctxsw,duh_invol_ctxsw,duh_cpu_pct"
                    ",duh_ul_pdus,duh_ul_decode_avg_us,duh_ul_decode_min_us,duh_ul_decode_max_us");
    }
    if (g->mac) {
        /* RLC cell totals over the bearers (extension version 5 for the drop/latency columns). */
        fprintf(fp, ",rlc_txsdu_pkts,rlc_rxsdu_pkts,rlc_txpdu_pkts,rlc_rxpdu_pkts,rlc_dl_mbps,rlc_ul_mbps"
                    ",rlc_tx_sdu_dropped,rlc_tx_sdu_discarded,rlc_tx_discard_failures,rlc_rx_pdu_malformed"
                    ",rlc_pdu_integrity_pct,rlc_tx_sdu_lat_avg_us,rlc_tx_sdu_lat_max_us,rlc_rx_sdu_lat_avg_us"
                    ",rlc_rx_sdu_lat_max_us,rlc_pull_lat_nof,rlc_pull_lat_avg_ns,rlc_pull_lat_max_ns");
        for (int k = 0; k < AURORA_RLC_PULL_LAT_BINS; k++) fprintf(fp, ",rlc_pull_lat_hist_%d", k);
    }
    if (g->pdcp) {
        fprintf(fp, ",pdcp_tx_cpu_pct,pdcp_rx_cpu_pct,pdcp_cpu_pct,pdcp_dl_mbps,pdcp_ul_mbps"
                    ",pdcp_dl_mbps_per_cpu_pct,pdcp_ul_mbps_per_cpu_pct,pdcp_dl_lat_avg_us,pdcp_ul_lat_avg_us"
                    ",pdcp_lat_diff_us,pdcp_rx_integrity_failed,pdcp_thp_asymmetry,pdcp_dl_active,pdcp_ul_active"
                    ",pdcp_fully_active");
    }
    if (g->kpm_pdcp_bitrate_split)
        fprintf(fp, ",kpm_DRB.PdcpSduBitrateDl,kpm_DRB.PdcpSduBitrateUl");
    if (g->cucp) {
        /* CU-CP (extension version 6), after every earlier extension column. */
        fprintf(fp, ",rrc_reest_attempts,rrc_reest_success_ctx,rrc_reest_success_noctx"
                    ",rrc_reest_attempts_total,rrc_reest_success_ctx_total,rrc_reest_success_noctx_total"
                    ",rrc_conn_cur,rrc_conn_mean,rrc_conn_max,rrc_inactive_cur,rrc_inactive_mean,rrc_inactive_max");
        fprintf(fp, ",meas_reports,meas_ues");
        static const char *const mq[] = {"rsrp", "rsrq", "sinr"};
        for (int k = 0; k < 3; k++)
            fprintf(fp, ",meas_serving_%s_nof,meas_serving_%s_avg,meas_serving_%s_min,meas_serving_%s_max", mq[k],
                    mq[k], mq[k], mq[k]);
        fprintf(fp, ",meas_neigh_reports,meas_neigh_best_rsrp_avg,meas_neigh_best_minus_serving_rsrp_avg");
        fprintf(fp, ",cucp_ues,cucp_ues_connected,cucp_ues_inactive,cucp_dus_with_ues,cucp_active_imeisvs,cucp_cells");
        for (int k = 0; k < g_csv_cucp_cells; k++)
            fprintf(fp, ",cucp_cell%d_du_id,cucp_cell%d_nci,cucp_cell%d_pci", k, k, k);
        fprintf(fp, ",ngap_amfs,ngap_amfs_connected,ngap_amf_up_events,ngap_amf_down_events"
                    ",ngap_pdu_requested,ngap_pdu_setup,ngap_pdu_failed"
                    ",ngap_pdu_requested_total,ngap_pdu_setup_total,ngap_pdu_failed_total,ngap_pdu_setup_success_rate"
                    ",ngap_pdu_failed_cause_radio_network,ngap_pdu_failed_cause_transport,ngap_pdu_failed_cause_nas"
                    ",ngap_pdu_failed_cause_protocol,ngap_pdu_failed_cause_misc,ngap_cn_paging");
    }
}
#undef AGG3

/* anomaly_label: the label set by the anomaly-injector sidecar, "normal" when none was set, "unknown" when the producer
 * does not publish it. Characters outside [a-z0-9_+-] (the producer only accepts those) become '_', so a label can
 * never break a CSV row. */
static void format_anomaly_label(const ext_snap_t *e, char *out, size_t out_sz)
{
    if (!e->anomaly_present) {
        snprintf(out, out_sz, "unknown");
        return;
    }
    snprintf(out, out_sz, "%s", e->anomaly_label[0] ? e->anomaly_label : "normal");
    for (char *c = out; *c; c++)
        if (!strchr("abcdefghijklmnopqrstuvwxyz0123456789_+-", *c))
            *c = '_';
}

static void write_agg3(FILE *fp, const agg_t *a)
{
    fprintf(fp, ",%.2f,%.2f,%.2f", a->n ? a->min : 0.0, a->n ? a->max : 0.0, agg_avg(a));
}

/* Writes one CSV value, or an empty field (left out of InfluxDB) when !present. */
static void write_opt(FILE *fp, int present, const char *fmt, double v)
{
    if (!present) {
        fputc(',', fp);
        return;
    }
    fputc(',', fp);
    fprintf(fp, fmt, v);
}

static double mbps(uint64_t bytes, uint32_t interval_ms)
{
    return interval_ms ? (double)bytes * 8.0 / ((double)interval_ms * 1000.0) : 0.0;
}

static void write_rlc_pdcp_csv_row(FILE *fp, const csv_gates_t *g, const ext_snap_t *e, const double *kpm)
{
    const int v5 = e->rlc_pdcp_present;
    if (g->mac) {
        fprintf(fp, ",%lu,%lu,%lu,%lu", (unsigned long)e->rlc_txsdu_pkts, (unsigned long)e->rlc_rxsdu_pkts,
                (unsigned long)e->rlc_txpdu_pkts, (unsigned long)e->rlc_rxpdu_pkts);
        write_opt(fp, e->interval_ms != 0, "%.3f", mbps(e->rlc_drb_txsdu_bytes, e->interval_ms));
        write_opt(fp, e->interval_ms != 0, "%.3f", mbps(e->rlc_drb_rxsdu_bytes, e->interval_ms));
        write_opt(fp, v5, "%.0f", (double)e->rlc_tx_sdu_dropped);
        write_opt(fp, v5, "%.0f", (double)e->rlc_tx_sdu_discarded);
        write_opt(fp, v5, "%.0f", (double)e->rlc_tx_discard_failures);
        write_opt(fp, v5, "%.0f", (double)e->rlc_rx_pdu_malformed);
        /* Share of the received PDUs that were not malformed; empty without RX traffic. */
        write_opt(fp, v5 && e->rlc_rxpdu_pkts > 0, "%.4f",
                  e->rlc_rxpdu_pkts ? 100.0 * (1.0 - (double)e->rlc_rx_pdu_malformed / (double)e->rlc_rxpdu_pkts) : 0);
        write_opt(fp, v5 && e->rlc_tx_sdu_lat_nof, "%.2f",
                  e->rlc_tx_sdu_lat_nof ? e->rlc_tx_sdu_lat_sum_us / (double)e->rlc_tx_sdu_lat_nof : 0);
        write_opt(fp, v5 && e->rlc_tx_sdu_lat_nof, "%.0f", (double)e->rlc_tx_sdu_lat_max_us);
        write_opt(fp, v5 && e->rlc_rx_sdu_lat_nof, "%.2f",
                  e->rlc_rx_sdu_lat_nof ? e->rlc_rx_sdu_lat_sum_us / (double)e->rlc_rx_sdu_lat_nof : 0);
        write_opt(fp, v5 && e->rlc_rx_sdu_lat_nof, "%.0f", (double)e->rlc_rx_sdu_lat_max_us);
        write_opt(fp, v5, "%.0f", (double)e->rlc_pull_lat_nof);
        write_opt(fp, v5 && e->rlc_pull_lat_nof, "%.0f", (double)e->rlc_pull_lat_avg_ns);
        write_opt(fp, v5 && e->rlc_pull_lat_nof, "%.0f", (double)e->rlc_pull_lat_max_ns);
        for (int k = 0; k < AURORA_RLC_PULL_LAT_BINS; k++)
            write_opt(fp, v5, "%.0f", (double)e->rlc_pull_lat_hist[k]);
    }
    if (g->pdcp) {
        const double dl     = mbps(e->pdcp_drb_txsdu_bytes, e->interval_ms);
        const double ul     = mbps(e->pdcp_drb_rxsdu_bytes, e->interval_ms);
        const int    has_iv = e->interval_ms != 0;
        write_opt(fp, v5, "%.4f", (double)e->pdcp_tx_cpu_pct);
        write_opt(fp, v5, "%.4f", (double)e->pdcp_rx_cpu_pct);
        write_opt(fp, v5, "%.4f", (double)e->pdcp_cpu_pct);
        write_opt(fp, has_iv, "%.3f", dl);
        write_opt(fp, has_iv, "%.3f", ul);
        /* Mbps per % of one core; empty without CPU use. */
        write_opt(fp, v5 && has_iv && e->pdcp_tx_cpu_pct > 0, "%.3f", e->pdcp_tx_cpu_pct > 0 ? dl / e->pdcp_tx_cpu_pct : 0);
        write_opt(fp, v5 && has_iv && e->pdcp_rx_cpu_pct > 0, "%.3f", e->pdcp_rx_cpu_pct > 0 ? ul / e->pdcp_rx_cpu_pct : 0);
        write_opt(fp, v5 && e->pdcp_dl_lat_nof, "%.2f", (double)e->pdcp_dl_lat_avg_us);
        write_opt(fp, v5 && e->pdcp_ul_lat_nof, "%.2f", (double)e->pdcp_ul_lat_avg_us);
        write_opt(fp, v5 && e->pdcp_dl_lat_nof && e->pdcp_ul_lat_nof, "%.2f",
                  (double)e->pdcp_dl_lat_avg_us - (double)e->pdcp_ul_lat_avg_us);
        write_opt(fp, v5, "%.0f", (double)e->pdcp_rx_integrity_failed);
        /* (DL - UL) / (DL + UL) in [-1, 1]; empty without traffic. */
        write_opt(fp, has_iv && dl + ul > 0, "%.4f", dl + ul > 0 ? (dl - ul) / (dl + ul) : 0);
        fprintf(fp, ",%d,%d,%d", e->pdcp_drb_txsdu_bytes > 0, e->pdcp_drb_rxsdu_bytes > 0,
                e->pdcp_drb_txsdu_bytes > 0 && e->pdcp_drb_rxsdu_bytes > 0);
    }
    if (g->kpm_pdcp_bitrate_split)
        fprintf(fp, ",%.2f,%.2f", kpm[8], kpm[9]);
}

/* CU-CP columns of write_ext_csv_header(); empty with a producer older than extension version 6. */
static void write_cucp_csv_row(FILE *fp, const csv_gates_t *g, const ext_snap_t *e)
{
    if (!g->cucp)
        return;
    const int v6 = e->cucp_present;
    const aurora_rrc_stats_t *r = &e->rrc;
    const double rrc_vals[12] = {r->reest_attempts,  r->reest_success_with_ue_ctx,  r->reest_success_without_ue_ctx,
                                 r->reest_attempts_total, r->reest_success_with_ue_ctx_total,
                                 r->reest_success_without_ue_ctx_total, r->conn_cur, r->conn_mean, r->conn_max,
                                 r->inactive_cur, r->inactive_mean, r->inactive_max};
    for (int k = 0; k < 12; k++)
        write_opt(fp, v6, (k == 7 || k == 10) ? "%.3f" : "%.0f", rrc_vals[k]);
    write_opt(fp, v6, "%.0f", (double)e->meas_reports);
    write_opt(fp, v6, "%.0f", (double)e->meas_ues);
    const aurora_ul_power_t *mq[] = {&e->meas_serving_rsrp, &e->meas_serving_rsrq, &e->meas_serving_sinr};
    for (int k = 0; k < 3; k++) {
        write_opt(fp, v6, "%.0f", (double)mq[k]->nof);
        write_opt(fp, v6 && mq[k]->nof, "%.2f", (double)mq[k]->avg);
        write_opt(fp, v6 && mq[k]->nof, "%.2f", (double)mq[k]->min);
        write_opt(fp, v6 && mq[k]->nof, "%.2f", (double)mq[k]->max);
    }
    write_opt(fp, v6, "%.0f", (double)e->meas_neigh_reports);
    write_opt(fp, v6 && e->meas_neigh_best_nof, "%.2f", (double)e->meas_neigh_best_rsrp_avg);
    write_opt(fp, v6 && e->meas_ho_margin_nof, "%.2f", (double)e->meas_ho_margin_rsrp_avg);
    write_opt(fp, v6, "%.0f", (double)e->cucp_ues);
    write_opt(fp, v6, "%.0f", (double)e->cucp_ues_connected);
    write_opt(fp, v6, "%.0f", (double)e->cucp_ues_inactive);
    write_opt(fp, v6, "%.0f", (double)e->cucp_dus_with_ues);
    write_opt(fp, v6, "%.0f", (double)e->cucp_active_imeisvs);
    write_opt(fp, v6, "%.0f", (double)e->cucp_cell_count);
    for (int k = 0; k < g_csv_cucp_cells; k++) {
        const aurora_cucp_cell_t *c = &e->cucp_cell[k];
        const int present = v6 && k < (int)e->cucp_cell_count && c->valid;
        if (present)
            fprintf(fp, ",%llu,%llu,%u", (unsigned long long)c->gnb_du_id, (unsigned long long)c->nci,
                    (unsigned)c->pci);
        else
            fprintf(fp, ",,,");
    }
    const double ngap_vals[10] = {e->ngap_amfs, e->ngap_amfs_connected, e->ngap_amf_up_events, e->ngap_amf_down_events,
                                  (double)e->ngap_pdu_requested, (double)e->ngap_pdu_setup, (double)e->ngap_pdu_failed,
                                  (double)e->ngap_pdu_requested_total, (double)e->ngap_pdu_setup_total,
                                  (double)e->ngap_pdu_failed_total};
    for (int k = 0; k < 10; k++)
        write_opt(fp, v6, "%.0f", ngap_vals[k]);
    write_opt(fp, v6 && e->ngap_pdu_requested_total, "%.4f",
              e->ngap_pdu_requested_total ? (double)e->ngap_pdu_setup_total / (double)e->ngap_pdu_requested_total : 0);
    for (int k = 0; k < 5; k++)
        write_opt(fp, v6, "%.0f", (double)e->ngap_pdu_failed_cause[k]);
    write_opt(fp, v6, "%.0f", (double)e->ngap_cn_paging);
}

static void write_ext_csv_row(FILE *fp, const csv_gates_t *g, const ext_snap_t *e)
{
    if (g->mac) {
        fprintf(fp, ",%lu,%lu", (unsigned long)e->csi_reports, (unsigned long)e->csi_invalid_reports);
        write_agg3(fp, &e->csi_ri);
        write_agg3(fp, &e->csi_li);
        write_agg3(fp, &e->csi_cqi_tb1);
        write_agg3(fp, &e->csi_cqi_tb2);
        write_agg3(fp, &e->csi_sb_cqi_diff);
        write_agg3(fp, &e->csi_pmi_i11);
        write_agg3(fp, &e->csi_pmi_i2);
        fprintf(fp, ",%u,%u,%u,%u,%u", e->pmi_type_ues[0], e->pmi_type_ues[1], e->pmi_type_ues[2],
                e->pmi_type_ues[3], e->ul_failure_ues);
        write_agg3(fp, &e->ul_failure_timer_ms);
        const aurora_ul_power_t *pw[] = {&e->ul_phy_pusch_rsrp, &e->ul_phy_pusch_rssi, &e->ul_phy_pucch_rsrp,
                                         &e->ul_phy_pucch_rssi};
        fprintf(fp, ",%u", e->ul_phy_ues);
        for (int k = 0; k < 4; k++)
            fprintf(fp, ",%u,%.2f,%.2f,%.2f", pw[k]->nof, (double)pw[k]->avg, (double)pw[k]->min, (double)pw[k]->max);
        const aurora_invalid_uci_t *iu = &e->ul_phy_invalid_uci;
        fprintf(fp, ",%u,%u,%u,%u,%u", iu->pucch_f0f1_harq, iu->pucch_f2f3f4_harq, iu->pusch_harq, iu->pucch_f2f3f4_csi,
                iu->pusch_csi);
    }
    if (g->handover) {
        fprintf(fp, ",%u,%u,%u,%u,%u", e->ho_prep_attempts, e->ho_prep_success, e->ho_prep_attempts_total,
                e->ho_prep_success_total, e->ho_du_count);
        for (int k = 0; k < g_csv_ho_dus; k++) {
            const aurora_du_ho_stats_t *d = &e->ho_du[k];
            fprintf(fp, ",%lu,%u,%u,%u,%u,%.4f", (unsigned long)d->gnb_du_id, d->exec_attempts, d->exec_success,
                    d->exec_attempts_total, d->exec_success_total, d->exec_success_rate);
        }
    }
    if (g->mac) {
        fprintf(fp, ",%.2f,%lu", (double)e->sched_latency_avg_us, (unsigned long)e->sched_latency_max_us);
        for (int k = 0; k < AURORA_SCHED_LAT_BINS; k++) fprintf(fp, ",%u", e->sched_latency_hist[k]);
        const aurora_sched_failed_t *f = &e->sched_failed;
        fprintf(fp, ",%u,%u,%u,%u,%u,%u,%u", f->dl_pdcch, f->ul_pdcch, f->common_dl_pdcch, f->common_ul_pdcch, f->uci,
                f->fallback_uci, e->sched_ue_reconf);
        const aurora_fapi_err_ind_t *ei = &e->sched_err_ind;
        fprintf(fp, ",%u", ei->total);
        uint32_t named = 0;
        for (int k = 0; k < SCHED_ERR_CODE_COLS; k++) {
            if (k_sched_err_code_cols[k].code >= 0) {
                uint32_t v = ei->by_code[k_sched_err_code_cols[k].code];
                named += v;
                fprintf(fp, ",%u", v);
            } else {
                fprintf(fp, ",%u", ei->total >= named ? ei->total - named : 0);
            }
        }
        fprintf(fp, ",%u,%u,%u,%u,%u", ei->by_msg[AURORA_FAPI_ERR_MSG_DL_TTI], ei->by_msg[AURORA_FAPI_ERR_MSG_UL_TTI],
                ei->by_msg[AURORA_FAPI_ERR_MSG_UL_DCI], ei->by_msg[AURORA_FAPI_ERR_MSG_TX_DATA],
                ei->by_msg[AURORA_FAPI_ERR_MSG_OTHER]);
        for (int k = 0; k < AURORA_SCHED_DELAY_KINDS; k++) {
            const aurora_delay_t *d = &e->sched_delay[k];
            fprintf(fp, ",%u,%.3f,%.3f", d->nof, (double)d->avg_ms, (double)d->max_ms);
        }
        for (int k = 0; k < 8; k++) {
            const aurora_lat_t *l = &e->duh_lat[k];
            fprintf(fp, ",%u,%.3f,%.3f,%.3f", l->nof, (double)l->avg_us, (double)l->min_us, (double)l->max_us);
        }
        fprintf(fp, ",%u,%u,%u,%.2f,%u,%.3f,%.3f,%.3f", e->duh_slots, e->duh_vol_ctxsw, e->duh_invol_ctxsw,
                (double)e->duh_cpu_pct, e->duh_ul_pdus, (double)e->duh_ul_decode.avg_us,
                (double)e->duh_ul_decode.min_us, (double)e->duh_ul_decode.max_us);
    }
}

/* L1 FAPI P7 boundary columns (extension version 7), after every earlier extension column. */
static const char *const k_l1_fapi_dl_cols[AURORA_L1_FAPI_DL_PDU_TYPES] = {"pdcch", "pdsch", "csi_rs", "ssb", "prs"};
static const char *const k_l1_fapi_ul_cols[AURORA_L1_FAPI_UL_PDU_TYPES] = {"prach", "pusch", "pucch", "srs"};

static void write_l1_fapi_csv_header(FILE *fp, const csv_gates_t *g)
{
    if (!g->mac)
        return;
    fprintf(fp, ",l1_fapi_sectors,l1_fapi_slot_ind,l1_fapi_slot_missed,l1_fapi_slot_non_advancing"
                ",l1_fapi_slot_interval_avg_ns,l1_fapi_slot_interval_min_ns,l1_fapi_slot_interval_max_ns"
                ",l1_fapi_slot_jitter_avg_ns,l1_fapi_slot_jitter_max_ns"
                ",l1_fapi_dl_tti_req,l1_fapi_ul_tti_req,l1_fapi_ul_dci_req,l1_fapi_tx_data_req");
    for (int k = 0; k < AURORA_L1_FAPI_DL_PDU_TYPES; k++) fprintf(fp, ",l1_fapi_dl_%s_pdus", k_l1_fapi_dl_cols[k]);
    for (int k = 0; k < AURORA_L1_FAPI_UL_PDU_TYPES; k++) fprintf(fp, ",l1_fapi_ul_%s_pdus", k_l1_fapi_ul_cols[k]);
    fprintf(fp, ",l1_fapi_ul_dci_pdcch_pdus,l1_fapi_tx_data_pdus,l1_fapi_tx_data_bytes"
                ",l1_fapi_rx_data_ind,l1_fapi_rx_data_empty,l1_fapi_rx_data_bytes,l1_fapi_crc_ind,l1_fapi_crc_ko"
                ",l1_fapi_uci_pusch_ind,l1_fapi_uci_pucch_f0f1_ind,l1_fapi_uci_pucch_f234_ind,l1_fapi_srs_ind"
                ",l1_fapi_rach_ind,l1_fapi_prach_preambles");
    static const char *const pw[] = {"pwr", "rssi", "snr"};
    for (int k = 0; k < 3; k++)
        fprintf(fp, ",l1_fapi_prach_%s_nof,l1_fapi_prach_%s_avg,l1_fapi_prach_%s_min,l1_fapi_prach_%s_max", pw[k],
                pw[k], pw[k], pw[k]);
    fprintf(fp, ",l1_fapi_prach_ta_avg_tc,l1_fapi_prach_ta_max_tc,l1_fapi_ul_ind_lag_avg_slots"
                ",l1_fapi_ul_ind_lag_max_slots,l1_fapi_err_ind");
}

static void write_l1_fapi_csv_row(FILE *fp, const csv_gates_t *g, const ext_snap_t *e)
{
    if (!g->mac)
        return;
    const aurora_l1_fapi_sector_t *o = &e->l1_fapi;
    fprintf(fp, ",%u,%u,%u,%u,%.1f,%u,%u,%.1f,%u,%u,%u,%u,%u", e->l1_fapi_sectors, o->slot_ind, o->slot_missed,
            o->slot_non_advancing, (double)o->slot_interval_avg_ns, o->slot_interval_min_ns, o->slot_interval_max_ns,
            (double)o->slot_jitter_avg_ns, o->slot_jitter_max_ns, o->dl_tti_req, o->ul_tti_req, o->ul_dci_req,
            o->tx_data_req);
    for (int k = 0; k < AURORA_L1_FAPI_DL_PDU_TYPES; k++) fprintf(fp, ",%u", o->dl_pdus[k]);
    for (int k = 0; k < AURORA_L1_FAPI_UL_PDU_TYPES; k++) fprintf(fp, ",%u", o->ul_pdus[k]);
    fprintf(fp, ",%u,%u,%lu,%u,%u,%lu,%u,%u,%u,%u,%u,%u,%u,%u", o->ul_dci_pdcch, o->tx_data_pdus,
            (unsigned long)o->tx_data_bytes, o->rx_data_ind, o->rx_data_empty, (unsigned long)o->rx_data_bytes,
            o->crc_ind, o->crc_ko, o->uci_ind[AURORA_L1_FAPI_UCI_PUSCH], o->uci_ind[AURORA_L1_FAPI_UCI_PUCCH_F0F1],
            o->uci_ind[AURORA_L1_FAPI_UCI_PUCCH_F234], o->srs_ind, o->rach_ind, o->prach_preambles);
    const aurora_ul_power_t *pw[] = {&o->prach_pwr, &o->prach_rssi, &o->prach_snr};
    for (int k = 0; k < 3; k++)
        fprintf(fp, ",%u,%.2f,%.2f,%.2f", pw[k]->nof, (double)pw[k]->avg, (double)pw[k]->min, (double)pw[k]->max);
    fprintf(fp, ",%.1f,%u,%.2f,%u,%u", (double)o->prach_ta_avg_tc, o->prach_ta_max_tc, (double)o->ul_lag_avg_slots,
            o->ul_lag_max_slots, o->err_ind);
}

/* Platform columns, after every earlier extension column: byte_buffer pool (extension version 8, every role) and
 * the infra host power, hwmon, extra NIC and fronthaul ethtool columns (only with --infra-enabled). */
#define CSV_HOST_PWR_COLS   AURORA_INFRA_MAX_POWER_SENSORS
#define CSV_HOST_TEMP_COLS  8
#define CSV_HOST_FAN_COLS   AURORA_INFRA_MAX_HWMON_FANS
#define CSV_HOST_THERM_COLS 8 /* thermal zones 1..7; zone 0 has its own older columns */
#define CSV_HOST_NIC_COLS   4
#define CSV_FH_COLS         AURORA_INFRA_MAX_ETHTOOL_NICS

static const char *const k_nic_cols[] = {"rx_bytes", "tx_bytes", "rx_pkts", "tx_pkts", "rx_errs",
                                         "tx_errs",  "rx_drops", "tx_drops", "carrier_changes"};
static const char *const k_fh_cols[]  = {"rx_bytes", "tx_bytes", "rx_pkts",  "tx_pkts",  "rx_discards",
                                         "tx_discards", "rx_oob", "rx_crc", "rx_symerr", "rx_lenerr",
                                         "rx_pause", "tx_pause", "link_down", "fec_corr"};

static void write_platform_csv_header(FILE *fp)
{
    fprintf(fp, ",bufpool_capacity,bufpool_free,bufpool_central,bufpool_central_min,bufpool_used_pct");
    if (!g_infra_metrics)
        return;
    fprintf(fp, ",infra_host_power_mw,infra_host_power_src");
    for (int i = 0; i < CSV_HOST_PWR_COLS; i++) fprintf(fp, ",infra_host_pwr%d_mw", i);
    fprintf(fp, ",infra_host_temp_max_mc");
    for (int i = 0; i < CSV_HOST_TEMP_COLS; i++) fprintf(fp, ",infra_host_temp%d_mc", i);
    for (int i = 0; i < CSV_HOST_FAN_COLS; i++) fprintf(fp, ",infra_host_fan%d_rpm", i);
    for (int i = 1; i < CSV_HOST_THERM_COLS; i++) fprintf(fp, ",infra_host_thermal%d_mc", i);
    /* nic0 rx/tx bytes, errors and carrier changes are the older columns of Group 18. */
    fprintf(fp, ",infra_host_nic0_rx_pkts,infra_host_nic0_tx_pkts,infra_host_nic0_rx_drops,infra_host_nic0_tx_drops");
    for (int i = 1; i < CSV_HOST_NIC_COLS; i++)
        for (size_t k = 0; k < sizeof(k_nic_cols) / sizeof(k_nic_cols[0]); k++)
            fprintf(fp, ",infra_host_nic%d_%s", i, k_nic_cols[k]);
    for (int i = 0; i < CSV_FH_COLS; i++)
        for (size_t k = 0; k < sizeof(k_fh_cols) / sizeof(k_fh_cols[0]); k++)
            fprintf(fp, ",infra_fh%d_%s", i, k_fh_cols[k]);
}

static void write_platform_csv_row(FILE *fp, const ext_snap_t *e, const aurora_infra_metrics_t *im)
{
    double used_pct = e->bufpool_capacity ? 100.0 * (1.0 - (double)e->bufpool_free / (double)e->bufpool_capacity)
                                          : 0.0;
    if (used_pct < 0.0) used_pct = 0.0;
    fprintf(fp, ",%lu,%lu,%lu,%lu,%.2f", (unsigned long)e->bufpool_capacity, (unsigned long)e->bufpool_free,
            (unsigned long)e->bufpool_central, (unsigned long)e->bufpool_central_min, used_pct);
    if (!g_infra_metrics)
        return;
    const aurora_host_metrics_t *h = &im->host;

    fprintf(fp, ",%u,%u", h->power.node_power_mw, h->power.source);
    for (uint32_t i = 0; i < CSV_HOST_PWR_COLS; i++)
        fprintf(fp, ",%u", (i < h->power.num && h->power.s[i].valid) ? h->power.s[i].power_mw : 0);
    fprintf(fp, ",%d", h->hwmon.max_temp_mc);
    for (uint32_t i = 0; i < CSV_HOST_TEMP_COLS; i++)
        fprintf(fp, ",%d", (i < h->hwmon.num_temps && h->hwmon.temps[i].valid) ? h->hwmon.temps[i].milli_c : 0);
    for (uint32_t i = 0; i < CSV_HOST_FAN_COLS; i++)
        fprintf(fp, ",%u", (i < h->hwmon.num_fans && h->hwmon.fans[i].valid) ? h->hwmon.fans[i].rpm : 0);
    for (uint32_t i = 1; i < CSV_HOST_THERM_COLS; i++)
        fprintf(fp, ",%d", i < h->thermal.num_zones ? h->thermal.zones[i].temp_millicelsius : 0);

    const aurora_host_nic_t *n0 = h->net.num_nics > 0 ? &h->net.nics[0] : NULL;
    fprintf(fp, ",%lu,%lu,%lu,%lu", n0 ? (unsigned long)n0->rx_packets : 0UL, n0 ? (unsigned long)n0->tx_packets : 0UL,
            n0 ? (unsigned long)n0->rx_drops : 0UL, n0 ? (unsigned long)n0->tx_drops : 0UL);
    for (uint32_t i = 1; i < CSV_HOST_NIC_COLS; i++) {
        aurora_host_nic_t z;
        memset(&z, 0, sizeof(z));
        const aurora_host_nic_t *n = i < h->net.num_nics ? &h->net.nics[i] : &z;
        fprintf(fp, ",%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu", (unsigned long)n->rx_bytes, (unsigned long)n->tx_bytes,
                (unsigned long)n->rx_packets, (unsigned long)n->tx_packets, (unsigned long)n->rx_errors,
                (unsigned long)n->tx_errors, (unsigned long)n->rx_drops, (unsigned long)n->tx_drops,
                (unsigned long)n->carrier_changes);
    }
    for (uint32_t i = 0; i < CSV_FH_COLS; i++) {
        aurora_host_ethtool_nic_t z;
        memset(&z, 0, sizeof(z));
        const aurora_host_ethtool_nic_t *f =
            (i < h->ethtool.num && h->ethtool.nics[i].valid) ? &h->ethtool.nics[i] : &z;
        fprintf(fp, ",%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu", (unsigned long)f->rx_bytes,
                (unsigned long)f->tx_bytes, (unsigned long)f->rx_pkts, (unsigned long)f->tx_pkts,
                (unsigned long)f->rx_discards, (unsigned long)f->tx_discards, (unsigned long)f->rx_out_of_buffer,
                (unsigned long)f->rx_crc_err, (unsigned long)f->rx_symbol_err, (unsigned long)f->rx_len_err,
                (unsigned long)f->rx_pause, (unsigned long)f->tx_pause, (unsigned long)f->link_down_events,
                (unsigned long)f->fec_corrected_bits);
    }
}

/* Columns appended after the platform block (extension version 9). */
static void write_v9_csv_header(FILE *fp, const csv_gates_t *g)
{
    if (g->handover)
        fprintf(fp, ",ho_du_overflow");
}

static void write_v9_csv_row(FILE *fp, const csv_gates_t *g, const ext_snap_t *e)
{
    if (g->handover)
        write_opt(fp, e->ho_du_overflow_present, "%.0f", (double)e->ho_du_overflow);
}

static void write_csv_header(FILE *fp, const struct aurora_metrics *m)
{
    /* Build the thread column layout from the current thread_stats snapshot.
     * The layout is fixed for the lifetime of this CSV file: threads that
     * start after this point are not added; dead threads emit zeros. */
    g_thread_ncols = 0;
    {
        uint32_t nth = (uint32_t)atomic_load_explicit(
            (const _Atomic uint32_t *)&m->thread_stats.num_threads,
            memory_order_relaxed);
        for (uint32_t i = 0; i < nth && g_thread_ncols < AURORA_MAX_MONITORED_THREADS; i++) {
            const aurora_thread_metrics_t *tm = &m->thread_stats.threads[i];
            if (!tm->valid) continue;
            thread_csv_col_t *col = &g_thread_cols[g_thread_ncols++];
            col->slot_idx = (int)i;
            strncpy(col->name, tm->thread_name, AURORA_THREAD_NAME_LEN - 1);
            col->name[AURORA_THREAD_NAME_LEN - 1] = '\0';
            sanitise_thread_name(col->name, col->safe_name, AURORA_THREAD_NAME_LEN);
            /* OCUDU: several threads can share a name (e.g. the main thread and threads inheriting its name, such
             * as the logger backend); make the CSV column names unique by appending the TID. */
            for (int k = 0; k < g_thread_ncols - 1; k++) {
                if (strcmp(g_thread_cols[k].name, col->name) == 0) {
                    char base[sizeof(col->safe_name)];
                    snprintf(base, sizeof(base), "%s", col->safe_name);
                    snprintf(col->safe_name, sizeof(col->safe_name), "%s_%d", base, (int)tm->tid);
                    break;
                }
            }
        }
    }

    /* One column per metric; timestamp is the index. Every subsequent
     * fprintf leads with its own comma so blocks can be gated with plain
     * `if (g.flag) { ... }` -- see compute_csv_gates() above. */
    csv_gates_t g = compute_csv_gates(m->ran_type);
    fprintf(fp, "timestamp_us");

    /* Group 1 — traffic flows (bytes/pkts/mean + Procedure-1 stats) */
#define FLOW_STAT_COLS(f) \
        "," f "_min," f "_max," f "_range," f "_iqr," \
        f "_variance," f "_std_dev," f "_skewness," f "_kurtosis," f "_outliers"
    if (g.bh_mh_tx) {
        fprintf(fp,
            ",bhtx_in_bytes,bhtx_in_pkts,bhtx_in_pkt_mean" FLOW_STAT_COLS("bhtx_in")
            ",bhtx_out_bytes,bhtx_out_pkts,bhtx_out_pkt_mean" FLOW_STAT_COLS("bhtx_out")
            ",bhrx_in_bytes,bhrx_in_pkts,bhrx_in_pkt_mean" FLOW_STAT_COLS("bhrx_in")
            ",bhrx_out_bytes,bhrx_out_pkts,bhrx_out_pkt_mean" FLOW_STAT_COLS("bhrx_out")
            ",mhtx_in_bytes,mhtx_in_pkts,mhtx_in_pkt_mean" FLOW_STAT_COLS("mhtx_in")
            ",mhtx_out_bytes,mhtx_out_pkts,mhtx_out_pkt_mean" FLOW_STAT_COLS("mhtx_out"));
    }
    if (g.mhrx) {
        fprintf(fp,
            ",mhrx_in_bytes,mhrx_in_pkts,mhrx_in_pkt_mean" FLOW_STAT_COLS("mhrx_in")
            ",mhrx_out_bytes,mhrx_out_pkts,mhrx_out_pkt_mean" FLOW_STAT_COLS("mhrx_out"));
    }
    if (g.mac) {
        fprintf(fp,
            ",f1u_rlc_bytes,f1u_rlc_pkts,f1u_rlc_pkt_mean" FLOW_STAT_COLS("f1u_rlc")
            ",rlc_f1_bytes,rlc_f1_pkts,rlc_f1_pkt_mean" FLOW_STAT_COLS("rlc_f1")
            ",rlc_mac_bytes,rlc_mac_pkts,rlc_mac_pkt_mean" FLOW_STAT_COLS("rlc_mac")
            ",mac_rlc_bytes,mac_rlc_pkts,mac_rlc_pkt_mean" FLOW_STAT_COLS("mac_rlc")
            ",mac_dl_bo,mac_dl_bo_samples,mac_dl_bo_mean" FLOW_STAT_COLS("mac_dl_bo"));
    }
#undef FLOW_STAT_COLS

    if (g.mac) {
        fprintf(fp,
            /* Group 2 — HARQ */
            ",dl_harq_ack,dl_harq_nack,dl_harq_total,dl_harq_loss_rate,dl_harq_max_cons"
            /* Group 3 — CRC */
            ",ul_crc_loss,ul_crc_total,ul_crc_loss_rate"
            /* Group 4 — SINR/CSI/RI/TA/BSR */
            ",sinr_min,sinr_max,sinr_avg"
            /* Wideband CQI over the active UEs, named "cqi" like OCUDU's own metrics (OAI: csi_min/max/avg). */
            ",cqi_min,cqi_max,cqi_avg"
            ",ri_min,ri_max,ri_avg"
            /* UL timing advance (units of Tc): general (PUSCH/CRC), SRS-based, PUCCH-based. */
            ",ta_min,ta_max,ta_avg"
            ",srs_ta_min,srs_ta_max,srs_ta_avg"
            ",pucch_ta_min,pucch_ta_max,pucch_ta_avg"
            ",bsr_min,bsr_max,bsr_avg"
            /* Group 5 — FAPI DL */
            /* The averages are exact (sum / count), so no separate *_hist_avg columns; the TBS average is
             * fapi_dl_avg_pdsch. */
            ",fapi_dl_pdsch_count,fapi_dl_avg_pdsch"
            ",dl_fapi_mcs_min,dl_fapi_mcs_max,dl_fapi_mcs_avg"
            ",dl_fapi_prb_min,dl_fapi_prb_max,dl_fapi_prb_avg"
            ",dl_fapi_tbs_min,dl_fapi_tbs_max"
            /* Group 6 — FAPI UL */
            ",fapi_ul_pusch_count,fapi_ul_avg_pusch"
            ",ul_fapi_mcs_min,ul_fapi_mcs_max,ul_fapi_mcs_avg"
            ",ul_fapi_prb_min,ul_fapi_prb_max,ul_fapi_prb_avg"
            ",ul_fapi_tbs_min,ul_fapi_tbs_max"
            ",fapi_ue_count"
            /* Group 7 — per-UE FAPI aggregates (the number of UEs is fapi_ue_count) */
            ",fapi_ue_dl_mcs_min,fapi_ue_dl_mcs_max,fapi_ue_dl_mcs_avg"
            ",fapi_ue_dl_prb_min,fapi_ue_dl_prb_max,fapi_ue_dl_prb_avg"
            ",fapi_ue_dl_tbs_min,fapi_ue_dl_tbs_max,fapi_ue_dl_tbs_avg"
            ",fapi_ue_ul_mcs_min,fapi_ue_ul_mcs_max,fapi_ue_ul_mcs_avg"
            ",fapi_ue_ul_prb_min,fapi_ue_ul_prb_max,fapi_ue_ul_prb_avg"
            ",fapi_ue_ul_tbs_min,fapi_ue_ul_tbs_max,fapi_ue_ul_tbs_avg"
            /* Group 8 — KPM items 1-8 (MAC-aggregator-derived) */
            ",kpm_RRC.ConnNumber,kpm_DRB.UEThpDl,kpm_DRB.UEThpUl"
            ",kpm_CARR.PDSCHMCSSched,kpm_CARR.PUSCHMCSSched"
            /* KPM 6/7: 3GPP TS 28.552 RRU.PrbUsedDl/Ul (mean PRBs used per slot). KPM 8 (CARR.AverageCQI) is
             * written as cqi_avg in Group 4: no standard name exists and OCUDU's own metrics call it "cqi". */
            ",kpm_RRU.PrbUsedDl,kpm_RRU.PrbUsedUl");
    }
    /* KPM items 9/10 -- see kpm_pdcp_bitrate comment on compute_csv_gates() */
    if (g.kpm_pdcp_bitrate) {
        fprintf(fp, ",kpm_DRB.PdcpSduBitrateDl,kpm_DRB.PdcpSduBitrateUl");
    }
    if (g.mac) {
        fprintf(fp,
            /* Group 8 — KPM items 11-16 (MAC-aggregator-derived) */
            /* L1M.DL-rsrpAvg (KPM 12) is not written: OCUDU configures CSI reports as cri-RI-PMI-CQI only
             * (csi_helper.cpp), so UEs never report L1-RSRP and it has no data source. */
            ",kpm_L1M.UL-sinrAvg"
            ",kpm_DRB.RlcPacketDropRateDl,kpm_RRU.PrbTotDl"
            ",kpm_RRU.PrbTotUl,kpm_L1M.UL-dtxRatio"
            /* Group 12 — per-UE MAC aggregates */
            ",mac_active_ues"
            ",mac_dl_tbs_sums_min,mac_dl_tbs_sums_max,mac_dl_tbs_sums_avg"
            ",mac_ul_tbs_sums_min,mac_ul_tbs_sums_max,mac_ul_tbs_sums_avg"
            ",mac_dl_prb_sums_min,mac_dl_prb_sums_max,mac_dl_prb_sums_avg"
            ",mac_ul_prb_sums_min,mac_ul_prb_sums_max,mac_ul_prb_sums_avg"
            ",mac_dl_mcs_min,mac_dl_mcs_max,mac_dl_mcs_avg"
            ",mac_ul_mcs_min,mac_ul_mcs_max,mac_ul_mcs_avg"
            ",mac_pusch_snr_min,mac_pusch_snr_max,mac_pusch_snr_avg"
            ",mac_pucch_snr_min,mac_pucch_snr_max,mac_pucch_snr_avg"
            ",mac_dl_bler_min,mac_dl_bler_max,mac_dl_bler_avg"
            ",mac_ul_bler_min,mac_ul_bler_max,mac_ul_bler_avg"
            ",mac_cqi_min,mac_cqi_max,mac_cqi_avg"
            ",mac_phr_min,mac_phr_max,mac_phr_avg"
            ",mac_bsr_min,mac_bsr_max,mac_bsr_avg"
            /* Group 13 — per-UE RLC aggregates */
            ",rlc_active_bearers"
            ",rlc_txpdu_bytes_min,rlc_txpdu_bytes_max,rlc_txpdu_bytes_avg"
            ",rlc_rxpdu_bytes_min,rlc_rxpdu_bytes_max,rlc_rxpdu_bytes_avg"
            ",rlc_txsdu_bytes_min,rlc_txsdu_bytes_max,rlc_txsdu_bytes_avg"
            ",rlc_rxsdu_bytes_min,rlc_rxsdu_bytes_max,rlc_rxsdu_bytes_avg"
            ",rlc_lost_pkts_min,rlc_lost_pkts_max,rlc_lost_pkts_avg"
            ",rlc_hol_us_min,rlc_hol_us_max,rlc_hol_us_avg"
            ",rlc_rx_hol_us_min,rlc_rx_hol_us_max,rlc_rx_hol_us_avg"
            ",rlc_retx_depth_min,rlc_retx_depth_max,rlc_retx_depth_avg"
            ",rlc_stall_events_min,rlc_stall_events_max,rlc_stall_events_avg"
            /* PDCP<->RLC queue depth (SDUs): DL = RLC TX SDU queue, UL = RLC RX reassembly. */
            ",rlc_dl_q_depth_min,rlc_dl_q_depth_max,rlc_dl_q_depth_avg"
            ",rlc_ul_q_depth_min,rlc_ul_q_depth_max,rlc_ul_q_depth_avg");
    }

    if (g.pdcp) {
        fprintf(fp,
            /* Group 14 — per-UE PDCP aggregates */
            ",pdcp_active_bearers"
            ",pdcp_txpdu_bytes_min,pdcp_txpdu_bytes_max,pdcp_txpdu_bytes_avg"
            ",pdcp_rxpdu_bytes_min,pdcp_rxpdu_bytes_max,pdcp_rxpdu_bytes_avg"
            ",pdcp_txsdu_bytes_min,pdcp_txsdu_bytes_max,pdcp_txsdu_bytes_avg"
            ",pdcp_rxsdu_bytes_min,pdcp_rxsdu_bytes_max,pdcp_rxsdu_bytes_avg"
            ",pdcp_lost_pkts_min,pdcp_lost_pkts_max,pdcp_lost_pkts_avg"
            ",pdcp_tx_proc_latency_us_min,pdcp_tx_proc_latency_us_max,pdcp_tx_proc_latency_us_avg");
    }

    if (g.gtp) {
        fprintf(fp,
            /* Group 15 — per-UE GTP aggregates */
            ",gtp_active_tunnels"
            ",gtp_tx_bytes_min,gtp_tx_bytes_max,gtp_tx_bytes_avg"
            ",gtp_rx_bytes_min,gtp_rx_bytes_max,gtp_rx_bytes_avg"
            ",gtp_tx_err_min,gtp_tx_err_max,gtp_tx_err_avg"
            ",gtp_rx_err_min,gtp_rx_err_max,gtp_rx_err_avg"
            ",gtp_tx_proc_latency_us_min,gtp_tx_proc_latency_us_max,gtp_tx_proc_latency_us_avg");
    }

    /* Group 11 — RC cell 0 */
    if (g.rc_cell_count) fprintf(fp, ",rc_cell_count");
    if (g.mac)           fprintf(fp, ",rc0_sinr_avg,rc0_cell_load_pct,rc0_interference_lvl");
    if (g.handover)      fprintf(fp, ",rc0_ho_attempts,rc0_ho_success,rc0_ho_success_rate");

    /* UE churn -- driven by gNB_scheduler_primitives.c (MAC scheduler, same gate as g.mac) */
    if (g.mac) fprintf(fp, ",ue_attach_count,ue_detach_count");
    /* du_count: CU-side gauge, same gate as rc0_ho_* (aurora_update_du_count()
     * is called from rrc_cell_management.c, same RRC/CU-side layer as
     * aurora_update_rc_handover()). */
    if (g.handover) fprintf(fp, ",du_count");

    /* Group 16 — process resource usage (universal: every role's own process) */
    fprintf(fp,
        ",ru_utime_us,ru_stime_us,ru_maxrss_kb"
        ",ru_minflt,ru_majflt,ru_inblock,ru_oublock,ru_nvcsw,ru_nivcsw");

    /* Group 17 — per-thread runtime metrics (one column group per monitored thread) */
    for (int i = 0; i < g_thread_ncols; i++) {
        const char *n = g_thread_cols[i].safe_name;
        fprintf(fp,
            ",THREAD_%s_total_events"
            ",THREAD_%s_max_runtime_ns"
            ",THREAD_%s_total_runtime_ns"
            ",THREAD_%s_mean_ns"
            ",THREAD_%s_range_ns"
            ",THREAD_%s_std_dev_ns"
            ",THREAD_%s_skewness"
            ",THREAD_%s_kurtosis"
            ",THREAD_%s_outliers_low"
            ",THREAD_%s_outliers_high"
            ",THREAD_%s_irq_count"
            ",THREAD_%s_voluntary_ctxsw"
            ",THREAD_%s_involuntary_ctxsw"
            ",THREAD_%s_cpu_migrations"
            ",THREAD_%s_cpu_id",
            n, n, n, n, n, n, n, n, n, n, n, n, n, n, n);
    }

    /* Group 18 — Infrastructure metrics (container + host + GPU) */
    if (g_infra_metrics) {
        fprintf(fp,
            /* Container CPU */
            ",infra_ctr_cpu_pct,infra_ctr_cpu_usage_us"
            ",infra_ctr_cpu_throttled_us,infra_ctr_cpu_throttle_count"
            ",infra_ctr_vol_ctxsw,infra_ctr_invol_ctxsw"
            /* Container memory */
            ",infra_ctr_mem_bytes,infra_ctr_mem_rss,infra_ctr_mem_cache"
            ",infra_ctr_mem_limit,infra_ctr_mem_pct,infra_ctr_mem_swap"
            ",infra_ctr_mem_oom_kills,infra_ctr_mem_pgfault,infra_ctr_mem_pgmajfault"
            ",infra_ctr_mem_psi_some10,infra_ctr_mem_psi_full10"
            /* Container network */
            ",infra_ctr_net_rx_bytes,infra_ctr_net_tx_bytes"
            ",infra_ctr_net_rx_pkts,infra_ctr_net_tx_pkts"
            ",infra_ctr_net_rx_errs,infra_ctr_net_tx_errs"
            ",infra_ctr_net_carrier_changes"
            ",infra_ctr_tcp_retrans,infra_ctr_tcp_estab"
            /* Container I/O */
            ",infra_ctr_io_read_bytes,infra_ctr_io_write_bytes"
            ",infra_ctr_io_read_ops,infra_ctr_io_write_ops"
            /* Container proc */
            ",infra_ctr_open_fds,infra_ctr_fd_limit"
            ",infra_ctr_threads,infra_ctr_processes"
            /* Host thermal (zone 0) */
            ",infra_host_thermal0_mc,infra_host_thermal0_trip"
            /* Host CPU */
            ",infra_host_load1,infra_host_load5,infra_host_load15"
            ",infra_host_cpu_user_pct,infra_host_cpu_sys_pct"
            ",infra_host_cpu_iowait_pct,infra_host_cpu_idle_pct"
            ",infra_host_cpu_psi_some10"
            ",infra_host_softirq_netrx,infra_host_softirq_nettx"
            /* Host memory */
            ",infra_host_mem_total_kb,infra_host_mem_avail_kb"
            ",infra_host_swap_total_kb,infra_host_swap_free_kb"
            ",infra_host_mem_psi_some10,infra_host_mem_psi_full10"
            /* Host disk */
            ",infra_host_disk_read_ios,infra_host_disk_write_ios"
            ",infra_host_disk_util_pct"
            ",infra_host_io_psi_some10,infra_host_io_psi_full10"
            /* Host network (NIC 0) */
            ",infra_host_nic0_rx_bytes,infra_host_nic0_tx_bytes"
            ",infra_host_nic0_rx_errs,infra_host_nic0_tx_errs"
            ",infra_host_nic0_carrier_changes"
            /* Host kernel */
            ",infra_host_entropy,infra_host_uptime_s"
            /* GPU 0 (if present) */
            ",infra_gpu0_util_pct,infra_gpu0_mem_util_pct"
            ",infra_gpu0_mem_used_mib,infra_gpu0_temp_c"
            ",infra_gpu0_power_mw,infra_gpu0_ecc_sbit,infra_gpu0_ecc_dbit");
    }

    write_f1_csv_header(fp, &g);
    write_ext_csv_header(fp, &g);
    write_l1_fapi_csv_header(fp, &g);
    write_platform_csv_header(fp);
    write_v9_csv_header(fp, &g);
    /* Aerial L1 scrape columns aerial_* (only with --aerial-metrics-url). */
    aurora_aerial_csv_header(fp);
    /* Ground-truth label of the row, always the last column. */
    fprintf(fp, ",anomaly_label\n");
}

static void write_csv_row(FILE *fp, const snapshot_t *s)
{
    /* Must derive the exact same gates as write_csv_header() for this
     * role, or the row's column count silently drifts from the header's. */
    csv_gates_t g = compute_csv_gates(s->ran_type);

    fprintf(fp, "%lu", s->timestamp_us);

    /* Group 1 (bytes/pkts/mean + Procedure-1 stats per flow) */
#define FLOW_STAT_FMT ",%.2f,%.2f,%.2f,%.2f,%.4f,%.4f,%.4f,%.4f,%u"
#define FLOW_STAT_ARGS(field) \
        s->field##_stats.min, s->field##_stats.max, s->field##_stats.range, s->field##_stats.iqr, \
        s->field##_stats.variance, s->field##_stats.std_dev, s->field##_stats.skewness, \
        s->field##_stats.kurtosis, s->field##_stats.outliers
    if (g.bh_mh_tx) {
        fprintf(fp,
            ",%lu,%u,%.2f" FLOW_STAT_FMT
            ",%lu,%u,%.2f" FLOW_STAT_FMT
            ",%lu,%u,%.2f" FLOW_STAT_FMT
            ",%lu,%u,%.2f" FLOW_STAT_FMT
            ",%lu,%u,%.2f" FLOW_STAT_FMT
            ",%lu,%u,%.2f" FLOW_STAT_FMT,
            s->bhtx_in_bytes,  s->bhtx_in_pkts,  s->bhtx_in_pkt_mean,  FLOW_STAT_ARGS(bhtx_in),
            s->bhtx_out_bytes, s->bhtx_out_pkts, s->bhtx_out_pkt_mean, FLOW_STAT_ARGS(bhtx_out),
            s->bhrx_in_bytes,  s->bhrx_in_pkts,  s->bhrx_in_pkt_mean,  FLOW_STAT_ARGS(bhrx_in),
            s->bhrx_out_bytes, s->bhrx_out_pkts, s->bhrx_out_pkt_mean, FLOW_STAT_ARGS(bhrx_out),
            s->mhtx_in_bytes,  s->mhtx_in_pkts,  s->mhtx_in_pkt_mean,  FLOW_STAT_ARGS(mhtx_in),
            s->mhtx_out_bytes, s->mhtx_out_pkts, s->mhtx_out_pkt_mean, FLOW_STAT_ARGS(mhtx_out));
    }
    if (g.mhrx) {
        fprintf(fp,
            ",%lu,%u,%.2f" FLOW_STAT_FMT
            ",%lu,%u,%.2f" FLOW_STAT_FMT,
            s->mhrx_in_bytes,  s->mhrx_in_pkts,  s->mhrx_in_pkt_mean,  FLOW_STAT_ARGS(mhrx_in),
            s->mhrx_out_bytes, s->mhrx_out_pkts, s->mhrx_out_pkt_mean, FLOW_STAT_ARGS(mhrx_out));
    }
    if (g.mac) {
        fprintf(fp,
            ",%lu,%u,%.2f" FLOW_STAT_FMT
            ",%lu,%u,%.2f" FLOW_STAT_FMT
            ",%lu,%u,%.2f" FLOW_STAT_FMT
            ",%lu,%u,%.2f" FLOW_STAT_FMT
            ",%lu,%u,%.2f" FLOW_STAT_FMT,
            s->f1u_rlc_bytes,  s->f1u_rlc_pkts,  s->f1u_rlc_pkt_mean,  FLOW_STAT_ARGS(f1u_rlc),
            s->rlc_f1_bytes,   s->rlc_f1_pkts,   s->rlc_f1_pkt_mean,   FLOW_STAT_ARGS(rlc_f1),
            s->rlc_mac_bytes,  s->rlc_mac_pkts,  s->rlc_mac_pkt_mean,  FLOW_STAT_ARGS(rlc_mac),
            s->mac_rlc_bytes,  s->mac_rlc_pkts,  s->mac_rlc_pkt_mean,  FLOW_STAT_ARGS(mac_rlc),
            s->mac_dl_bo,      s->mac_dl_bo_smpl, s->mac_dl_bo_mean,   FLOW_STAT_ARGS(mac_dl_bo));
    }
#undef FLOW_STAT_FMT
#undef FLOW_STAT_ARGS

    if (g.mac) {
        fprintf(fp,
            /* Group 2 */
            ",%lu,%lu,%lu,%.6f,%u"
            /* Group 3 */
            ",%lu,%lu,%.6f"
            /* Group 4 */
            ",%.2f,%.2f,%.2f"
            ",%u,%u,%.2f"
            ",%u,%u,%.2f"
            ",%d,%d,%.2f"
            ",%d,%d,%.2f"
            ",%d,%d,%.2f"
            ",%u,%u,%.2f"
            /* Group 5 */
            ",%u,%.2f"
            ",%u,%u,%.2f"
            ",%u,%u,%.2f"
            ",%u,%u"
            /* Group 6 */
            ",%u,%.2f"
            ",%u,%u,%.2f"
            ",%u,%u,%.2f"
            ",%u,%u"
            ",%u"
            /* Group 7 — per-UE FAPI aggregates */
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            /* Group 8 — KPM items 1-7 */
            ",%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f",

            /* Group 2 */
            s->dl_harq_ack, s->dl_harq_nack, s->dl_harq_total,
            s->dl_harq_loss_rate, s->dl_harq_max_cons,

            /* Group 3 */
            s->ul_crc_loss, s->ul_crc_total, s->ul_crc_loss_rate,

            /* Group 4 */
            (double)s->sinr_min, (double)s->sinr_max, (double)s->sinr_avg,
            (unsigned)s->cqi_min, (unsigned)s->cqi_max, (double)s->cqi_avg,
            (unsigned)s->ri_min, (unsigned)s->ri_max, (double)s->ri_avg,
            (int)s->ta_min, (int)s->ta_max, (double)s->ta_avg,
            (int)s->srs_ta_min, (int)s->srs_ta_max, (double)s->srs_ta_avg,
            (int)s->pucch_ta_min, (int)s->pucch_ta_max, (double)s->pucch_ta_avg,
            s->bsr_min, s->bsr_max, (double)s->bsr_avg,

            /* Group 5 */
            s->fapi_dl_pdsch_count, (double)s->fapi_dl_avg_pdsch,
            (unsigned)s->dl_fapi_mcs_min, (unsigned)s->dl_fapi_mcs_max, (double)s->dl_fapi_mcs_avg,
            s->dl_fapi_prb_min, s->dl_fapi_prb_max, (double)s->dl_fapi_prb_avg,
            s->dl_fapi_tbs_min, s->dl_fapi_tbs_max,

            /* Group 6 */
            s->fapi_ul_pusch_count, (double)s->fapi_ul_avg_pusch,
            (unsigned)s->ul_fapi_mcs_min, (unsigned)s->ul_fapi_mcs_max, (double)s->ul_fapi_mcs_avg,
            s->ul_fapi_prb_min, s->ul_fapi_prb_max, (double)s->ul_fapi_prb_avg,
            s->ul_fapi_tbs_min, s->ul_fapi_tbs_max,
            s->fapi_ue_count,

            /* Group 7 — per-UE FAPI aggregates */
            s->fapi_ue_dl_mcs_min, s->fapi_ue_dl_mcs_max, s->fapi_ue_dl_mcs_avg,
            s->fapi_ue_dl_prb_min, s->fapi_ue_dl_prb_max, s->fapi_ue_dl_prb_avg,
            s->fapi_ue_dl_tbs_min, s->fapi_ue_dl_tbs_max, s->fapi_ue_dl_tbs_avg,
            s->fapi_ue_ul_mcs_min, s->fapi_ue_ul_mcs_max, s->fapi_ue_ul_mcs_avg,
            s->fapi_ue_ul_prb_min, s->fapi_ue_ul_prb_max, s->fapi_ue_ul_prb_avg,
            s->fapi_ue_ul_tbs_min, s->fapi_ue_ul_tbs_max, s->fapi_ue_ul_tbs_avg,

            /* Group 8 — KPM items 1-7 */
            s->kpm[0], s->kpm[1], s->kpm[2], s->kpm[3],
            s->kpm[4], s->kpm[5], s->kpm[6]);
    }

    /* KPM items 9/10 -- see kpm_pdcp_bitrate comment on compute_csv_gates() */
    if (g.kpm_pdcp_bitrate) {
        fprintf(fp, ",%.2f,%.2f", s->kpm[8], s->kpm[9]);
    }

    if (g.mac) {
        fprintf(fp,
            /* Group 8 — KPM items 11, 13-16 */
            ",%.2f,%.6f,%.2f,%.2f,%.6f"
            /* Group 12 — MAC aggregates */
            ",%d"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.4f,%.4f,%.4f"
            ",%.4f,%.4f,%.4f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            /* Group 13 — RLC aggregates */
            ",%d"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f",

            /* Group 8 — KPM items 11, 13-16 */
            s->kpm[10], s->kpm[12], s->kpm[13], s->kpm[14], s->kpm[15],

            /* Group 12 — MAC */
            s->mac_active_ues,
            s->mac_dl_tbs_sums_min, s->mac_dl_tbs_sums_max, s->mac_dl_tbs_sums_avg,
            s->mac_ul_tbs_sums_min, s->mac_ul_tbs_sums_max, s->mac_ul_tbs_sums_avg,
            s->mac_dl_prb_sums_min, s->mac_dl_prb_sums_max, s->mac_dl_prb_sums_avg,
            s->mac_ul_prb_sums_min, s->mac_ul_prb_sums_max, s->mac_ul_prb_sums_avg,
            s->mac_dl_mcs_min,    s->mac_dl_mcs_max,    s->mac_dl_mcs_avg,
            s->mac_ul_mcs_min,    s->mac_ul_mcs_max,    s->mac_ul_mcs_avg,
            s->mac_pusch_snr_min, s->mac_pusch_snr_max, s->mac_pusch_snr_avg,
            s->mac_pucch_snr_min, s->mac_pucch_snr_max, s->mac_pucch_snr_avg,
            s->mac_dl_bler_min,   s->mac_dl_bler_max,   s->mac_dl_bler_avg,
            s->mac_ul_bler_min,   s->mac_ul_bler_max,   s->mac_ul_bler_avg,
            s->mac_cqi_min,       s->mac_cqi_max,       s->mac_cqi_avg,
            s->mac_phr_min,       s->mac_phr_max,       s->mac_phr_avg,
            s->mac_bsr_min,       s->mac_bsr_max,       s->mac_bsr_avg,

            /* Group 13 — RLC */
            s->rlc_active_bearers,
            s->rlc_txpdu_bytes_min, s->rlc_txpdu_bytes_max, s->rlc_txpdu_bytes_avg,
            s->rlc_rxpdu_bytes_min, s->rlc_rxpdu_bytes_max, s->rlc_rxpdu_bytes_avg,
            s->rlc_txsdu_bytes_min, s->rlc_txsdu_bytes_max, s->rlc_txsdu_bytes_avg,
            s->rlc_rxsdu_bytes_min, s->rlc_rxsdu_bytes_max, s->rlc_rxsdu_bytes_avg,
            s->rlc_lost_pkts_min,   s->rlc_lost_pkts_max,   s->rlc_lost_pkts_avg,
            s->rlc_hol_us_min,      s->rlc_hol_us_max,      s->rlc_hol_us_avg,
            s->rlc_rx_hol_us_min,   s->rlc_rx_hol_us_max,   s->rlc_rx_hol_us_avg,
            s->rlc_retx_depth_min,  s->rlc_retx_depth_max,  s->rlc_retx_depth_avg,
            s->rlc_stall_events_min, s->rlc_stall_events_max, s->rlc_stall_events_avg,
            s->rlc_dl_q_depth_min,  s->rlc_dl_q_depth_max,  s->rlc_dl_q_depth_avg,
            s->rlc_ul_q_depth_min,  s->rlc_ul_q_depth_max,  s->rlc_ul_q_depth_avg);
    }

    if (g.pdcp) {
        fprintf(fp,
            /* Group 14 — PDCP */
            ",%d"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f",
            s->pdcp_active_bearers,
            s->pdcp_txpdu_bytes_min, s->pdcp_txpdu_bytes_max, s->pdcp_txpdu_bytes_avg,
            s->pdcp_rxpdu_bytes_min, s->pdcp_rxpdu_bytes_max, s->pdcp_rxpdu_bytes_avg,
            s->pdcp_txsdu_bytes_min, s->pdcp_txsdu_bytes_max, s->pdcp_txsdu_bytes_avg,
            s->pdcp_rxsdu_bytes_min, s->pdcp_rxsdu_bytes_max, s->pdcp_rxsdu_bytes_avg,
            s->pdcp_lost_pkts_min,   s->pdcp_lost_pkts_max,   s->pdcp_lost_pkts_avg,
            s->pdcp_tx_proc_latency_us_min, s->pdcp_tx_proc_latency_us_max, s->pdcp_tx_proc_latency_us_avg);
    }

    if (g.gtp) {
        fprintf(fp,
            /* Group 15 — GTP */
            ",%d"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f"
            ",%.2f,%.2f,%.2f",
            s->gtp_active_tunnels,
            s->gtp_tx_bytes_min, s->gtp_tx_bytes_max, s->gtp_tx_bytes_avg,
            s->gtp_rx_bytes_min, s->gtp_rx_bytes_max, s->gtp_rx_bytes_avg,
            s->gtp_tx_err_min,   s->gtp_tx_err_max,   s->gtp_tx_err_avg,
            s->gtp_rx_err_min,   s->gtp_rx_err_max,   s->gtp_rx_err_avg,
            s->gtp_tx_proc_latency_us_min, s->gtp_tx_proc_latency_us_max, s->gtp_tx_proc_latency_us_avg);
    }

    /* Group 11 — RC cell 0 */
    if (g.rc_cell_count) fprintf(fp, ",%d", s->rc_cell_count);
    if (g.mac) {
        fprintf(fp, ",%.2f,%u,%u", s->rc0_sinr_avg, s->rc0_cell_load_pct, s->rc0_interference_lvl);
    }
    if (g.handover) {
        fprintf(fp, ",%u,%u,%.4f",
            s->rc0_ho_attempts, s->rc0_ho_success, s->rc0_ho_success_rate);
    }

    /* UE churn -- same gate as g.mac, see write_csv_header() */
    if (g.mac) {
        fprintf(fp, ",%u,%u", s->ue_attach_count, s->ue_detach_count);
    }
    /* du_count -- same gate as g.handover, see write_csv_header() */
    if (g.handover) {
        fprintf(fp, ",%u", s->du_count);
    }

    /* Group 16 — rusage (universal) */
    fprintf(fp,
        ",%lu,%lu,%lu"
        ",%lu,%lu,%lu,%lu,%lu,%lu",
        s->ru_utime_us, s->ru_stime_us, s->ru_maxrss_kb,
        s->ru_minflt, s->ru_majflt, s->ru_inblock,
        s->ru_oublock, s->ru_nvcsw, s->ru_nivcsw);

    /* Group 17 — per-thread runtime metrics */
    for (int i = 0; i < g_thread_ncols; i++) {
        const thread_snap_t *t = &s->thread_snaps[i];
        fprintf(fp,
            ",%lu,%lu,%.3f,%.3f,%.3f,%.3f,%.6f,%.6f,%lu,%lu,%lu,%lu,%lu,%lu,%d",
            t->total_events, t->max_runtime_ns,
            t->total_runtime_ns, t->mean_ns, t->range_ns, t->std_deviation_ns,
            t->skewness, t->kurtosis,
            t->outliers_low, t->outliers_high,
            t->irq_count, t->voluntary_ctxsw, t->involuntary_ctxsw,
            t->cpu_migrations, t->cpu_id);
    }

    /* Group 18 — Infrastructure metrics */
    if (g_infra_metrics) {
        const aurora_infra_metrics_t *im = &s->infra;
        const aurora_container_metrics_t *c = &im->container;
        const aurora_host_metrics_t *h = &im->host;

        fprintf(fp,
            /* Container CPU */
            ",%.2f,%lu,%lu,%u,%lu,%lu"
            /* Container memory */
            ",%lu,%lu,%lu,%lu,%.2f,%lu,%u,%lu,%lu,%.2f,%.2f"
            /* Container network */
            ",%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu"
            /* Container I/O */
            ",%lu,%lu,%lu,%lu"
            /* Container proc */
            ",%u,%u,%u,%u"
            /* Host thermal zone 0 */
            ",%d,%d"
            /* Host CPU */
            ",%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%lu,%lu"
            /* Host memory */
            ",%lu,%lu,%lu,%lu,%.2f,%.2f"
            /* Host disk */
            ",%lu,%lu,%.2f,%.2f,%.2f"
            /* Host network NIC 0 */
            ",%lu,%lu,%lu,%lu,%lu"
            /* Host kernel */
            ",%u,%.1f"
            /* GPU 0 */
            ",%u,%u,%lu,%d,%u,%lu,%lu",

            /* Container CPU values */
            c->cpu.cpu_usage_pct, (unsigned long)c->cpu.cpu_usage_us,
            (unsigned long)c->cpu.cpu_throttled_us, c->cpu.cpu_throttle_count,
            (unsigned long)c->cpu.voluntary_ctxsw, (unsigned long)c->cpu.involuntary_ctxsw,

            /* Container memory values */
            (unsigned long)c->mem.mem_current_bytes, (unsigned long)c->mem.mem_rss_bytes,
            (unsigned long)c->mem.mem_cache_bytes, (unsigned long)c->mem.mem_limit_bytes,
            c->mem.mem_usage_pct, (unsigned long)c->mem.mem_swap_bytes,
            c->mem.mem_oom_kill_count,
            (unsigned long)c->mem.mem_pgfault, (unsigned long)c->mem.mem_pgmajfault,
            (double)c->mem.mem_psi_some_avg10, (double)c->mem.mem_psi_full_avg10,

            /* Container network values */
            (unsigned long)c->net.rx_bytes, (unsigned long)c->net.tx_bytes,
            (unsigned long)c->net.rx_packets, (unsigned long)c->net.tx_packets,
            (unsigned long)c->net.rx_errors, (unsigned long)c->net.tx_errors,
            (unsigned long)c->net.carrier_changes,
            (unsigned long)c->net.tcp_retransmits, (unsigned long)c->net.tcp_curr_estab,

            /* Container I/O values */
            (unsigned long)c->io.io_read_bytes, (unsigned long)c->io.io_write_bytes,
            (unsigned long)c->io.io_read_ops, (unsigned long)c->io.io_write_ops,

            /* Container proc values */
            c->proc.open_fds, c->proc.fd_limit,
            c->proc.thread_count, c->proc.process_count,

            /* Host thermal zone 0 */
            (h->thermal.num_zones > 0) ? h->thermal.zones[0].temp_millicelsius : 0,
            (h->thermal.num_zones > 0) ? h->thermal.zones[0].trip_point_0_mc : 0,

            /* Host CPU */
            (double)h->cpu.load_1min, (double)h->cpu.load_5min, (double)h->cpu.load_15min,
            h->cpu.cpu_user_pct, h->cpu.cpu_system_pct,
            h->cpu.cpu_iowait_pct, h->cpu.cpu_idle_pct,
            (double)h->cpu.cpu_psi_some_avg10,
            (unsigned long)h->cpu.softirq_net_rx, (unsigned long)h->cpu.softirq_net_tx,

            /* Host memory */
            (unsigned long)h->mem.mem_total_kb, (unsigned long)h->mem.mem_available_kb,
            (unsigned long)h->mem.swap_total_kb, (unsigned long)h->mem.swap_free_kb,
            (double)h->mem.mem_psi_some_avg10, (double)h->mem.mem_psi_full_avg10,

            /* Host disk */
            (unsigned long)h->disk.read_ios, (unsigned long)h->disk.write_ios,
            h->disk.disk_util_pct,
            (double)h->disk.io_psi_some_avg10, (double)h->disk.io_psi_full_avg10,

            /* Host network NIC 0 */
            (h->net.num_nics > 0) ? (unsigned long)h->net.nics[0].rx_bytes : 0UL,
            (h->net.num_nics > 0) ? (unsigned long)h->net.nics[0].tx_bytes : 0UL,
            (h->net.num_nics > 0) ? (unsigned long)h->net.nics[0].rx_errors : 0UL,
            (h->net.num_nics > 0) ? (unsigned long)h->net.nics[0].tx_errors : 0UL,
            (h->net.num_nics > 0) ? (unsigned long)h->net.nics[0].carrier_changes : 0UL,

            /* Host kernel */
            h->kernel.entropy_avail, h->kernel.uptime_sec,

            /* GPU 0 */
            (im->gpu.num_gpus > 0) ? im->gpu.gpus[0].gpu_util_pct : 0,
            (im->gpu.num_gpus > 0) ? im->gpu.gpus[0].mem_util_pct : 0,
            (im->gpu.num_gpus > 0) ? (unsigned long)im->gpu.gpus[0].mem_used_mib : 0UL,
            (im->gpu.num_gpus > 0) ? im->gpu.gpus[0].temperature_c : 0,
            (im->gpu.num_gpus > 0) ? im->gpu.gpus[0].power_draw_mw : 0,
            (im->gpu.num_gpus > 0) ? (unsigned long)im->gpu.gpus[0].ecc_single_bit : 0UL,
            (im->gpu.num_gpus > 0) ? (unsigned long)im->gpu.gpus[0].ecc_double_bit : 0UL);
    }

    write_f1_csv_row(fp, &g, &s->f1);
    write_ext_csv_row(fp, &g, &s->ext);
    write_rlc_pdcp_csv_row(fp, &g, &s->ext, s->kpm);
    write_cucp_csv_row(fp, &g, &s->ext);
    write_l1_fapi_csv_row(fp, &g, &s->ext);
    write_platform_csv_row(fp, &s->ext, &s->infra);
    write_v9_csv_row(fp, &g, &s->ext);
    aurora_aerial_csv_row(fp, s->aerial_fresh ? &s->aerial : NULL);
    char label[128];
    format_anomaly_label(&s->ext, label, sizeof(label));
    fprintf(fp, ",%s\n", label);
}

/* =========================================================
 * Signal handling for graceful shutdown
 * ========================================================= */

static volatile sig_atomic_t g_running = 1;

static void sig_handler(int sig)
{
    (void)sig;
    g_running = 0;
}

/* =========================================================
 * main
 * ========================================================= */

#define DEFAULT_BATCH_SIZE 100

/* =========================================================
 * Minimal reader of the OCUDU YAML "aurora:" section (no YAML library dependency):
 *   aurora:
 *     shm_key: 0xDEADBEEF
 *     collection_interval_ms: 100
 *     ran_type: du        # auto|gnb|du|cu|cu_cp|cu_up
 * ========================================================= */
static char *trim(char *s)
{
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
    if ((*s == '"' || *s == '\'') && e > s + 1 && e[-1] == *s) { e[-1] = '\0'; s++; }
    return s;
}

static int load_aurora_yaml_section(const char *path, aurora_config_t *cfg, bool keep_ran_type)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    char line[1024];
    int in_section = 0;
    while (fgets(line, sizeof(line), fp)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        line[strcspn(line, "\r")] = '\0'; /* CRLF files */
        if (line[0] != ' ' && line[0] != '\t' && line[0] != '\n' && line[0] != '\0') {
            in_section = (strncmp(line, "aurora:", 7) == 0);
            continue;
        }
        if (!in_section) continue;
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        char *key = trim(line);
        char *val = trim(colon + 1);
        if (!strcmp(key, "shm_key")) {
            cfg->shm_key = (key_t)strtoul(val, NULL, 0);
        } else if (!strcmp(key, "collection_interval_ms")) {
            cfg->collection_interval_ms = (uint32_t)strtoul(val, NULL, 0);
        } else if (!strcmp(key, "ran_type") && !keep_ran_type) {
            if      (!strcmp(val, "gnb"))   cfg->ran_type = RAN_GNB;
            else if (!strcmp(val, "du"))    cfg->ran_type = RAN_DU;
            else if (!strcmp(val, "cu"))    cfg->ran_type = RAN_CU;
            else if (!strcmp(val, "cu_cp")) cfg->ran_type = RAN_CU_CP;
            else if (!strcmp(val, "cu_up")) cfg->ran_type = RAN_CU_UP;
        }
    }
    fclose(fp);
    return 0;
}

int main(int argc, char **argv)
{
    /* --- argument parsing --- */
    aurora_config_t aurora_cfg = {0};
    aurora_cfg.collection_interval_ms = 100;
    aurora_cfg.shm_key  = 0xDEADBEEF;
    aurora_cfg.ran_type = RAN_GNB;

    char csv_path[512]    = "";
    const char *ue_csv_path = getenv("AURORA_UE_OUTPUT");
    const char *rb_csv_path = getenv("AURORA_RB_OUTPUT");
    /* aurora_rlc_rb / aurora_pdcp_rb / aurora_gtp_tunnel InfluxDB points */
    bool        influx_per_bearer = true;
    /* aurora_ue / aurora_ue_meas / aurora_cucp_ue / aurora_handover_du InfluxDB points */
    bool        influx_per_ue = true;
    bool print_once       = false;
    int  batch_size       = DEFAULT_BATCH_SIZE;
    /* Aerial L1 scrape; the environment is the default, the CLI wins. */
    aurora_aerial_cfg_t aerial_cfg = {getenv("AURORA_AERIAL_METRICS_URL"), getenv("AURORA_AERIAL_CELLS"), 0, 0};
    char *config_file     = NULL;
    bool ran_type_from_cli = false;
    /* OCUDU: outputs. Environment variables give the defaults (convenient in Kubernetes), CLI options win. */
    bool        out_csv    = true, out_influx = false;
    const char *influx_url = getenv("AURORA_INFLUX_URL") ? getenv("AURORA_INFLUX_URL") : "udp://127.0.0.1:8094";
    if (getenv("AURORA_SERVING_CELL_PCI") && *getenv("AURORA_SERVING_CELL_PCI"))
        g_serving_cell_pci = atoi(getenv("AURORA_SERVING_CELL_PCI"));
    const char *output_mode = getenv("AURORA_OUTPUT_MODE");
    /* OCUDU: samples of the first warmup_s seconds after the first publication are dropped (CSV and InfluxDB), e.g. so
     * that a restarted RAN process records only once its cell is up and its UEs are attached again. */
    double      warmup_s   = getenv("AURORA_WARMUP_S") ? atof(getenv("AURORA_WARMUP_S")) : 0.0;
    const char *influx_cli_tags[32];
    int         nof_influx_cli_tags = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            fprintf(stderr,
                "Usage: %s [config_file] [options]\n\n"
                "Continuous collection mode (default):\n"
                "  Polls shared memory every <interval> ms.\n"
                "  After every <samples> samples, appends rows to the CSV.\n"
                "  Each row = one collection interval; timestamp_us is the index.\n"
                "  Per-UE metrics are aggregated across active UEs/bearers/tunnels\n"
                "  into _min, _max, _avg columns.\n\n"
                "Options:\n"
                "  --ran-type <type>    RAN_GNB|RAN_DU|RAN_CU|RAN_CU_CP|RAN_CU_UP\n"
                "  --shm-key <hex>      Shared memory key (default 0xDEADBEEF)\n"
                "  --interval <ms>      Poll interval in ms (default 100)\n"
                "  --output <file>      CSV output file (default: aurora_metrics_<ts>.csv)\n"
                "  --samples <N>        Rows to buffer before flushing to CSV (default %d)\n"
                "  --warmup <s>         Drop the samples of the first <s> seconds after the first publication\n"
                "                       (CSV and InfluxDB; default 0, env AURORA_WARMUP_S)\n"
                "  --once               Print one formatted snapshot and exit\n"
                "  --ue-output <file>   Per-UE long-format CSV: one row per active UE and interval\n"
                "                       (InfluxDB: measurement aurora_ue, tags rnti and ue_slot;\n"
                "                       env AURORA_UE_OUTPUT)\n"
                "  --rb-output <file>   Per-bearer long-format CSV: one row per active RLC bearer, PDCP bearer\n"
                "                       and GTP-U tunnel and interval (env AURORA_RB_OUTPUT)\n"
                "  --csv-ho-dus <N>     Per-DU handover column blocks ho_du0..ho_du<N-1> (1..16, default 4)\n"
                "  --csv-cucp-cells <N> CU-CP served cell column blocks cucp_cell0..<N-1> (1..16, default 4)\n"
                "\nOutputs (OCUDU):\n"
                "  --output-mode <m>    csv|influx|both (default csv, env AURORA_OUTPUT_MODE)\n"
                "  --influx-url <url>   Telegraf socket_listener: udp://host:port, tcp://host:port or\n"
                "                       unix:///path (default udp://127.0.0.1:8094, env AURORA_INFLUX_URL)\n"
                "  --influx-tag <k=v>   Extra tag on every InfluxDB point, repeatable\n"
                "  --serving-cell-pci <n>  serving_cell_pci tag on every InfluxDB point (0-1007; default: the\n"
                "                       DU's cell, or the CU-CP's only cell; env AURORA_SERVING_CELL_PCI)\n"
                "                       (also env AURORA_INFLUX_TAGS=k=v,k=v)\n"
                "  --no-influx-per-bearer  Do not send the per-bearer InfluxDB measurements aurora_rlc_rb,\n"
                "                       aurora_pdcp_rb (tags ue_slot, rnti, rb, rbid, mode) and aurora_gtp_tunnel\n"
                "                       (tags ue_slot, rnti, tunnel, qfi); on by default, --influx-per-bearer\n"
                "                       turns them back on\n"
                "  --no-influx-per-ue   Do not send the per-UE InfluxDB measurements aurora_ue, aurora_ue_meas,\n"
                "                       aurora_cucp_ue and the per-DU aurora_handover_du; on by default,\n"
                "                       --influx-per-ue turns them back on\n"
                "\nInfrastructure metrics (sidecar mode):\n"
                "  --infra-enabled yes|no     Enable infra metrics collection\n"
                "  --infra-interval <ms>      Default infra poll interval (default 100)\n"
                "  --infra-container <name>   Target container name\n"
                "  --infra-container-interval <ms>  Base poll interval for all container\n"
                "                             categories (0=use --infra-interval)\n"
                "  --infra-discover <mode>    manual|auto (default auto)\n"
                "  --infra-gpu yes|no         Enable GPU metrics\n"
                "  --infra-host-proc <prefix> Host /proc mount prefix (default /host)\n"
                "  --infra-host-sys <prefix>  Host /sys mount prefix (default /host)\n"
                "  --infra-cpu-interval <ms>  CPU poll interval (0=use default)\n"
                "  --infra-mem-interval <ms>  Memory poll interval\n"
                "  --infra-net-interval <ms>  Network poll interval\n"
                "  --infra-disk-interval <ms> Disk poll interval\n"
                "  --infra-host-interval <ms> Host metrics poll interval\n"
                "  --infra-gpu-interval <ms>  GPU poll interval\n"
                "  --infra-nics <if|bdf>,...  Fronthaul NICs for ethtool counters, at most 4\n"
                "                             (env AURORA_INFRA_NICS; default none)\n"
                "  --infra-nic-filter <p>,... Skip host NICs with these name prefixes, - = none\n"
                "                             (env AURORA_INFRA_NIC_FILTER)\n"
                "\nNVIDIA Aerial L1 scrape (Prometheus endpoint of cuphycontroller):\n"
                "  --aerial-metrics-url <url> http://host:port/path, e.g. http://127.0.0.1:8081/metrics; adds the\n"
                "                             aerial_* columns (env AURORA_AERIAL_METRICS_URL; default off)\n"
                "  --aerial-cells <L>,...     Aerial 'cell' label values to keep, at most 8, [A-Za-z0-9]\n"
                "                             (env AURORA_AERIAL_CELLS; default 1)\n"
                "  --aerial-interval <ms>     Scrape period (default 1000)\n"
                "  --aerial-timeout <ms>      Timeout of one HTTP exchange (default 300)\n"
                "\n  --help, -h           Show this help\n",
                argv[0], DEFAULT_BATCH_SIZE);
            return 0;
        } else if (!strcmp(argv[i], "--ran-type") && i + 1 < argc) {
            i++;
            ran_type_from_cli = true;
            if      (!strcmp(argv[i], "RAN_GNB")   || !strcmp(argv[i], "gnb"))   aurora_cfg.ran_type = RAN_GNB;
            else if (!strcmp(argv[i], "RAN_DU")    || !strcmp(argv[i], "du"))    aurora_cfg.ran_type = RAN_DU;
            else if (!strcmp(argv[i], "RAN_CU")    || !strcmp(argv[i], "cu"))    aurora_cfg.ran_type = RAN_CU;
            else if (!strcmp(argv[i], "RAN_CU_CP") || !strcmp(argv[i], "cu-cp") || !strcmp(argv[i], "cu_cp")) aurora_cfg.ran_type = RAN_CU_CP;
            else if (!strcmp(argv[i], "RAN_CU_UP") || !strcmp(argv[i], "cu-up") || !strcmp(argv[i], "cu_up")) aurora_cfg.ran_type = RAN_CU_UP;
        } else if (!strcmp(argv[i], "--shm-key") && i + 1 < argc) {
            aurora_cfg.shm_key = (key_t)strtol(argv[++i], NULL, 16);
        } else if (!strcmp(argv[i], "--interval") && i + 1 < argc) {
            aurora_cfg.collection_interval_ms = (uint32_t)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--output") && i + 1 < argc) {
            snprintf(csv_path, sizeof(csv_path), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--ue-output") && i + 1 < argc) {
            ue_csv_path = argv[++i];
        } else if (!strcmp(argv[i], "--rb-output") && i + 1 < argc) {
            rb_csv_path = argv[++i];
        } else if (!strcmp(argv[i], "--influx-per-ue")) {
            influx_per_ue = true;
        } else if (!strcmp(argv[i], "--no-influx-per-ue")) {
            influx_per_ue = false;
        } else if (!strcmp(argv[i], "--samples") && i + 1 < argc) {
            batch_size = atoi(argv[++i]);
            if (batch_size < 1) batch_size = 1;
        } else if (!strcmp(argv[i], "--once")) {
            print_once = true;
        } else if (!strcmp(argv[i], "--output-mode") && i + 1 < argc) {
            output_mode = argv[++i];
        } else if (!strcmp(argv[i], "--influx-url") && i + 1 < argc) {
            influx_url = argv[++i];
        } else if (!strcmp(argv[i], "--serving-cell-pci") && i + 1 < argc) {
            g_serving_cell_pci = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--influx-tag") && i + 1 < argc) {
            if (nof_influx_cli_tags < (int)(sizeof(influx_cli_tags) / sizeof(influx_cli_tags[0])))
                influx_cli_tags[nof_influx_cli_tags++] = argv[i + 1];
            i++;
        } else if (!strcmp(argv[i], "--influx-per-bearer")) {
            influx_per_bearer = true;
        } else if (!strcmp(argv[i], "--no-influx-per-bearer")) {
            influx_per_bearer = false;
        } else if (!strcmp(argv[i], "--warmup") && i + 1 < argc) {
            warmup_s = atof(argv[++i]);
        } else if (!strcmp(argv[i], "--csv-ho-dus") && i + 1 < argc) {
            int n = atoi(argv[++i]);
            g_csv_ho_dus = n < 1 ? 1 : (n > AURORA_MAX_HO_DUS ? AURORA_MAX_HO_DUS : n);
        } else if (!strcmp(argv[i], "--csv-cucp-cells") && i + 1 < argc) {
            int n = atoi(argv[++i]);
            g_csv_cucp_cells = n < 1 ? 1 : (n > AURORA_MAX_CUCP_CELLS ? AURORA_MAX_CUCP_CELLS : n);
        } else if (!strcmp(argv[i], "--aerial-metrics-url") && i + 1 < argc) {
            aerial_cfg.url = argv[++i];
        } else if (!strcmp(argv[i], "--aerial-cells") && i + 1 < argc) {
            aerial_cfg.cells = argv[++i];
        } else if (!strcmp(argv[i], "--aerial-interval") && i + 1 < argc) {
            aerial_cfg.interval_ms = (unsigned)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--aerial-timeout") && i + 1 < argc) {
            aerial_cfg.timeout_ms = (unsigned)atoi(argv[++i]);
        } else if (!strncmp(argv[i], "--infra-", 8)) {
            /* Parsed later by aurora_infra_parse_cli(); skip the flag and its value. */
            if (i + 1 < argc) i++;
        } else if (argv[i][0] != '-' && !config_file) {
            config_file = argv[i];
        } else {
            fprintf(stderr, "aurora_reader: ignoring unknown option '%s'\n", argv[i]);
        }
    }

    if (output_mode) {
        if      (!strcmp(output_mode, "csv"))    { out_csv = true;  out_influx = false; }
        else if (!strcmp(output_mode, "influx")) { out_csv = false; out_influx = true; }
        else if (!strcmp(output_mode, "both"))   { out_csv = true;  out_influx = true; }
        else {
            fprintf(stderr, "aurora_reader: invalid output mode '%s' (csv, influx or both)\n", output_mode);
            return 1;
        }
    }

    /* OCUDU: read shm_key / collection_interval_ms / ran_type from the "aurora:" section of the
     * application YAML config file, if provided. CLI options given explicitly still win. */
    if (config_file) {
        if (load_aurora_yaml_section(config_file, &aurora_cfg, ran_type_from_cli) != 0)
            fprintf(stderr, "Warning: failed to load aurora section from %s\n", config_file);
    }

    /* Attach to shared memory */
    struct aurora_metrics *metrics = aurora_get_metrics_by_key(aurora_cfg.shm_key);

    if (!metrics) {
        fprintf(stderr, "aurora_reader: cannot attach to shared memory key 0x%x "
                        "(is the OCUDU app running with aurora.enable=true?)\n",
                aurora_cfg.shm_key);
        return 1;
    }

    /* OCUDU: the producing process publishes its role in shared memory; use it unless forced on the CLI. */
    if (!ran_type_from_cli && metrics->ran_type <= RAN_CU_UP)
        aurora_cfg.ran_type = metrics->ran_type;

    /* Infrastructure metrics — CLI-only configuration.
     * Config file is NOT consulted for the infra section so the reader
     * is fully controlled by command-line arguments. */
    g_infra_cfg = aurora_infra_default_config();
    aurora_infra_parse_cli(&g_infra_cfg, argc, argv);

    if (g_infra_cfg.enabled) {
        /* Auto-select container from ran_type if not provided via CLI (docker only; a pod UID selects the
         * container by process name). */
        if (g_infra_cfg.container_name[0] == '\0' && g_infra_cfg.pod_uid[0] == '\0') {
            static const char *ran_hint[] = {"gnb","du","cu","cu_cp","cu_up"};
            const char *hint = (aurora_cfg.ran_type <= RAN_CU_UP)
                               ? ran_hint[aurora_cfg.ran_type] : "gnb";
            aurora_infra_auto_select_container(&g_infra_cfg, hint);
        }

        fprintf(stderr,
                "aurora_reader: infra cfg: container='%s' "
                "host_proc='%s' host_sys='%s'\n",
                g_infra_cfg.container_name,
                g_infra_cfg.host_proc_prefix, g_infra_cfg.host_sys_prefix);

        if (aurora_infra_init(&g_infra_cfg) == 0) {
            /* In-process store (same process as the collector thread) */
            g_infra_metrics = aurora_infra_get_metrics();
            if (!g_infra_metrics)
                fprintf(stderr, "aurora_reader: infra store unavailable (continuing without)\n");
            else
                fprintf(stderr, "aurora_reader: infra metrics enabled\n");
        }
    }

    /* Aerial L1 scrape: started before the header is rendered, which fixes the aerial_* columns. */
    if (!print_once && aerial_cfg.url && *aerial_cfg.url && aurora_aerial_start(&aerial_cfg) != 0)
        fprintf(stderr, "aurora_reader: Aerial L1 scrape disabled\n");

    /* -----------------------------------------------------------
     * --once mode: print a single formatted snapshot and exit.
     * ----------------------------------------------------------- */
    if (print_once) {
        static const char *ran_names[] = {"RAN_GNB","RAN_DU","RAN_CU","RAN_CU_CP","RAN_CU_UP"};
        const char *rn = (aurora_cfg.ran_type <= RAN_CU_UP) ? ran_names[aurora_cfg.ran_type] : "?";
        printf("AURORA snapshot  ran_type=%s  key=0x%x  ts=%lu us\n",
               rn, aurora_cfg.shm_key, metrics->timestamp_us);

        snapshot_t s;
        fill_snapshot_consistent(&s, metrics);

        printf("\n--- Traffic flows (bytes | pkts | mean-pkt-bytes) ---\n");
#define PRINT_FLOW(name, field) \
        printf("  %-12s  %12lu B  %8u pkts  mean=%8.1f B\n", \
               name, s.field##_bytes, s.field##_pkts, s.field##_pkt_mean)
        PRINT_FLOW("Bhtx_in",  bhtx_in);
        PRINT_FLOW("Bhtx_out", bhtx_out);
        PRINT_FLOW("Bhrx_in",  bhrx_in);
        PRINT_FLOW("Bhrx_out", bhrx_out);
        PRINT_FLOW("Mhtx_in",  mhtx_in);
        PRINT_FLOW("Mhtx_out", mhtx_out);
        PRINT_FLOW("Mhrx_in",  mhrx_in);
        PRINT_FLOW("Mhrx_out", mhrx_out);
        PRINT_FLOW("F1u_rlc",  f1u_rlc);
        PRINT_FLOW("Rlc_f1",   rlc_f1);
        PRINT_FLOW("Rlc_mac",  rlc_mac);
        PRINT_FLOW("Mac_rlc",  mac_rlc);
#undef PRINT_FLOW
        printf("  %-12s  %12lu B  %8u smpl  mean=%8.1f B\n",
               "Mac_dl_bo", s.mac_dl_bo, s.mac_dl_bo_smpl, s.mac_dl_bo_mean);

        printf("\n--- HARQ / CRC ---\n");
        printf("  dl_harq  ack=%-8lu  nack=%-8lu  total=%-8lu  loss=%.3f%%  max_cons=%u\n",
               s.dl_harq_ack, s.dl_harq_nack, s.dl_harq_total,
               s.dl_harq_loss_rate * 100.0, s.dl_harq_max_cons);
        printf("  ul_crc   loss=%-8lu  total=%-8lu  rate=%.3f%%\n",
               s.ul_crc_loss, s.ul_crc_total, s.ul_crc_loss_rate * 100.0);

        printf("\n--- SINR / CSI / BSR aggregates ---\n");
        printf("  Active UEs: %u\n", metrics->active_ue_count);
        printf("  Sched: loop_avg=%.1f us  PRB_util: DL=%.1f%%  UL=%.1f%%\n",
               metrics->sched_loop_avg_us, metrics->dl_prb_utilization_pct, metrics->ul_prb_utilization_pct);
        if (metrics->ue_attach_count > 0 || metrics->ue_detach_count > 0)
            printf("  UE churn: attach=%u  detach=%u\n", metrics->ue_attach_count, metrics->ue_detach_count);
        if (metrics->f1u_dl_loss_rate > 0.001f)
            printf("  F1-U DL loss rate: %.3f%%\n", metrics->f1u_dl_loss_rate * 100.0f);
        printf("  SINR  min=%.2f  max=%.2f  avg=%.2f dB\n",
               s.sinr_min, s.sinr_max, s.sinr_avg);
        printf("  CQI   min=%u    max=%u    avg=%.2f\n",
               s.cqi_min, s.cqi_max, (double)s.cqi_avg);
        printf("  BSR   min=%u  max=%u  avg=%.0f bytes\n",
               s.bsr_min, s.bsr_max, s.bsr_avg);

        printf("\n--- Per-UE MAC aggregates (active UEs: %d) ---\n", s.mac_active_ues);
        printf("  DL TBS sum (B) min=%.0f  max=%.0f  avg=%.0f\n",
               s.mac_dl_tbs_sums_min, s.mac_dl_tbs_sums_max, s.mac_dl_tbs_sums_avg);
        printf("  UL TBS sum (B) min=%.0f  max=%.0f  avg=%.0f\n",
               s.mac_ul_tbs_sums_min, s.mac_ul_tbs_sums_max, s.mac_ul_tbs_sums_avg);
        printf("  DL PRB sum     min=%.0f  max=%.0f  avg=%.1f\n",
               s.mac_dl_prb_sums_min, s.mac_dl_prb_sums_max, s.mac_dl_prb_sums_avg);
        printf("  PUSCH SNR (dB) min=%.1f  max=%.1f  avg=%.1f\n",
               s.mac_pusch_snr_min, s.mac_pusch_snr_max, s.mac_pusch_snr_avg);
        printf("  DL BLER        min=%.4f  max=%.4f  avg=%.4f\n",
               s.mac_dl_bler_min, s.mac_dl_bler_max, s.mac_dl_bler_avg);

        printf("\n--- Per-UE Phase 1 CSI / beam / UL-health ---\n");
        for (int i = 0; i < MAX_NO_UEs; i++) {
            const aurora_mac_ue_stats_t *u = &metrics->mac_ue_stats[i];
            if (u->rnti == 0) continue;
            printf("  UE rnti=0x%04x\n", u->rnti);
            printf("    CSI: RI=%u PMI(x1=%u,x2=%u) dl_max_mcs=%u\n",
                   u->ri, u->pmi_x1, u->pmi_x2, u->dl_max_mcs);
            if (u->ul_failure || u->pusch_consec_dtx > 3 || u->pucch_consec_dtx > 3) {
                printf("    *** UL Health: ul_failure=%u timer=%u slots, pusch_dtx=%u pucch_dtx=%u ***\n",
                       u->ul_failure, u->ul_failure_timer, u->pusch_consec_dtx, u->pucch_consec_dtx);
            }
            // Phase 2: HARQ round distribution
            int max_rounds = (int)u->dl_num_harq;
            if (max_rounds > 8) max_rounds = 8;
            if (max_rounds > 0) {
                printf("    DL HARQ rounds: ");
                for (int r = 0; r < max_rounds; r++)
                    printf("[%d]=%u ", r, u->dl_harq_rounds[r]);
                printf("  errors=%lu  UL DTX=%u\n", (unsigned long)u->dl_harq_errors, u->ulsch_dtx);
            }
            // Phase 3: starvation events (cumulative — only print when non-zero)
            if (u->dl_starvation_events > 0 || u->ul_starvation_events > 0)
                printf("    Starvation: DL=%u  UL=%u intervals\n",
                       u->dl_starvation_events, u->ul_starvation_events);
        }

        printf("\n--- Per-bearer RLC (active bearers: %d) ---\n", s.rlc_active_bearers);
        printf("  TX PDU bytes  min=%.0f  max=%.0f  avg=%.0f\n",
               s.rlc_txpdu_bytes_min, s.rlc_txpdu_bytes_max, s.rlc_txpdu_bytes_avg);
        // Phase 4: per-RB mode always shown; AM ARQ depth detail only printed for
        // bearers with activity (mode: 0=AM, 1=UM, 2=TM — see aurora.h/aurora_rlc.c).
        for (int i = 0; i < MAX_NO_UEs; i++) {
            for (int rb = 0; rb < MAX_RBS_PER_UE; rb++) {
                const aurora_rlc_radio_bearer_stats_t *rb_s = &metrics->rlc_rb_stats[i][rb];
                if (rb_s->rnti == 0) continue;
                static const char *mode_name[] = {"AM", "UM", "TM"};
                const char *mname = (rb_s->mode < 3) ? mode_name[rb_s->mode] : "?";
                const char *kind = (rb < 4) ? "SRB" : "DRB";
                printf("      %s%u (rb_idx=%d) mode=%s(%u) rxpdu_dd=%lu rxpdu_ow=%lu rxpdu_lost=%lu\n",
                       kind, rb_s->rbid, rb, mname, rb_s->mode,
                       (unsigned long)rb_s->rxpdu_dd_pkts,
                       (unsigned long)rb_s->rxpdu_ow_pkts,
                       (unsigned long)rb_s->rxpdu_lost_pkts);
                if (rb_s->txpdu_retx_pkts > 0 || rb_s->txpdu_dd_pkts > 0 || rb_s->retransmit_list_depth > 0) {
                    printf("      %s%u: retx_pkts=%u retx_bytes=%u dd_pkts=%u dd_bytes=%u "
                           "seg=%u txbuf=%u rxbuf=%u retx_list=%u stalls=%u\n",
                           kind, rb_s->rbid,
                           rb_s->txpdu_retx_pkts, rb_s->txpdu_retx_bytes,
                           rb_s->txpdu_dd_pkts, rb_s->txpdu_dd_bytes,
                           rb_s->txpdu_segmented,
                           rb_s->txbuf_occ_bytes, rb_s->rxbuf_occ_bytes,
                           rb_s->retransmit_list_depth,
                           rb_s->tx_window_stall_events);
                }
            }
        }

        printf("\n--- Per-bearer PDCP (active bearers: %d) ---\n", s.pdcp_active_bearers);
        printf("  TX PDU bytes  min=%.0f  max=%.0f  avg=%.0f\n",
               s.pdcp_txpdu_bytes_min, s.pdcp_txpdu_bytes_max, s.pdcp_txpdu_bytes_avg);
        printf("  TX proc latency (us, not HOL delay -- PDCP has no TX queue)  min=%.1f  max=%.1f  avg=%.1f\n",
               s.pdcp_tx_proc_latency_us_min, s.pdcp_tx_proc_latency_us_max, s.pdcp_tx_proc_latency_us_avg);

        printf("\n--- GTP tunnels (active: %d) ---\n", s.gtp_active_tunnels);
        printf("  TX bytes  min=%.0f  max=%.0f  avg=%.0f\n",
               s.gtp_tx_bytes_min, s.gtp_tx_bytes_max, s.gtp_tx_bytes_avg);
        for (int i = 0; i < MAX_NO_UEs; i++) {
            for (int t = 0; t < MAX_RBS_PER_UE; t++) {
                const aurora_gtp_tunnel_stats_t *tun = &metrics->gtp_tunnel_stats[i][t];
                if (tun->tx_pkts > 0 || tun->rx_pkts > 0) {
                    printf("    GTP tunnel RNTI=%u: tx=%lu rx=%lu tx_loss=%.3f%% rx_loss=%.3f%%\n",
                           tun->rnti, (unsigned long)tun->tx_pkts, (unsigned long)tun->rx_pkts,
                           tun->tx_loss_rate * 100.0f, tun->rx_loss_rate * 100.0f);
                }
            }
        }

        printf("\n--- F1-C (F1AP) ---\n");
        printf("  DL msgs=%lu bytes=%lu max=%u   UL msgs=%lu bytes=%lu max=%u   links up=%u\n",
               (unsigned long)metrics->f1c_dl_msgs, (unsigned long)metrics->f1c_dl_bytes, metrics->f1c_dl_bytes_max,
               (unsigned long)metrics->f1c_ul_msgs, (unsigned long)metrics->f1c_ul_bytes, metrics->f1c_ul_bytes_max,
               metrics->f1c_links_up);
        printf("  RRC transfer: DL msgs=%lu bytes=%lu  UL msgs=%lu bytes=%lu  initial UL RRC=%u\n",
               (unsigned long)metrics->f1c_dl_rrc_msgs, (unsigned long)metrics->f1c_dl_rrc_bytes,
               (unsigned long)metrics->f1c_ul_rrc_msgs, (unsigned long)metrics->f1c_ul_rrc_bytes,
               metrics->f1c_init_ul_rrc);
        {
            const aurora_f1c_proc_stats_t *procs[F1C_NOF_PROCS] = {&metrics->f1c_f1_setup, &metrics->f1c_ue_ctx_setup,
                                                                  &metrics->f1c_ue_ctx_mod,
                                                                  &metrics->f1c_ue_ctx_release};
            for (int i = 0; i < F1C_NOF_PROCS; i++)
                printf("  %-20s att=%u succ=%u fail=%u latency avg=%.0f max=%u us\n", f1c_proc_names[i],
                       procs[i]->attempts, procs[i]->success, procs[i]->failure, (double)procs[i]->latency_avg_us,
                       procs[i]->latency_max_us);
        }
        printf("  release req=%u paging=%u resets=%u error ind=%u timeouts=%u decode errors=%u\n",
               metrics->f1c_ue_ctx_release_req, metrics->f1c_paging, metrics->f1c_resets,
               metrics->f1c_error_indications, metrics->f1c_proc_timeouts, metrics->f1c_decode_errors);
        printf("\n--- F1-U (NR-U) ---\n");
        printf("  DL pdus=%lu dropped=%u discards=%u   UL pdus=%lu dropped=%u   DDS=%u failures=%u\n",
               (unsigned long)metrics->f1u_dl_pdus, metrics->f1u_dl_dropped, metrics->f1u_dl_discards,
               (unsigned long)metrics->f1u_ul_pdus, metrics->f1u_ul_dropped, metrics->f1u_dds,
               metrics->f1u_dds_failures);

        printf("\n--- RC cell 0 ---\n");
        printf("  SINR=%.2f dB  load=%u%%  intf=%u\n", s.rc0_sinr_avg, s.rc0_cell_load_pct, s.rc0_interference_lvl);
        printf("  HO attempts=%u  success=%u  rate=%.3f\n",
               s.rc0_ho_attempts, s.rc0_ho_success, s.rc0_ho_success_rate);

        {
            ext_snap_t e;
            memset(&e, 0, sizeof(e));
            fill_ext_snapshot(&e, metrics);
            if (e.present) {
                printf("\n--- OCUDU extension: CSI (last report per UE) ---\n");
                printf("  reports=%lu invalid=%lu\n", (unsigned long)e.csi_reports, (unsigned long)e.csi_invalid_reports);
                for (int i = 0; i < MAX_NO_UEs; i++) {
                    const aurora_csi_ue_stats_t *c = &metrics->ext.csi[i];
                    if (c->rnti == 0) continue;
                    printf("  UE 0x%04x: RI=%u LI=%u CQI(tb1/tb2)=%u/%u subbands=%u PMI type=%u"
                           " i11=%u i12=%u i13=%u i2=%u\n",
                           c->rnti, c->ri, c->li, c->wb_cqi_tb1, c->wb_cqi_tb2, c->nof_subbands_tb1, c->pmi_type,
                           c->pmi_i11, c->pmi_i12, c->pmi_i13, c->pmi_i2);
                }
                printf("  UL failure: ues=%u timer_ms max=%.0f\n", e.ul_failure_ues,
                       e.ul_failure_timer_ms.n ? e.ul_failure_timer_ms.max : 0.0);
                char anomaly_label[128];
                format_anomaly_label(&e, anomaly_label, sizeof(anomaly_label));
                printf("\n--- OCUDU extension: anomaly ground truth ---\n");
                printf("  anomaly_label=%s\n", anomaly_label);
                printf("\n--- OCUDU extension: handover per source DU ---\n");
                printf("  N2 preparations: attempts=%u success=%u (total %u/%u)\n", e.ho_prep_attempts,
                       e.ho_prep_success, e.ho_prep_attempts_total, e.ho_prep_success_total);
                for (uint32_t k = 0; k < metrics->ext.ho_du_count && k < AURORA_MAX_HO_DUS; k++) {
                    const aurora_du_ho_stats_t *d = &metrics->ext.ho_du[k];
                    printf("  DU %lu: exec attempts=%u success=%u (total %u/%u, rate=%.3f)\n",
                           (unsigned long)d->gnb_du_id, d->exec_attempts, d->exec_success, d->exec_attempts_total,
                           d->exec_success_total, d->exec_success_rate);
                }
                printf("\n--- OCUDU extension: scheduler and DU-high (version 4) ---\n");
                printf("  latency hist (50 us bins):");
                for (int k = 0; k < AURORA_SCHED_LAT_BINS; k++) printf(" %u", e.sched_latency_hist[k]);
                printf("\n  failed allocs: dl_pdcch=%u ul_pdcch=%u uci=%u fallback_uci=%u  ue_reconf=%u\n",
                       e.sched_failed.dl_pdcch, e.sched_failed.ul_pdcch, e.sched_failed.uci,
                       e.sched_failed.fallback_uci, e.sched_ue_reconf);
                printf("  FAPI ERROR.indication: total=%u\n", e.sched_err_ind.total);
                for (int k = 0; k < AURORA_SCHED_DELAY_KINDS; k++)
                    if (e.sched_delay[k].nof)
                        printf("  %s: nof=%u avg=%.3f ms max=%.3f ms\n", k_sched_delay_cols[k], e.sched_delay[k].nof,
                               (double)e.sched_delay[k].avg_ms, (double)e.sched_delay[k].max_ms);
                for (int k = 0; k < 8; k++)
                    if (e.duh_lat[k].nof)
                        printf("  duh %s: nof=%u avg=%.1f us max=%.1f us\n", k_duh_stage_cols[k], e.duh_lat[k].nof,
                               (double)e.duh_lat[k].avg_us, (double)e.duh_lat[k].max_us);
                printf("  DU-high cpu=%.1f%%  UL PDUs=%u decode avg=%.2f us\n", (double)e.duh_cpu_pct, e.duh_ul_pdus,
                       (double)e.duh_ul_decode.avg_us);
            }
        }
        printf("\n--- Process resource usage (delta) ---\n");
        printf("  user_cpu=%lu us  sys_cpu=%lu us  rss=%lu kB\n",
               s.ru_utime_us, s.ru_stime_us, s.ru_maxrss_kb);

        // KPM metrics
        if (metrics->kpm_metric_count > 0) {
            printf("\n  --- KPM Metrics (%u entries) ---\n", metrics->kpm_metric_count);
            for (uint32_t k = 0; k < metrics->kpm_metric_count && k < AURORA_MAX_KPM_METRICS; k++) {
                const aurora_kpm_metric_t *kpm = &metrics->kpm_metrics[k];
                if (kpm->value_type == 0)
                    printf("  [%2u] %-35s = %lu\n", kpm->measurement_id, kpm->name,
                           (unsigned long)kpm->value);
                else
                    printf("  [%2u] %-35s = %.6f\n", kpm->measurement_id, kpm->name,
                           kpm->value_real);
            }
        }

        // ---- RAN Resiliency Summary ----
        printf("\n  === RAN Resiliency Summary ===\n");

        // UL failure detection
        int ues_in_ul_failure = 0;
        for (int i = 0; i < MAX_NO_UEs; i++) {
            if (metrics->mac_ue_stats[i].rnti != 0 && metrics->mac_ue_stats[i].ul_failure)
                ues_in_ul_failure++;
        }
        if (ues_in_ul_failure > 0)
            printf("  [ALARM] %d UE(s) in UL failure state\n", ues_in_ul_failure);
        else
            printf("  [OK]    No UEs in UL failure\n");

        // HARQ health: check if round-3/4 retransmissions are high (>20% of round-0)
        uint32_t total_round0 = 0, total_round3plus = 0;
        for (int i = 0; i < MAX_NO_UEs; i++) {
            if (metrics->mac_ue_stats[i].rnti == 0) continue;
            total_round0    += metrics->mac_ue_stats[i].dl_harq_rounds[0];
            for (int r = 3; r < 8; r++)
                total_round3plus += metrics->mac_ue_stats[i].dl_harq_rounds[r];
        }
        if (total_round0 > 0) {
            float deep_retx_ratio = (float)total_round3plus / (float)total_round0;
            if (deep_retx_ratio > 0.2f)
                printf("  [ALARM] Deep HARQ retx ratio=%.1f%% (round3+/round0)\n",
                       deep_retx_ratio * 100.0f);
            else
                printf("  [OK]    HARQ deep retx ratio=%.1f%%\n", deep_retx_ratio * 100.0f);
        }

        // Scheduler starvation
        int starved_ues = 0;
        for (int i = 0; i < MAX_NO_UEs; i++) {
            if (metrics->mac_ue_stats[i].rnti == 0) continue;
            if (metrics->mac_ue_stats[i].dl_starvation_events > 2 ||
                metrics->mac_ue_stats[i].ul_starvation_events > 2)
                starved_ues++;
        }
        if (starved_ues > 0)
            printf("  [WARN]  %d UE(s) with scheduling starvation (>2 missed intervals)\n", starved_ues);
        else
            printf("  [OK]    No scheduler starvation detected\n");

        // RLC drop rate
        double rlc_drop = 0.0;
        for (uint32_t k = 0; k < metrics->kpm_metric_count; k++) {
            if (metrics->kpm_metrics[k].measurement_id == 13) {
                rlc_drop = metrics->kpm_metrics[k].value_real;
                break;
            }
        }
        if (rlc_drop > 0.01)
            printf("  [ALARM] RLC DL drop rate=%.2f%%\n", rlc_drop * 100.0);
        else
            printf("  [OK]    RLC DL drop rate=%.3f%%\n", rlc_drop * 100.0);

        // SINR
        if (s.sinr_avg < 0.0f)
            printf("  [ALARM] Average SINR=%.1f dB (negative -- severe interference)\n", s.sinr_avg);
        else if (s.sinr_avg < 5.0f)
            printf("  [WARN]  Average SINR=%.1f dB (low)\n", s.sinr_avg);
        else
            printf("  [OK]    Average SINR=%.1f dB\n", s.sinr_avg);

        printf("  ==============================\n");

        /* -------------------------------------------------------
         * Thread runtime metrics
         * ------------------------------------------------------- */
        {
            const aurora_thread_stats_t *ts = &metrics->thread_stats;
            uint32_t nth = (uint32_t)atomic_load_explicit(
                               (const _Atomic uint32_t *)&ts->num_threads,
                               memory_order_relaxed);
            if (nth > 0) {
                printf("\n--- Thread Runtime Metrics (%u monitored threads) ---\n", nth);
                printf("  %-16s  %-6s  %-3s  %-8s  %-10s  %-10s  %-10s"
                       "  %-7s  %-7s  %-8s  %-9s\n",
                       "Thread", "TID", "CPU", "Events", "Max(us)", "Mean(us)",
                       "Std(us)", "Skew", "Kurt", "Outliers", "ctxsw(i)");
                printf("  %-16s  %-6s  %-3s  %-8s  %-10s  %-10s  %-10s"
                       "  %-7s  %-7s  %-8s  %-9s\n",
                       "----------------", "------", "---", "--------",
                       "----------", "----------", "----------",
                       "-------", "-------", "--------", "---------");

                for (uint32_t i = 0; i < nth && i < AURORA_MAX_MONITORED_THREADS; i++) {
                    const aurora_thread_metrics_t *m = &ts->threads[i];
                    if (!m->valid)
                        continue;

                    uint64_t outliers = m->outliers_low + m->outliers_high;
                    printf("  %-16s  %-6d  %-3d  %-8lu  %-10.1f  %-10.1f  %-10.1f"
                           "  %-7.2f  %-7.2f  %-8lu  %-9lu\n",
                           m->thread_name,
                           (int)m->tid,
                           m->cpu_id,
                           (unsigned long)m->total_events,
                           (double)m->max_runtime_ns / 1000.0,
                           m->mean_ns / 1000.0,
                           m->std_deviation_ns / 1000.0,
                           m->skewness,
                           m->kurtosis,
                           (unsigned long)outliers,
                           (unsigned long)m->involuntary_ctxsw);
                }

                /* Summary: flag threads with high involuntary preemptions */
                printf("\n  Real-time health:\n");
                for (uint32_t i = 0; i < nth && i < AURORA_MAX_MONITORED_THREADS; i++) {
                    const aurora_thread_metrics_t *m = &ts->threads[i];
                    if (!m->valid || m->total_events == 0)
                        continue;
                    double outlier_pct = (m->total_events > 0)
                        ? (double)(m->outliers_low + m->outliers_high)
                          * 100.0 / (double)m->total_events
                        : 0.0;
                    if (m->involuntary_ctxsw > 10)
                        printf("  [WARN]  %-16s  preemptions=%lu (involuntary ctxsw)\n",
                               m->thread_name, (unsigned long)m->involuntary_ctxsw);
                    if (outlier_pct > 5.0)
                        printf("  [WARN]  %-16s  runtime_outliers=%.1f%%"
                               " (mean±2σ threshold)\n",
                               m->thread_name, outlier_pct);
                }
            } else {
                printf("\n--- Thread Runtime Metrics: not yet available"
                       " (collection not started or no matching threads)\n");
            }
        }

        return 0;
    }

    /* -----------------------------------------------------------
     * Continuous collection mode
     * ----------------------------------------------------------- */

    /* RAN type of the producer (shared memory), which selects the columns; the configured one only applies when the
     * published value is not valid. It names the CSV file and tags the InfluxDB points. */
    static const char *ran_prefixes[] = {"gnb", "du", "cu", "cu-cp", "cu-up"};
    const int shm_rt = (int)metrics->ran_type;
    const int rt     = (shm_rt >= (int)RAN_GNB && shm_rt <= (int)RAN_CU_UP) ? shm_rt : (int)aurora_cfg.ran_type;
    if (ran_type_from_cli && rt != (int)aurora_cfg.ran_type)
        fprintf(stderr, "aurora_reader: --ran-type %s differs from the producer's RAN type %s; using %s\n",
                (aurora_cfg.ran_type <= RAN_CU_UP) ? ran_prefixes[aurora_cfg.ran_type] : "?",
                ran_prefixes[rt], ran_prefixes[rt]);
    const char *rp = (rt >= (int)RAN_GNB && rt <= (int)RAN_CU_UP) ? ran_prefixes[rt] : "gnb";

    /* Header rendered once, for both outputs (it also fixes the per-thread column layout). */
    char  *header     = NULL;
    size_t header_len = 0;
    {
        FILE *hs = open_memstream(&header, &header_len);
        if (!hs) { perror("aurora_reader: open_memstream"); return 1; }
        write_csv_header(hs, metrics);
        fclose(hs);
    }

    FILE *fp = NULL;
    if (out_csv) {
        /* Build default CSV filename from start timestamp if not provided */
        if (csv_path[0] == '\0') {
            time_t now = time(NULL);
            struct tm *t = localtime(&now);
            snprintf(csv_path, sizeof(csv_path),
                     "aurora_metrics_%04d%02d%02d_%02d%02d%02d.csv",
                     t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
                     t->tm_hour, t->tm_min, t->tm_sec);
        }

        /* Prefix the CSV basename with the RAN type (e.g. "du_aurora_metrics_...csv")
         * unless the basename already begins with "<rp>_" to avoid duplication. */
        {
            const char *slash = strrchr(csv_path, '/');
            const char *base  = slash ? slash + 1 : csv_path;
            size_t rplen = strlen(rp);
            int already_prefixed = (strncmp(base, rp, rplen) == 0 && base[rplen] == '_');
            if (!already_prefixed) {
                char tmp[sizeof(csv_path)];
                if (slash)
                    snprintf(tmp, sizeof(tmp), "%.*s%s_%s",
                             (int)(base - csv_path), csv_path, rp, base);
                else
                    snprintf(tmp, sizeof(tmp), "%s_%s", rp, csv_path);
                memcpy(csv_path, tmp, sizeof(csv_path));
            }
        }

        /* Open CSV file — write header immediately */
        fp = fopen(csv_path, "w");
        if (!fp) {
            perror("aurora_reader: cannot open CSV file");
            return 1;
        }
        fputs(header, fp);
        fflush(fp);
    }

    if (out_influx) {
        if (aurora_influx_open(influx_url) != 0) return 1;
        aurora_influx_add_tag("source", "aurora");
        aurora_influx_add_tag("ran_component", rp);
        aurora_influx_add_tags(getenv("AURORA_INFLUX_TAGS"));
        for (int i = 0; i < nof_influx_cli_tags; i++) aurora_influx_add_tags(influx_cli_tags[i]);
        /* Thread columns: tag thread=<name>; threads sharing a name keep the CSV's unique "<name>_<tid>". */
        char        prefixes[AURORA_MAX_MONITORED_THREADS][AURORA_THREAD_NAME_LEN + 32];
        const char *prefix_ptrs[AURORA_MAX_MONITORED_THREADS];
        const char *name_ptrs[AURORA_MAX_MONITORED_THREADS];
        for (int i = 0; i < g_thread_ncols; i++) {
            snprintf(prefixes[i], sizeof(prefixes[i]), "THREAD_%s_", g_thread_cols[i].safe_name);
            prefix_ptrs[i] = prefixes[i];
            int dup = 0;
            for (int k = 0; k < i; k++) dup |= !strcmp(g_thread_cols[k].name, g_thread_cols[i].name);
            name_ptrs[i] = dup ? g_thread_cols[i].safe_name : g_thread_cols[i].name;
        }
        header[strcspn(header, "\n")] = '\0';
        aurora_influx_set_header(header, prefix_ptrs, name_ptrs, (size_t)g_thread_ncols);
        fprintf(stderr, "aurora_reader: sending InfluxDB line protocol to %s\n", influx_url);
    }
    free(header);

    /* Per-UE rows (OCUDU): long-format CSV and/or InfluxDB measurement aurora_ue. */
    FILE *ue_fp = NULL;
    if (ue_csv_path && ue_csv_path[0]) {
        ue_fp = fopen(ue_csv_path, "w");
        if (!ue_fp) {
            perror("aurora_reader: cannot open per-UE CSV file");
            return 1;
        }
        aurora_ue_write_csv_header(ue_fp);
        fflush(ue_fp);
        fprintf(stderr, "aurora_reader: writing per-UE rows to '%s'\n", ue_csv_path);
    }
    FILE *rb_fp = NULL;
    if (rb_csv_path && rb_csv_path[0]) {
        rb_fp = fopen(rb_csv_path, "w");
        if (!rb_fp) {
            perror("aurora_reader: cannot open per-bearer CSV file");
            return 1;
        }
        aurora_rb_write_csv_header(rb_fp);
        fflush(rb_fp);
        fprintf(stderr, "aurora_reader: writing per-bearer rows to '%s'\n", rb_csv_path);
    }
    static aurora_ue_row_t ue_rows[MAX_NO_UEs];
    static aurora_rlc_rb_rec_t  rlc_recs[AURORA_RB_MAX_RECS];
    static aurora_pdcp_rb_rec_t pdcp_recs[AURORA_RB_MAX_RECS];
    static aurora_gtp_rec_t     gtp_recs[AURORA_RB_MAX_RECS];
    /* CU-CP per-UE tables and per-DU handover entries, copied under the seqlock. */
    static aurora_ue_meas_t     meas_copy[MAX_NO_UEs];
    static aurora_cucp_ue_t     cucp_copy[MAX_NO_UEs];
    static aurora_du_ho_stats_t ho_du_copy[AURORA_MAX_HO_DUS];

    /* Install signal handler for graceful shutdown */
    signal(SIGINT,  sig_handler);
    signal(SIGTERM, sig_handler);

    /* Batch buffer — allocated once on the heap. Without CSV only one snapshot is kept. */
    if (!out_csv) batch_size = 1;
    snapshot_t *batch = calloc((size_t)batch_size, sizeof(snapshot_t));
    if (!batch) {
        fprintf(stderr, "aurora_reader: out of memory for batch buffer\n");
        if (fp) fclose(fp);
        return 1;
    }

    if (out_csv)
        fprintf(stderr,
                "aurora_reader: writing to '%s'  interval=%u ms  flush every %d samples\n"
                "  Press Ctrl-C to stop.\n",
                csv_path, aurora_cfg.collection_interval_ms, batch_size);

    int      batch_count  = 0;
    uint64_t total_rows   = 0;
    int      flush_count  = 0;
    uint64_t last_ts      = 0;

    /* OCUDU: poll at a quarter of the producer's publication interval and keep only new publications (timestamp_us
     * changed). Sleeping one full interval after each read made every loop slightly longer than the publisher's
     * fixed schedule, so the reader drifted and skipped one publication about every 500. The interval is the one the
     * producer published, which may differ from the reader's configuration. */
    const uint32_t interval_ms = metrics->collection_interval_ms != 0 ? metrics->collection_interval_ms
                                                                      : aurora_cfg.collection_interval_ms;
    unsigned int   poll_us     = interval_ms * 1000u / 4u;
    if (poll_us < 1000u)
        poll_us = 1000u;
    uint64_t missed_intervals = 0;
    if (warmup_s < 0)
        warmup_s = 0;
    const uint64_t warmup_us   = (uint64_t)(warmup_s * 1e6);
    uint64_t       first_ts    = 0;
    bool           warming_up  = warmup_us > 0;
    uint64_t       warmup_drop = 0;
    if (warming_up)
        fprintf(stderr, "aurora_reader: warm-up: dropping the samples of the first %.1f s\n", warmup_s);

    while (g_running) {
        usleep(poll_us);

        /* Skip if shared memory hasn't been updated since last read */
        if (metrics->timestamp_us == last_ts)
            continue;
        /* A step of more than 1.5 intervals means publications were missed (reader stalled, e.g. on disk I/O). */
        if (last_ts != 0 && interval_ms != 0 && metrics->timestamp_us > last_ts) {
            const uint64_t step_us = metrics->timestamp_us - last_ts;
            if (step_us * 2u > 3u * (uint64_t)interval_ms * 1000u)
                missed_intervals += (step_us + (uint64_t)interval_ms * 500u) / ((uint64_t)interval_ms * 1000u) - 1u;
        }
        last_ts = metrics->timestamp_us;

        if (warming_up) {
            if (first_ts == 0)
                first_ts = last_ts;
            if (last_ts < first_ts + warmup_us) {
                warmup_drop++;
                continue;
            }
            warming_up = false;
            fprintf(stderr, "aurora_reader: warm-up over after %lu dropped samples, recording from timestamp_us=%lu\n",
                    (unsigned long)warmup_drop, (unsigned long)last_ts);
        }

        fill_snapshot_consistent(&batch[batch_count], metrics);
        if (g_infra_metrics) {
            const aurora_infra_metrics_t *im = &batch[batch_count].infra;
            aurora_infra_snapshot(&batch[batch_count].infra);
            /* The collection runs while this row is written, so the next row gets a sample taken after this one. */
            aurora_infra_request_sample();
            if (aurora_aerial_enabled())
                aurora_aerial_set_infra_gpu_power(im->gpu.num_gpus > 0 ? (double)im->gpu.gpus[0].power_draw_mw : -1.0);
        }
        if (aurora_aerial_enabled()) {
            batch[batch_count].aerial_fresh = aurora_aerial_take(&batch[batch_count].aerial);
        } else {
            batch[batch_count].aerial_fresh = 0;
        }
        total_rows++;

        /* Version 10: cells of a DU, DUs of a CU. A DU publishing its cells sets serving_cell_pci only with one cell
         * (the per-cell points carry their own pci). */
        static aurora_cells_t cells;
        if (out_influx) {
            uint64_t cells_ts;
            for (;;) {
                uint32_t seq = aurora_seq_read_begin(metrics);
                cells_ts     = metrics->timestamp_us;
                aurora_cells_collect(metrics, &cells);
                if (!aurora_seq_read_retry(metrics, seq))
                    break;
            }
            const snapshot_t *cur = &batch[batch_count];
            int pci = sample_serving_cell_pci(cur);
            if (g_serving_cell_pci < 0 && cells.present && (cur->ran_type == RAN_DU || cur->ran_type == RAN_GNB))
                pci = aurora_cells_du_serving_pci(&cells);
            aurora_influx_set_serving_cell_pci(pci);

            char ctags[96], cfields[2048];
            for (uint32_t i = 0; i < cells.nof_du_cells; i++)
                if (aurora_cells_format_du_cell(&cells, i, metrics->collection_interval_ms, ctags, sizeof(ctags), cfields, sizeof(cfields)) == 0)
                    aurora_influx_send_point("aurora_du_cell", ctags, cfields, (unsigned long long)cells_ts);
            for (uint32_t i = 0; i < cells.nof_cu_dus; i++)
                if (aurora_cells_format_cu_du(&cells, i, metrics->collection_interval_ms, ctags, sizeof(ctags), cfields, sizeof(cfields)) == 0)
                    aurora_influx_send_point("aurora_cu_du", ctags, cfields, (unsigned long long)cells_ts);
            aurora_influx_flush_points();
        }

        const bool ue_influx = out_influx && influx_per_ue;
        if (ue_fp || ue_influx) {
            int      nof_ue_rows;
            uint64_t ue_ts;
            int      has_cucp;
            uint32_t nof_ho_du;
            for (;;) {
                uint32_t seq = aurora_seq_read_begin(metrics);
                ue_ts        = metrics->timestamp_us;
                nof_ue_rows  = aurora_ue_collect(metrics, ue_rows);
                has_cucp     = ue_influx && aurora_ue_has_cucp(metrics);
                if (has_cucp) {
                    memcpy(meas_copy, metrics->ext.ue_meas, sizeof(meas_copy));
                    memcpy(cucp_copy, metrics->ext.cucp_ue, sizeof(cucp_copy));
                }
                nof_ho_du = metrics->ext.ho_du_count < AURORA_MAX_HO_DUS ? metrics->ext.ho_du_count
                                                                         : AURORA_MAX_HO_DUS;
                if (ue_influx)
                    memcpy(ho_du_copy, metrics->ext.ho_du, sizeof(ho_du_copy));
                if (!aurora_seq_read_retry(metrics, seq))
                    break;
            }
            char tags[160], fields[8192];
            for (int u = 0; u < nof_ue_rows; u++) {
                if (ue_fp)
                    aurora_ue_write_csv_row(ue_fp, ue_ts, &ue_rows[u]);
                if (ue_influx &&
                    aurora_ue_format_point(&ue_rows[u], tags, sizeof(tags), fields, sizeof(fields)) == 0) {
                    const int ue_pci = aurora_cells_ue_pci(&cells, ue_rows[u].ue_slot);
                    size_t    tl     = strlen(tags);
                    if (ue_pci >= 0)
                        snprintf(tags + tl, sizeof(tags) - tl, ",pci=%d", ue_pci);
                    aurora_influx_send_point("aurora_ue", tags, fields, (unsigned long long)ue_ts);
                }
            }
            if (ue_influx) {
                for (uint32_t u = 0; has_cucp && u < MAX_NO_UEs; u++) {
                    if (aurora_ue_format_meas_point(&meas_copy[u], u, tags, sizeof(tags), fields, sizeof(fields)) > 0)
                        aurora_influx_send_point("aurora_ue_meas", tags, fields, (unsigned long long)ue_ts);
                    if (aurora_ue_format_cucp_point(&cucp_copy[u], tags, sizeof(tags), fields, sizeof(fields)) > 0)
                        aurora_influx_send_point("aurora_cucp_ue", tags, fields, (unsigned long long)ue_ts);
                }
                for (uint32_t k = 0; k < nof_ho_du; k++)
                    if (aurora_ho_du_format_point(&ho_du_copy[k], tags, sizeof(tags), fields, sizeof(fields)) > 0)
                        aurora_influx_send_point("aurora_handover_du", tags, fields, (unsigned long long)ue_ts);
                aurora_influx_flush_points();
            }
        }

        /* Per-bearer points (OCUDU): measurements aurora_rlc_rb, aurora_pdcp_rb and aurora_gtp_tunnel, and the
         * per-bearer CSV. */
        const bool rb_influx = out_influx && influx_per_bearer;
        if (rb_influx || rb_fp) {
            int      nof_rlc, nof_pdcp, nof_gtp;
            uint64_t rb_ts;
            uint32_t rb_interval_ms;
            for (;;) {
                uint32_t seq   = aurora_seq_read_begin(metrics);
                rb_ts          = metrics->timestamp_us;
                rb_interval_ms = metrics->collection_interval_ms;
                nof_rlc        = aurora_rb_collect_rlc(metrics, rlc_recs);
                nof_pdcp       = aurora_rb_collect_pdcp(metrics, pdcp_recs);
                nof_gtp        = aurora_rb_collect_gtp(metrics, gtp_recs);
                if (!aurora_seq_read_retry(metrics, seq))
                    break;
            }
            char tags[128], fields[2048];
            for (int b = 0; b < nof_rlc; b++) {
                if (aurora_rb_format_rlc_point(&rlc_recs[b], rb_interval_ms, tags, sizeof(tags), fields,
                                               sizeof(fields)) != 0)
                    continue;
                if (rb_influx)
                    aurora_influx_send_point("aurora_rlc_rb", tags, fields, (unsigned long long)rb_ts);
                if (rb_fp)
                    aurora_rb_write_csv_row(rb_fp, rb_ts, "rlc", tags, fields);
            }
            for (int b = 0; b < nof_pdcp; b++) {
                if (aurora_rb_format_pdcp_point(&pdcp_recs[b], rb_interval_ms, tags, sizeof(tags), fields,
                                                sizeof(fields)) != 0)
                    continue;
                if (rb_influx)
                    aurora_influx_send_point("aurora_pdcp_rb", tags, fields, (unsigned long long)rb_ts);
                if (rb_fp)
                    aurora_rb_write_csv_row(rb_fp, rb_ts, "pdcp", tags, fields);
            }
            for (int b = 0; b < nof_gtp; b++) {
                if (aurora_rb_format_gtp_point(&gtp_recs[b], rb_interval_ms, tags, sizeof(tags), fields,
                                               sizeof(fields)) != 0)
                    continue;
                if (rb_influx)
                    aurora_influx_send_point("aurora_gtp_tunnel", tags, fields, (unsigned long long)rb_ts);
                if (rb_fp)
                    aurora_rb_write_csv_row(rb_fp, rb_ts, "gtp", tags, fields);
            }
            if (rb_influx)
                aurora_influx_flush_points();
        }

        /* InfluxDB: every sample at once (Telegraf batches the writes). */
        if (out_influx) {
            char  *row     = NULL;
            size_t row_len = 0;
            FILE  *rs      = open_memstream(&row, &row_len);
            if (rs) {
                write_csv_row(rs, &batch[batch_count]);
                fclose(rs);
                row[strcspn(row, "\n")] = '\0';
                aurora_influx_send_row(row);
            }
            free(row);
        }
        if (!out_csv)
            continue;
        batch_count++;

        if (batch_count >= batch_size) {
            /* Flush batch to CSV */
            for (int i = 0; i < batch_count; i++)
                write_csv_row(fp, &batch[i]);
            fflush(fp);
            if (ue_fp)
                fflush(ue_fp);
            if (rb_fp)
                fflush(rb_fp);
            flush_count++;
            fprintf(stderr, "  [flush #%d]  %lu rows written  last_ts=%lu\n",
                    flush_count, total_rows, last_ts);
            batch_count = 0;
        }
    }

    /* Flush any remaining partial batch */
    if (batch_count > 0) {
        for (int i = 0; i < batch_count; i++)
            write_csv_row(fp, &batch[i]);
        fflush(fp);
        flush_count++;
        fprintf(stderr, "  [final flush #%d]  %d rows\n", flush_count, batch_count);
    }
    if (missed_intervals != 0)
        fprintf(stderr, "aurora_reader: %lu publication interval(s) missed\n", (unsigned long)missed_intervals);
    if (out_influx) {
        fprintf(stderr, "aurora_reader: InfluxDB rows sent=%lu dropped=%lu\n", aurora_influx_rows_sent(),
                aurora_influx_rows_dropped());
        aurora_influx_close();
    }

    if (fp) fclose(fp);
    if (ue_fp) fclose(ue_fp);
    if (rb_fp) fclose(rb_fp);
    free(batch);

    /* Shut down infrastructure metrics collector if running */
    if (g_infra_cfg.enabled)
        aurora_infra_shutdown();
    aurora_aerial_stop();

    fprintf(stderr, "aurora_reader: done.  Total rows=%lu  Flushes=%d  CSV='%s'\n",
            total_rows, flush_count, out_csv ? csv_path : "(disabled)");
    return 0;
}

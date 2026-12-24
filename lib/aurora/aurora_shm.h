/*
 * AURORA shared-memory layout (OCUDU port).
 *
 * Ported from OAI openair2/AURORA/aurora.h. The struct layout of `struct aurora_metrics`
 * is kept byte-identical to the OAI version so that aurora_reader and any other
 * external SysV-SHM consumer can attach to an OCUDU process unchanged.
 *
 * Plain C header: included by the C reader/collectors and by the C++ core (lib/aurora/aurora.cpp).
 *
 * OCUDU UE key note: OAI indexes per-UE arrays by `rnti % MAX_NO_UEs`. OCUDU has no RNTI in
 * RLC/PDCP/F1-U/GTP-U, so the OCUDU producers index per-UE arrays by UE index
 * (du_ue_index on DU/gNB, cu_up_ue_index on CU-UP); the `rnti` field holds the C-RNTI where
 * the producing layer knows it, otherwise (CU-UP) the CU-UP UE index.
 */

#ifndef OCUDU_AURORA_SHM_H
#define OCUDU_AURORA_SHM_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/ipc.h>
#include "thread/aurora_thread.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_NO_UEs 100
#define MAX_RBS_PER_UE 36  // 4 SRBs (0-3) + 32 DRBs (max per 3GPP TS 38.413)

// Capacity limits for extended metric categories
#define AURORA_MAX_KPM_METRICS  32
#define AURORA_MAX_RC_CELLS      4

// Histogram for packet/sample size distributions.
// Statistical variants (min, max, mean, IQR, variance, std_dev, skewness, kurtosis, outliers)
// are computed by aurora_reader from the bin counts; only raw bins are stored here.
// Bin boundaries (bytes): [0,64) [64,128) [128,256) [256,512) [512,1K) [1K,2K)
//   [2K,4K) [4K,8K) [8K,16K) [16K,32K) [32K,64K) [64K,128K) [128K,256K) [256K,512K) [512K,1M) [1M,∞)
#define AURORA_HIST_BINS 16

typedef struct {
    uint32_t bins[AURORA_HIST_BINS];  // per-bin sample counts
    uint32_t count;                   // total samples recorded this interval
    uint32_t min_val;                 // exact minimum value seen (bytes)
    uint32_t max_val;                 // exact maximum value seen (bytes)
    uint64_t sum;                     // exact sum of values seen (bytes); mean = sum/count.
                                       // The bin-midpoint mean derivable from bins[] alone can
                                       // fall outside [min_val, max_val] when few samples land
                                       // in a wide high-numbered bin -- tracking the exact sum
                                       // is nearly free and avoids reporting an impossible mean.
} aurora_hist_t;


// Shift-type histogram (Procedure-2): bucket = 2^shift; shift=2 for MCS (BUCKET=4), shift=5 for PRB (BUCKET=32)

/* ---------------------------------------------------------------
 * Per-UE FAPI metrics
 * Per-RNTI snapshot of the last scheduled DL/UL PDU parameters
 * (MCS, PRB count, TBS). Indexed by rnti % MAX_NO_UEs.
 * --------------------------------------------------------------- */
typedef struct {
    uint16_t rnti;     // 0 = slot unused
    uint8_t  dl_mcs;
    uint32_t dl_prb;
    uint32_t dl_tbs;
    uint8_t  ul_mcs;
    uint32_t ul_prb;
    uint32_t ul_tbs;
} aurora_fapi_ue_metrics_t;

/* ---------------------------------------------------------------
 * KPM metrics — standard cell-level O-RAN Key Performance Measurements.
 * Automatically recomputed from MAC/PDCP statistics each scheduling round
 * inside aurora_recompute_ue_aggregates(), which also assigns the
 * measurement IDs and names.
 * --------------------------------------------------------------- */
typedef struct {
    uint32_t measurement_id;
    char     name[64];
    uint64_t value;       // integer value (value_type=0)
    double   value_real;  // real value (value_type=1)
    uint8_t  value_type;  // 0=integer, 1=real
} aurora_kpm_metric_t;

/* ---------------------------------------------------------------
 * Radio Control cell metrics.
 * Up to AURORA_MAX_RC_CELLS (4) cells tracked simultaneously.
 * Cell 0 (primary serving cell) is auto-derived from per-UE MAC
 * stats by aurora_recompute_ue_aggregates() each scheduling round.
 * Handover counters are updated via aurora_update_rc_handover().
 * --------------------------------------------------------------- */
typedef struct {
    uint32_t cell_id;
    double   rsrp_avg;             // dBm (averaged over all active UEs)
    double   rsrq_avg;             // dB  (reserved; not tracked in OAI MAC)
    double   sinr_avg;             // dB
    uint32_t handover_attempts;
    uint32_t handover_success;
    double   handover_success_rate;// 0.0–1.0
    uint32_t cell_load_percent;    // total DL PRBs / max PRBs × 100, rounded
    uint32_t interference_level;   // 0=low 1=medium 2=high (derived from SINR), 3=unknown (no active UE)
} aurora_rc_stats_t;

typedef enum {
    RAN_GNB,
    RAN_DU,
    RAN_CU,
    RAN_CU_CP,
    RAN_CU_UP
} ran_type_t;

typedef struct {
    uint32_t collection_interval_ms;
    key_t shm_key;
    ran_type_t ran_type;
    aurora_thread_config_t thread_cfg;  /* Thread metrics collection config */
} aurora_config_t;


typedef struct {
    uint64_t dl_aggr_tbs;
    uint64_t ul_aggr_tbs;
    uint64_t dl_aggr_bytes_sdus;
    uint64_t ul_aggr_bytes_sdus;
    uint64_t dl_curr_tbs;
    uint64_t ul_curr_tbs;
    uint64_t dl_sched_rb;
    uint64_t ul_sched_rb;

    float pusch_snr;
    float pucch_snr;

    float dl_bler;
    float ul_bler;

    uint32_t dl_harq[5];
    uint32_t ul_harq[5];
    uint32_t dl_num_harq;
    uint32_t ul_num_harq;

    uint32_t rnti;
    uint32_t dl_aggr_prb;
    uint32_t ul_aggr_prb;
    uint32_t dl_aggr_sdus;
    uint32_t ul_aggr_sdus;
    uint32_t dl_aggr_retx_prb;
    uint32_t ul_aggr_retx_prb;

    uint32_t bsr;
    uint16_t frame;
    uint16_t slot;

    uint8_t wb_cqi;
    uint8_t dl_mcs1;
    uint8_t ul_mcs1;
    uint8_t dl_mcs2;
    uint8_t ul_mcs2;
    int8_t phr;
    float rsrp_avg;   // Average RSRP (dBm) from CSI-RS/SSB measurements

    /* --- Phase 1: CSI spatial quality (from sched_ctrl->CSI_report) --- */
    uint8_t  ri;                  // Rank Indicator from CRI-RI-LI-PMI-CQI report
    uint8_t  pmi_x1;              // Precoding Matrix Indicator wideband i1
    uint8_t  pmi_x2;              // Precoding Matrix Indicator wideband i2
    uint8_t  dl_max_mcs;          // Scheduler-estimated max DL MCS (from dl_max_mcs)

    /* --- Phase 1: SSB / CSI-RS beam quality --- */
    int16_t  ssb_rsrp_best;       // Best SSB RSRP (raw integer, from CSI report)
    int16_t  csirs_rsrp_best;     // Best CSI-RS RSRP (raw integer, from CSI report)
    int16_t  sinr_csi_x10;        // SINR×10 dB from SSB RSRP report (r[0].SINRx10)

    /* --- Phase 1: UL failure / DTX indicators (RLF precursors) --- */
    uint16_t pusch_consec_dtx;    // Consecutive PUSCH DTX count (sched_ctrl->pusch_consecutive_dtx_cnt)
    uint16_t pucch_consec_dtx;    // Consecutive PUCCH DTX count (sched_ctrl->pucch_consecutive_dtx_cnt)
    uint8_t  ul_failure;          // UL failure flag (sched_ctrl->ul_failure)
    uint32_t ul_failure_timer;    // Slots since UL failure declared (sched_ctrl->ul_failure_timer)

    /* --- Phase 2: Per-interval HARQ round distribution (resiliency indicators) --- */
    uint32_t dl_harq_rounds[8];   // Per-interval DL transmissions per HARQ round (round 0 = initial tx)
    uint32_t ul_harq_rounds[8];   // Per-interval UL transmissions per HARQ round
    uint64_t dl_harq_errors;      // Per-interval DL MAC scheduler errors (stats->dl.errors delta)
    uint64_t ul_harq_errors;      // Per-interval UL MAC scheduler errors (stats->ul.errors delta)
    uint32_t ulsch_dtx;           // Per-interval UL HARQ DTX count (stats->ulsch_DTX delta)

    /* --- Phase 3: Scheduler starvation indicators --- */
    uint32_t dl_starvation_events; // Intervals where this UE received zero DL bytes (cumulative)
    uint32_t ul_starvation_events; // Intervals where this UE received zero UL bytes (cumulative)
} aurora_mac_ue_stats_t;


// RLC Radio Bearer Statistics structure
typedef struct {
    uint32_t rnti;
    uint8_t rbid;
    uint32_t mode;  // 0=AM, 1=UM, 2=TM

    // TX statistics
    uint64_t txpdu_pkts;
    uint64_t txpdu_bytes;
    uint64_t txsdu_pkts;
    uint64_t txsdu_bytes;

    // RX statistics
    uint64_t rxpdu_pkts;
    uint64_t rxpdu_bytes;
    uint64_t rxsdu_pkts;
    uint64_t rxsdu_bytes;

    // Error statistics
    uint64_t rxpdu_lost_pkts;
    uint64_t rxpdu_dd_pkts;
    uint64_t rxpdu_ow_pkts;  // out-of-window RX PDU count (OAI RLC has no distinct out-of-order counter)

    // Additional fields to match E2AP structure
    uint32_t txsdu_wt_us;  // HOL delay in microseconds (TX direction -- oldest item in tx_list/retransmit_list)
    uint32_t rxsdu_wt_us;  // RX-direction counterpart -- reorder/reassembly wait of the oldest pending PDU segment; always 0 for TM (no reordering)

    /* --- Phase 4: RLC AM ARQ depth metrics --- */
    uint32_t txpdu_retx_pkts;        // AM retransmitted PDUs this interval (delta)
    uint32_t txpdu_retx_bytes;       // AM retransmitted bytes this interval (delta)
    uint32_t txpdu_dd_pkts;          // TX SDU discards this interval (timer expiry/window full)
    uint32_t txpdu_dd_bytes;         // TX SDU discard bytes this interval
    uint32_t txpdu_segmented;        // Segmentation events this interval (window pressure)
    uint32_t txbuf_occ_bytes;        // Current TX buffer occupancy (gauge, snapshot)
    uint32_t rxbuf_occ_bytes;        // Current RX buffer occupancy (gauge, snapshot)
    uint16_t retransmit_list_depth;  // AM retransmit list length (snapshot; 0 for UM/TM)
    uint32_t tx_window_stall_events; // Estimated window stall count (retransmit_list non-empty + tx buffer occupancy > 0)

    // PDCP<->RLC interface queue occupancy (gauge, snapshot). srsRAN-native equivalent of
    // OAI's pdcp_rlc_q_depth / rlc_pdcp_q_depth: srsRAN PDCP hands SDUs directly to RLC with
    // no internal twin queues, so the real queues are RLC's own. DL = depth (in SDUs) of the
    // RLC TX SDU queue (SDUs submitted by PDCP, awaiting MAC pull); UL = SDUs held in RLC RX
    // reassembly awaiting in-order delivery up to PDCP. Both 0 for TM.
    uint32_t pdcp_rlc_q_depth;       // DL: RLC TX SDU-queue depth (SDUs queued toward RLC from PDCP)
    uint32_t rlc_pdcp_q_depth;       // UL: RLC RX reassembly depth (SDUs pending delivery to PDCP)
} aurora_rlc_radio_bearer_stats_t;


// PDCP Radio Bearer Statistics structure
typedef struct {
    uint32_t rnti;
    uint8_t rbid;
    uint32_t mode;  // 0=PDCP AM, 1=PDCP UM, 2=PDCP TM

    // TX statistics
    uint64_t txpdu_pkts;
    uint64_t txpdu_bytes;
    uint64_t txsdu_pkts;
    uint64_t txsdu_bytes;

    // RX statistics
    uint64_t rxpdu_pkts;
    uint64_t rxpdu_bytes;
    uint64_t rxsdu_pkts;
    uint64_t rxsdu_bytes;

    // Error statistics
    uint64_t rxpdu_lost_pkts;
    uint64_t rxpdu_dd_pkts;
    uint64_t rxpdu_oo_pkts;

    // Additional fields to match E2AP structure
    uint32_t txsdu_wt_us;  // HOL delay in microseconds -- always 0 for PDCP: no TX queue exists here (see tx_proc_latency_us below for what PDCP actually tracks)

    // PDCP has no TX-side queue (unlike RLC's tx_list/retransmit_list), so there is no
    // head-of-line wait time to report in txsdu_wt_us above. This is a different quantity:
    // the average per-SDU TX processing cost (header build + cipher + integrity) this
    // interval, measured from nr_pdcp_data_req_{srb,drb}() entry to pre-unlock. Not
    // comparable to RLC's txsdu_wt_us -- do not sum or average the two together.
    uint32_t tx_proc_latency_us;  // avg PDCP TX processing latency this interval, microseconds
} aurora_pdcp_radio_bearer_stats_t;

// GTP Tunnel Statistics structure
typedef struct {
    // Basic tunnel identification
    uint32_t rnti;        // user id
    uint32_t teidgnb;     // tunnel id from gnb
    uint8_t qfi;          // QoS flow indicator
    uint32_t teidupf;     // tunnel id from upf

    // Detailed TX statistics
    uint64_t tx_pkts;     // Total transmitted packets
    uint64_t tx_bytes;    // Total transmitted bytes
    uint64_t tx_gpdupkts; // Transmitted G-PDU packets
    uint64_t tx_err_pkts; // Transmission error packets

    // Detailed RX statistics
    uint64_t rx_pkts;     // Total received packets
    uint64_t rx_bytes;    // Total received bytes
    uint64_t rx_gpdupkts; // Received G-PDU packets
    uint64_t rx_err_pkts; // Reception error packets
    uint64_t rx_unkwn_teid_pkts; // Unknown TEID packets

    // QoS metrics
    uint32_t delay_us;    // End-to-end delay in microseconds -- reserved, not tracked (GTP-U bearer state carries no peer-to-peer packet timestamps); NOT the same quantity as tx_proc_latency_us below
    uint32_t jitter_us;   // Jitter in microseconds -- reserved, not tracked

    // GTP-U has no TX queue (direct sendto(), same architecture as PDCP's TX
    // path), so this is processing latency (gtpv1uSendDirect entry to
    // successful sendto() completion this interval, averaged), not a
    // queuing/transit delay. Distinct from the reserved delay_us above.
    uint32_t tx_proc_latency_us;

    // Buffer occupancy
    uint32_t tx_buf_occ;  // TX buffer occupancy (bytes)
    uint32_t rx_buf_occ;  // RX buffer occupancy (bytes)

    /* --- Phase 5: Derived tunnel health --- */
    float    tx_loss_rate;   // Per-interval TX packet loss rate (tx_err_pkts / (tx_pkts + tx_err_pkts))
    float    rx_loss_rate;   // Per-interval RX packet loss rate (rx_err_pkts / (rx_pkts + rx_err_pkts))
} aurora_gtp_tunnel_stats_t;

/* ===================================================================================================================
 * OCUDU extension (appended after the OAI layout, which stays byte-identical so OAI-built readers keep working on the
 * common prefix). Check `ext.version` / `ext.size` before using it.
 * =================================================================================================================== */
#define AURORA_EXT_VERSION         10  /* 2: anomaly_label, 3: ul_phy, 4: sched/du_high, 5: rlc/pdcp, 6: cu-cp,
                                          7: l1_fapi, 8: bufpool, 9: ue_ext/ho_du_overflow,
                                          10: du_cell/ue_pci, cu_up_ue_cucp_index/f1c_du */
#define AURORA_ANOMALY_LABEL_LEN   32  /* anomaly_label, NUL included */
#define AURORA_CSI_MAX_RS          4   /* csi_max_nof_reported_rs */
#define AURORA_CSI_MAX_SUBBANDS    18  /* csi_max_nof_subbands */
#define AURORA_CSI_MAX_T2_LAYERS   2   /* max_nof_typeII_layers */
#define AURORA_CSI_MAX_T2_COEFFS   8   /* max_nof_typeII_coefficients */
#define AURORA_MAX_HO_DUS          16
#define AURORA_MAX_DU_CELLS        16  /* cells scheduled by one DU (du_cell[]) */
#define AURORA_MAX_F1C_DUS         16  /* F1-C associations of one CU-CP (f1c_du[]) */
#define AURORA_UE_PCI_UNKNOWN      0xFFFFFFFFu
#define AURORA_CSI_NOT_REPORTED    0xFF

/* PMI codebook of the last CSI report (aurora_csi_ue_stats_t.pmi_type). */
#define AURORA_PMI_NONE            0
#define AURORA_PMI_TWO_PORT        1
#define AURORA_PMI_TYPEI_SP        2   /* Type-I single panel */
#define AURORA_PMI_TYPEII          3

/* Full content of the last decoded UE CSI report (OCUDU csi_report_data) plus interval report counters.
 * Indexed like mac_ue_stats (ue_index % MAX_NO_UEs); rnti == 0 means unused. 8-bit fields set to
 * AURORA_CSI_NOT_REPORTED (0xFF) when the quantity was not part of the last report. */
typedef struct {
    uint32_t rnti;
    uint32_t nof_reports;             /* interval: CSI reports received (valid + invalid) */
    uint32_t nof_invalid_reports;     /* interval: reports flagged invalid (not decoded / DTX) */

    /* CRI / L1-RSRP (cri-RSRP or ssb-Index-RSRP report quantity). */
    uint8_t  nof_rs;                  /* number of reported resources (0..4) */
    uint8_t  rsrp_from_ssb;           /* 1: SSB resource indexes (SSBRI), 0: CSI-RS resource indexes (CRI) */
    uint8_t  cri[AURORA_CSI_MAX_RS];  /* CRI / SSBRI of each reported resource */
    int16_t  l1_rsrp_dbm[AURORA_CSI_MAX_RS]; /* L1-RSRP of each reported resource, dBm [-140, -44] */
    int16_t  l1_rsrp_best_dbm;        /* strongest reported L1-RSRP, dBm (0 if none) */

    /* RI / LI / CQI. */
    uint8_t  ri;                      /* rank indicator 1..8 */
    uint8_t  li;                      /* layer indicator 0..7 */
    uint8_t  wb_cqi_tb1;              /* wideband CQI, first TB, 0..15 */
    uint8_t  wb_cqi_tb2;              /* wideband CQI, second TB, 0..15 */
    uint8_t  nof_subbands_tb1;
    uint8_t  nof_subbands_tb2;
    uint8_t  sb_cqi_diff_tb1[AURORA_CSI_MAX_SUBBANDS]; /* subband differential CQI 0..3 */
    uint8_t  sb_cqi_diff_tb2[AURORA_CSI_MAX_SUBBANDS];

    /* PMI. */
    uint8_t  pmi_type;                /* AURORA_PMI_* */
    uint8_t  pmi_two_port;            /* two-port codebook PMI 0..3 */
    uint8_t  pmi_i11;                 /* Type-I SP / Type-II i1,1 */
    uint8_t  pmi_i12;                 /* Type-I SP i1,2 (0xFF if absent) */
    uint8_t  pmi_i13;                 /* Type-I SP i1,3 (0xFF if absent) */
    uint8_t  pmi_i2;                  /* Type-I SP i2 */
    uint16_t t2_i12;                  /* Type-II i1,2 (beam combination) */
    uint8_t  t2_nof_layers;
    uint8_t  t2_i13[AURORA_CSI_MAX_T2_LAYERS];         /* strongest coefficient per layer */
    uint8_t  t2_nof_coeffs[AURORA_CSI_MAX_T2_LAYERS];
    uint8_t  t2_i14[AURORA_CSI_MAX_T2_LAYERS][AURORA_CSI_MAX_T2_COEFFS]; /* wideband amplitudes */
    uint8_t  t2_i21[AURORA_CSI_MAX_T2_LAYERS][AURORA_CSI_MAX_T2_COEFFS]; /* phases */
    uint8_t  t2_i22[AURORA_CSI_MAX_T2_LAYERS][AURORA_CSI_MAX_T2_COEFFS]; /* subband amplitudes */
    uint8_t  _pad[2];
} aurora_csi_ue_stats_t;

/* Handover executions per source DU (CU-CP mobility manager, keyed by gNB-DU ID). */
typedef struct {
    uint64_t gnb_du_id;
    uint32_t valid;
    uint32_t exec_attempts;           /* interval */
    uint32_t exec_success;            /* interval */
    uint32_t exec_attempts_total;     /* cumulative */
    uint32_t exec_success_total;      /* cumulative */
    uint32_t _pad;
    double   exec_success_rate;       /* exec_success_total / exec_attempts_total */
} aurora_du_ho_stats_t;

/* One UL power quantity over the collection interval, in dBFS as reported by the L1 through FAPI (OCUDU convention).
 * min/max/avg are 0 when nof == 0. */
typedef struct {
    uint32_t nof;                     /* interval: reports carrying the quantity */
    float    avg;
    float    min;
    float    max;
} aurora_ul_power_t;

/* Invalid UCI decodes (UCI.indication with failed detection/CRC), same classes as the OCUDU scheduler metrics. */
typedef struct {
    uint32_t pucch_f0f1_harq;         /* HARQ-ACK on PUCCH format 0/1 not detected */
    uint32_t pucch_f2f3f4_harq;       /* HARQ-ACK on PUCCH format 2/3/4 failed decoding */
    uint32_t pusch_harq;              /* HARQ-ACK multiplexed on PUSCH failed decoding */
    uint32_t pucch_f2f3f4_csi;        /* CSI on PUCCH format 2/3/4 failed decoding */
    uint32_t pusch_csi;               /* CSI multiplexed on PUSCH failed decoding */
} aurora_invalid_uci_t;

/* UL L1 measurements of one UE from the FAPI CRC.indication (PUSCH) and UCI.indication (PUCCH). Indexed like
 * mac_ue_stats; rnti == 0 means unused. Filled by any FAPI L1, e.g. the NVIDIA Aerial L1 (cuPHY), which reports
 * RSRP/RSSI only when the CONFIG.request enables the RSRP/RSSI measurement TLVs. */
typedef struct {
    uint32_t             rnti;
    aurora_ul_power_t    pusch_rsrp;
    aurora_ul_power_t    pusch_rssi;
    aurora_ul_power_t    pucch_rsrp;
    aurora_ul_power_t    pucch_rssi;
    aurora_invalid_uci_t invalid_uci; /* interval */
} aurora_ul_phy_ue_stats_t;

/* Scheduler decision latency histogram: AURORA_SCHED_LAT_BINS bins of AURORA_SCHED_LAT_BIN_US, last bin open. */
#define AURORA_SCHED_LAT_BINS      10
#define AURORA_SCHED_LAT_BIN_US    50

/* Per-UE scheduler delays (aurora_sched_ue_stats_t.delay[], ext.sched_delay[]). */
#define AURORA_SCHED_DELAY_UL_CE          0  /* PHR MAC CE reception to processing */
#define AURORA_SCHED_DELAY_CRC            1  /* PUSCH slot to CRC.indication processing */
#define AURORA_SCHED_DELAY_PUSCH_HARQ     2  /* PUSCH slot to processing of its HARQ-ACK */
#define AURORA_SCHED_DELAY_PUCCH_HARQ     3  /* PUCCH slot to processing of its HARQ-ACK */
#define AURORA_SCHED_DELAY_SR_TO_PUSCH    4  /* oldest unserved SR to the next PUSCH grant */
#define AURORA_SCHED_DELAY_PDSCH_DISTANCE 5  /* gap between consecutive PDSCH grants */
#define AURORA_SCHED_DELAY_PUSCH_DISTANCE 6  /* gap between consecutive PUSCH grants */
#define AURORA_SCHED_DELAY_SRB0_FLUSH     7  /* SRB0 DL buffer non-empty to empty */
#define AURORA_SCHED_DELAY_SRB1_FLUSH     8  /* SRB1 DL buffer non-empty to empty */
#define AURORA_SCHED_DELAY_KINDS          9

/* FAPI ERROR.indication breakdown. Codes 0..12 are the SCF error codes; index AURORA_FAPI_ERR_CODE_OTHER holds the
 * rest. Message types: DL_TTI, UL_TTI, UL_DCI, TX_Data, other. */
#define AURORA_FAPI_ERR_CODES      16
#define AURORA_FAPI_ERR_CODE_OTHER 15
#define AURORA_FAPI_ERR_MSG_DL_TTI  0
#define AURORA_FAPI_ERR_MSG_UL_TTI  1
#define AURORA_FAPI_ERR_MSG_UL_DCI  2
#define AURORA_FAPI_ERR_MSG_TX_DATA 3
#define AURORA_FAPI_ERR_MSG_OTHER   4
#define AURORA_FAPI_ERR_MSGS        5

/* One delay over the collection interval, in ms. avg_ms/max_ms are 0 when nof == 0. */
typedef struct {
    uint32_t nof;                     /* interval: samples */
    float    avg_ms;
    float    max_ms;
} aurora_delay_t;

/* One processing latency over the collection interval, in us. All 0 when nof == 0. */
typedef struct {
    uint32_t nof;                     /* interval: samples */
    float    avg_us;
    float    min_us;
    float    max_us;
} aurora_lat_t;

/* Failed scheduler allocation attempts over the interval (sched_result failed_attempts). */
typedef struct {
    uint32_t dl_pdcch;                /* DL PDCCH, common and UE-dedicated SearchSpaces */
    uint32_t ul_pdcch;                /* UL PDCCH, common and UE-dedicated SearchSpaces */
    uint32_t common_dl_pdcch;         /* subset of dl_pdcch in common SearchSpaces */
    uint32_t common_ul_pdcch;         /* subset of ul_pdcch in common SearchSpaces */
    uint32_t uci;                     /* UCI allocations */
    uint32_t fallback_uci;            /* fallback DL grants dropped for a common HARQ-ACK PUCCH collision */
} aurora_sched_failed_t;

/* FAPI ERROR.indication messages received from the L1 over the interval. */
typedef struct {
    uint32_t total;
    uint32_t by_code[AURORA_FAPI_ERR_CODES];  /* SCF error code, AURORA_FAPI_ERR_CODE_OTHER for the rest */
    uint32_t by_msg[AURORA_FAPI_ERR_MSGS];    /* AURORA_FAPI_ERR_MSG_* */
} aurora_fapi_err_ind_t;

/* Per-UE scheduler stats that mac_ue_stats lacks. Indexed like mac_ue_stats; rnti == 0 means unused. */
typedef struct {
    uint32_t       rnti;
    aurora_delay_t delay[AURORA_SCHED_DELAY_KINDS];   /* interval, AURORA_SCHED_DELAY_* */
    uint32_t       dl_harq_ack;       /* interval: DL HARQ-ACK ACKs */
    uint32_t       dl_harq_nack;      /* interval: DL HARQ-ACK NACKs and DTX */
    uint32_t       ul_crc_ok;         /* interval: PUSCH CRC OK */
    uint32_t       ul_crc_nok;        /* interval: PUSCH CRC KO */
    int32_t        ta_tc;             /* last PUSCH TA offset, Tc */
    int32_t        srs_ta_tc;         /* last SRS TA offset, Tc */
    int32_t        pucch_ta_tc;       /* last PUCCH TA offset, Tc */
    uint32_t       dl_bo_bytes;       /* last DL buffer occupancy, sum over LCIDs */
    uint32_t       dl_bo_srb_bytes;   /* same, SRB LCIDs 0..2 only */
} aurora_sched_ue_stats_t;

/* Per-UE counters that neither mac_ue_stats nor sched_ue carry (extension version 9). Indexed like mac_ue_stats;
 * rnti == 0 means unused. */
typedef struct {
    uint32_t rnti;
    uint32_t dl_harq_dtx;             /* interval: DL HARQ-ACK DTX (not detected), a subset of sched_ue.dl_harq_nack */
} aurora_ue_ext_t;

/* RLC MAC pull latency histogram (ext.rlc_pull_lat_hist): bin i holds pulls of [i, i+1) us, the last bin >= 7 us. Same
 * binning as the OCUDU RLC metrics (pdu_latency_hist_ns). */
#define AURORA_RLC_PULL_LAT_BINS   8

/* RLC counters and latencies of one bearer that the OAI layout (aurora_rlc_radio_bearer_stats_t) does not carry.
 * Indexed like rlc_rb_stats; rnti == 0 means unused. Interval values; the averages are 0 when nof == 0. */
typedef struct {
    uint32_t rnti;
    uint32_t tx_sdu_dropped;          /* TX SDUs dropped on a full SDU queue */
    uint32_t tx_sdu_discarded;        /* TX SDUs discarded on PDCP request */
    uint32_t tx_sdu_discard_failures; /* PDCP discard requests that found no SDU to discard */
    uint32_t rx_pdu_malformed;        /* malformed RX PDUs */
    uint32_t tx_sdu_lat_nof;          /* TX SDU latency: SDU arrival to MAC pull of its last byte */
    uint32_t tx_sdu_lat_avg_us;
    uint32_t tx_sdu_lat_max_us;
    uint32_t tx_pull_lat_nof;         /* duration of the MAC pulls (pull_pdu) */
    uint32_t tx_pull_lat_avg_ns;
    uint32_t tx_pull_lat_max_ns;
    uint32_t rx_sdu_lat_nof;          /* RX SDU latency: first segment to delivery to PDCP */
    uint32_t rx_sdu_lat_avg_us;
    uint32_t rx_sdu_lat_max_us;
} aurora_rlc_rb_ext_t;

/* PDCP CPU use and latencies of one bearer that the OAI layout (aurora_pdcp_radio_bearer_stats_t) does not carry.
 * Indexed like pdcp_rb_stats; rnti == 0 means unused. Interval values; the averages are 0 when nof == 0.
 * cpu_pct = crypto time / collection interval x 100, so 100 is one core fully used by this bearer. */
typedef struct {
    uint32_t rnti;
    float    tx_cpu_pct;              /* TX (DL) header, ciphering and integrity protection */
    float    rx_cpu_pct;              /* RX (UL) deciphering and integrity verification */
    uint32_t tx_proc_nof;
    float    tx_proc_avg_ns;
    uint32_t rx_proc_nof;
    float    rx_proc_avg_ns;
    uint32_t rx_sdu_lat_nof;          /* RX (UL) SDU latency: PDU reception to delivery to the upper layer */
    float    rx_sdu_lat_avg_us;
    uint32_t rx_sdu_lat_max_us;
    uint32_t tx_sdu_lat_max_us;       /* TX (DL) SDU latency (sojourn): SDU arrival to hand-over to the lower layer */
    uint32_t rx_integrity_failed;     /* RX PDUs that failed integrity verification */
    uint32_t tx_sdu_lat_nof;
    float    tx_sdu_lat_avg_us;
} aurora_pdcp_rb_ext_t;

/* CU-CP (extension version 6). */
#define AURORA_MAX_MEAS_NEIGH      8   /* neighbour cells kept per UE measurement report */
#define AURORA_MAX_CUCP_CELLS      16  /* served cells of the DUs connected to the CU-CP */
#define AURORA_MAX_AMFS            4
#define AURORA_AMF_NAME_LEN        32  /* amf_name, NUL included */
/* NGAP causes, indexed as OCUDU cause_to_index(): radio network 0..56, transport 57..58, NAS 59..62, protocol
 * 63..69, misc 70..74. */
#define AURORA_NGAP_NOF_CAUSES             75
#define AURORA_NGAP_CAUSE_RADIO_NETWORK    0
#define AURORA_NGAP_CAUSE_TRANSPORT        57
#define AURORA_NGAP_CAUSE_NAS              59
#define AURORA_NGAP_CAUSE_PROTOCOL         63
#define AURORA_NGAP_CAUSE_MISC             70

/* aurora_meas_cell_t.valid bits. */
#define AURORA_MEAS_RSRP           0x1
#define AURORA_MEAS_RSRQ           0x2
#define AURORA_MEAS_SINR           0x4

/* aurora_cucp_ue_t.rrc_state, same values as OCUDU rrc_state. */
#define AURORA_RRC_STATE_IDLE      0
#define AURORA_RRC_STATE_CONNECTED 1
#define AURORA_RRC_STATE_INACTIVE  2

/* RRC re-establishments and RRC connection counts of the CU-CP, summed over its DUs (OCUDU rrc_du_metrics). The
 * means are time-weighted over the interval; the maxima are the largest count seen in the interval. */
typedef struct {
    uint32_t reest_attempts;                    /* interval */
    uint32_t reest_success_with_ue_ctx;         /* interval */
    uint32_t reest_success_without_ue_ctx;      /* interval: fallback to RRC setup */
    uint32_t reest_attempts_total;              /* cumulative */
    uint32_t reest_success_with_ue_ctx_total;   /* cumulative */
    uint32_t reest_success_without_ue_ctx_total;/* cumulative */
    uint32_t conn_cur;                          /* RRC_CONNECTED UEs at the end of the interval */
    uint32_t conn_max;
    float    conn_mean;
    uint32_t inactive_cur;                      /* RRC_INACTIVE UEs at the end of the interval */
    uint32_t inactive_max;
    float    inactive_mean;
} aurora_rrc_stats_t;

/* SSB quantities of one cell in a UE measurement report. Only the quantities flagged in valid were reported. */
typedef struct {
    float    rsrp_dbm;                /* SS-RSRP, dBm */
    float    rsrq_db;                 /* SS-RSRQ, dB */
    float    sinr_db;                 /* SS-SINR, dB */
    uint16_t pci;
    uint8_t  valid;                   /* AURORA_MEAS_* bits */
    uint8_t  _pad;
} aurora_meas_cell_t;

/* Last RRC measurement report of one UE (CU-CP). Indexed by CU-CP UE index % MAX_NO_UEs; valid == 0 means unused. */
typedef struct {
    uint32_t           valid;
    uint32_t           cu_cp_ue_index;
    uint32_t           rnti;
    uint32_t           nof_reports;   /* interval */
    uint16_t           serving_pci;
    uint16_t           nof_neigh;     /* entries of neigh[], in report order, truncated to AURORA_MAX_MEAS_NEIGH */
    aurora_meas_cell_t serving;
    aurora_meas_cell_t neigh[AURORA_MAX_MEAS_NEIGH];
} aurora_ue_meas_t;

/* One UE of the CU-CP. The masked IMEISV (from NGAP) is a device identifier. */
typedef struct {
    uint32_t valid;
    uint16_t rnti;
    uint16_t pci;                     /* PCell */
    uint64_t gnb_du_id;
    uint8_t  rrc_state;               /* AURORA_RRC_STATE_* */
    uint8_t  has_imeisv;
    uint16_t _pad;
    uint32_t cu_cp_ue_index;
    uint64_t masked_imeisv;           /* valid if has_imeisv */
} aurora_cucp_ue_t;

/* One served cell of a DU connected to the CU-CP (F1 Setup / gNB-DU Configuration Update). */
typedef struct {
    uint64_t gnb_du_id;
    uint64_t nci;                     /* NR cell identity, 36 bits */
    uint32_t plmn;                    /* PLMN identity, BCD (OCUDU plmn_identity::to_bcd()) */
    uint16_t pci;
    uint16_t valid;
} aurora_cucp_cell_t;

/* One AMF of the CU-CP (NGAP). PDU session counters are summed over every S-NSSAI. */
typedef struct {
    char     amf_name[AURORA_AMF_NAME_LEN];
    uint32_t valid;
    uint32_t amf_index;
    uint32_t connected;
    uint32_t up_events;               /* interval: transitions to connected */
    uint32_t down_events;             /* interval: transitions to disconnected */
    uint32_t pdu_requested_total;     /* cumulative: PDU sessions requested to set up */
    uint32_t pdu_setup_total;         /* cumulative: PDU sessions set up */
    uint32_t pdu_failed_total;        /* cumulative: PDU sessions that failed to set up */
    uint32_t pdu_requested;           /* interval */
    uint32_t pdu_setup;               /* interval */
    uint32_t pdu_failed;              /* interval */
    uint32_t cn_paging_total;         /* cumulative: CN-initiated paging requests */
    uint32_t cn_paging;               /* interval */
    uint32_t pdu_failed_by_cause_total[AURORA_NGAP_NOF_CAUSES]; /* cumulative, AURORA_NGAP_CAUSE_* index */
    uint32_t pdu_failed_by_cause[AURORA_NGAP_NOF_CAUSES];       /* interval */
} aurora_ngap_amf_t;

/* L1 FAPI P7 PDU types (aurora_l1_fapi_sector_t.dl_pdus[] / ul_pdus[]), in FAPI variant order. */
#define AURORA_L1_FAPI_DL_PDCCH    0
#define AURORA_L1_FAPI_DL_PDSCH    1
#define AURORA_L1_FAPI_DL_CSI_RS   2
#define AURORA_L1_FAPI_DL_SSB      3
#define AURORA_L1_FAPI_DL_PRS      4
#define AURORA_L1_FAPI_DL_PDU_TYPES 5
#define AURORA_L1_FAPI_UL_PRACH    0
#define AURORA_L1_FAPI_UL_PUSCH    1
#define AURORA_L1_FAPI_UL_PUCCH    2
#define AURORA_L1_FAPI_UL_SRS      3
#define AURORA_L1_FAPI_UL_PDU_TYPES 4
/* UCI.indication kinds (aurora_l1_fapi_sector_t.uci_ind[]). */
#define AURORA_L1_FAPI_UCI_PUSCH      0
#define AURORA_L1_FAPI_UCI_PUCCH_F0F1 1
#define AURORA_L1_FAPI_UCI_PUCCH_F234 2
#define AURORA_L1_FAPI_UCI_KINDS      3

/* L1 FAPI P7 boundary of one sector (cell) of the DU process, seen by the MAC-side FAPI translators: SLOT.indication
 * timing, P7 requests sent to the L1, UL indications, RACH.indication and ERROR.indication. Filled by any FAPI L1,
 * e.g. the NVIDIA Aerial L1 through the Aerial plugin. Interval values, except valid and numerology. Times use the
 * DU monotonic clock at the translator. All min/avg/max are 0 when their count is 0. */
typedef struct {
    uint32_t valid;                   /* 1 once the sector has exchanged a FAPI message */
    uint32_t numerology;              /* of the last SLOT.indication */
    uint32_t slot_ind;                /* SLOT.indications */
    uint32_t slot_missed;             /* slots skipped between consecutive SLOT.indications */
    uint32_t slot_non_advancing;      /* SLOT.indications that repeat or go back */
    uint32_t slot_interval_min_ns;    /* time between consecutive SLOT.indications */
    uint32_t slot_interval_max_ns;
    float    slot_interval_avg_ns;
    float    slot_jitter_avg_ns;      /* |interval - nominal slot x slots advanced| */
    uint32_t slot_jitter_max_ns;
    uint32_t dl_tti_req;              /* DL_TTI.requests */
    uint32_t ul_tti_req;              /* UL_TTI.requests */
    uint32_t ul_dci_req;              /* UL_DCI.requests */
    uint32_t tx_data_req;             /* TX_Data.requests */
    uint32_t dl_pdus[AURORA_L1_FAPI_DL_PDU_TYPES]; /* DL_TTI.request PDUs, AURORA_L1_FAPI_DL_* */
    uint32_t ul_pdus[AURORA_L1_FAPI_UL_PDU_TYPES]; /* UL_TTI.request PDUs, AURORA_L1_FAPI_UL_* */
    uint32_t ul_dci_pdcch;            /* UL_DCI.request PDCCH PDUs */
    uint32_t tx_data_pdus;            /* TX_Data.request PDUs */
    uint32_t _pad0;
    uint64_t tx_data_bytes;           /* TX_Data.request payload bytes */
    uint32_t rx_data_ind;             /* RX_Data.indications */
    uint32_t rx_data_empty;           /* RX_Data.indications with an empty TB (not decoded) */
    uint64_t rx_data_bytes;           /* RX_Data.indication TB bytes */
    uint32_t crc_ind;                 /* CRC.indications */
    uint32_t crc_ko;                  /* CRC.indications with a failed TB CRC */
    uint32_t uci_ind[AURORA_L1_FAPI_UCI_KINDS]; /* UCI.indications, AURORA_L1_FAPI_UCI_* */
    uint32_t srs_ind;                 /* SRS.indications */
    uint32_t rach_ind;                /* RACH.indications (PRACH occasions with a detection) */
    uint32_t prach_preambles;         /* preambles over every RACH.indication */
    aurora_ul_power_t prach_pwr;      /* preamble power, dBFS */
    aurora_ul_power_t prach_rssi;     /* occasion average RSSI, dBFS */
    aurora_ul_power_t prach_snr;      /* occasion average SNR, dB */
    float    prach_ta_avg_tc;         /* preamble timing advance, Tc units */
    uint32_t prach_ta_max_tc;
    uint32_t ul_lag_nof;              /* CRC/UCI.indications with a lag sample */
    float    ul_lag_avg_slots;        /* last SLOT.indication slot - CRC/UCI.indication slot */
    uint32_t ul_lag_max_slots;
    uint32_t err_ind;                 /* ERROR.indications (breakdown pooled in ext.sched_err_ind) */
} aurora_l1_fapi_sector_t;

/* One cell scheduled by the DU (Version 10), from the scheduler result of every slot of the cell. Interval values,
 * except pci and the PRB counts. */
typedef struct {
    uint16_t pci;
    uint16_t valid;
    uint32_t nof_dl_prbs;             /* PRBs of the cell (DL / UL BWP) */
    uint32_t nof_ul_prbs;
    uint32_t sched_slots;             /* slots the scheduler ran for the cell */
    uint32_t dl_slots;                /* slots with DL symbols */
    uint32_t ul_slots;                /* slots with UL symbols */
    uint32_t sched_latency_max_us;    /* scheduler decision latency */
    float    sched_latency_avg_us;
    uint32_t dl_grants;               /* PDSCH UE grants (new transmissions and retransmissions) */
    uint32_t ul_grants;               /* PUSCH UE grants */
    uint32_t dl_retx_grants;
    uint32_t ul_retx_grants;
    uint64_t dl_prbs;                 /* PRBs over every grant */
    uint64_t ul_prbs;
    uint64_t dl_tbs_bytes;            /* TB bytes over every grant */
    uint64_t ul_tbs_bytes;
    float    dl_mcs_avg;              /* per grant */
    float    ul_mcs_avg;
    float    dl_prb_util_pct;         /* dl_prbs / (nof_dl_prbs * dl_slots) */
    float    ul_prb_util_pct;
    uint32_t nof_ues;                 /* MAC UEs with this PCell (gauge) */
    uint32_t _pad;
} aurora_du_cell_t;

/* F1-C traffic of one DU association of the CU-CP (Version 10). Interval values, except gnb_du_id, links_up. */
typedef struct {
    uint64_t gnb_du_id;               /* from F1 Setup; 0 until then */
    uint32_t valid;
    uint32_t links_up;                /* 1 from the F1 Setup Response until the association closes */
    uint64_t dl_msgs;                 /* F1AP messages CU-CP -> DU */
    uint64_t ul_msgs;
    uint64_t dl_bytes;                /* encoded F1AP bytes */
    uint64_t ul_bytes;
    uint64_t dl_rrc_msgs;             /* DL / UL RRC Message Transfers */
    uint64_t ul_rrc_msgs;
} aurora_f1c_du_t;

/* A F1AP request without outcome after this time counts as a procedure timeout. */
#define AURORA_F1C_PROC_TIMEOUT_MS 5000

struct aurora_metrics_ext {
    uint32_t version;                 /* AURORA_EXT_VERSION */
    uint32_t size;                    /* sizeof(struct aurora_metrics_ext) */

    aurora_csi_ue_stats_t csi[MAX_NO_UEs];

    /* Handover. Executions per source DU; preparations (N2 inter-gNB source side) are not per DU. */
    uint32_t             ho_du_count;
    uint32_t             _pad0;
    aurora_du_ho_stats_t ho_du[AURORA_MAX_HO_DUS];
    uint32_t             ho_prep_attempts;        /* interval */
    uint32_t             ho_prep_success;         /* interval */
    uint32_t             ho_prep_attempts_total;  /* cumulative */
    uint32_t             ho_prep_success_total;   /* cumulative */

    /* Version 2. Anomaly label set by the anomaly-injector sidecar (ANOMALY "LABEL value=..."), NUL-terminated,
     * [a-z0-9_+-]. Kept until the sidecar sends another one; "normal" until the first. */
    char                 anomaly_label[AURORA_ANOMALY_LABEL_LEN];

    /* Version 3. UL L1 measurements (FAPI CRC.indication / UCI.indication), per UE and over all UEs of the process.
     * The cell values pool every report of the interval (not a mean of the UE means). */
    aurora_ul_phy_ue_stats_t ul_phy[MAX_NO_UEs];
    aurora_ul_power_t        ul_phy_pusch_rsrp;
    aurora_ul_power_t        ul_phy_pusch_rssi;
    aurora_ul_power_t        ul_phy_pucch_rsrp;
    aurora_ul_power_t        ul_phy_pucch_rssi;
    aurora_invalid_uci_t     ul_phy_invalid_uci;
    uint32_t                 _pad1;

    /* Version 4. MAC scheduler: decision latency histogram, failed allocations, UE reconfigurations, FAPI
     * ERROR.indications, per-UE delays and counters (sched_ue[], indexed like mac_ue_stats) and the delays pooled over
     * every sample of every UE (sched_delay[]). All interval values. */
    uint32_t                sched_latency_hist[AURORA_SCHED_LAT_BINS];
    aurora_sched_failed_t   sched_failed;
    uint32_t                sched_ue_reconf;
    aurora_fapi_err_ind_t   sched_err_ind;
    aurora_delay_t          sched_delay[AURORA_SCHED_DELAY_KINDS];
    aurora_sched_ue_stats_t sched_ue[MAX_NO_UEs];

    /* Version 4. DU-high MAC DL slot processing, pooled over the cells of the process: SLOT.indication dequeue to end
     * of slot (wall), SLOT.indication queueing (dequeue), scheduler, FAPI DL_TTI/TX_Data/UL_TTI request build, gap
     * between SLOT.indications and RLC pull. duh_cpu_pct = wall time / (slots x slot duration). UL MAC PDU decode. */
    aurora_lat_t            duh_wall;
    aurora_lat_t            duh_dequeue;
    aurora_lat_t            duh_sched;
    aurora_lat_t            duh_dl_tti;
    aurora_lat_t            duh_tx_data;
    aurora_lat_t            duh_ul_tti;
    aurora_lat_t            duh_slot_ind_gap;
    aurora_lat_t            duh_rlc_pull;
    uint32_t                duh_slots;
    uint32_t                duh_vol_ctxsw;
    uint32_t                duh_invol_ctxsw;
    float                   duh_cpu_pct;
    uint32_t                duh_ul_pdus;
    aurora_lat_t            duh_ul_decode;
    uint32_t                _pad2;

    /* Version 5. RLC and PDCP per bearer (indexed like rlc_rb_stats / pdcp_rb_stats) and per process. RLC MAC pull
     * latency pooled over every pull of every bearer. PDCP CPU percentages summed over the bearers; DL latency = TX
     * SDU sojourn, UL latency = RX SDU latency, pooled over every SDU of every bearer. All interval values. */
    aurora_rlc_rb_ext_t     rlc_rb_ext[MAX_NO_UEs][MAX_RBS_PER_UE];
    aurora_pdcp_rb_ext_t    pdcp_rb_ext[MAX_NO_UEs][MAX_RBS_PER_UE];
    uint32_t                rlc_pull_lat_hist[AURORA_RLC_PULL_LAT_BINS];
    uint32_t                rlc_pull_lat_nof;
    uint32_t                rlc_pull_lat_avg_ns;
    uint32_t                rlc_pull_lat_max_ns;
    float                   pdcp_tx_cpu_pct;
    float                   pdcp_rx_cpu_pct;
    float                   pdcp_cpu_pct;       /* pdcp_tx_cpu_pct + pdcp_rx_cpu_pct */
    uint32_t                pdcp_dl_lat_nof;
    float                   pdcp_dl_lat_avg_us;
    uint32_t                pdcp_dl_lat_max_us;
    uint32_t                pdcp_ul_lat_nof;
    float                   pdcp_ul_lat_avg_us;
    uint32_t                pdcp_ul_lat_max_us;

    /* Version 6. CU-CP: RRC re-establishments and connection counts, UE measurement reports (last report per UE,
     * serving-cell quantities pooled over every report of the interval), UEs, served cells of the DUs and AMFs. The
     * UE, cell and AMF tables are refreshed by the CU-CP once per collection interval. */
    aurora_rrc_stats_t      rrc;
    aurora_ue_meas_t        ue_meas[MAX_NO_UEs];
    aurora_ul_power_t       meas_serving_rsrp;  /* {nof, avg, min, max} in dBm (not dBFS) */
    aurora_ul_power_t       meas_serving_rsrq;  /* dB */
    aurora_ul_power_t       meas_serving_sinr;  /* dB */
    uint32_t                meas_reports;       /* interval: measurement reports */
    uint32_t                meas_neigh_reports; /* interval: neighbour cell entries over every report */
    uint32_t                meas_neigh_best_nof;
    float                   meas_neigh_best_rsrp_avg;      /* mean over reports of the strongest neighbour RSRP */
    uint32_t                meas_ho_margin_nof;
    float                   meas_ho_margin_rsrp_avg;       /* mean of strongest neighbour RSRP - serving RSRP */
    uint32_t                cucp_ue_count;
    uint32_t                cucp_imeisv_count;  /* distinct masked IMEISVs among the UEs */
    aurora_cucp_ue_t        cucp_ue[MAX_NO_UEs];
    uint32_t                cucp_cell_count;
    uint32_t                _pad3;
    aurora_cucp_cell_t      cucp_cell[AURORA_MAX_CUCP_CELLS];
    uint32_t                ngap_amf_count;
    uint32_t                _pad4;
    aurora_ngap_amf_t       ngap_amf[AURORA_MAX_AMFS];
    /* Version 7. L1 FAPI P7 boundary per sector (FAPI sector id = DU cell index). l1_fapi_nof_sectors = highest valid
     * sector + 1. */
    uint32_t                l1_fapi_nof_sectors;
    uint32_t                _pad5;
    aurora_l1_fapi_sector_t l1_fapi[AURORA_MAX_RC_CELLS];
    /* Version 8. byte_buffer segment pool of the process (DU-high, CU: MAC/RLC/PDCP/F1/GTP-U), sampled once per
     * interval, in segments. free is the central cache plus the local cache of the publishing thread; segments held in
     * the local caches of other worker threads count as used. central_min is the lowest central cache size seen at a
     * publish since the process started. */
    uint64_t                bufpool_capacity_segments;
    uint64_t                bufpool_free_segments_approx;
    uint64_t                bufpool_central_cache_segments;
    uint64_t                bufpool_central_cache_min_segments;
    /* Version 9. Per-UE counters (ue_ext[], indexed like mac_ue_stats) and the HO execution attempts of source DUs
     * that found no free ho_du[] entry (cumulative). */
    aurora_ue_ext_t         ue_ext[MAX_NO_UEs];
    uint32_t                ho_du_overflow;
    uint32_t                _pad6;
    /* Version 10. DU: the cells the DU schedules (du_cell_count valid entries, in order of their first slot) and the
     * PCell PCI of every MAC UE slot (indexed like mac_ue_stats, AURORA_UE_PCI_UNKNOWN when free or unknown).
     * CU: the CU-CP UE index + 1 of every CU-UP UE slot (indexed like pdcp_stats / gtp_tunnel_stats, 0 when unknown),
     * linked through the gNB-CU-CP UE E1AP ID when CU-CP and CU-UP share the process, and the F1-C traffic per DU
     * association. */
    uint32_t                du_cell_count;
    uint32_t                f1c_du_count;
    aurora_du_cell_t        du_cell[AURORA_MAX_DU_CELLS];
    uint32_t                ue_pci[MAX_NO_UEs];
    uint32_t                cu_up_ue_cucp_index[MAX_NO_UEs];
    aurora_f1c_du_t         f1c_du[AURORA_MAX_F1C_DUS];
};

/* One F1AP elementary procedure (request / response) over the collection interval. */
typedef struct {
    uint32_t attempts;        /* requests */
    uint32_t success;         /* successful outcomes */
    uint32_t failure;         /* unsuccessful outcomes */
    uint32_t latency_max_us;  /* request to outcome, matched by gNB-CU UE F1AP ID or transaction ID */
    float    latency_avg_us;
    uint32_t _pad0;
} aurora_f1c_proc_stats_t;

struct aurora_metrics {
    ran_type_t ran_type;
    uint32_t collection_interval_ms;  // Configured collection interval in milliseconds
    
    // Backhaul traffic metrics (L3 PDCP level) - aggregated across all UEs
    uint64_t bhtx_in_size;   // DL traffic from BH at L3 entering the queue (rxsdu_bytes total)
    uint64_t bhtx_out_size;  // DL traffic at L3 leaving the queue (txsdu_bytes total)
    
    // Backhaul RX traffic metrics (L3 PDCP level) - aggregated across all UEs
    uint64_t bhrx_in_size;   // UL traffic from L3 at exit to core queue (queue an outgoing UL packet for the core into the egress queue)
    uint64_t bhrx_out_size;  // UL traffic at L3 leaving the queue (the UL packet is actually transmitted on the network)
    
    // CU-DU interface traffic metrics (F1 interface) - aggregated across all UEs
    uint64_t mhtx_in_size;   // DL traffic from CU to DU entering the queue (PDCP SDU->PDU conversion)
    uint64_t mhtx_out_size;  // DL traffic from CU to DU leaving the queue (F1 transmission)
    uint64_t mhrx_in_size;   // UL traffic from DU to CU entering the queue (PDCP PDU reception from F1)
    uint64_t mhrx_out_size;  // UL traffic from DU to CU leaving the queue (F1 transmission)
    
    // F1-RLC interface traffic metrics - aggregated across all UEs
    uint64_t f1u_rlc_size;   // Downlink traffic from f1 to rlc
    uint64_t rlc_f1_size;    // Uplink traffic from rlc to f1
    
    // RLC-MAC interface traffic metrics - aggregated across all UEs
    uint64_t rlc_mac_size;   // Downlink traffic from rlc to mac
    uint64_t mac_rlc_size;   // Uplink traffic from mac to rlc
    uint64_t mac_dl_bo;      // DL buffer occupancy in MAC layer
    
    // HARQ metrics (DU side) - aggregated across all UEs
    uint64_t dl_harq_ack;        // Total HARQ ACKs
    uint64_t dl_harq_nack;       // Total HARQ NACKs (NACK + DTX)
    uint64_t dl_harq_total;      // Total HARQ reports
    double dl_harq_loss_rate;    // NACK to total ratio
    uint32_t dl_harq_max_cons;   // Maximum consecutive NACKs
    
    // CRC metrics (DU side, UL) - aggregated across all UEs
    uint64_t ul_crc_loss;        // Total CRC losses
    uint64_t ul_crc_total;       // Total CRC reports
    double ul_crc_loss_rate;     // Loss to total ratio
    
    // FAPI metrics - detailed FAPI-level metrics
    uint32_t fapi_dl_total_pdsch_count;
    uint64_t fapi_dl_total_pdsch_size;  // Accumulator for calculating average
    float fapi_dl_avg_pdsch;
    uint32_t fapi_ul_total_pusch_count;
    uint64_t fapi_ul_total_pusch_size;  // Accumulator for calculating average
    float fapi_ul_avg_pusch;
    uint32_t fapi_ue_count;

    // SINR aggregate metrics: minimum, maximum, and mean SINR (dB) across all active UEs.
    // Computed from per-UE mac_ue_stats[].pusch_snr each scheduling round
    float sinr_min;     // MIN SINR (dB) amongst all active UEs
    float sinr_max;     // MAX SINR (dB) amongst all active UEs
    float sinr_avg;     // Average SINR (dB) across all active UEs

    // CSI (CQI) aggregate metrics: minimum, maximum, and mean wideband CQI across all active UEs.
    // Computed from per-UE mac_ue_stats[].wb_cqi each scheduling round
    uint8_t csi_min;    // MIN wideband CQI reported amongst all active UEs
    uint8_t csi_max;    // MAX wideband CQI reported amongst all active UEs
    float   csi_avg;    // Average wideband CQI across all active UEs

    // RI (Rank Indicator) aggregate metrics: minimum, maximum, and mean Rank Indicator
    // across all active UEs. Computed from per-UE mac_ue_stats[].ri each scheduling round
    // (already captured from CSI reports; see aurora::on_csi_report).
    uint8_t ri_min;     // MIN Rank Indicator reported amongst all active UEs
    uint8_t ri_max;     // MAX Rank Indicator reported amongst all active UEs
    float   ri_avg;     // Average Rank Indicator across all active UEs

    // TA (Timing Advance) aggregate metrics (units of Tc): min, max, and mean per-UE UL
    // timing-advance command across all active UEs. Derived from the PUSCH/CRC timing
    // estimate (crc.time_advance_offset), the general UL TA -- see aurora::on_ta_update.
    int16_t ta_min;     // MIN TA command (Tc) amongst all active UEs
    int16_t ta_max;     // MAX TA command (Tc) amongst all active UEs
    float   ta_avg;     // Average TA command (Tc) across all active UEs

    // SRS-based TA aggregate metrics (units of Tc): separate UL reference signal from ta_*
    // above -- from srs_indication.time_advance_offset. See aurora::on_srs_ta_update.
    int16_t srs_ta_min; // MIN SRS-based TA (Tc) amongst all active UEs
    int16_t srs_ta_max; // MAX SRS-based TA (Tc) amongst all active UEs
    float   srs_ta_avg; // Average SRS-based TA (Tc) across all active UEs

    // PUCCH-based TA aggregate metrics (units of Tc): from the PUCCH UCI timing estimate
    // (uci action.time_advance_offset, non-PUSCH). See aurora::on_pucch_ta_update.
    int16_t pucch_ta_min; // MIN PUCCH-based TA (Tc) amongst all active UEs
    int16_t pucch_ta_max; // MAX PUCCH-based TA (Tc) amongst all active UEs
    float   pucch_ta_avg; // Average PUCCH-based TA (Tc) across all active UEs

    // BSR aggregate metrics: minimum, maximum, and mean Buffer Status Report value across all active UEs.
    // Computed from per-UE mac_ue_stats[].bsr each scheduling round
    uint32_t bsr_min;   // Min Buffer Status Report value amongst all active UEs
    uint32_t bsr_max;   // Max Buffer Status Report value amongst all active UEs
    float    bsr_avg;   // Average BSR value across all active UEs

    // FAPI DL per-PDU aggregate metrics: min/max/avg of MCS, PRB allocation, and TBS for all DL scheduled PDSCHs.
    // Updated per PDSCH PDU in gNB_scheduler_dlsch.c
    uint8_t  dl_fapi_mcs_max;    // Max MCS amongst all DL scheduled PDSCHs
    uint8_t  dl_fapi_mcs_min;    // Min MCS amongst all DL scheduled PDSCHs
    float    dl_fapi_mcs_avg;    // Average MCS across all DL scheduled PDSCHs
    uint32_t dl_fapi_prb_max;    // Max PRB allocation amongst all DL scheduled PDSCHs
    uint32_t dl_fapi_prb_min;    // Min PRB allocation amongst all DL scheduled PDSCHs
    float    dl_fapi_prb_avg;    // Average PRB allocation for DL
    uint32_t dl_fapi_tbs_max;    // Max TBS amongst all DL scheduled PDSCHs
    uint32_t dl_fapi_tbs_min;    // Min TBS amongst all DL scheduled PDSCHs
    float    dl_fapi_tbs_avg;    // Average TBS for DL (per PDSCH)

    // FAPI UL per-PDU aggregate metrics: min/max/avg of MCS, PRB allocation, and TBS for all UL scheduled PUSCHs.
    // Updated per PUSCH PDU in gNB_scheduler_ulsch.c
    uint8_t  ul_fapi_mcs_max;    // Max MCS amongst all UL scheduled PUSCHs
    uint8_t  ul_fapi_mcs_min;    // Min MCS amongst all UL scheduled PUSCHs
    float    ul_fapi_mcs_avg;    // Average MCS across all UL scheduled PUSCHs
    uint32_t ul_fapi_prb_max;    // Max PRB allocation amongst all UL scheduled PUSCHs
    uint32_t ul_fapi_prb_min;    // Min PRB allocation amongst all UL scheduled PUSCHs
    float    ul_fapi_prb_avg;    // Average PRB allocation for UL
    uint32_t ul_fapi_tbs_max;    // Max TBS amongst all UL scheduled PUSCHs
    uint32_t ul_fapi_tbs_min;    // Min TBS amongst all UL scheduled PUSCHs
    float    ul_fapi_tbs_avg;    // Average TBS for UL (per PUSCH)


    // Packet-size histograms for traffic flow statistical analysis.
    // Each histogram records per-packet (or per-sample) sizes within the collection interval.
    // aurora_reader derives: min, max, mean, range, IQR, variance, std_dev, skewness, kurtosis, outliers.
    aurora_hist_t hist_bhtx_in;    // Bhtx_in  — BH DL ingress packet sizes
    aurora_hist_t hist_bhtx_out;   // Bhtx_out — BH DL egress packet sizes
    aurora_hist_t hist_bhrx_in;    // Bhrx_in  — BH UL ingress packet sizes
    aurora_hist_t hist_bhrx_out;   // Bhrx_out — BH UL egress packet sizes
    aurora_hist_t hist_mhtx_in;    // Mhtx_in  — MH DL (CU→DU) ingress PDU sizes
    aurora_hist_t hist_mhtx_out;   // Mhtx_out — MH DL (CU→DU) egress PDU sizes
    aurora_hist_t hist_mhrx_in;    // Mhrx_in  — MH UL (DU→CU) ingress PDU sizes
    aurora_hist_t hist_mhrx_out;   // Mhrx_out — MH UL (DU→CU) egress PDU sizes
    aurora_hist_t hist_f1u_rlc;    // F1u_rlc  — F1-U→RLC DL PDU sizes
    aurora_hist_t hist_rlc_f1;     // Rlc_f1   — RLC→F1-U UL PDU sizes
    aurora_hist_t hist_rlc_mac;    // Rlc_mac  — RLC→MAC DL PDU sizes
    aurora_hist_t hist_mac_rlc;    // Mac_rlc  — MAC→RLC UL PDU sizes
    aurora_hist_t hist_mac_dl_bo;  // Mac_dl_bo — MAC DL buffer occupancy samples

    // Shift-type histograms for FAPI MCS/PRB (used by Procedure-2 in aurora_reader)
    // DL MCS: shift=2 (BUCKET=4), bin i covers [4*i, 4*(i+1)-1]; 16 bins → [0,3]..[60,63]
    aurora_hist_t hist_dl_fapi_mcs;
    // DL PRB: shift=5 (BUCKET=32), bin i covers [32*i, 32*(i+1)-1]; 16 bins → [0,31]..[480,511]
    aurora_hist_t hist_dl_fapi_prb;
    // UL MCS: shift=2 (BUCKET=4)
    aurora_hist_t hist_ul_fapi_mcs;
    // UL PRB: shift=5 (BUCKET=32)
    aurora_hist_t hist_ul_fapi_prb;

    /* -------------------------------------------------------
     * Per-UE FAPI metrics
     * Per-RNTI snapshot of the last scheduled DL/UL PDU parameters
     * (MCS, PRB count, TBS). Indexed by rnti % MAX_NO_UEs; rnti=0 means slot unused.
     * ------------------------------------------------------- */
    aurora_fapi_ue_metrics_t fapi_ue_metrics[MAX_NO_UEs];

    /* -------------------------------------------------------
     * KPM cell-level metrics (O-RAN WG3 Key Performance Measurements)
     * 12 standard O-RAN measurements automatically recomputed in
     * aurora_recompute_ue_aggregates() from MAC/PDCP aggregates.
     * ------------------------------------------------------- */
    uint32_t kpm_metric_count;
    aurora_kpm_metric_t kpm_metrics[AURORA_MAX_KPM_METRICS];

    /* -------------------------------------------------------
     * Radio Control cell metrics
     * Per-cell RSRP, SINR, load percentage, and interference level derived
     * from UE aggregates. Handover attempt/success counters updated via
     * aurora_update_rc_handover().
     * ------------------------------------------------------- */
    uint32_t rc_cell_count;
    aurora_rc_stats_t rc_metrics[AURORA_MAX_RC_CELLS];

    /* --- Phase 1: Active UE count (recomputed each interval) --- */
    uint32_t active_ue_count;     // Number of UEs with non-zero RNTI this interval

    /* --- Phase 3: Cell-level scheduler health --- */
    float    sched_loop_avg_us;      // Average scheduler loop execution time (microseconds)
    uint64_t sched_loop_max_us;      // Worst-case scheduler loop execution time (microseconds)
    float    dl_prb_utilization_pct; // DL PRB utilization % this interval (total_dl_prbs / max_prbs)
    float    ul_prb_utilization_pct; // UL PRB utilization % this interval (total_ul_prbs / max_prbs)

    /* --- Phase 5: Interface health and UE churn --- */
    float    f1u_dl_loss_rate;  // DL F1-U loss rate estimate (f1u_rlc_size vs rlc_mac_size delta ratio)
    uint32_t ue_attach_count;   // UE attach/context-setup events this interval
    uint32_t ue_detach_count;   // UE detach/release events this interval
    uint32_t du_count;          // CU-side: number of DUs currently connected (RRC rrc->num_dus
                                 // gauge, mirrored here via aurora_update_du_count() -- see
                                 // rrc_cell_management.c's rrc_add_du()/rrc_rm_du())

    aurora_mac_ue_stats_t mac_ue_stats[MAX_NO_UEs]; // Store stats for up to 'MAX_NO_UEs' UEs (indexed by RNTI)
    aurora_rlc_radio_bearer_stats_t rlc_rb_stats[MAX_NO_UEs][MAX_RBS_PER_UE]; // Store stats for up to 'MAX_NO_UEs' UEs and MAX_RBS_PER_UE RBs per UE
    aurora_pdcp_radio_bearer_stats_t pdcp_rb_stats[MAX_NO_UEs][MAX_RBS_PER_UE]; // Store stats for up to 'MAX_NO_UEs' UEs and MAX_RBS_PER_UE RBs per UE
    aurora_gtp_tunnel_stats_t gtp_tunnel_stats[MAX_NO_UEs][MAX_RBS_PER_UE]; // Store GTP tunnel stats for up to 'MAX_NO_UEs' UEs and MAX_RBS_PER_UE RBs per UE
    
    uint64_t timestamp_us;  // Timestamp in microseconds since epoch when metrics were last updated

    /* Process resource usage (as reported by getrusage()) */
    uint64_t ru_utime_us;    // User CPU time in microseconds
    uint64_t ru_stime_us;    // System CPU time in microseconds
    uint64_t ru_maxrss_kb;   // Maximum resident set size (kB)
    uint64_t ru_minflt;      // Page reclaims (minor faults)
    uint64_t ru_majflt;      // Page faults (major)
    uint64_t ru_inblock;     // Block input operations
    uint64_t ru_oublock;     // Block output operations
    uint64_t ru_nvcsw;       // Voluntary context switches
    uint64_t ru_nivcsw;      // Involuntary context switches

    /* -------------------------------------------------------
     * Per-thread runtime metrics (Phase 2 extension)
     * Scheduling latency histograms and derived statistics for
     * all named worker threads (up to AURORA_MAX_MONITORED_THREADS).
     * Populated by the aurora_thread procfs/eBPF collector.
     * ------------------------------------------------------- */
    aurora_thread_stats_t thread_stats;

    /* -------------------------------------------------------
     * F1-C (F1AP) interface. DL = CU-CP -> DU, UL = DU -> CU-CP.
     * Every F1AP message is counted once per process, at the F1-C gateway.
     * ------------------------------------------------------- */
    uint64_t f1c_dl_msgs;            /* F1AP messages, interval */
    uint64_t f1c_ul_msgs;
    uint64_t f1c_dl_bytes;           /* encoded F1AP bytes, interval */
    uint64_t f1c_ul_bytes;
    uint32_t f1c_dl_bytes_max;       /* largest F1AP message, interval */
    uint32_t f1c_ul_bytes_max;
    uint64_t f1c_dl_rrc_msgs;        /* DL RRC Message Transfer (SRB traffic carried by F1-C) */
    uint64_t f1c_ul_rrc_msgs;        /* UL RRC Message Transfer */
    uint64_t f1c_dl_rrc_bytes;
    uint64_t f1c_ul_rrc_bytes;
    uint32_t f1c_decode_errors;      /* received F1AP PDUs that failed to decode */
    uint32_t f1c_init_ul_rrc;        /* Initial UL RRC Message Transfer (new UEs) */
    uint32_t f1c_paging;             /* Paging messages */
    uint32_t f1c_ue_ctx_release_req; /* DU-initiated UE Context Release Requests */
    uint32_t f1c_resets;             /* F1 Reset procedures */
    uint32_t f1c_error_indications;  /* Error Indication messages */
    uint32_t f1c_proc_timeouts;      /* requests without outcome after AURORA_F1C_PROC_TIMEOUT_MS */
    uint32_t f1c_links_up;           /* F1 links established (gauge) */
    aurora_f1c_proc_stats_t f1c_f1_setup;
    aurora_f1c_proc_stats_t f1c_ue_ctx_setup;
    aurora_f1c_proc_stats_t f1c_ue_ctx_mod;
    aurora_f1c_proc_stats_t f1c_ue_ctx_release;   /* Release Command -> Complete */

    /* -------------------------------------------------------
     * F1-U (NR-U) interface, counted once per process (CU-UP side
     * when a CU-UP is present, DU side otherwise). Interval values.
     * ------------------------------------------------------- */
    uint64_t f1u_dl_pdus;            /* NR-U DL PDUs */
    uint64_t f1u_ul_pdus;            /* NR-U UL PDUs */
    uint32_t f1u_dl_dropped;         /* DL PDUs dropped in F1-U */
    uint32_t f1u_ul_dropped;         /* UL PDUs dropped in F1-U */
    uint32_t f1u_dl_discards;        /* PDCP SDU discards requested towards the DU */
    uint32_t f1u_dds;                /* DL Data Delivery Status messages */
    uint32_t f1u_dds_failures;       /* DL Data Delivery Status that could not be handled */
    uint32_t _f1u_pad0;

    /* -------------------------------------------------------
     * Phase 6: seqlock for torn-read-free reads.
     *
     * Single writer (the publishing process), many readers. Odd = a write is in progress (readers must not
     * trust the snapshot); even = stable. The writer increments `seq` to odd before touching any field of
     * this interval and back to even after `timestamp_us` has been written (see
     * detail::publish_interval()/aurora_seq_begin_write()/aurora_seq_end_write()). Readers call
     * aurora_seq_read_begin() before copying any field out of a live segment and aurora_seq_read_retry()
     * after; a torn/concurrent read is detected (not prevented) and must be retried.
     *
     * This replaces the older "poll until timestamp_us changes, accept whatever you read" convention (see
     * the comment at the top of aurora_publish.cpp): that convention could still hand a reader a mix of two
     * consecutive intervals if it sampled mid-write. The seqlock catches that case instead of silently
     * returning torn data.
     * ------------------------------------------------------- */
    uint32_t seq;

    /* OCUDU extension, see struct aurora_metrics_ext. Must stay the last member. */
    struct aurora_metrics_ext ext;
};

/* ---- Seqlock helpers (single writer / many readers). GCC/Clang builtins so the same inline code works
 * unchanged from both the C reader/collectors and the C++ core -- no <stdatomic.h>/<atomic> mismatch. ---- */

/* Writer: call before writing any field of this interval's snapshot. */
static inline void aurora_seq_begin_write(struct aurora_metrics *m)
{
    __atomic_add_fetch(&m->seq, 1, __ATOMIC_RELEASE); /* now odd: write in progress */
}

/* Writer: call after every field, including timestamp_us, has been written. */
static inline void aurora_seq_end_write(struct aurora_metrics *m)
{
    __atomic_add_fetch(&m->seq, 1, __ATOMIC_RELEASE); /* now even: stable again */
}

/* Reader: call before copying anything out of a live (attached) segment. Spins briefly while a write is
 * in progress (odd) -- the writer's critical section is a handful of microseconds. Returns the sequence
 * number to pass to aurora_seq_read_retry() once the copy is done. */
static inline uint32_t aurora_seq_read_begin(const struct aurora_metrics *m)
{
    uint32_t s;
    do {
        s = __atomic_load_n(&m->seq, __ATOMIC_ACQUIRE);
    } while (s & 1u);
    return s;
}

/* Reader: call after copying. Returns true if the copy must be discarded and retried (the writer ran
 * concurrently, so some fields may be a mix of two consecutive intervals). */
static inline bool aurora_seq_read_retry(const struct aurora_metrics *m, uint32_t start)
{
    return __atomic_load_n(&m->seq, __ATOMIC_ACQUIRE) != start;
}

void aurora_hist_record(aurora_hist_t *hist, uint32_t val);
void aurora_hist_record_shift(aurora_hist_t *hist, uint32_t val, int shift);

/* Attach read-only (SHM_RDONLY, consumer side) to an existing segment. Returns NULL on failure. */
struct aurora_metrics *aurora_get_metrics_by_key(key_t shm_key);

/* Wall-clock timestamp in microseconds since epoch. */
uint64_t aurora_get_current_timestamp_us(void);

#ifdef __cplusplus
}
#endif

#endif /* OCUDU_AURORA_SHM_H */

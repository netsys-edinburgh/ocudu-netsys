// AURORA process-private accumulators.
//
// Hooks (aurora_hooks.cpp) write these with relaxed atomics from any thread. The publisher thread
// (aurora_publish.cpp) drains them once per collection interval into the shared-memory `aurora_metrics`.

#pragma once

#include "aurora_shm.h"
#include "ocudu/aurora/aurora.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>

namespace ocudu {
namespace aurora {
namespace detail {

constexpr unsigned max_harq_ids     = 16;
constexpr unsigned max_rc_cells     = AURORA_MAX_RC_CELLS;
constexpr unsigned nof_hist_bins    = AURORA_HIST_BINS;
constexpr unsigned max_gtp_tunnels  = max_rbs_per_ue;
constexpr uint32_t u32_max          = std::numeric_limits<uint32_t>::max();
constexpr unsigned dl_harq_round_nb = 5; ///< Size of the OAI dl_harq[]/ul_harq[] arrays.
constexpr unsigned max_lcids        = 64;

inline unsigned ue_slot(unsigned ue_index)
{
  return ue_index % max_nof_ues;
}

template <typename T>
inline void atomic_max(std::atomic<T>& a, T v)
{
  T cur = a.load(std::memory_order_relaxed);
  while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
  }
}

template <typename T>
inline void atomic_min(std::atomic<T>& a, T v)
{
  T cur = a.load(std::memory_order_relaxed);
  while (v < cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
  }
}

inline void add(std::atomic<uint64_t>& a, uint64_t v)
{
  a.fetch_add(v, std::memory_order_relaxed);
}
inline void add(std::atomic<uint32_t>& a, uint32_t v)
{
  a.fetch_add(v, std::memory_order_relaxed);
}

template <typename T>
inline void set(std::atomic<T>& a, T v)
{
  a.store(v, std::memory_order_relaxed);
}

template <typename T>
inline T get(const std::atomic<T>& a)
{
  return a.load(std::memory_order_relaxed);
}

template <typename T>
inline T take(std::atomic<T>& a, T reset_value = T{})
{
  return a.exchange(reset_value, std::memory_order_relaxed);
}

/// Interval histogram, same binning as aurora_hist_record()/aurora_hist_record_shift().
struct hist_acc {
  std::array<std::atomic<uint32_t>, nof_hist_bins> bins{};
  std::atomic<uint32_t>                             count{0};
  std::atomic<uint32_t>                             min_val{u32_max};
  std::atomic<uint32_t>                             max_val{0};
  std::atomic<uint64_t>                             sum{0};

  /// shift < 0 selects the exponential byte-size binning, otherwise bucket = 2^shift.
  void record(uint32_t val, int shift = -1);
  /// Moves the interval content into `out` and resets the accumulator.
  void drain(aurora_hist_t& out);
};

/// DU-high MAC DL slot processing stage.
enum duh_stage : unsigned { duh_wall, duh_dequeue, duh_sched, duh_dl_tti, duh_tx_data, duh_ul_tti, duh_slot_ind_gap,
                            duh_rlc_pull, nof_duh_stages };

/// Running min/max/sum/count of an interval quantity.
struct stat_acc {
  std::atomic<uint32_t> count{0};
  std::atomic<uint64_t> sum{0};
  std::atomic<uint32_t> min_val{u32_max};
  std::atomic<uint32_t> max_val{0};

  void record(uint32_t v)
  {
    add(count, 1U);
    add(sum, uint64_t{v});
    atomic_min(min_val, v);
    atomic_max(max_val, v);
  }
  void reset()
  {
    set(count, 0U);
    set(sum, uint64_t{0});
    set(min_val, u32_max);
    set(max_val, 0U);
  }
};

/// Interval count/sum/max of a latency, without the min CAS of stat_acc (hot paths: RLC pulls, PDCP SDUs).
struct sum_max_acc {
  std::atomic<uint32_t> count{0};
  std::atomic<uint64_t> sum{0};
  std::atomic<uint64_t> max_val{0};

  void record(uint64_t v)
  {
    add(count, 1U);
    add(sum, v);
    atomic_max(max_val, v);
  }
  void reset()
  {
    set(count, 0U);
    set(sum, uint64_t{0});
    set(max_val, uint64_t{0});
  }
};

/// Interval count/min/max/sum of a dB quantity, held in milli-dB (C++17 has no atomic floating-point add).
struct db_acc {
  std::atomic<uint32_t> count{0};
  std::atomic<int64_t>  sum_mdb{0};
  std::atomic<int32_t>  min_mdb{std::numeric_limits<int32_t>::max()};
  std::atomic<int32_t>  max_mdb{std::numeric_limits<int32_t>::min()};

  void record(float db)
  {
    // Clamp before the conversion: FAPI power values are bounded, but a corrupt one must not overflow int32.
    auto mdb = static_cast<int32_t>(std::max(-1.0e6F, std::min(1.0e6F, db)) * 1000.0F);
    count.fetch_add(1, std::memory_order_relaxed);
    sum_mdb.fetch_add(mdb, std::memory_order_relaxed);
    atomic_min(min_mdb, mdb);
    atomic_max(max_mdb, mdb);
  }
  void reset()
  {
    set(count, 0U);
    set(sum_mdb, int64_t{0});
    set(min_mdb, std::numeric_limits<int32_t>::max());
    set(max_mdb, std::numeric_limits<int32_t>::min());
  }
};

/// One F1AP elementary procedure (request / response).
struct f1c_proc_acc {
  std::atomic<uint32_t> attempts{0}, success{0}, failure{0};
  stat_acc              latency_us;
};

/// F1AP request waiting for its outcome, for latency and timeout accounting.
struct f1c_pending_request {
  bool     valid    = false;
  unsigned proc     = 0;
  uint64_t key      = 0;
  uint64_t start_ns = 0;
};

/// F1-C (F1AP) interface accumulators. Index 0 = DL (CU-CP -> DU), 1 = UL.
struct f1c_acc {
  std::array<std::atomic<uint64_t>, 2> msgs{}, bytes{}, rrc_msgs{}, rrc_bytes{};
  std::array<std::atomic<uint32_t>, 2> bytes_max{};
  std::atomic<uint32_t>                decode_errors{0}, init_ul_rrc{0}, paging{0}, ue_ctx_release_req{0}, resets{0},
      error_indications{0}, timeouts{0};
  std::atomic<uint32_t> links_up{0};
  /// Request/response procedures: F1 Setup, UE Context Setup, Modification and Release.
  std::array<f1c_proc_acc, 4> procs;

  static constexpr unsigned                   max_pending = 128;
  std::mutex                                  pending_mutex; ///< F1-C is low rate; hooks run on control executors.
  std::array<f1c_pending_request, max_pending> pending;
};

/// F1-U (NR-U) interface accumulators, indexed by f1u_event.
struct f1u_acc {
  std::array<std::atomic<uint64_t>, static_cast<unsigned>(f1u_event::nof_events)> events{};
};

struct flow_acc {
  std::atomic<uint64_t> bytes{0};
  hist_acc              hist;
};

struct mac_ue_acc {
  std::atomic<bool>     active{false};
  std::atomic<uint32_t> owner{u32_max}; ///< UE index owning the slot (slots are shared modulo max_nof_ues).
  std::atomic<uint16_t> rnti{0};

  // Interval counters.
  std::atomic<uint64_t>                              dl_tbs{0}, ul_tbs{0};
  std::atomic<uint64_t>                              dl_sdu_bytes{0}, ul_sdu_bytes{0};
  std::atomic<uint64_t>                              dl_prbs{0}, ul_prbs{0};
  std::atomic<uint32_t>                              dl_sdus{0}, ul_sdus{0};
  std::atomic<uint32_t>                              dl_retx_prbs{0}, ul_retx_prbs{0};
  std::array<std::atomic<uint32_t>, max_harq_rounds> dl_rounds{}, ul_rounds{};
  std::atomic<uint32_t>                              dl_harq_errors{0}, ul_harq_errors{0};
  std::atomic<uint32_t>                              ulsch_dtx{0};
  std::atomic<uint32_t>                              dl_ok{0}, dl_nok{0}, ul_ok{0}, ul_nok{0};
  std::atomic<uint32_t>                              dl_dtx{0}; ///< Subset of dl_nok.
  std::atomic<bool>                                  dl_granted{false}, ul_granted{false};

  // Last-value gauges.
  std::atomic<float>    pusch_snr{0}, pucch_snr{0}, rsrp_dbm{0};
  std::atomic<uint32_t> wb_cqi{0}, ri{0}, pmi_x1{0}, pmi_x2{0};
  std::atomic<int32_t>  ssb_rsrp{0}, csirs_rsrp{0};
  std::atomic<uint32_t> dl_mcs{0}, ul_mcs{0}, dl_mcs_table{0}, ul_mcs_table{0}, dl_max_mcs{0};
  std::atomic<uint32_t> dl_prb_last{0}, ul_prb_last{0}, dl_tbs_last{0}, ul_tbs_last{0};
  std::atomic<int32_t>  phr{0};
  // UL Timing Advance commands (units of Tc). Last value seen per UL reference signal this interval.
  std::atomic<int32_t>  ta_update{0}, srs_ta{0}, pucch_ta{0};
  std::atomic<uint32_t> bsr{0};
  std::atomic<uint32_t> frame{0}, slot{0};
  std::atomic<uint32_t> pusch_kos{0}, pucch_kos{0};
  std::atomic<bool>     ul_failure{false};
  std::atomic<uint64_t> ul_failure_since_ns{0};
  /// PCI of the PCell (Version 10), unknown_pci when not known.
  std::atomic<uint32_t> pcell_pci{unknown_pci};

  // UL L1 measurements of the interval (FAPI CRC.indication / UCI.indication).
  db_acc pusch_rsrp, pusch_rssi, pucch_rsrp, pucch_rssi;
  std::array<std::atomic<uint32_t>, static_cast<unsigned>(invalid_uci::nof_kinds)> invalid_uci_cnt{};

  // Scheduler delays of the interval, in us.
  std::array<stat_acc, static_cast<unsigned>(sched_delay::nof_kinds)> sched_delay_us;

  // Last DL buffer occupancy per logical channel.
  std::array<std::atomic<uint32_t>, max_lcids> dl_bo{};

  // Last decoded CSI report (Group 12 extension) and interval report counters. CSI reports arrive on the cell
  // executor, the publisher copies the snapshot: guarded by a mutex (uncontended in practice, ~1 report / 10-80 ms).
  std::mutex            csi_mutex;
  aurora_csi_ue_stats_t csi_snapshot{};
  std::atomic<uint32_t> csi_reports{0}, csi_invalid_reports{0};

  // DL HARQ consecutive NACK/DTX per HARQ process.
  std::array<std::atomic<uint32_t>, max_harq_ids> cons_nack{};

  // Publisher-owned cumulative counters (only the publisher touches them); a new UE requests their reset.
  uint32_t          dl_starvation_events = 0;
  uint32_t          ul_starvation_events = 0;
  std::atomic<bool> reset_starvation{false};
};

struct rlc_bearer_acc {
  std::atomic<bool>                                                                   active{false};
  std::atomic<uint32_t>                                                               owner{u32_max};
  std::atomic<uint32_t>                                                               mode{0};
  std::array<std::atomic<uint64_t>, static_cast<unsigned>(rlc_counter::nof_counters)> c{};
  std::array<std::atomic<uint32_t>, static_cast<unsigned>(rlc_gauge::nof_gauges)>     g{};
  sum_max_acc tx_sdu_lat_us, rx_sdu_lat_us, pull_lat_ns;
};

struct pdcp_bearer_acc {
  std::atomic<bool>                                                                    active{false};
  std::atomic<uint32_t>                                                                owner{u32_max};
  std::atomic<uint32_t>                                                                mode{0};
  std::array<std::atomic<uint64_t>, static_cast<unsigned>(pdcp_counter::nof_counters)> c{};
  std::atomic<uint64_t> latency_sum_ns{0}, sojourn_sum_ns{0};
  std::atomic<uint32_t> latency_count{0}, sojourn_count{0};
  std::atomic<uint64_t> sojourn_max_ns{0};
  /// RX crypto cost, written from the security engine threads.
  sum_max_acc rx_proc_ns;
  sum_max_acc rx_sojourn_ns;
};

struct gtp_tunnel_acc {
  std::atomic<bool>                                                                   active{false};
  std::atomic<uint32_t>                                                               owner{u32_max};
  std::atomic<uint32_t>                                                               teid_local{0}, teid_peer{0};
  std::atomic<uint32_t>                                                               qfi{0};
  std::array<std::atomic<uint64_t>, static_cast<unsigned>(gtp_counter::nof_counters)> c{};
  std::atomic<uint64_t> latency_sum_ns{0};
  std::atomic<uint32_t> latency_count{0};
};

/// Handover executions of one source DU.
struct du_ho_acc {
  std::atomic<bool>     used{false};
  std::atomic<uint64_t> gnb_du_id{0};
  std::atomic<uint32_t> attempts{0}, success{0};             ///< Interval.
  std::atomic<uint32_t> attempts_total{0}, success_total{0}; ///< Cumulative.
};

/// RRC re-establishments and time-weighted RRC connection counts of the CU-CP. RRC events and the publisher take the
/// mutex: the events are rare and run on the CU-CP executor, never on a slot path.
struct rrc_acc {
  static constexpr unsigned nof_reest = static_cast<unsigned>(rrc_reest_event::nof_events);

  std::mutex                         mutex;
  std::array<uint32_t, nof_reest>    reest{};       ///< Interval.
  std::array<uint32_t, nof_reest>    reest_total{}; ///< Cumulative.
  int32_t                            conn_cur = 0, inactive_cur = 0;
  uint32_t                           conn_max = 0, inactive_max = 0;
  /// Integral of the counts over the interval, in UE x ns.
  double   conn_area = 0, inactive_area = 0;
  uint64_t last_change_ns = 0;
  /// Start of the current interval, set by start() and by every publication.
  uint64_t iv_start_ns = 0;

  /// Adds the counts held since the last change (or the interval start) to the integrals.
  void close_segment(uint64_t now_ns)
  {
    const uint64_t from = std::max(last_change_ns, iv_start_ns);
    if (now_ns > from) {
      conn_area += double(conn_cur) * double(now_ns - from);
      inactive_area += double(inactive_cur) * double(now_ns - from);
    }
    last_change_ns = now_ns;
  }
};

/// Min/max/sum/count of a measured quantity (CU-CP measurement reports, under meas_acc::mutex).
struct meas_pool {
  uint32_t n   = 0;
  double   sum = 0;
  float    min = 0, max = 0;

  void record(float v)
  {
    min = n == 0 ? v : std::min(min, v);
    max = n == 0 ? v : std::max(max, v);
    sum += v;
    ++n;
  }
};

/// Last measurement report of one CU-CP UE.
struct ue_meas_slot {
  bool             valid = false;
  aurora_ue_meas_t last{};
  uint32_t         nof_reports = 0; ///< Interval.
};

/// UE measurement reports of the CU-CP. Reports arrive on the CU-CP executor at a few per second per UE; the hook and
/// the publisher take the mutex.
struct meas_acc {
  std::mutex                              mutex;
  std::array<ue_meas_slot, max_nof_ues>   ues;
  meas_pool                               serving_rsrp, serving_rsrq, serving_sinr;
  uint32_t                                reports = 0, neigh_reports = 0;
  meas_pool                               neigh_best_rsrp, ho_margin_rsrp;
};

/// Cumulative NGAP counters of one AMF.
struct amf_counters {
  uint32_t                              pdu_requested = 0, pdu_setup = 0, pdu_failed = 0, cn_paging = 0;
  std::array<uint32_t, ngap_nof_causes> pdu_failed_by_cause{};
};

/// One AMF in the latest CU-CP snapshot.
struct amf_snapshot {
  unsigned     amf_index = 0;
  char         name[AURORA_AMF_NAME_LEN]{};
  bool         connected = false;
  amf_counters totals;
};

/// Latest CU-CP snapshot (UEs, served cells, AMFs), written by on_cu_cp_snapshot() once per interval on the CU-CP
/// executor and copied by the publisher under the mutex.
struct cucp_acc {
  std::mutex                                       mutex;
  std::array<aurora_cucp_ue_t, max_nof_ues>        ues{};
  uint32_t                                         nof_ues      = 0;
  uint32_t                                         imeisv_count = 0;
  std::array<aurora_cucp_cell_t, AURORA_MAX_CUCP_CELLS> cells{};
  uint32_t                                         nof_cells = 0;
  std::array<amf_snapshot, AURORA_MAX_AMFS>        amfs{};
  uint32_t                                         nof_amfs = 0;

  /// AMF connection transitions per AMF index % AURORA_MAX_AMFS (interval), and the last state (0: unknown,
  /// 1: disconnected, 2: connected).
  std::array<std::atomic<uint32_t>, AURORA_MAX_AMFS> amf_up{}, amf_down{};
  std::array<std::atomic<uint32_t>, AURORA_MAX_AMFS> amf_state{};

  /// Publisher-only: totals published last time per AMF index % AURORA_MAX_AMFS, for the interval deltas.
  struct prev_totals {
    bool         valid = false;
    char         name[AURORA_AMF_NAME_LEN]{};
    amf_counters totals;
  };
  std::array<prev_totals, AURORA_MAX_AMFS> prev;
};

/// L1 FAPI P7 boundary accumulators of one sector (Version 7 extension). Interval values, except the persistent
/// last-slot state and numerology.
struct fapi_sector_acc {
  std::atomic<uint32_t> slot_ind{0}, slot_missed{0}, slot_non_advancing{0};
  stat_acc              slot_interval_ns, slot_jitter_ns;
  std::atomic<uint32_t> dl_tti_req{0}, ul_tti_req{0}, ul_dci_req{0}, tx_data_req{0}, ul_dci_pdcch{0}, tx_data_pdus{0};
  std::array<std::atomic<uint32_t>, fapi_nof_dl_pdu_types> dl_pdus{};
  std::array<std::atomic<uint32_t>, fapi_nof_ul_pdu_types> ul_pdus{};
  std::atomic<uint64_t>                                    tx_data_bytes{0}, rx_data_bytes{0};
  std::atomic<uint32_t> rx_data_ind{0}, rx_data_empty{0}, crc_ind{0}, crc_ko{0}, srs_ind{0}, rach_ind{0},
      prach_preambles{0}, err_ind{0};
  /// UCI.indications: PUSCH, PUCCH format 0/1, PUCCH format 2/3/4.
  std::array<std::atomic<uint32_t>, 3> uci_ind{};
  db_acc                               prach_pwr, prach_rssi, prach_snr;
  stat_acc                             prach_ta_tc, ul_lag_slots;

  /// Extended slot count of the last SLOT.indication, UINT64_MAX before the first.
  std::atomic<uint64_t> last_slot_count{std::numeric_limits<uint64_t>::max()};
  /// Monotonic time of the last SLOT.indication, in ns.
  std::atomic<uint64_t> last_slot_ns{0};
  std::atomic<uint32_t> numerology{0};
  /// Set by the first FAPI message of the sector.
  std::atomic<uint32_t> valid{0};
};

/// One cell scheduled by the DU (Version 10). The first scheduler slot of a cell claims a free entry by setting
/// pci_plus1, so the claimed entries are the leading ones. Interval values, except the PRB counts.
struct du_cell_acc {
  std::atomic<uint32_t> pci_plus1{0};
  std::atomic<uint32_t> nof_dl_prbs{0}, nof_ul_prbs{0};
  std::atomic<uint32_t> sched_slots{0}, dl_slots{0}, ul_slots{0};
  std::atomic<uint64_t> sched_latency_sum_us{0}, sched_latency_max_us{0};
  std::atomic<uint32_t> dl_grants{0}, ul_grants{0}, dl_retx_grants{0}, ul_retx_grants{0};
  std::atomic<uint64_t> dl_prbs{0}, ul_prbs{0}, dl_tbs_bytes{0}, ul_tbs_bytes{0}, dl_mcs_sum{0}, ul_mcs_sum{0};
};

/// F1-C traffic of one DU association of the CU-CP (Version 10). Index 0 = DL (CU-CP -> DU), 1 = UL.
struct f1c_du_acc {
  std::atomic<bool>                    used{false};
  std::atomic<uint64_t>                gnb_du_id{0};
  std::atomic<uint32_t>                link_up{0};
  std::array<std::atomic<uint64_t>, 2> msgs{}, bytes{}, rrc_msgs{};
};

/// CU-CP UE of a gNB-CU-CP UE E1AP ID (Version 10), stored at E1AP ID % max_nof_ues.
struct e1ap_cucp_link {
  std::atomic<uint64_t> e1ap_id_plus1{0};
  std::atomic<uint32_t> cu_cp_ue_index{0};
};

struct global_state {
  config cfg;

  std::array<flow_acc, static_cast<unsigned>(flow::nof_flows)> flows;

  // Group 2/3.
  std::atomic<uint64_t> dl_harq_ack{0}, dl_harq_nack{0};
  std::atomic<uint32_t> dl_harq_max_cons{0};
  std::atomic<uint64_t> ul_crc_ok{0}, ul_crc_ko{0};

  // Group 5/6 (per grant).
  stat_acc pdsch_mcs, pdsch_prb, pdsch_tbs;
  stat_acc pusch_mcs, pusch_prb, pusch_tbs;
  hist_acc hist_dl_mcs, hist_dl_prb, hist_ul_mcs, hist_ul_prb;

  // Group 11 (cell health).
  std::atomic<uint32_t> nof_cell_prbs{0};
  std::atomic<uint32_t> cell_pci{0};
  std::atomic<uint32_t> sched_slots{0}, dl_slots{0}, ul_slots{0};
  std::atomic<uint64_t> sched_latency_sum_us{0}, sched_latency_max_us{0};
  std::atomic<uint32_t> ue_attach{0}, ue_detach{0};
  std::atomic<uint32_t> du_count{0};
  std::atomic<float>    rsrq_sum{0};
  std::atomic<uint32_t> rsrq_count{0};
  std::array<du_ho_acc, AURORA_MAX_HO_DUS> ho_dus;
  std::mutex                               ho_dus_mutex; ///< Serializes DU slot allocation (rare events).
  std::atomic<uint32_t>                    ho_prep_attempts{0}, ho_prep_success{0};
  std::atomic<uint32_t>                    ho_prep_attempts_total{0}, ho_prep_success_total{0};
  /// HO execution attempts of source DUs that found no free ho_dus entry (cumulative).
  std::atomic<uint32_t>                    ho_du_overflow{0};
  std::atomic<uint64_t>                 gtp_unknown_teid{0};

  // MAC scheduler (Version 4 extension).
  std::array<std::atomic<uint32_t>, sched_lat_hist_bins> sched_lat_hist{};
  std::atomic<uint32_t> failed_dl_pdcch{0}, failed_ul_pdcch{0}, failed_common_dl_pdcch{0}, failed_common_ul_pdcch{0},
      failed_uci{0}, failed_fallback_uci{0};
  std::atomic<uint32_t>                                          ue_reconf{0};
  std::atomic<uint32_t>                                          fapi_err_total{0};
  std::array<std::atomic<uint32_t>, AURORA_FAPI_ERR_CODES>       fapi_err_code{};
  std::array<std::atomic<uint32_t>, AURORA_FAPI_ERR_MSGS>        fapi_err_msg{};

  // DU-high MAC DL slot processing, in ns, indexed by duh_stage.
  std::array<stat_acc, nof_duh_stages> duh_lat_ns;
  std::atomic<uint32_t>                duh_vol_ctxsw{0}, duh_invol_ctxsw{0};
  std::atomic<uint64_t>                duh_slot_dur_ns{0};
  stat_acc                             mac_ul_decode_ns;

  // RLC MAC pull latency pooled over the bearers (Version 5 extension).
  std::array<std::atomic<uint32_t>, AURORA_RLC_PULL_LAT_BINS> rlc_pull_hist{};
  sum_max_acc                                                 rlc_pull_ns;

  f1c_acc f1c;
  f1u_acc f1u;

  // CU-CP (Version 6 extension).
  rrc_acc  rrc;
  meas_acc meas;
  cucp_acc cucp;

  // L1 FAPI P7 boundary per sector (Version 7 extension).
  std::array<fapi_sector_acc, max_rc_cells> fapi_sectors;

  // Version 10: DU cells, F1-C per DU association, CU-UP UE to CU-CP UE links.
  std::array<du_cell_acc, AURORA_MAX_DU_CELLS>   du_cells;
  std::array<f1c_du_acc, AURORA_MAX_F1C_DUS>     f1c_dus;
  std::array<e1ap_cucp_link, max_nof_ues>        cucp_e1ap;
  /// gNB-CU-CP UE E1AP ID + 1 of every CU-UP UE slot, 0 when unknown.
  std::array<std::atomic<uint64_t>, max_nof_ues> cu_up_e1ap_plus1{};

  std::array<mac_ue_acc, max_nof_ues>                                  mac_ues;
  /// Sink for per-UE updates of grants whose UE slot is not owned (never published).
  mac_ue_acc scratch_ue;
  std::array<std::array<rlc_bearer_acc, max_rbs_per_ue>, max_nof_ues>  rlc;
  std::array<std::array<pdcp_bearer_acc, max_rbs_per_ue>, max_nof_ues> pdcp;
  std::array<std::array<gtp_tunnel_acc, max_gtp_tunnels>, max_nof_ues> gtp;

  /// Group 17 working buffer: the thread collector fills it, the publisher copies it to shared memory and resets it.
  aurora_thread_stats_t thread_buf{};
};

/// Process-wide state, allocated by start() (release) and read by hooks (acquire).
extern std::atomic<global_state*> state;
/// Attached shared memory segment, set by start().
extern aurora_metrics* shm;

/// Drains all accumulators into `shm` (publisher thread only).
void publish_interval(aurora_metrics& out, global_state& st);
/// Initialises the shared memory content (static fields, min sentinels).
void init_shm_content(aurora_metrics& out, const config& cfg);

uint64_t monotonic_ns();

/// Samples the byte_buffer segment pool gauges into the version 8 extension fields (publisher thread only).
void publish_bufpool(aurora_metrics_ext& x);

} // namespace detail
} // namespace aurora
} // namespace ocudu

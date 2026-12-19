// AURORA RAN metrics framework (port of OAI openair2/AURORA).
//
// Producers anywhere in the stack (MAC/scheduler, RLC, PDCP, F1-U, GTP-U, CU-CP) call the hooks
// below. Every hook is a cheap no-op until the application calls aurora::start(). Hooks only touch
// process-private relaxed atomics; a background publisher thread ("aurora_reset") folds them every
// collection interval into the SysV shared-memory `struct aurora_metrics` (lib/aurora/aurora_shm.h),
// whose layout is identical to the OAI one so the same aurora_reader works unchanged.
//
// UE key: OAI uses `rnti % 100`. OCUDU RLC/PDCP/F1-U/GTP-U have no RNTI, so per-UE slots are indexed by
// UE index (DU: du_ue_index, CU-UP: cu_up_ue_index) modulo max_nof_ues.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ocudu {
namespace aurora {

/// Same numeric values as OAI `ran_type_t` (shared memory field).
enum class ran_type : int { gnb = 0, du = 1, cu = 2, cu_cp = 3, cu_up = 4 };

/// Same numeric values as `aurora_thread_backend_t`.
enum class thread_backend : int { automatic = 0, ebpf = 1, procfs = 2 };

/// Capacity limits, identical to the OAI shared-memory layout.
constexpr unsigned max_nof_ues        = 100;
constexpr unsigned max_rbs_per_ue     = 36; ///< 4 SRBs (0-3) + 32 DRBs (4-35).
constexpr unsigned max_harq_rounds    = 8;
constexpr unsigned first_drb_rb_index = 4;

struct config {
  bool                      enabled = false;
  ran_type                  type    = ran_type::gnb;
  std::chrono::milliseconds collection_interval{100};
  uint32_t                  shm_key = 0xdeadbeef;
  bool                      thread_metrics_enabled = true;
  thread_backend            thread_metrics_backend = thread_backend::automatic;
  /// Comma-separated thread names; trailing '*' is a prefix wildcard.
  std::string thread_metrics_whitelist;
  /// Anomaly-injection TCP control server (port defaults per role: 47010 + ran_type).
  bool anomaly_enabled = true;
  /// CPUs the publisher thread ("aurora_reset") is pinned to. Empty leaves it unpinned.
  std::vector<unsigned> cpus;
  /// E3 agent serving the AURORA_KPM service model to dApps (needs ZeroMQ at build time). Default ports are those of
  /// the "OAI_L2" agent entry of the aerial-sample-apps e3_config.json; use distinct ports per process on a host.
  bool        e3_enabled      = false;
  std::string e3_bind_address = "127.0.0.1";
  uint16_t    e3_rep_port     = 9990;
  uint16_t    e3_pub_port     = 9991;
  uint16_t    e3_sub_port     = 9999;
};

/// Default OCUDU thread whitelist (OS thread names created by worker_manager / io_broker / remote server).
const char* default_thread_whitelist();

/// Creates the shared memory segment and starts the publisher, thread collector and anomaly server.
/// Returns 0 on success. Fails if another live process is attached to a segment with the same key.
int start(const config& cfg);
/// Stops all AURORA threads, detaches and removes the shared memory segment (as OAI aurora_cleanup()).
void stop();

namespace detail {
extern std::atomic<bool> active;
} // namespace detail

/// True once start() succeeded. Hooks may use it to skip computing expensive arguments.
inline bool is_active() noexcept
{
  return detail::active.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------------------------------------------------
// Group 1 - traffic flows (bytes + per-packet size histogram).
// ---------------------------------------------------------------------------------------------------------------------

enum class flow : unsigned {
  bhtx_in = 0, ///< DL: N3 GTP-U PDU received from core, queued.
  bhtx_out,    ///< DL: N3 PDU dequeued towards SDAP/PDCP.
  bhrx_in,     ///< UL: GTP-U PDU queued for transmission to core.
  bhrx_out,    ///< UL: GTP-U PDU transmitted to core.
  mhtx_in,     ///< DL: PDCP PDU queued for F1-U transmission.
  mhtx_out,    ///< DL: F1-U PDU transmitted to DU.
  mhrx_in,     ///< UL: F1-U PDU received from DU, queued.
  mhrx_out,    ///< UL: F1-U PDU dequeued towards PDCP.
  f1u_rlc,     ///< DL: F1-U PDU delivered to RLC (DU).
  rlc_f1,      ///< UL: RLC SDU submitted to F1-U (DU).
  rlc_mac,     ///< DL: RLC PDU pulled by MAC.
  mac_rlc,     ///< UL: MAC SDU delivered to RLC.
  mac_dl_bo,   ///< DL buffer occupancy samples reported to MAC.
  nof_flows
};

void record_flow(flow f, uint64_t nof_bytes) noexcept;

// ---------------------------------------------------------------------------------------------------------------------
// MAC / scheduler hooks (DU, gNB). Groups 2-8, 11, 12.
// ---------------------------------------------------------------------------------------------------------------------

enum class harq_ack_status { ack, nack, dtx };

struct grant_info {
  unsigned ue_index   = 0;
  uint16_t rnti       = 0;
  unsigned mcs        = 0;
  unsigned mcs_table  = 0; ///< 0 = qam64, 1 = qam256, 2 = qam64LowSe ... (OAI mcsTableIdx semantics).
  unsigned nof_prbs   = 0;
  unsigned tbs_bytes  = 0;
  unsigned nof_retxs  = 0; ///< 0 = new transmission.
  unsigned sfn        = 0;
  unsigned slot_index = 0;
};

void on_ue_created(unsigned ue_index, uint16_t rnti) noexcept;
void on_ue_removed(unsigned ue_index) noexcept;
void on_pdsch_grant(const grant_info& grant) noexcept;
void on_pusch_grant(const grant_info& grant) noexcept;
void on_dl_harq_feedback(unsigned ue_index, uint16_t rnti, unsigned harq_id, harq_ack_status status) noexcept;
/// PUSCH CRC indication. `sinr_db` is the PUSCH SINR estimate, when available.
void on_ul_crc(unsigned ue_index, uint16_t rnti, bool crc_ok, std::optional<float> sinr_db) noexcept;
/// PUSCH expected but not detected (UL HARQ DTX).
void on_ul_dtx(unsigned ue_index) noexcept;
/// HARQ process discarded after reaching max retransmissions without ACK.
void on_harq_max_retx_failure(unsigned ue_index, bool is_dl) noexcept;
void on_pucch_snr(unsigned ue_index, float snr_db) noexcept;

/// UL channel of an L1 power measurement.
enum class ul_power_channel : unsigned { pusch, pucch };

/// UL received power of one PUSCH (FAPI CRC.indication) or PUCCH (FAPI UCI.indication) as reported by the L1, in dBFS
/// (OCUDU FAPI convention). Quantities the L1 does not report are std::nullopt. With the NVIDIA Aerial L1 they are
/// reported only when the CONFIG.request enables the RSRP/RSSI measurement TLVs.
void on_ul_power(unsigned                 ue_index,
                 ul_power_channel         channel,
                 std::optional<float>     rsrp_dbfs,
                 std::optional<float>     rssi_dbfs) noexcept;

/// Kind of UCI that the L1 could not decode (same classes as the scheduler metrics nof_*_invalid_{harqs,csis}).
enum class invalid_uci : unsigned {
  pucch_f0f1_harq,   ///< HARQ-ACK on PUCCH format 0/1 not detected.
  pucch_f2f3f4_harq, ///< HARQ-ACK on PUCCH format 2/3/4 failed decoding.
  pusch_harq,        ///< HARQ-ACK multiplexed on PUSCH failed decoding.
  pucch_f2f3f4_csi,  ///< CSI on PUCCH format 2/3/4 failed decoding.
  pusch_csi,         ///< CSI multiplexed on PUSCH failed decoding.
  nof_kinds
};

/// One UCI the L1 reported as not decodable.
void on_invalid_uci(unsigned ue_index, invalid_uci kind) noexcept;

/// UL Timing Advance command for a UE, in units of Tc. Three independent UL references, each
/// surfaced where the scheduler already consumes a time_advance_offset: PUSCH/CRC (general TA),
/// SRS, and PUCCH. Aggregated per interval into the top-level {ta,srs_ta,pucch_ta}_{min,max,avg}.
void on_ta_update(unsigned ue_index, int ta_tc) noexcept;
void on_srs_ta_update(unsigned ue_index, int ta_tc) noexcept;
void on_pucch_ta_update(unsigned ue_index, int ta_tc) noexcept;

/// Full content of one decoded UE CSI report (OCUDU csi_report_data: CRI/RI/LI/PMI/CQI and L1-RSRP quantities).
struct csi_info {
  static constexpr unsigned max_rs        = 4;  ///< csi_max_nof_reported_rs.
  static constexpr unsigned max_subbands  = 18; ///< csi_max_nof_subbands.
  static constexpr unsigned max_t2_layers = 2;  ///< max_nof_typeII_layers.
  static constexpr unsigned max_t2_coeffs = 8;  ///< max_nof_typeII_coefficients.

  enum class pmi_kind : uint8_t { none = 0, two_port = 1, typeI_single_panel = 2, typeII = 3 };

  /// False if the report could not be decoded (counted, content ignored).
  bool valid = true;

  // CRI / SSBRI and L1-RSRP of each reported resource.
  unsigned                      nof_rs = 0;
  std::array<uint8_t, max_rs>   cri{};
  std::array<int16_t, max_rs>   l1_rsrp_dbm{};
  /// True if the reported resources are SSBs (ssb-Index-RSRP), false for CSI-RS (cri-RSRP).
  bool rsrp_from_ssb = false;

  std::optional<unsigned> ri;
  std::optional<unsigned> li;
  std::optional<unsigned> wb_cqi;     ///< First TB.
  std::optional<unsigned> wb_cqi_tb2; ///< Second TB.
  unsigned                               nof_subbands_tb1 = 0;
  unsigned                               nof_subbands_tb2 = 0;
  std::array<uint8_t, max_subbands>      sb_cqi_diff_tb1{};
  std::array<uint8_t, max_subbands>      sb_cqi_diff_tb2{};

  pmi_kind                pmi = pmi_kind::none;
  unsigned                pmi_two_port = 0;
  std::optional<unsigned> pmi_i1;  ///< i1,1 (Type-I SP / Type-II).
  std::optional<unsigned> pmi_i12; ///< Type-I SP i1,2.
  std::optional<unsigned> pmi_i13; ///< Type-I SP i1,3.
  std::optional<unsigned> pmi_i2;  ///< Type-I SP i2 (two-port PMI for the two-port codebook).
  unsigned                t2_i12        = 0;
  unsigned                t2_nof_layers = 0;
  std::array<uint8_t, max_t2_layers>                             t2_i13{};
  std::array<uint8_t, max_t2_layers>                             t2_nof_coeffs{};
  std::array<std::array<uint8_t, max_t2_coeffs>, max_t2_layers> t2_i14{};
  std::array<std::array<uint8_t, max_t2_coeffs>, max_t2_layers> t2_i21{};
  std::array<std::array<uint8_t, max_t2_coeffs>, max_t2_layers> t2_i22{};

  /// Strongest reported L1-RSRP, if any.
  std::optional<float> l1_rsrp_best_dbm() const
  {
    if (nof_rs == 0) {
      return std::nullopt;
    }
    int16_t best = l1_rsrp_dbm[0];
    for (unsigned i = 1; i < nof_rs && i < max_rs; ++i) {
      best = std::max(best, l1_rsrp_dbm[i]);
    }
    return static_cast<float>(best);
  }
};
void on_csi_report(unsigned ue_index, const csi_info& csi) noexcept;
void on_bsr(unsigned ue_index, uint32_t nof_bytes) noexcept;
void on_phr(unsigned ue_index, int ph_db) noexcept;
/// RLC DL buffer occupancy update of one logical channel. AURORA samples the per-UE total (sum over LCIDs), as OAI
/// update_dlsch_buffer() does.
void on_dl_buffer_state(unsigned ue_index, unsigned lcid, uint32_t nof_bytes) noexcept;
/// MAC SDU (RLC PDU) multiplexed into a DL MAC PDU.
void on_mac_dl_sdu(unsigned ue_index, uint32_t nof_bytes) noexcept;
/// MAC SDU demultiplexed from a UL MAC PDU and delivered to RLC.
void on_mac_ul_sdu(unsigned ue_index, uint32_t nof_bytes) noexcept;
/// Max DL MCS the scheduler may assign to this UE (link adaptation ceiling).
void on_dl_max_mcs(unsigned ue_index, unsigned mcs) noexcept;
/// Consecutive PUSCH/PUCCH KO (DTX/CRC-fail) counters as tracked by the MAC RLF detector.
void on_consecutive_ul_ko(unsigned ue_index, unsigned pusch_kos, unsigned pucch_kos) noexcept;
/// Radio link failure declared (true) or cleared on UE recovery/removal (false).
void on_ul_failure(unsigned ue_index, bool declared) noexcept;
/// One scheduler slot decision for a cell.
void on_scheduler_slot(unsigned pci,
                       std::chrono::microseconds decision_latency,
                       unsigned                  nof_cell_prbs,
                       bool                      is_dl_slot,
                       bool                      is_ul_slot) noexcept;

// ---------------------------------------------------------------------------------------------------------------------
// CU-CP hooks. Group 11.
// ---------------------------------------------------------------------------------------------------------------------

/// Handover execution requested / successful, keyed by source gNB-DU ID (per-DU table in the OCUDU extension; the
/// totals also fill RC cell 0 handover counters).
void on_handover_attempt(uint64_t source_gnb_du_id) noexcept;
void on_handover_success(uint64_t source_gnb_du_id) noexcept;
/// N2 (inter-gNB) handover preparation requested / successful on the source side. Not attributable to a DU.
void on_handover_preparation_attempt() noexcept;
void on_handover_preparation_success() noexcept;
void on_du_count(unsigned nof_dus) noexcept;
/// L3 RSRQ (dB) from a UE measurement report of the serving cell.
void on_serving_cell_rsrq(float rsrq_db) noexcept;

// ---------------------------------------------------------------------------------------------------------------------
// F1-C (F1AP) hooks, called by the F1-C gateways for every F1AP message, once per process.
// ---------------------------------------------------------------------------------------------------------------------

/// Message direction on the F1 interface: DL is CU-CP -> DU, UL is DU -> CU-CP.
enum class f1c_dir : unsigned { dl = 0, ul = 1 };

/// F1AP elementary procedures AURORA tells apart. Everything else is counted as other.
enum class f1c_proc : unsigned {
  f1_setup = 0,          ///< F1 Setup (DU -> CU-CP request).
  ue_ctx_setup,          ///< UE Context Setup (CU-CP -> DU request).
  ue_ctx_mod,            ///< UE Context Modification (CU-CP -> DU request).
  ue_ctx_release,        ///< UE Context Release Command / Complete.
  ue_ctx_release_req,    ///< UE Context Release Request (DU -> CU-CP).
  init_ul_rrc,           ///< Initial UL RRC Message Transfer (new UE).
  ul_rrc,                ///< UL RRC Message Transfer.
  dl_rrc,                ///< DL RRC Message Transfer.
  paging,                ///< Paging (CU-CP -> DU).
  reset,                 ///< F1 Reset.
  error_indication,      ///< Error Indication.
  other,
  nof_procs
};

/// Kind of F1AP PDU.
enum class f1c_outcome : unsigned { initiating = 0, successful, unsuccessful };

struct f1c_msg_info {
  f1c_dir     dir     = f1c_dir::dl;
  f1c_proc    proc    = f1c_proc::other;
  f1c_outcome outcome = f1c_outcome::initiating;
  /// Request/response matching key: gNB-CU UE F1AP ID for UE-associated procedures, transaction ID otherwise.
  std::optional<uint64_t> key;
  /// Encoded (APER) size of the F1AP PDU.
  uint32_t nof_bytes = 0;
};

void on_f1c_message(const f1c_msg_info& msg) noexcept;
/// Received F1AP PDU that could not be decoded.
void on_f1c_decode_error(f1c_dir dir) noexcept;
/// F1 link established (F1 Setup Response sent/received) or closed.
void on_f1c_link_up() noexcept;
void on_f1c_link_down() noexcept;

// ---------------------------------------------------------------------------------------------------------------------
// F1-U (NR-U) hooks.
// ---------------------------------------------------------------------------------------------------------------------

/// Side of the F1-U bearer reporting an event. In a co-located gNB both sides exist; to count every NR-U PDU once,
/// DU-side events only count in a DU-only process, CU-UP-side events in every process with a CU-UP.
enum class f1u_side : unsigned { cu_up = 0, du };

enum class f1u_event : unsigned {
  dl_pdu = 0,  ///< NR-U DL PDU sent by the CU-UP / received by the DU.
  ul_pdu,      ///< NR-U UL PDU received by the CU-UP / sent by the DU.
  dl_dropped,  ///< DL PDU dropped in F1-U.
  ul_dropped,  ///< UL PDU dropped in F1-U.
  dl_discard,  ///< PDCP SDU discard requested towards the DU.
  dds,         ///< DL Data Delivery Status handled (CU-UP) / sent (DU).
  dds_failure, ///< DL Data Delivery Status that could not be handled.
  nof_events
};

void on_f1u_event(f1u_side side, f1u_event event, uint32_t count = 1) noexcept;

// ---------------------------------------------------------------------------------------------------------------------
// RLC bearer hooks (DU, gNB). Group 13.
// ---------------------------------------------------------------------------------------------------------------------

enum class rlc_mode : uint32_t { am = 0, um = 1, tm = 2 }; ///< OAI numeric encoding.

/// Bearer slot index in [0, max_rbs_per_ue): SRB n -> n, DRB n -> 3 + n.
constexpr unsigned srb_rb_index(unsigned srb_id)
{
  return srb_id;
}
constexpr unsigned drb_rb_index(unsigned drb_id)
{
  return first_drb_rb_index - 1 + drb_id;
}

enum class rlc_counter : unsigned {
  txpdu_pkts = 0,
  txpdu_bytes,
  txsdu_pkts,
  txsdu_bytes,
  rxpdu_pkts,
  rxpdu_bytes,
  rxsdu_pkts,
  rxsdu_bytes,
  rxpdu_lost_pkts,
  rxpdu_dd_pkts,
  rxpdu_ow_pkts,
  txpdu_retx_pkts,
  txpdu_retx_bytes,
  txpdu_dd_pkts,
  txpdu_dd_bytes,
  txpdu_segmented,
  tx_window_stall_events,
  nof_counters
};
enum class rlc_gauge : unsigned {
  txsdu_wt_us = 0,
  rxsdu_wt_us,
  txbuf_occ_bytes,
  rxbuf_occ_bytes,
  retransmit_list_depth,
  tx_sdu_queue_depth, ///< DL: RLC TX SDU-queue depth in SDUs (PDCP->RLC submit queue equivalent).
  rx_sdu_queue_depth, ///< UL: RLC RX reassembly depth in SDUs (RLC->PDCP delivery backlog equivalent).
  nof_gauges
};

void rlc_bearer_created(unsigned ue_index, unsigned rb_index, rlc_mode mode) noexcept;
void rlc_add(unsigned ue_index, unsigned rb_index, rlc_counter c, uint64_t value = 1) noexcept;
void rlc_set(unsigned ue_index, unsigned rb_index, rlc_gauge g, uint32_t value) noexcept;
/// ANOMALY injection point on the RLC data path (QUEUE_TUNING jitter).
void rlc_hook_anomaly() noexcept;

// ---------------------------------------------------------------------------------------------------------------------
// PDCP bearer hooks (gNB, CU, CU-UP, CU-CP). Group 14.
// ---------------------------------------------------------------------------------------------------------------------

enum class pdcp_counter : unsigned {
  txpdu_pkts = 0,
  txpdu_bytes,
  txsdu_pkts,
  txsdu_bytes,
  rxpdu_pkts,
  rxpdu_bytes,
  rxsdu_pkts,
  rxsdu_bytes,
  rxpdu_lost_pkts,
  rxpdu_dd_pkts,
  rxpdu_oo_pkts,
  nof_counters
};

void pdcp_bearer_created(unsigned ue_index, unsigned rb_index, rlc_mode mode) noexcept;
void pdcp_bearer_removed(unsigned ue_index, unsigned rb_index) noexcept;
void pdcp_add(unsigned ue_index, unsigned rb_index, pdcp_counter c, uint64_t value = 1) noexcept;
/// TX processing cost of one PDU (header + ciphering + integrity), OAI tx_proc_latency_us.
void pdcp_tx_proc_latency(unsigned ue_index, unsigned rb_index, uint64_t proc_latency_ns) noexcept;
/// TX sojourn of one SDU: arrival at PDCP until the PDU is handed to the lower layers. AURORA reports
/// txsdu_wt_us = avg sojourn - avg processing cost (i.e. queueing in the crypto / UE executors).
void pdcp_tx_sojourn(unsigned ue_index, unsigned rb_index, uint64_t sojourn_ns) noexcept;
/// ANOMALY injection point on the PDCP data path (QUEUE_TUNING jitter).
void pdcp_hook_anomaly() noexcept;

// ---------------------------------------------------------------------------------------------------------------------
// GTP-U N3 tunnel hooks (gNB, CU, CU-UP). Group 15. Each tunnel occupies one of the UE's max_rbs_per_ue slots.
// ---------------------------------------------------------------------------------------------------------------------

enum class gtp_counter : unsigned {
  tx_pkts = 0,
  tx_bytes,
  tx_err_pkts,
  rx_pkts,
  rx_bytes,
  rx_err_pkts,
  rx_unkwn_teid_pkts,
  nof_counters
};

/// Allocates a free tunnel slot of the UE. Returns the slot index, or -1 if AURORA is inactive or the UE has no free
/// slot left.
int gtp_tunnel_created(unsigned ue_index, uint32_t local_teid, uint32_t peer_teid) noexcept;
void gtp_tunnel_removed(unsigned ue_index, unsigned tunnel_index) noexcept;
void gtp_set_qfi(unsigned ue_index, unsigned tunnel_index, uint8_t qfi) noexcept;
void gtp_add(unsigned ue_index, unsigned tunnel_index, gtp_counter c, uint64_t value = 1) noexcept;
/// Packet with unknown TEID at the N3 demux (not attributable to a UE).
void gtp_unknown_teid() noexcept;
void gtp_tx_latency(unsigned ue_index, unsigned tunnel_index, uint64_t proc_latency_ns) noexcept;

} // namespace aurora
} // namespace ocudu

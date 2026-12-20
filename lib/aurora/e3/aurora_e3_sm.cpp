// AURORA E3 service model ("AURORA_KPM"): stream descriptors and snapshot encoder. See aurora_e3_sm.h.

#include "aurora_e3_sm.h"
#include <cstring>
#include <string>

using namespace ocudu;
using namespace aurora;
using json = nlohmann::json;

#define AURORA_E3_FIELD(obj, src, name) (obj)[#name] = (src).name

namespace {

struct stream_desc {
  e3sm::telemetry  id;
  std::string_view stream_id;
  std::string_view data_type;
  std::string_view description;
};

// Keep in telemetry identifier order.
constexpr stream_desc streams[] = {
    {e3sm::telemetry::timestamp, "timestamp_us", "uint64", "Snapshot wall clock, microseconds since epoch"},
    {e3sm::telemetry::node, "node", "object", "RAN node type, collection interval (ms) and snapshot sequence"},
    {e3sm::telemetry::anomaly_label, "anomaly_label", "string", "Label set by the anomaly-injector sidecar"},
    {e3sm::telemetry::cell,
     "cell",
     "object",
     "Cell-level KPIs: HARQ/CRC loss, SINR/CQI/RI/TA/BSR min-max-avg, PRB utilisation, scheduler loop, UE churn"},
    {e3sm::telemetry::kpm, "kpm", "array(object)", "O-RAN KPM measurements {measurement_id, name, value}"},
    {e3sm::telemetry::rc_cells,
     "rc_cells",
     "array(object)",
     "Radio-control cell stats: RSRP, SINR, load, interference level, handover counters"},
    {e3sm::telemetry::fapi, "fapi", "object", "FAPI PDSCH/PUSCH counts and MCS/PRB/TBS min-max-avg"},
    {e3sm::telemetry::flows,
     "flows",
     "object",
     "Interval byte counters of the BH/MH/F1-U/RLC/MAC data flows and MAC DL buffer occupancy"},
    {e3sm::telemetry::histograms, "hist", "object", "Packet-size and FAPI MCS/PRB histograms (16 bins)"},
    {e3sm::telemetry::ue_mac, "ue_mac", "object", "MAC scheduler stats [per-UE, ues[].mac]"},
    {e3sm::telemetry::ue_fapi, "ue_fapi", "object", "Last DL/UL FAPI PDU MCS/PRB/TBS [per-UE, ues[].fapi]"},
    {e3sm::telemetry::ue_csi, "ue_csi", "object", "Content of the last CSI report [per-UE, ues[].csi]"},
    {e3sm::telemetry::ue_rlc, "ue_rlc", "array(object)", "RLC stats per radio bearer [per-UE, ues[].rlc]"},
    {e3sm::telemetry::ue_pdcp, "ue_pdcp", "array(object)", "PDCP stats per radio bearer [per-UE, ues[].pdcp]"},
    {e3sm::telemetry::ue_gtp, "ue_gtp", "array(object)", "GTP-U stats per tunnel [per-UE, ues[].gtp]"},
    {e3sm::telemetry::f1c, "f1c", "object", "F1AP message counters and F1 setup / UE context procedure stats"},
    {e3sm::telemetry::f1u, "f1u", "object", "NR-U PDU, drop and delivery-status counters"},
    {e3sm::telemetry::handover, "handover", "object", "Handover executions per source DU and preparations"},
    {e3sm::telemetry::process, "process", "object", "getrusage() of the RAN process"},
    {e3sm::telemetry::threads, "threads", "array(object)", "Per-thread runtime distribution metrics"},
    {e3sm::telemetry::ul_phy,
     "ul_phy",
     "object",
     "UL L1 PUSCH/PUCCH RSRP and RSSI (dBFS, nof/avg/min/max) and invalid UCI decodes, over all UEs"},
    {e3sm::telemetry::ue_ul_phy,
     "ue_ul_phy",
     "object",
     "UL L1 PUSCH/PUCCH RSRP and RSSI (dBFS) and invalid UCI decodes [per-UE, ues[].ul_phy]"},
    {e3sm::telemetry::sched,
     "sched",
     "object",
     "Scheduler decision latency histogram, failed allocations, UE reconfigurations, FAPI ERROR.indications and "
     "delays pooled over all UEs"},
    {e3sm::telemetry::ue_sched,
     "ue_sched",
     "object",
     "Scheduler delays, HARQ-ACK/DTX/CRC counts, TA and DL buffer occupancy [per-UE, ues[].sched]"},
    {e3sm::telemetry::du_high,
     "du_high",
     "object",
     "MAC DL slot processing latency per stage (us), CPU usage, context switches and UL MAC PDU decode"},
    {e3sm::telemetry::rlc_cell,
     "rlc_cell",
     "object",
     "RLC MAC pull latency (ns, nof/avg/max and 8-bin 1 us histogram) over all bearers"},
    {e3sm::telemetry::pdcp_cell,
     "pdcp_cell",
     "object",
     "PDCP crypto CPU usage (% of one core, TX/RX/total) and DL/UL SDU latency (us) over all bearers"},
    {e3sm::telemetry::rrc,
     "rrc",
     "object",
     "CU-CP RRC re-establishments (interval and total) and RRC_CONNECTED / RRC_INACTIVE counts (cur, mean, max)"},
    {e3sm::telemetry::ngap,
     "ngap",
     "object",
     "CU-CP AMFs: connection state and changes, PDU sessions requested / set up / failed, failures per NGAP cause"},
    {e3sm::telemetry::cucp_cells,
     "cucp_cells",
     "array(object)",
     "Served cells of the DUs connected to the CU-CP {gnb_du_id, nci, pci, plmn}"},
    {e3sm::telemetry::cucp_ues,
     "cucp_ues",
     "object",
     "CU-CP UEs {cu_cp_ue_index, rnti, pci, gnb_du_id, rrc_state, masked_imeisv} and distinct masked IMEISVs"},
    {e3sm::telemetry::ue_meas,
     "ue_meas",
     "array(object)",
     "Last RRC measurement report per CU-CP UE: serving and neighbour cell SS-RSRP (dBm), SS-RSRQ and SS-SINR (dB)"},
    {e3sm::telemetry::l1_fapi,
     "l1_fapi",
     "array(object)",
     "L1 FAPI P7 boundary per sector: SLOT.indication gaps and timing, P7 requests and PDUs per type, UL indications, "
     "RACH.indication (preamble power/TA, RSSI/SNR), CRC/UCI lag and ERROR.indications"},
    {e3sm::telemetry::bufpool,
     "bufpool",
     "object",
     "byte_buffer segment pool of the process: capacity, free, central cache and lowest central cache (segments)"},
};
static_assert(sizeof(streams) / sizeof(streams[0]) == e3sm::nof_telemetry_ids, "one descriptor per telemetry id");

std::string c_string(const char* s, size_t max_len)
{
  return std::string(s, ::strnlen(s, max_len));
}

const char* ran_type_name(ran_type_t t)
{
  switch (t) {
    case RAN_GNB:
      return "gnb";
    case RAN_DU:
      return "du";
    case RAN_CU:
      return "cu";
    case RAN_CU_CP:
      return "cu_cp";
    case RAN_CU_UP:
      return "cu_up";
  }
  return "unknown";
}

json encode_hist(const aurora_hist_t& h)
{
  json o;
  o["bins"] = h.bins;
  AURORA_E3_FIELD(o, h, count);
  AURORA_E3_FIELD(o, h, min_val);
  AURORA_E3_FIELD(o, h, max_val);
  AURORA_E3_FIELD(o, h, sum);
  return o;
}

json encode_node(const aurora_metrics& m)
{
  json o;
  o["ran_type"] = ran_type_name(m.ran_type);
  AURORA_E3_FIELD(o, m, collection_interval_ms);
  AURORA_E3_FIELD(o, m, seq);
  return o;
}

json encode_cell(const aurora_metrics& m)
{
  json o;
  AURORA_E3_FIELD(o, m, active_ue_count);
  AURORA_E3_FIELD(o, m, dl_harq_ack);
  AURORA_E3_FIELD(o, m, dl_harq_nack);
  AURORA_E3_FIELD(o, m, dl_harq_total);
  AURORA_E3_FIELD(o, m, dl_harq_loss_rate);
  AURORA_E3_FIELD(o, m, dl_harq_max_cons);
  AURORA_E3_FIELD(o, m, ul_crc_loss);
  AURORA_E3_FIELD(o, m, ul_crc_total);
  AURORA_E3_FIELD(o, m, ul_crc_loss_rate);
  AURORA_E3_FIELD(o, m, sinr_min);
  AURORA_E3_FIELD(o, m, sinr_max);
  AURORA_E3_FIELD(o, m, sinr_avg);
  AURORA_E3_FIELD(o, m, csi_min);
  AURORA_E3_FIELD(o, m, csi_max);
  AURORA_E3_FIELD(o, m, csi_avg);
  AURORA_E3_FIELD(o, m, ri_min);
  AURORA_E3_FIELD(o, m, ri_max);
  AURORA_E3_FIELD(o, m, ri_avg);
  AURORA_E3_FIELD(o, m, ta_min);
  AURORA_E3_FIELD(o, m, ta_max);
  AURORA_E3_FIELD(o, m, ta_avg);
  AURORA_E3_FIELD(o, m, srs_ta_min);
  AURORA_E3_FIELD(o, m, srs_ta_max);
  AURORA_E3_FIELD(o, m, srs_ta_avg);
  AURORA_E3_FIELD(o, m, pucch_ta_min);
  AURORA_E3_FIELD(o, m, pucch_ta_max);
  AURORA_E3_FIELD(o, m, pucch_ta_avg);
  AURORA_E3_FIELD(o, m, bsr_min);
  AURORA_E3_FIELD(o, m, bsr_max);
  AURORA_E3_FIELD(o, m, bsr_avg);
  AURORA_E3_FIELD(o, m, sched_loop_avg_us);
  AURORA_E3_FIELD(o, m, sched_loop_max_us);
  AURORA_E3_FIELD(o, m, dl_prb_utilization_pct);
  AURORA_E3_FIELD(o, m, ul_prb_utilization_pct);
  AURORA_E3_FIELD(o, m, f1u_dl_loss_rate);
  AURORA_E3_FIELD(o, m, ue_attach_count);
  AURORA_E3_FIELD(o, m, ue_detach_count);
  AURORA_E3_FIELD(o, m, du_count);
  return o;
}

json encode_kpm(const aurora_metrics& m)
{
  json     arr = json::array();
  unsigned n   = m.kpm_metric_count < AURORA_MAX_KPM_METRICS ? m.kpm_metric_count : AURORA_MAX_KPM_METRICS;
  for (unsigned i = 0; i != n; ++i) {
    const aurora_kpm_metric_t& k = m.kpm_metrics[i];
    json                       o;
    AURORA_E3_FIELD(o, k, measurement_id);
    o["name"] = c_string(k.name, sizeof(k.name));
    if (k.value_type == 1) {
      o["value"] = k.value_real;
    } else {
      o["value"] = k.value;
    }
    arr.push_back(std::move(o));
  }
  return arr;
}

json encode_rc_cells(const aurora_metrics& m)
{
  json     arr = json::array();
  unsigned n   = m.rc_cell_count < AURORA_MAX_RC_CELLS ? m.rc_cell_count : AURORA_MAX_RC_CELLS;
  for (unsigned i = 0; i != n; ++i) {
    const aurora_rc_stats_t& c = m.rc_metrics[i];
    json                     o;
    AURORA_E3_FIELD(o, c, cell_id);
    AURORA_E3_FIELD(o, c, rsrp_avg);
    AURORA_E3_FIELD(o, c, rsrq_avg);
    AURORA_E3_FIELD(o, c, sinr_avg);
    AURORA_E3_FIELD(o, c, handover_attempts);
    AURORA_E3_FIELD(o, c, handover_success);
    AURORA_E3_FIELD(o, c, handover_success_rate);
    AURORA_E3_FIELD(o, c, cell_load_percent);
    AURORA_E3_FIELD(o, c, interference_level);
    arr.push_back(std::move(o));
  }
  return arr;
}

json encode_fapi(const aurora_metrics& m)
{
  json o;
  AURORA_E3_FIELD(o, m, fapi_dl_total_pdsch_count);
  AURORA_E3_FIELD(o, m, fapi_dl_total_pdsch_size);
  AURORA_E3_FIELD(o, m, fapi_dl_avg_pdsch);
  AURORA_E3_FIELD(o, m, fapi_ul_total_pusch_count);
  AURORA_E3_FIELD(o, m, fapi_ul_total_pusch_size);
  AURORA_E3_FIELD(o, m, fapi_ul_avg_pusch);
  AURORA_E3_FIELD(o, m, fapi_ue_count);
  AURORA_E3_FIELD(o, m, dl_fapi_mcs_max);
  AURORA_E3_FIELD(o, m, dl_fapi_mcs_min);
  AURORA_E3_FIELD(o, m, dl_fapi_mcs_avg);
  AURORA_E3_FIELD(o, m, dl_fapi_prb_max);
  AURORA_E3_FIELD(o, m, dl_fapi_prb_min);
  AURORA_E3_FIELD(o, m, dl_fapi_prb_avg);
  AURORA_E3_FIELD(o, m, dl_fapi_tbs_max);
  AURORA_E3_FIELD(o, m, dl_fapi_tbs_min);
  AURORA_E3_FIELD(o, m, dl_fapi_tbs_avg);
  AURORA_E3_FIELD(o, m, ul_fapi_mcs_max);
  AURORA_E3_FIELD(o, m, ul_fapi_mcs_min);
  AURORA_E3_FIELD(o, m, ul_fapi_mcs_avg);
  AURORA_E3_FIELD(o, m, ul_fapi_prb_max);
  AURORA_E3_FIELD(o, m, ul_fapi_prb_min);
  AURORA_E3_FIELD(o, m, ul_fapi_prb_avg);
  AURORA_E3_FIELD(o, m, ul_fapi_tbs_max);
  AURORA_E3_FIELD(o, m, ul_fapi_tbs_min);
  AURORA_E3_FIELD(o, m, ul_fapi_tbs_avg);
  return o;
}

json encode_flows(const aurora_metrics& m)
{
  json o;
  AURORA_E3_FIELD(o, m, bhtx_in_size);
  AURORA_E3_FIELD(o, m, bhtx_out_size);
  AURORA_E3_FIELD(o, m, bhrx_in_size);
  AURORA_E3_FIELD(o, m, bhrx_out_size);
  AURORA_E3_FIELD(o, m, mhtx_in_size);
  AURORA_E3_FIELD(o, m, mhtx_out_size);
  AURORA_E3_FIELD(o, m, mhrx_in_size);
  AURORA_E3_FIELD(o, m, mhrx_out_size);
  AURORA_E3_FIELD(o, m, f1u_rlc_size);
  AURORA_E3_FIELD(o, m, rlc_f1_size);
  AURORA_E3_FIELD(o, m, rlc_mac_size);
  AURORA_E3_FIELD(o, m, mac_rlc_size);
  AURORA_E3_FIELD(o, m, mac_dl_bo);
  return o;
}

json encode_histograms(const aurora_metrics& m)
{
  json o;
  o["bhtx_in"]     = encode_hist(m.hist_bhtx_in);
  o["bhtx_out"]    = encode_hist(m.hist_bhtx_out);
  o["bhrx_in"]     = encode_hist(m.hist_bhrx_in);
  o["bhrx_out"]    = encode_hist(m.hist_bhrx_out);
  o["mhtx_in"]     = encode_hist(m.hist_mhtx_in);
  o["mhtx_out"]    = encode_hist(m.hist_mhtx_out);
  o["mhrx_in"]     = encode_hist(m.hist_mhrx_in);
  o["mhrx_out"]    = encode_hist(m.hist_mhrx_out);
  o["f1u_rlc"]     = encode_hist(m.hist_f1u_rlc);
  o["rlc_f1"]      = encode_hist(m.hist_rlc_f1);
  o["rlc_mac"]     = encode_hist(m.hist_rlc_mac);
  o["mac_rlc"]     = encode_hist(m.hist_mac_rlc);
  o["mac_dl_bo"]   = encode_hist(m.hist_mac_dl_bo);
  o["dl_fapi_mcs"] = encode_hist(m.hist_dl_fapi_mcs);
  o["dl_fapi_prb"] = encode_hist(m.hist_dl_fapi_prb);
  o["ul_fapi_mcs"] = encode_hist(m.hist_ul_fapi_mcs);
  o["ul_fapi_prb"] = encode_hist(m.hist_ul_fapi_prb);
  return o;
}

json encode_ue_mac(const aurora_mac_ue_stats_t& u)
{
  json o;
  AURORA_E3_FIELD(o, u, dl_aggr_tbs);
  AURORA_E3_FIELD(o, u, ul_aggr_tbs);
  AURORA_E3_FIELD(o, u, dl_aggr_bytes_sdus);
  AURORA_E3_FIELD(o, u, ul_aggr_bytes_sdus);
  AURORA_E3_FIELD(o, u, dl_curr_tbs);
  AURORA_E3_FIELD(o, u, ul_curr_tbs);
  AURORA_E3_FIELD(o, u, dl_sched_rb);
  AURORA_E3_FIELD(o, u, ul_sched_rb);
  AURORA_E3_FIELD(o, u, pusch_snr);
  AURORA_E3_FIELD(o, u, pucch_snr);
  AURORA_E3_FIELD(o, u, dl_bler);
  AURORA_E3_FIELD(o, u, ul_bler);
  o["dl_harq"] = u.dl_harq;
  o["ul_harq"] = u.ul_harq;
  AURORA_E3_FIELD(o, u, dl_num_harq);
  AURORA_E3_FIELD(o, u, ul_num_harq);
  AURORA_E3_FIELD(o, u, dl_aggr_prb);
  AURORA_E3_FIELD(o, u, ul_aggr_prb);
  AURORA_E3_FIELD(o, u, dl_aggr_sdus);
  AURORA_E3_FIELD(o, u, ul_aggr_sdus);
  AURORA_E3_FIELD(o, u, dl_aggr_retx_prb);
  AURORA_E3_FIELD(o, u, ul_aggr_retx_prb);
  AURORA_E3_FIELD(o, u, bsr);
  AURORA_E3_FIELD(o, u, frame);
  AURORA_E3_FIELD(o, u, slot);
  AURORA_E3_FIELD(o, u, wb_cqi);
  AURORA_E3_FIELD(o, u, dl_mcs1);
  AURORA_E3_FIELD(o, u, ul_mcs1);
  AURORA_E3_FIELD(o, u, dl_mcs2);
  AURORA_E3_FIELD(o, u, ul_mcs2);
  AURORA_E3_FIELD(o, u, phr);
  AURORA_E3_FIELD(o, u, rsrp_avg);
  AURORA_E3_FIELD(o, u, ri);
  AURORA_E3_FIELD(o, u, pmi_x1);
  AURORA_E3_FIELD(o, u, pmi_x2);
  AURORA_E3_FIELD(o, u, dl_max_mcs);
  AURORA_E3_FIELD(o, u, ssb_rsrp_best);
  AURORA_E3_FIELD(o, u, csirs_rsrp_best);
  AURORA_E3_FIELD(o, u, sinr_csi_x10);
  AURORA_E3_FIELD(o, u, pusch_consec_dtx);
  AURORA_E3_FIELD(o, u, pucch_consec_dtx);
  AURORA_E3_FIELD(o, u, ul_failure);
  AURORA_E3_FIELD(o, u, ul_failure_timer);
  o["dl_harq_rounds"] = u.dl_harq_rounds;
  o["ul_harq_rounds"] = u.ul_harq_rounds;
  AURORA_E3_FIELD(o, u, dl_harq_errors);
  AURORA_E3_FIELD(o, u, ul_harq_errors);
  AURORA_E3_FIELD(o, u, ulsch_dtx);
  AURORA_E3_FIELD(o, u, dl_starvation_events);
  AURORA_E3_FIELD(o, u, ul_starvation_events);
  return o;
}

json encode_ue_fapi(const aurora_fapi_ue_metrics_t& f)
{
  json o;
  AURORA_E3_FIELD(o, f, dl_mcs);
  AURORA_E3_FIELD(o, f, dl_prb);
  AURORA_E3_FIELD(o, f, dl_tbs);
  AURORA_E3_FIELD(o, f, ul_mcs);
  AURORA_E3_FIELD(o, f, ul_prb);
  AURORA_E3_FIELD(o, f, ul_tbs);
  return o;
}

json encode_ue_csi(const aurora_csi_ue_stats_t& c)
{
  json     o;
  unsigned nof_rs = c.nof_rs < AURORA_CSI_MAX_RS ? c.nof_rs : AURORA_CSI_MAX_RS;
  AURORA_E3_FIELD(o, c, nof_reports);
  AURORA_E3_FIELD(o, c, nof_invalid_reports);
  AURORA_E3_FIELD(o, c, rsrp_from_ssb);
  o["cri"]         = json::array();
  o["l1_rsrp_dbm"] = json::array();
  for (unsigned i = 0; i != nof_rs; ++i) {
    o["cri"].push_back(c.cri[i]);
    o["l1_rsrp_dbm"].push_back(c.l1_rsrp_dbm[i]);
  }
  AURORA_E3_FIELD(o, c, l1_rsrp_best_dbm);
  AURORA_E3_FIELD(o, c, ri);
  AURORA_E3_FIELD(o, c, li);
  AURORA_E3_FIELD(o, c, wb_cqi_tb1);
  AURORA_E3_FIELD(o, c, wb_cqi_tb2);
  unsigned nsb1        = c.nof_subbands_tb1 < AURORA_CSI_MAX_SUBBANDS ? c.nof_subbands_tb1 : AURORA_CSI_MAX_SUBBANDS;
  unsigned nsb2        = c.nof_subbands_tb2 < AURORA_CSI_MAX_SUBBANDS ? c.nof_subbands_tb2 : AURORA_CSI_MAX_SUBBANDS;
  o["sb_cqi_diff_tb1"] = std::vector<uint8_t>(c.sb_cqi_diff_tb1, c.sb_cqi_diff_tb1 + nsb1);
  o["sb_cqi_diff_tb2"] = std::vector<uint8_t>(c.sb_cqi_diff_tb2, c.sb_cqi_diff_tb2 + nsb2);
  AURORA_E3_FIELD(o, c, pmi_type);
  AURORA_E3_FIELD(o, c, pmi_two_port);
  AURORA_E3_FIELD(o, c, pmi_i11);
  AURORA_E3_FIELD(o, c, pmi_i12);
  AURORA_E3_FIELD(o, c, pmi_i13);
  AURORA_E3_FIELD(o, c, pmi_i2);
  if (c.pmi_type == AURORA_PMI_TYPEII) {
    unsigned nl = c.t2_nof_layers < AURORA_CSI_MAX_T2_LAYERS ? c.t2_nof_layers : AURORA_CSI_MAX_T2_LAYERS;
    json     t2;
    t2["i12"]    = c.t2_i12;
    t2["layers"] = json::array();
    for (unsigned l = 0; l != nl; ++l) {
      unsigned nc = c.t2_nof_coeffs[l] < AURORA_CSI_MAX_T2_COEFFS ? c.t2_nof_coeffs[l] : AURORA_CSI_MAX_T2_COEFFS;
      json     lo;
      lo["i13"] = c.t2_i13[l];
      lo["i14"] = std::vector<uint8_t>(c.t2_i14[l], c.t2_i14[l] + nc);
      lo["i21"] = std::vector<uint8_t>(c.t2_i21[l], c.t2_i21[l] + nc);
      lo["i22"] = std::vector<uint8_t>(c.t2_i22[l], c.t2_i22[l] + nc);
      t2["layers"].push_back(std::move(lo));
    }
    o["type2"] = std::move(t2);
  }
  return o;
}

json encode_rlc(const aurora_rlc_radio_bearer_stats_t& r)
{
  json o;
  AURORA_E3_FIELD(o, r, rbid);
  AURORA_E3_FIELD(o, r, mode);
  AURORA_E3_FIELD(o, r, txpdu_pkts);
  AURORA_E3_FIELD(o, r, txpdu_bytes);
  AURORA_E3_FIELD(o, r, txsdu_pkts);
  AURORA_E3_FIELD(o, r, txsdu_bytes);
  AURORA_E3_FIELD(o, r, rxpdu_pkts);
  AURORA_E3_FIELD(o, r, rxpdu_bytes);
  AURORA_E3_FIELD(o, r, rxsdu_pkts);
  AURORA_E3_FIELD(o, r, rxsdu_bytes);
  AURORA_E3_FIELD(o, r, rxpdu_lost_pkts);
  AURORA_E3_FIELD(o, r, rxpdu_dd_pkts);
  AURORA_E3_FIELD(o, r, rxpdu_ow_pkts);
  AURORA_E3_FIELD(o, r, txsdu_wt_us);
  AURORA_E3_FIELD(o, r, rxsdu_wt_us);
  AURORA_E3_FIELD(o, r, txpdu_retx_pkts);
  AURORA_E3_FIELD(o, r, txpdu_retx_bytes);
  AURORA_E3_FIELD(o, r, txpdu_dd_pkts);
  AURORA_E3_FIELD(o, r, txpdu_dd_bytes);
  AURORA_E3_FIELD(o, r, txpdu_segmented);
  AURORA_E3_FIELD(o, r, txbuf_occ_bytes);
  AURORA_E3_FIELD(o, r, rxbuf_occ_bytes);
  AURORA_E3_FIELD(o, r, retransmit_list_depth);
  AURORA_E3_FIELD(o, r, tx_window_stall_events);
  AURORA_E3_FIELD(o, r, pdcp_rlc_q_depth);
  AURORA_E3_FIELD(o, r, rlc_pdcp_q_depth);
  return o;
}

/// Merges the Version 5 counters and latencies of the bearer into its encode_rlc() entry.
void encode_rlc_ext(json& o, const aurora_rlc_rb_ext_t& x)
{
  AURORA_E3_FIELD(o, x, tx_sdu_dropped);
  AURORA_E3_FIELD(o, x, tx_sdu_discarded);
  AURORA_E3_FIELD(o, x, tx_sdu_discard_failures);
  AURORA_E3_FIELD(o, x, rx_pdu_malformed);
  o["tx_sdu_latency"] = {{"nof", x.tx_sdu_lat_nof}, {"avg_us", x.tx_sdu_lat_avg_us}, {"max_us", x.tx_sdu_lat_max_us}};
  o["pull_latency"] = {{"nof", x.tx_pull_lat_nof}, {"avg_ns", x.tx_pull_lat_avg_ns}, {"max_ns", x.tx_pull_lat_max_ns}};
  o["rx_sdu_latency"] = {{"nof", x.rx_sdu_lat_nof}, {"avg_us", x.rx_sdu_lat_avg_us}, {"max_us", x.rx_sdu_lat_max_us}};
}

json encode_pdcp(const aurora_pdcp_radio_bearer_stats_t& p)
{
  json o;
  AURORA_E3_FIELD(o, p, rbid);
  AURORA_E3_FIELD(o, p, mode);
  AURORA_E3_FIELD(o, p, txpdu_pkts);
  AURORA_E3_FIELD(o, p, txpdu_bytes);
  AURORA_E3_FIELD(o, p, txsdu_pkts);
  AURORA_E3_FIELD(o, p, txsdu_bytes);
  AURORA_E3_FIELD(o, p, rxpdu_pkts);
  AURORA_E3_FIELD(o, p, rxpdu_bytes);
  AURORA_E3_FIELD(o, p, rxsdu_pkts);
  AURORA_E3_FIELD(o, p, rxsdu_bytes);
  AURORA_E3_FIELD(o, p, rxpdu_lost_pkts);
  AURORA_E3_FIELD(o, p, rxpdu_dd_pkts);
  AURORA_E3_FIELD(o, p, rxpdu_oo_pkts);
  AURORA_E3_FIELD(o, p, tx_proc_latency_us);
  return o;
}

/// Merges the Version 5 CPU usage and latencies of the bearer into its encode_pdcp() entry.
void encode_pdcp_ext(json& o, const aurora_pdcp_rb_ext_t& x)
{
  o["cpu"]            = {{"tx_pct", x.tx_cpu_pct}, {"rx_pct", x.rx_cpu_pct}};
  o["tx_proc"]        = {{"nof", x.tx_proc_nof}, {"avg_ns", x.tx_proc_avg_ns}};
  o["rx_proc"]        = {{"nof", x.rx_proc_nof}, {"avg_ns", x.rx_proc_avg_ns}};
  o["tx_sdu_latency"] = {{"nof", x.tx_sdu_lat_nof}, {"avg_us", x.tx_sdu_lat_avg_us}, {"max_us", x.tx_sdu_lat_max_us}};
  o["rx_sdu_latency"] = {{"nof", x.rx_sdu_lat_nof}, {"avg_us", x.rx_sdu_lat_avg_us}, {"max_us", x.rx_sdu_lat_max_us}};
  AURORA_E3_FIELD(o, x, rx_integrity_failed);
}

json encode_gtp(const aurora_gtp_tunnel_stats_t& g)
{
  json o;
  AURORA_E3_FIELD(o, g, teidgnb);
  AURORA_E3_FIELD(o, g, qfi);
  AURORA_E3_FIELD(o, g, teidupf);
  AURORA_E3_FIELD(o, g, tx_pkts);
  AURORA_E3_FIELD(o, g, tx_bytes);
  AURORA_E3_FIELD(o, g, tx_gpdupkts);
  AURORA_E3_FIELD(o, g, tx_err_pkts);
  AURORA_E3_FIELD(o, g, rx_pkts);
  AURORA_E3_FIELD(o, g, rx_bytes);
  AURORA_E3_FIELD(o, g, rx_gpdupkts);
  AURORA_E3_FIELD(o, g, rx_err_pkts);
  AURORA_E3_FIELD(o, g, rx_unkwn_teid_pkts);
  AURORA_E3_FIELD(o, g, tx_proc_latency_us);
  AURORA_E3_FIELD(o, g, tx_buf_occ);
  AURORA_E3_FIELD(o, g, rx_buf_occ);
  AURORA_E3_FIELD(o, g, tx_loss_rate);
  AURORA_E3_FIELD(o, g, rx_loss_rate);
  return o;
}

json encode_f1c_proc(const aurora_f1c_proc_stats_t& p)
{
  json o;
  AURORA_E3_FIELD(o, p, attempts);
  AURORA_E3_FIELD(o, p, success);
  AURORA_E3_FIELD(o, p, failure);
  AURORA_E3_FIELD(o, p, latency_max_us);
  AURORA_E3_FIELD(o, p, latency_avg_us);
  return o;
}

json encode_f1c(const aurora_metrics& m)
{
  json o;
  AURORA_E3_FIELD(o, m, f1c_dl_msgs);
  AURORA_E3_FIELD(o, m, f1c_ul_msgs);
  AURORA_E3_FIELD(o, m, f1c_dl_bytes);
  AURORA_E3_FIELD(o, m, f1c_ul_bytes);
  AURORA_E3_FIELD(o, m, f1c_dl_bytes_max);
  AURORA_E3_FIELD(o, m, f1c_ul_bytes_max);
  AURORA_E3_FIELD(o, m, f1c_dl_rrc_msgs);
  AURORA_E3_FIELD(o, m, f1c_ul_rrc_msgs);
  AURORA_E3_FIELD(o, m, f1c_dl_rrc_bytes);
  AURORA_E3_FIELD(o, m, f1c_ul_rrc_bytes);
  AURORA_E3_FIELD(o, m, f1c_decode_errors);
  AURORA_E3_FIELD(o, m, f1c_init_ul_rrc);
  AURORA_E3_FIELD(o, m, f1c_paging);
  AURORA_E3_FIELD(o, m, f1c_ue_ctx_release_req);
  AURORA_E3_FIELD(o, m, f1c_resets);
  AURORA_E3_FIELD(o, m, f1c_error_indications);
  AURORA_E3_FIELD(o, m, f1c_proc_timeouts);
  AURORA_E3_FIELD(o, m, f1c_links_up);
  o["f1_setup"]       = encode_f1c_proc(m.f1c_f1_setup);
  o["ue_ctx_setup"]   = encode_f1c_proc(m.f1c_ue_ctx_setup);
  o["ue_ctx_mod"]     = encode_f1c_proc(m.f1c_ue_ctx_mod);
  o["ue_ctx_release"] = encode_f1c_proc(m.f1c_ue_ctx_release);
  return o;
}

json encode_f1u(const aurora_metrics& m)
{
  json o;
  AURORA_E3_FIELD(o, m, f1u_dl_pdus);
  AURORA_E3_FIELD(o, m, f1u_ul_pdus);
  AURORA_E3_FIELD(o, m, f1u_dl_dropped);
  AURORA_E3_FIELD(o, m, f1u_ul_dropped);
  AURORA_E3_FIELD(o, m, f1u_dl_discards);
  AURORA_E3_FIELD(o, m, f1u_dds);
  AURORA_E3_FIELD(o, m, f1u_dds_failures);
  return o;
}

json encode_ul_power(const aurora_ul_power_t& p)
{
  json o;
  AURORA_E3_FIELD(o, p, nof);
  AURORA_E3_FIELD(o, p, avg);
  AURORA_E3_FIELD(o, p, min);
  AURORA_E3_FIELD(o, p, max);
  return o;
}

json encode_invalid_uci(const aurora_invalid_uci_t& u)
{
  json o;
  AURORA_E3_FIELD(o, u, pucch_f0f1_harq);
  AURORA_E3_FIELD(o, u, pucch_f2f3f4_harq);
  AURORA_E3_FIELD(o, u, pusch_harq);
  AURORA_E3_FIELD(o, u, pucch_f2f3f4_csi);
  AURORA_E3_FIELD(o, u, pusch_csi);
  return o;
}

json encode_ul_phy_ue(const aurora_ul_phy_ue_stats_t& u)
{
  json o;
  o["pusch_rsrp"]  = encode_ul_power(u.pusch_rsrp);
  o["pusch_rssi"]  = encode_ul_power(u.pusch_rssi);
  o["pucch_rsrp"]  = encode_ul_power(u.pucch_rsrp);
  o["pucch_rssi"]  = encode_ul_power(u.pucch_rssi);
  o["invalid_uci"] = encode_invalid_uci(u.invalid_uci);
  return o;
}

json encode_ul_phy(const aurora_metrics_ext& x)
{
  json o;
  o["pusch_rsrp"]  = encode_ul_power(x.ul_phy_pusch_rsrp);
  o["pusch_rssi"]  = encode_ul_power(x.ul_phy_pusch_rssi);
  o["pucch_rsrp"]  = encode_ul_power(x.ul_phy_pucch_rsrp);
  o["pucch_rssi"]  = encode_ul_power(x.ul_phy_pucch_rssi);
  o["invalid_uci"] = encode_invalid_uci(x.ul_phy_invalid_uci);
  return o;
}

constexpr const char* sched_delay_names[AURORA_SCHED_DELAY_KINDS] = {
    "ce", "crc", "pusch_harq", "pucch_harq", "sr_to_pusch", "pdsch_distance", "pusch_distance", "srb0_flush",
    "srb1_flush"};

json encode_delays(const aurora_delay_t (&d)[AURORA_SCHED_DELAY_KINDS])
{
  json o;
  for (unsigned k = 0; k != AURORA_SCHED_DELAY_KINDS; ++k) {
    json v;
    AURORA_E3_FIELD(v, d[k], nof);
    AURORA_E3_FIELD(v, d[k], avg_ms);
    AURORA_E3_FIELD(v, d[k], max_ms);
    o[sched_delay_names[k]] = std::move(v);
  }
  return o;
}

json encode_sched(const aurora_metrics_ext& x)
{
  json o;
  o["latency_hist"]     = x.sched_latency_hist;
  o["latency_bin_us"]   = AURORA_SCHED_LAT_BIN_US;
  json f;
  AURORA_E3_FIELD(f, x.sched_failed, dl_pdcch);
  AURORA_E3_FIELD(f, x.sched_failed, ul_pdcch);
  AURORA_E3_FIELD(f, x.sched_failed, common_dl_pdcch);
  AURORA_E3_FIELD(f, x.sched_failed, common_ul_pdcch);
  AURORA_E3_FIELD(f, x.sched_failed, uci);
  AURORA_E3_FIELD(f, x.sched_failed, fallback_uci);
  o["failed_allocs"] = std::move(f);
  o["ue_reconf"]     = x.sched_ue_reconf;
  static constexpr const char* code_names[] = {"msg_ok",
                                               "msg_invalid_state",
                                               "msg_invalid_config",
                                               "out_of_sync",
                                               "msg_slot_err",
                                               "msg_bch_missing",
                                               "msg_invalid_sfn",
                                               "msg_ul_dci_err",
                                               "msg_tx_err",
                                               "msg_invalid_phy_id",
                                               "msg_uninstantiated_phy",
                                               "msg_invalid_dfe_profile",
                                               "phy_profile_incompatible_running_phy"};
  static constexpr const char* msg_names[AURORA_FAPI_ERR_MSGS] = {"dl_tti", "ul_tti", "ul_dci", "tx_data", "other"};
  json err;
  err["total"] = x.sched_err_ind.total;
  json by_code;
  for (unsigned i = 0; i != sizeof(code_names) / sizeof(code_names[0]); ++i) {
    by_code[code_names[i]] = x.sched_err_ind.by_code[i];
  }
  by_code["other"] = x.sched_err_ind.by_code[AURORA_FAPI_ERR_CODE_OTHER];
  err["by_code"]   = std::move(by_code);
  json by_msg;
  for (unsigned i = 0; i != AURORA_FAPI_ERR_MSGS; ++i) {
    by_msg[msg_names[i]] = x.sched_err_ind.by_msg[i];
  }
  err["by_msg"]  = std::move(by_msg);
  o["err_ind"]   = std::move(err);
  o["delay"]     = encode_delays(x.sched_delay);
  return o;
}

json encode_ue_sched(const aurora_sched_ue_stats_t& u)
{
  json o;
  o["delay"] = encode_delays(u.delay);
  AURORA_E3_FIELD(o, u, dl_harq_ack);
  AURORA_E3_FIELD(o, u, dl_harq_nack);
  AURORA_E3_FIELD(o, u, ul_crc_ok);
  AURORA_E3_FIELD(o, u, ul_crc_nok);
  AURORA_E3_FIELD(o, u, ta_tc);
  AURORA_E3_FIELD(o, u, srs_ta_tc);
  AURORA_E3_FIELD(o, u, pucch_ta_tc);
  AURORA_E3_FIELD(o, u, dl_bo_bytes);
  AURORA_E3_FIELD(o, u, dl_bo_srb_bytes);
  return o;
}

json encode_lat(const aurora_lat_t& l)
{
  json o;
  AURORA_E3_FIELD(o, l, nof);
  AURORA_E3_FIELD(o, l, avg_us);
  AURORA_E3_FIELD(o, l, min_us);
  AURORA_E3_FIELD(o, l, max_us);
  return o;
}

json encode_du_high(const aurora_metrics_ext& x)
{
  json o;
  o["wall"]         = encode_lat(x.duh_wall);
  o["dequeue"]      = encode_lat(x.duh_dequeue);
  o["sched"]        = encode_lat(x.duh_sched);
  o["dl_tti"]       = encode_lat(x.duh_dl_tti);
  o["tx_data"]      = encode_lat(x.duh_tx_data);
  o["ul_tti"]       = encode_lat(x.duh_ul_tti);
  o["slot_ind_gap"] = encode_lat(x.duh_slot_ind_gap);
  o["rlc_pull"]     = encode_lat(x.duh_rlc_pull);
  o["slots"]        = x.duh_slots;
  o["cpu_pct"]      = x.duh_cpu_pct;
  o["ctxsw"]        = {{"vol", x.duh_vol_ctxsw}, {"invol", x.duh_invol_ctxsw}};
  o["ul"]           = {{"pdus", x.duh_ul_pdus}, {"decode", encode_lat(x.duh_ul_decode)}};
  return o;
}

json encode_rlc_cell(const aurora_metrics_ext& x)
{
  json o;
  o["pull_latency"] = {{"nof", x.rlc_pull_lat_nof},
                       {"avg_ns", x.rlc_pull_lat_avg_ns},
                       {"max_ns", x.rlc_pull_lat_max_ns},
                       {"hist", x.rlc_pull_lat_hist}};
  return o;
}

json encode_pdcp_cell(const aurora_metrics_ext& x)
{
  json o;
  o["cpu_pct"]    = x.pdcp_cpu_pct;
  o["tx_cpu_pct"] = x.pdcp_tx_cpu_pct;
  o["rx_cpu_pct"] = x.pdcp_rx_cpu_pct;
  o["dl_latency"] = {{"nof", x.pdcp_dl_lat_nof}, {"avg_us", x.pdcp_dl_lat_avg_us}, {"max_us", x.pdcp_dl_lat_max_us}};
  o["ul_latency"] = {{"nof", x.pdcp_ul_lat_nof}, {"avg_us", x.pdcp_ul_lat_avg_us}, {"max_us", x.pdcp_ul_lat_max_us}};
  return o;
}

json encode_handover(const aurora_metrics_ext& x)
{
  json o;
  o["du"]         = json::array();
  unsigned nof_du = x.ho_du_count < AURORA_MAX_HO_DUS ? x.ho_du_count : AURORA_MAX_HO_DUS;
  for (unsigned i = 0; i != nof_du; ++i) {
    const aurora_du_ho_stats_t& d = x.ho_du[i];
    if (d.valid == 0) {
      continue;
    }
    json e;
    AURORA_E3_FIELD(e, d, gnb_du_id);
    AURORA_E3_FIELD(e, d, exec_attempts);
    AURORA_E3_FIELD(e, d, exec_success);
    AURORA_E3_FIELD(e, d, exec_attempts_total);
    AURORA_E3_FIELD(e, d, exec_success_total);
    AURORA_E3_FIELD(e, d, exec_success_rate);
    o["du"].push_back(std::move(e));
  }
  AURORA_E3_FIELD(o, x, ho_prep_attempts);
  AURORA_E3_FIELD(o, x, ho_prep_success);
  AURORA_E3_FIELD(o, x, ho_prep_attempts_total);
  AURORA_E3_FIELD(o, x, ho_prep_success_total);
  AURORA_E3_FIELD(o, x, ho_du_overflow);
  return o;
}

json encode_rrc(const aurora_metrics_ext& x)
{
  json                      o;
  const aurora_rrc_stats_t& r = x.rrc;
  AURORA_E3_FIELD(o, r, reest_attempts);
  AURORA_E3_FIELD(o, r, reest_success_with_ue_ctx);
  AURORA_E3_FIELD(o, r, reest_success_without_ue_ctx);
  AURORA_E3_FIELD(o, r, reest_attempts_total);
  AURORA_E3_FIELD(o, r, reest_success_with_ue_ctx_total);
  AURORA_E3_FIELD(o, r, reest_success_without_ue_ctx_total);
  AURORA_E3_FIELD(o, r, conn_cur);
  AURORA_E3_FIELD(o, r, conn_mean);
  AURORA_E3_FIELD(o, r, conn_max);
  AURORA_E3_FIELD(o, r, inactive_cur);
  AURORA_E3_FIELD(o, r, inactive_mean);
  AURORA_E3_FIELD(o, r, inactive_max);
  return o;
}

/// Non-zero entries of a per-cause counter array, keyed by the decimal cause index.
json encode_causes(const uint32_t (&c)[AURORA_NGAP_NOF_CAUSES])
{
  json o = json::object();
  for (unsigned k = 0; k != AURORA_NGAP_NOF_CAUSES; ++k) {
    if (c[k] != 0) {
      o[std::to_string(k)] = c[k];
    }
  }
  return o;
}

json encode_ngap(const aurora_metrics_ext& x)
{
  json     o;
  json     amfs  = json::array();
  unsigned nof   = x.ngap_amf_count < AURORA_MAX_AMFS ? x.ngap_amf_count : AURORA_MAX_AMFS;
  for (unsigned i = 0; i != nof; ++i) {
    const aurora_ngap_amf_t& a = x.ngap_amf[i];
    if (a.valid == 0) {
      continue;
    }
    json e;
    e["amf_name"] = c_string(a.amf_name, sizeof(a.amf_name));
    AURORA_E3_FIELD(e, a, amf_index);
    e["connected"] = a.connected != 0;
    AURORA_E3_FIELD(e, a, up_events);
    AURORA_E3_FIELD(e, a, down_events);
    e["pdu_sessions"] = {{"requested", a.pdu_requested},
                         {"setup", a.pdu_setup},
                         {"failed", a.pdu_failed},
                         {"requested_total", a.pdu_requested_total},
                         {"setup_total", a.pdu_setup_total},
                         {"failed_total", a.pdu_failed_total},
                         {"failed_by_cause", encode_causes(a.pdu_failed_by_cause)},
                         {"failed_by_cause_total", encode_causes(a.pdu_failed_by_cause_total)}};
    AURORA_E3_FIELD(e, a, cn_paging);
    AURORA_E3_FIELD(e, a, cn_paging_total);
    amfs.push_back(std::move(e));
  }
  o["amfs"] = std::move(amfs);
  return o;
}

json encode_cucp_cells(const aurora_metrics_ext& x)
{
  json     o   = json::array();
  unsigned nof = x.cucp_cell_count < AURORA_MAX_CUCP_CELLS ? x.cucp_cell_count : AURORA_MAX_CUCP_CELLS;
  for (unsigned i = 0; i != nof; ++i) {
    const aurora_cucp_cell_t& c = x.cucp_cell[i];
    if (c.valid == 0) {
      continue;
    }
    json e;
    AURORA_E3_FIELD(e, c, gnb_du_id);
    AURORA_E3_FIELD(e, c, nci);
    AURORA_E3_FIELD(e, c, pci);
    AURORA_E3_FIELD(e, c, plmn);
    o.push_back(std::move(e));
  }
  return o;
}

const char* rrc_state_name(uint8_t s)
{
  switch (s) {
    case AURORA_RRC_STATE_IDLE:
      return "idle";
    case AURORA_RRC_STATE_CONNECTED:
      return "connected";
    case AURORA_RRC_STATE_INACTIVE:
      return "inactive";
    default:
      return "unknown";
  }
}

json encode_cucp_ues(const aurora_metrics_ext& x)
{
  json     ues = json::array();
  unsigned nof = x.cucp_ue_count < MAX_NO_UEs ? x.cucp_ue_count : MAX_NO_UEs;
  for (unsigned i = 0; i != nof; ++i) {
    const aurora_cucp_ue_t& u = x.cucp_ue[i];
    if (u.valid == 0) {
      continue;
    }
    json e;
    AURORA_E3_FIELD(e, u, cu_cp_ue_index);
    AURORA_E3_FIELD(e, u, rnti);
    AURORA_E3_FIELD(e, u, pci);
    AURORA_E3_FIELD(e, u, gnb_du_id);
    e["rrc_state"] = rrc_state_name(u.rrc_state);
    if (u.has_imeisv != 0) {
      AURORA_E3_FIELD(e, u, masked_imeisv);
    }
    ues.push_back(std::move(e));
  }
  json o;
  o["ues"]            = std::move(ues);
  o["active_imeisvs"] = x.cucp_imeisv_count;
  return o;
}

json encode_meas_cell(const aurora_meas_cell_t& c, bool with_pci)
{
  json o = json::object();
  if (with_pci) {
    o["pci"] = c.pci;
  }
  if (c.valid & AURORA_MEAS_RSRP) {
    o["rsrp_dbm"] = c.rsrp_dbm;
  }
  if (c.valid & AURORA_MEAS_RSRQ) {
    o["rsrq_db"] = c.rsrq_db;
  }
  if (c.valid & AURORA_MEAS_SINR) {
    o["sinr_db"] = c.sinr_db;
  }
  return o;
}

json encode_ue_meas(const aurora_metrics_ext& x)
{
  json o = json::array();
  for (unsigned i = 0; i != MAX_NO_UEs; ++i) {
    const aurora_ue_meas_t& u = x.ue_meas[i];
    if (u.valid == 0) {
      continue;
    }
    json e;
    e["ue_slot"] = i;
    AURORA_E3_FIELD(e, u, cu_cp_ue_index);
    AURORA_E3_FIELD(e, u, rnti);
    AURORA_E3_FIELD(e, u, serving_pci);
    AURORA_E3_FIELD(e, u, nof_reports);
    e["serving"]    = encode_meas_cell(u.serving, false);
    json neighbours = json::array();
    for (unsigned k = 0; k != u.nof_neigh && k != AURORA_MAX_MEAS_NEIGH; ++k) {
      neighbours.push_back(encode_meas_cell(u.neigh[k], true));
    }
    e["neighbours"] = std::move(neighbours);
    o.push_back(std::move(e));
  }
  return o;
}

json encode_l1_fapi(const aurora_metrics_ext& x)
{
  static constexpr const char* dl_names[AURORA_L1_FAPI_DL_PDU_TYPES] = {"pdcch", "pdsch", "csi_rs", "ssb", "prs"};
  static constexpr const char* ul_names[AURORA_L1_FAPI_UL_PDU_TYPES] = {"prach", "pusch", "pucch", "srs"};
  static constexpr const char* uci_names[AURORA_L1_FAPI_UCI_KINDS]   = {"pusch", "pucch_f0f1", "pucch_f234"};

  json     o = json::array();
  unsigned n = x.l1_fapi_nof_sectors < AURORA_MAX_RC_CELLS ? x.l1_fapi_nof_sectors : AURORA_MAX_RC_CELLS;
  for (unsigned i = 0; i != n; ++i) {
    const aurora_l1_fapi_sector_t& s = x.l1_fapi[i];
    if (s.valid == 0) {
      continue;
    }
    json e;
    e["sector"] = i;
    AURORA_E3_FIELD(e, s, numerology);
    AURORA_E3_FIELD(e, s, slot_ind);
    AURORA_E3_FIELD(e, s, slot_missed);
    AURORA_E3_FIELD(e, s, slot_non_advancing);
    AURORA_E3_FIELD(e, s, slot_interval_min_ns);
    AURORA_E3_FIELD(e, s, slot_interval_max_ns);
    AURORA_E3_FIELD(e, s, slot_interval_avg_ns);
    AURORA_E3_FIELD(e, s, slot_jitter_avg_ns);
    AURORA_E3_FIELD(e, s, slot_jitter_max_ns);
    AURORA_E3_FIELD(e, s, dl_tti_req);
    AURORA_E3_FIELD(e, s, ul_tti_req);
    AURORA_E3_FIELD(e, s, ul_dci_req);
    AURORA_E3_FIELD(e, s, tx_data_req);
    json dl;
    for (unsigned k = 0; k != AURORA_L1_FAPI_DL_PDU_TYPES; ++k) {
      dl[dl_names[k]] = s.dl_pdus[k];
    }
    e["dl_pdus"] = std::move(dl);
    json ul;
    for (unsigned k = 0; k != AURORA_L1_FAPI_UL_PDU_TYPES; ++k) {
      ul[ul_names[k]] = s.ul_pdus[k];
    }
    e["ul_pdus"] = std::move(ul);
    AURORA_E3_FIELD(e, s, ul_dci_pdcch);
    AURORA_E3_FIELD(e, s, tx_data_pdus);
    AURORA_E3_FIELD(e, s, tx_data_bytes);
    AURORA_E3_FIELD(e, s, rx_data_ind);
    AURORA_E3_FIELD(e, s, rx_data_empty);
    AURORA_E3_FIELD(e, s, rx_data_bytes);
    AURORA_E3_FIELD(e, s, crc_ind);
    AURORA_E3_FIELD(e, s, crc_ko);
    json uci;
    for (unsigned k = 0; k != AURORA_L1_FAPI_UCI_KINDS; ++k) {
      uci[uci_names[k]] = s.uci_ind[k];
    }
    e["uci_ind"] = std::move(uci);
    AURORA_E3_FIELD(e, s, srs_ind);
    AURORA_E3_FIELD(e, s, rach_ind);
    AURORA_E3_FIELD(e, s, prach_preambles);
    e["prach_pwr"]  = encode_ul_power(s.prach_pwr);
    e["prach_rssi"] = encode_ul_power(s.prach_rssi);
    e["prach_snr"]  = encode_ul_power(s.prach_snr);
    AURORA_E3_FIELD(e, s, prach_ta_avg_tc);
    AURORA_E3_FIELD(e, s, prach_ta_max_tc);
    AURORA_E3_FIELD(e, s, ul_lag_nof);
    AURORA_E3_FIELD(e, s, ul_lag_avg_slots);
    AURORA_E3_FIELD(e, s, ul_lag_max_slots);
    AURORA_E3_FIELD(e, s, err_ind);
    o.push_back(std::move(e));
  }
  return o;
}

json encode_process(const aurora_metrics& m)
{
  json o;
  AURORA_E3_FIELD(o, m, ru_utime_us);
  AURORA_E3_FIELD(o, m, ru_stime_us);
  AURORA_E3_FIELD(o, m, ru_maxrss_kb);
  AURORA_E3_FIELD(o, m, ru_minflt);
  AURORA_E3_FIELD(o, m, ru_majflt);
  AURORA_E3_FIELD(o, m, ru_inblock);
  AURORA_E3_FIELD(o, m, ru_oublock);
  AURORA_E3_FIELD(o, m, ru_nvcsw);
  AURORA_E3_FIELD(o, m, ru_nivcsw);
  return o;
}

json encode_bufpool(const aurora_metrics_ext& x)
{
  json o;
  o["capacity"]    = x.bufpool_capacity_segments;
  o["free"]        = x.bufpool_free_segments_approx;
  o["central"]     = x.bufpool_central_cache_segments;
  o["central_min"] = x.bufpool_central_cache_min_segments;
  return o;
}

json encode_threads(const aurora_thread_stats_t& ts)
{
  json arr = json::array();
  for (unsigned i = 0; i != AURORA_MAX_MONITORED_THREADS; ++i) {
    const aurora_thread_metrics_t& t = ts.threads[i];
    if (t.valid == 0) {
      continue;
    }
    json o;
    o["process_name"] = c_string(t.process_name, sizeof(t.process_name));
    o["thread_name"]  = c_string(t.thread_name, sizeof(t.thread_name));
    AURORA_E3_FIELD(o, t, pid);
    AURORA_E3_FIELD(o, t, tid);
    AURORA_E3_FIELD(o, t, cpu_id);
    AURORA_E3_FIELD(o, t, total_events);
    AURORA_E3_FIELD(o, t, max_runtime_ns);
    o["hist_runtime"]          = t.hist_runtime.bin;
    o["hist_runtime_overflow"] = t.hist_runtime.overflow;
    AURORA_E3_FIELD(o, t, total_runtime_ns);
    AURORA_E3_FIELD(o, t, mean_ns);
    AURORA_E3_FIELD(o, t, range_ns);
    AURORA_E3_FIELD(o, t, variance_ns2);
    AURORA_E3_FIELD(o, t, std_deviation_ns);
    AURORA_E3_FIELD(o, t, skewness);
    AURORA_E3_FIELD(o, t, kurtosis);
    AURORA_E3_FIELD(o, t, outliers_low);
    AURORA_E3_FIELD(o, t, outliers_high);
    AURORA_E3_FIELD(o, t, irq_count);
    AURORA_E3_FIELD(o, t, voluntary_ctxsw);
    AURORA_E3_FIELD(o, t, involuntary_ctxsw);
    AURORA_E3_FIELD(o, t, cpu_migrations);
    arr.push_back(std::move(o));
  }
  return arr;
}

/// Per-bearer arrays of one UE slot; entries with rnti == 0 are unused.
template <typename T, typename Encoder>
json encode_bearers(const T (&rbs)[MAX_RBS_PER_UE], Encoder enc)
{
  json arr = json::array();
  for (const T& rb : rbs) {
    if (rb.rnti != 0) {
      arr.push_back(enc(rb));
    }
  }
  return arr;
}

/// Encodes the bearers of \p rbs, merging the extension row of each bearer (indexed like \p rbs) into its entry.
template <typename T, typename X, typename Encoder, typename ExtEncoder>
json encode_bearers(const T (&rbs)[MAX_RBS_PER_UE], const X (&ext)[MAX_RBS_PER_UE], Encoder enc, ExtEncoder ext_enc)
{
  json arr = json::array();
  for (unsigned i = 0; i != MAX_RBS_PER_UE; ++i) {
    if (rbs[i].rnti == 0) {
      continue;
    }
    json o = enc(rbs[i]);
    if (ext[i].rnti == rbs[i].rnti) {
      ext_enc(o, ext[i]);
    }
    arr.push_back(std::move(o));
  }
  return arr;
}

json encode_ues(const aurora_metrics& m, const e3sm::telemetry_mask& mask)
{
  using e3sm::telemetry;
  const bool mac  = e3sm::has(mask, telemetry::ue_mac);
  const bool fapi = e3sm::has(mask, telemetry::ue_fapi);
  const bool csi  = e3sm::has(mask, telemetry::ue_csi);
  const bool rlc  = e3sm::has(mask, telemetry::ue_rlc);
  const bool pdcp = e3sm::has(mask, telemetry::ue_pdcp);
  const bool gtp  = e3sm::has(mask, telemetry::ue_gtp);
  const bool phy  = e3sm::has(mask, telemetry::ue_ul_phy);
  const bool schd = e3sm::has(mask, telemetry::ue_sched);

  json arr = json::array();
  for (unsigned i = 0; i != MAX_NO_UEs; ++i) {
    json ue;
    // The UE key of a slot is the same in every per-UE array of the slot (C-RNTI, or UE index + 1 where the layer
    // has no RNTI, see aurora_shm.h). Take it from the first array that holds the slot.
    uint32_t rnti = 0;
    if (mac && m.mac_ue_stats[i].rnti != 0) {
      ue["mac"] = encode_ue_mac(m.mac_ue_stats[i]);
      rnti      = m.mac_ue_stats[i].rnti;
    }
    if (fapi && m.fapi_ue_metrics[i].rnti != 0) {
      ue["fapi"] = encode_ue_fapi(m.fapi_ue_metrics[i]);
      rnti       = rnti != 0 ? rnti : m.fapi_ue_metrics[i].rnti;
    }
    if (csi && m.ext.csi[i].rnti != 0) {
      ue["csi"] = encode_ue_csi(m.ext.csi[i]);
      rnti      = rnti != 0 ? rnti : m.ext.csi[i].rnti;
    }
    if (phy && m.ext.ul_phy[i].rnti != 0) {
      ue["ul_phy"] = encode_ul_phy_ue(m.ext.ul_phy[i]);
      rnti         = rnti != 0 ? rnti : m.ext.ul_phy[i].rnti;
    }
    if (schd && m.ext.sched_ue[i].rnti != 0) {
      ue["sched"] = encode_ue_sched(m.ext.sched_ue[i]);
      if (m.ext.ue_ext[i].rnti == m.ext.sched_ue[i].rnti) {
        ue["sched"]["dl_harq_dtx"] = m.ext.ue_ext[i].dl_harq_dtx;
      }
      rnti        = rnti != 0 ? rnti : m.ext.sched_ue[i].rnti;
    }
    if (rlc) {
      json rbs = encode_bearers(m.rlc_rb_stats[i], m.ext.rlc_rb_ext[i], encode_rlc, encode_rlc_ext);
      if (!rbs.empty()) {
        ue["rlc"] = std::move(rbs);
      }
    }
    if (pdcp) {
      json rbs = encode_bearers(m.pdcp_rb_stats[i], m.ext.pdcp_rb_ext[i], encode_pdcp, encode_pdcp_ext);
      if (!rbs.empty()) {
        ue["pdcp"] = std::move(rbs);
      }
    }
    if (gtp) {
      json tun = encode_bearers(m.gtp_tunnel_stats[i], encode_gtp);
      if (!tun.empty()) {
        ue["gtp"] = std::move(tun);
      }
    }
    if (ue.empty()) {
      continue;
    }
    if (rnti == 0) {
      // Only bearer arrays matched: take the key of the first valid bearer/tunnel.
      for (unsigned rb = 0; rb != MAX_RBS_PER_UE && rnti == 0; ++rb) {
        rnti = m.rlc_rb_stats[i][rb].rnti != 0    ? m.rlc_rb_stats[i][rb].rnti
               : m.pdcp_rb_stats[i][rb].rnti != 0 ? m.pdcp_rb_stats[i][rb].rnti
                                                  : m.gtp_tunnel_stats[i][rb].rnti;
      }
    }
    ue["ue_slot"] = i;
    ue["rnti"]    = rnti;
    arr.push_back(std::move(ue));
  }
  return arr;
}

} // namespace

json e3sm::ran_function_data()
{
  json arr = json::array();
  for (const stream_desc& s : streams) {
    json d;
    d["telemetryIdentifier"] = static_cast<uint32_t>(s.id);
    d["stream_id"]           = s.stream_id;
    d["data_type"]           = s.data_type;
    d["description"]         = s.description;
    d["status"]              = "available";
    json delivery;
    delivery["transport_type"] = "protocolData";
    delivery["keyword"]        = s.stream_id;
    delivery["encoding"]       = "json";
    d["delivery_method"]       = std::move(delivery);
    arr.push_back(std::move(d));
  }
  return arr;
}

json e3sm::ran_function_definition()
{
  json ids = json::array();
  for (uint32_t id = 1; id <= nof_telemetry_ids; ++id) {
    ids.push_back(id);
  }
  json rf;
  rf["ranFunctionIdentifier"]   = ran_function_id;
  rf["ranFunctionName"]         = ran_function_name;
  rf["ranFunctionVersion"]      = ran_function_version;
  rf["telemetryIdentifierList"] = std::move(ids);
  rf["controlIdentifierList"]   = json::array();
  rf["ranFunctionData"]         = ran_function_data();
  return rf;
}

json e3sm::encode_protocol_data(const aurora_metrics& m, const telemetry_mask& mask)
{
  json pd = json::object();
  if (has(mask, telemetry::timestamp)) {
    pd["timestamp_us"] = m.timestamp_us;
  }
  if (has(mask, telemetry::node)) {
    pd["node"] = encode_node(m);
  }
  if (has(mask, telemetry::anomaly_label)) {
    pd["anomaly_label"] = c_string(m.ext.anomaly_label, sizeof(m.ext.anomaly_label));
  }
  if (has(mask, telemetry::cell)) {
    pd["cell"] = encode_cell(m);
  }
  if (has(mask, telemetry::kpm)) {
    pd["kpm"] = encode_kpm(m);
  }
  if (has(mask, telemetry::rc_cells)) {
    pd["rc_cells"] = encode_rc_cells(m);
  }
  if (has(mask, telemetry::fapi)) {
    pd["fapi"] = encode_fapi(m);
  }
  if (has(mask, telemetry::flows)) {
    pd["flows"] = encode_flows(m);
  }
  if (has(mask, telemetry::histograms)) {
    pd["hist"] = encode_histograms(m);
  }
  if (has(mask, telemetry::ue_mac) || has(mask, telemetry::ue_fapi) || has(mask, telemetry::ue_csi) ||
      has(mask, telemetry::ue_rlc) || has(mask, telemetry::ue_pdcp) || has(mask, telemetry::ue_gtp) ||
      has(mask, telemetry::ue_ul_phy) || has(mask, telemetry::ue_sched)) {
    pd["ues"] = encode_ues(m, mask);
  }
  if (has(mask, telemetry::f1c)) {
    pd["f1c"] = encode_f1c(m);
  }
  if (has(mask, telemetry::f1u)) {
    pd["f1u"] = encode_f1u(m);
  }
  if (has(mask, telemetry::handover)) {
    pd["handover"] = encode_handover(m.ext);
  }
  if (has(mask, telemetry::process)) {
    pd["process"] = encode_process(m);
  }
  if (has(mask, telemetry::threads)) {
    pd["threads"] = encode_threads(m.thread_stats);
  }
  if (has(mask, telemetry::ul_phy)) {
    pd["ul_phy"] = encode_ul_phy(m.ext);
  }
  if (has(mask, telemetry::sched)) {
    pd["sched"] = encode_sched(m.ext);
  }
  if (has(mask, telemetry::du_high)) {
    pd["du_high"] = encode_du_high(m.ext);
  }
  if (has(mask, telemetry::rlc_cell)) {
    pd["rlc_cell"] = encode_rlc_cell(m.ext);
  }
  if (has(mask, telemetry::pdcp_cell)) {
    pd["pdcp_cell"] = encode_pdcp_cell(m.ext);
  }
  if (has(mask, telemetry::rrc)) {
    pd["rrc"] = encode_rrc(m.ext);
  }
  if (has(mask, telemetry::ngap)) {
    pd["ngap"] = encode_ngap(m.ext);
  }
  if (has(mask, telemetry::cucp_cells)) {
    pd["cucp_cells"] = encode_cucp_cells(m.ext);
  }
  if (has(mask, telemetry::cucp_ues)) {
    pd["cucp_ues"] = encode_cucp_ues(m.ext);
  }
  if (has(mask, telemetry::ue_meas)) {
    pd["ue_meas"] = encode_ue_meas(m.ext);
  }
  if (has(mask, telemetry::l1_fapi)) {
    pd["l1_fapi"] = encode_l1_fapi(m.ext);
  }
  if (has(mask, telemetry::bufpool)) {
    pd["bufpool"] = encode_bufpool(m.ext);
  }
  return pd;
}

// AURORA E3 interface tests: AURORA_KPM service model encoding and, when built with ZeroMQ, an end-to-end E3AP
// exchange (setup, subscription, indications, delete, release) against a running AURORA instance, with this test
// playing the role of the E3 Manager.

#include "lib/aurora/e3/aurora_e3_sm.h"
#include "ocudu/aurora/aurora.h"
#include <cstring>
#include <gtest/gtest.h>
#include <memory>
#include <thread>
#include <unistd.h>
#ifdef AURORA_E3_ENABLED
#include <zmq.h>
#endif

using namespace ocudu;
using namespace aurora;
using json = nlohmann::json;

namespace {

std::unique_ptr<aurora_metrics> make_snapshot()
{
  auto m = std::make_unique<aurora_metrics>();
  std::memset(m.get(), 0, sizeof(aurora_metrics));
  m->ran_type               = RAN_DU;
  m->collection_interval_ms = 100;
  m->timestamp_us           = 1234567;
  m->active_ue_count        = 1;
  m->sinr_avg               = 17.5F;
  std::snprintf(m->ext.anomaly_label, sizeof(m->ext.anomaly_label), "normal");
  m->kpm_metric_count              = 1;
  m->kpm_metrics[0].measurement_id = 7;
  std::snprintf(m->kpm_metrics[0].name, sizeof(m->kpm_metrics[0].name), "DRB.UEThpDl");
  m->kpm_metrics[0].value_type   = 1;
  m->kpm_metrics[0].value_real   = 42.5;
  m->mac_ue_stats[3].rnti        = 0x4601;
  m->mac_ue_stats[3].wb_cqi      = 12;
  m->ext.csi[3].rnti             = 0x4601;
  m->ext.csi[3].nof_rs           = 2;
  m->rlc_rb_stats[3][4].rnti     = 0x4601;
  m->rlc_rb_stats[3][4].rbid     = 4;
  m->gtp_tunnel_stats[5][0].rnti = 6; // A UE slot with only a GTP-U tunnel (CU-UP style key).
  m->ext.ul_phy[3].rnti                        = 0x4601;
  m->ext.ul_phy[3].pusch_rsrp.nof              = 4;
  m->ext.ul_phy[3].pusch_rsrp.avg              = -71.5F;
  m->ext.ul_phy[3].invalid_uci.pucch_f0f1_harq = 2;
  m->ext.ul_phy_pucch_rssi.nof                 = 9;
  m->ext.sched_ue[3].rnti                                       = 0x4601;
  m->ext.sched_ue[3].dl_harq_ack                                = 7;
  m->ext.sched_ue[3].ta_tc                                      = -12;
  m->ext.ue_ext[3].rnti                                         = 0x4601;
  m->ext.ue_ext[3].dl_harq_dtx                                  = 2;
  m->ext.ho_du_overflow                                         = 5;
  m->ext.sched_ue[3].delay[AURORA_SCHED_DELAY_CRC].nof          = 2;
  m->ext.sched_ue[3].delay[AURORA_SCHED_DELAY_CRC].max_ms       = 1.5F;
  m->ext.sched_latency_hist[9]                                  = 3;
  m->ext.sched_failed.uci                                       = 5;
  m->ext.sched_err_ind.total                                    = 2;
  m->ext.sched_err_ind.by_code[4]                               = 2;
  m->ext.sched_err_ind.by_msg[AURORA_FAPI_ERR_MSG_DL_TTI]       = 2;
  m->ext.sched_delay[AURORA_SCHED_DELAY_SR_TO_PUSCH].avg_ms     = 4.25F;
  m->ext.duh_wall.nof                                           = 10;
  m->ext.duh_wall.max_us                                        = 321.0F;
  m->ext.duh_cpu_pct                                            = 12.5F;
  m->ext.duh_ul_pdus                                            = 6;
  m->ext.rlc_rb_ext[3][4].rnti                                  = 0x4601;
  m->ext.rlc_rb_ext[3][4].tx_sdu_dropped                        = 3;
  m->ext.rlc_rb_ext[3][4].tx_pull_lat_nof                       = 2;
  m->ext.rlc_rb_ext[3][4].tx_pull_lat_max_ns                    = 9000;
  m->ext.rlc_pull_lat_hist[7]                                   = 2;
  m->ext.rlc_pull_lat_nof                                       = 2;
  m->pdcp_rb_stats[5][4].rnti                                   = 6;
  m->pdcp_rb_stats[5][4].rbid                                   = 1;
  m->ext.pdcp_rb_ext[5][4].rnti                                 = 6;
  m->ext.pdcp_rb_ext[5][4].rx_cpu_pct                           = 2.5F;
  m->ext.pdcp_rb_ext[5][4].rx_integrity_failed                  = 1;
  m->ext.pdcp_cpu_pct                                           = 7.5F;
  m->ext.pdcp_ul_lat_avg_us                                     = 120.0F;
  return m;
}

} // namespace

TEST(aurora_e3_sm, ran_function_definition_lists_every_stream)
{
  json rf = e3sm::ran_function_definition();
  EXPECT_EQ(rf["ranFunctionIdentifier"], e3sm::ran_function_id);
  ASSERT_EQ(rf["telemetryIdentifierList"].size(), e3sm::nof_telemetry_ids);
  ASSERT_EQ(rf["ranFunctionData"].size(), e3sm::nof_telemetry_ids);
  for (uint32_t i = 0; i != e3sm::nof_telemetry_ids; ++i) {
    EXPECT_EQ(rf["ranFunctionData"][i]["telemetryIdentifier"], i + 1);
    EXPECT_EQ(rf["ranFunctionData"][i]["delivery_method"]["transport_type"], "protocolData");
  }
}

TEST(aurora_e3_sm, only_subscribed_streams_are_encoded)
{
  auto                 m = make_snapshot();
  e3sm::telemetry_mask mask;
  e3sm::add(mask, e3sm::telemetry::timestamp);
  e3sm::add(mask, e3sm::telemetry::cell);
  json pd = e3sm::encode_protocol_data(*m, mask);
  EXPECT_EQ(pd["timestamp_us"], 1234567U);
  EXPECT_FLOAT_EQ(pd["cell"]["sinr_avg"].get<float>(), 17.5F);
  EXPECT_FALSE(pd.contains("ues"));
  EXPECT_FALSE(pd.contains("kpm"));
  EXPECT_FALSE(pd.contains("anomaly_label"));
}

TEST(aurora_e3_sm, all_streams_encode_root_and_per_ue_data)
{
  auto                 m = make_snapshot();
  e3sm::telemetry_mask mask;
  mask.set();
  json pd = e3sm::encode_protocol_data(*m, mask);
  EXPECT_EQ(pd["anomaly_label"], "normal");
  EXPECT_EQ(pd["node"]["ran_type"], "du");
  ASSERT_EQ(pd["kpm"].size(), 1U);
  EXPECT_EQ(pd["kpm"][0]["name"], "DRB.UEThpDl");
  EXPECT_DOUBLE_EQ(pd["kpm"][0]["value"].get<double>(), 42.5);
  ASSERT_EQ(pd["ues"].size(), 2U);
  const json& ue = pd["ues"][0];
  EXPECT_EQ(ue["ue_slot"], 3U);
  EXPECT_EQ(ue["rnti"], 0x4601U);
  EXPECT_EQ(ue["mac"]["wb_cqi"], 12U);
  EXPECT_EQ(ue["csi"]["cri"].size(), 2U);
  EXPECT_EQ(ue["ul_phy"]["pusch_rsrp"]["nof"], 4U);
  EXPECT_FLOAT_EQ(ue["ul_phy"]["pusch_rsrp"]["avg"].get<float>(), -71.5F);
  EXPECT_EQ(ue["ul_phy"]["invalid_uci"]["pucch_f0f1_harq"], 2U);
  EXPECT_FALSE(pd["ues"][1].contains("ul_phy"));
  EXPECT_EQ(pd["ul_phy"]["pucch_rssi"]["nof"], 9U);
  EXPECT_EQ(ue["sched"]["dl_harq_ack"], 7U);
  EXPECT_EQ(ue["sched"]["ta_tc"], -12);
  EXPECT_EQ(ue["sched"]["delay"]["crc"]["nof"], 2U);
  EXPECT_FLOAT_EQ(ue["sched"]["delay"]["crc"]["max_ms"].get<float>(), 1.5F);
  EXPECT_EQ(ue["sched"]["dl_harq_dtx"], 2U);
  EXPECT_FALSE(pd["ues"][1].contains("sched"));
  ASSERT_EQ(pd["sched"]["latency_hist"].size(), size_t(AURORA_SCHED_LAT_BINS));
  EXPECT_EQ(pd["sched"]["latency_hist"][9], 3U);
  EXPECT_EQ(pd["sched"]["failed_allocs"]["uci"], 5U);
  EXPECT_EQ(pd["sched"]["err_ind"]["total"], 2U);
  EXPECT_EQ(pd["sched"]["err_ind"]["by_code"]["msg_slot_err"], 2U);
  EXPECT_EQ(pd["sched"]["err_ind"]["by_msg"]["dl_tti"], 2U);
  EXPECT_FLOAT_EQ(pd["sched"]["delay"]["sr_to_pusch"]["avg_ms"].get<float>(), 4.25F);
  EXPECT_EQ(pd["du_high"]["wall"]["nof"], 10U);
  EXPECT_FLOAT_EQ(pd["du_high"]["wall"]["max_us"].get<float>(), 321.0F);
  EXPECT_FLOAT_EQ(pd["du_high"]["cpu_pct"].get<float>(), 12.5F);
  EXPECT_EQ(pd["du_high"]["ul"]["pdus"], 6U);
  ASSERT_EQ(ue["rlc"].size(), 1U);
  EXPECT_EQ(ue["rlc"][0]["rbid"], 4U);
  EXPECT_EQ(ue["rlc"][0]["tx_sdu_dropped"], 3U);
  EXPECT_EQ(ue["rlc"][0]["tx_sdu_discarded"], 0U);
  EXPECT_EQ(ue["rlc"][0]["pull_latency"]["nof"], 2U);
  EXPECT_EQ(ue["rlc"][0]["pull_latency"]["max_ns"], 9000U);
  EXPECT_TRUE(ue["rlc"][0].contains("rx_sdu_latency"));
  ASSERT_EQ(pd["rlc_cell"]["pull_latency"]["hist"].size(), size_t(AURORA_RLC_PULL_LAT_BINS));
  EXPECT_EQ(pd["rlc_cell"]["pull_latency"]["hist"][7], 2U);
  EXPECT_EQ(pd["rlc_cell"]["pull_latency"]["nof"], 2U);
  ASSERT_EQ(pd["ues"][1]["pdcp"].size(), 1U);
  EXPECT_FLOAT_EQ(pd["ues"][1]["pdcp"][0]["cpu"]["rx_pct"].get<float>(), 2.5F);
  EXPECT_EQ(pd["ues"][1]["pdcp"][0]["rx_integrity_failed"], 1U);
  EXPECT_FLOAT_EQ(pd["pdcp_cell"]["cpu_pct"].get<float>(), 7.5F);
  EXPECT_FLOAT_EQ(pd["pdcp_cell"]["ul_latency"]["avg_us"].get<float>(), 120.0F);
  EXPECT_FALSE(ue.contains("gtp"));
  EXPECT_EQ(pd["ues"][1]["ue_slot"], 5U);
  EXPECT_EQ(pd["ues"][1]["rnti"], 6U);
  EXPECT_EQ(pd["ues"][1]["gtp"].size(), 1U);
  EXPECT_TRUE(pd["threads"].is_array());
  EXPECT_TRUE(pd["handover"]["du"].is_array());
  EXPECT_EQ(pd["handover"]["ho_du_overflow"], 5U);
  // Serialisable (no invalid UTF-8 from the fixed-size char arrays).
  EXPECT_FALSE(pd.dump().empty());
}

TEST(aurora_e3_sm, cu_cp_streams_encode_rrc_ngap_cells_ues_and_measurements)
{
  auto m      = make_snapshot();
  m->ran_type = RAN_CU_CP;
  aurora_metrics_ext& x                 = m->ext;
  x.rrc.reest_attempts                  = 3;
  x.rrc.reest_success_without_ue_ctx    = 1;
  x.rrc.conn_cur                        = 2;
  x.rrc.conn_mean                       = 1.5F;
  x.rrc.inactive_max                    = 1;
  x.ngap_amf_count                      = 1;
  x.ngap_amf[0].valid                   = 1;
  x.ngap_amf[0].connected               = 1;
  x.ngap_amf[0].down_events             = 1;
  x.ngap_amf[0].pdu_requested_total     = 7;
  x.ngap_amf[0].pdu_failed              = 1;
  x.ngap_amf[0].pdu_failed_by_cause[60] = 1;
  std::snprintf(x.ngap_amf[0].amf_name, sizeof(x.ngap_amf[0].amf_name), "open5gs-amf0");
  x.cucp_cell_count        = 1;
  x.cucp_cell[0].valid     = 1;
  x.cucp_cell[0].gnb_du_id = 411;
  x.cucp_cell[0].nci       = 0x66c000;
  x.cucp_cell[0].pci       = 1;
  x.cucp_cell[0].plmn      = 0x00f110;
  x.cucp_ue_count          = 2;
  x.cucp_imeisv_count      = 1;
  x.cucp_ue[0]             = {1, 0x4601, 1, 411, AURORA_RRC_STATE_CONNECTED, 1, 0, 0, 0x3569000012345U};
  x.cucp_ue[1]             = {1, 0x4602, 1, 411, AURORA_RRC_STATE_INACTIVE, 0, 0, 1, 0};
  x.ue_meas[0].valid       = 1;
  x.ue_meas[0].rnti        = 0x4601;
  x.ue_meas[0].serving_pci = 1;
  x.ue_meas[0].nof_reports = 2;
  x.ue_meas[0].serving     = {-80.0F, -10.5F, 0, 1, AURORA_MEAS_RSRP | AURORA_MEAS_RSRQ, 0};
  x.ue_meas[0].nof_neigh   = 1;
  x.ue_meas[0].neigh[0]    = {-85.0F, 0, 12.0F, 2, AURORA_MEAS_RSRP | AURORA_MEAS_SINR, 0};

  e3sm::telemetry_mask mask;
  for (auto t : {e3sm::telemetry::rrc,
                 e3sm::telemetry::ngap,
                 e3sm::telemetry::cucp_cells,
                 e3sm::telemetry::cucp_ues,
                 e3sm::telemetry::ue_meas}) {
    e3sm::add(mask, t);
  }
  json pd = e3sm::encode_protocol_data(*m, mask);
  EXPECT_EQ(pd.size(), 5U);

  EXPECT_EQ(pd["rrc"]["reest_attempts"], 3U);
  EXPECT_EQ(pd["rrc"]["reest_success_without_ue_ctx"], 1U);
  EXPECT_EQ(pd["rrc"]["conn_cur"], 2U);
  EXPECT_FLOAT_EQ(pd["rrc"]["conn_mean"].get<float>(), 1.5F);
  EXPECT_EQ(pd["rrc"]["inactive_max"], 1U);

  ASSERT_EQ(pd["ngap"]["amfs"].size(), 1U);
  const json& amf = pd["ngap"]["amfs"][0];
  EXPECT_EQ(amf["amf_name"], "open5gs-amf0");
  EXPECT_EQ(amf["connected"], true);
  EXPECT_EQ(amf["down_events"], 1U);
  EXPECT_EQ(amf["pdu_sessions"]["requested_total"], 7U);
  EXPECT_EQ(amf["pdu_sessions"]["failed"], 1U);
  EXPECT_EQ(amf["pdu_sessions"]["failed_by_cause"], json({{"60", 1}}));
  EXPECT_TRUE(amf["pdu_sessions"]["failed_by_cause_total"].empty());

  ASSERT_EQ(pd["cucp_cells"].size(), 1U);
  EXPECT_EQ(pd["cucp_cells"][0]["gnb_du_id"], 411U);
  EXPECT_EQ(pd["cucp_cells"][0]["nci"], 0x66c000U);
  EXPECT_EQ(pd["cucp_cells"][0]["pci"], 1U);
  EXPECT_EQ(pd["cucp_cells"][0]["plmn"], 0x00f110U);

  ASSERT_EQ(pd["cucp_ues"]["ues"].size(), 2U);
  EXPECT_EQ(pd["cucp_ues"]["active_imeisvs"], 1U);
  EXPECT_EQ(pd["cucp_ues"]["ues"][0]["rrc_state"], "connected");
  EXPECT_EQ(pd["cucp_ues"]["ues"][0]["masked_imeisv"], 0x3569000012345U);
  EXPECT_EQ(pd["cucp_ues"]["ues"][1]["rrc_state"], "inactive");
  EXPECT_EQ(pd["cucp_ues"]["ues"][1]["cu_cp_ue_index"], 1U);
  EXPECT_FALSE(pd["cucp_ues"]["ues"][1].contains("masked_imeisv"));

  ASSERT_EQ(pd["ue_meas"].size(), 1U);
  const json& meas = pd["ue_meas"][0];
  EXPECT_EQ(meas["rnti"], 0x4601U);
  EXPECT_EQ(meas["nof_reports"], 2U);
  EXPECT_FLOAT_EQ(meas["serving"]["rsrp_dbm"].get<float>(), -80.0F);
  EXPECT_FLOAT_EQ(meas["serving"]["rsrq_db"].get<float>(), -10.5F);
  EXPECT_FALSE(meas["serving"].contains("sinr_db"));
  ASSERT_EQ(meas["neighbours"].size(), 1U);
  EXPECT_EQ(meas["neighbours"][0]["pci"], 2U);
  EXPECT_FLOAT_EQ(meas["neighbours"][0]["sinr_db"].get<float>(), 12.0F);
  EXPECT_FALSE(meas["neighbours"][0].contains("rsrq_db"));
  EXPECT_FALSE(pd.dump().empty());
}

TEST(aurora_e3_sm, l1_fapi_stream_encodes_valid_sectors)
{
  auto                m = make_snapshot();
  aurora_metrics_ext& x = m->ext;
  x.l1_fapi_nof_sectors = 2;
  // Sector 0 never exchanged a FAPI message: skipped.
  aurora_l1_fapi_sector_t& s                = x.l1_fapi[1];
  s.valid                                   = 1;
  s.numerology                              = 1;
  s.slot_ind                                = 200;
  s.slot_missed                             = 3;
  s.slot_jitter_max_ns                      = 4000;
  s.dl_pdus[AURORA_L1_FAPI_DL_SSB]          = 4;
  s.ul_pdus[AURORA_L1_FAPI_UL_PUCCH]        = 9;
  s.tx_data_bytes                           = 5000000000ULL;
  s.uci_ind[AURORA_L1_FAPI_UCI_PUCCH_F0F1]  = 7;
  s.rach_ind                                = 1;
  s.prach_preambles                         = 2;
  s.prach_pwr                               = {2, -30.0F, -35.0F, -25.0F};
  s.ul_lag_avg_slots                        = 4.0F;
  s.err_ind                                 = 1;

  e3sm::telemetry_mask mask;
  e3sm::add(mask, e3sm::telemetry::l1_fapi);
  json pd = e3sm::encode_protocol_data(*m, mask);
  EXPECT_EQ(pd.size(), 1U);
  ASSERT_EQ(pd["l1_fapi"].size(), 1U);
  const json& e = pd["l1_fapi"][0];
  EXPECT_EQ(e["sector"], 1U);
  EXPECT_EQ(e["numerology"], 1U);
  EXPECT_EQ(e["slot_ind"], 200U);
  EXPECT_EQ(e["slot_missed"], 3U);
  EXPECT_EQ(e["slot_jitter_max_ns"], 4000U);
  EXPECT_EQ(e["dl_pdus"]["ssb"], 4U);
  EXPECT_EQ(e["dl_pdus"]["pdsch"], 0U);
  EXPECT_EQ(e["ul_pdus"]["pucch"], 9U);
  EXPECT_EQ(e["tx_data_bytes"], 5000000000ULL);
  EXPECT_EQ(e["uci_ind"]["pucch_f0f1"], 7U);
  EXPECT_EQ(e["prach_preambles"], 2U);
  EXPECT_EQ(e["prach_pwr"]["nof"], 2U);
  EXPECT_FLOAT_EQ(e["prach_pwr"]["max"].get<float>(), -25.0F);
  EXPECT_FLOAT_EQ(e["ul_lag_avg_slots"].get<float>(), 4.0F);
  EXPECT_EQ(e["err_ind"], 1U);
}

TEST(aurora_e3_sm, bufpool_stream_encodes_pool_gauges)
{
  auto                m = make_snapshot();
  aurora_metrics_ext& x = m->ext;
  x.bufpool_capacity_segments          = 1024;
  x.bufpool_free_segments_approx       = 900;
  x.bufpool_central_cache_segments     = 864;
  x.bufpool_central_cache_min_segments = 512;

  e3sm::telemetry_mask mask;
  e3sm::add(mask, e3sm::telemetry::bufpool);
  ASSERT_TRUE(e3sm::is_valid_telemetry_id(34));
  json pd = e3sm::encode_protocol_data(*m, mask);
  EXPECT_EQ(pd.size(), 1U);
  const json& b = pd["bufpool"];
  EXPECT_EQ(b["capacity"], 1024U);
  EXPECT_EQ(b["free"], 900U);
  EXPECT_EQ(b["central"], 864U);
  EXPECT_EQ(b["central_min"], 512U);
}

#ifdef AURORA_E3_ENABLED

namespace {

struct zmq_peer {
  void* ctx = zmq_ctx_new();
  void* req = zmq_socket(ctx, ZMQ_REQ);
  void* sub = zmq_socket(ctx, ZMQ_SUB);
  void* pub = zmq_socket(ctx, ZMQ_PUB);

  zmq_peer(uint16_t rep_port, uint16_t pub_port, uint16_t sub_port)
  {
    int timeout_ms = 3000;
    int linger     = 0;
    for (void* s : {req, sub, pub}) {
      zmq_setsockopt(s, ZMQ_RCVTIMEO, &timeout_ms, sizeof(timeout_ms));
      zmq_setsockopt(s, ZMQ_LINGER, &linger, sizeof(linger));
    }
    zmq_setsockopt(sub, ZMQ_SUBSCRIBE, "", 0);
    zmq_connect(req, ("tcp://127.0.0.1:" + std::to_string(rep_port)).c_str());
    zmq_connect(sub, ("tcp://127.0.0.1:" + std::to_string(pub_port)).c_str());
    zmq_connect(pub, ("tcp://127.0.0.1:" + std::to_string(sub_port)).c_str());
  }
  ~zmq_peer()
  {
    zmq_close(req);
    zmq_close(sub);
    zmq_close(pub);
    zmq_ctx_term(ctx);
  }

  static void send(void* s, const json& j)
  {
    std::string m = j.dump();
    zmq_send(s, m.data(), m.size(), 0);
  }

  static json recv(void* s)
  {
    char buf[1 << 20];
    int  n = zmq_recv(s, buf, sizeof(buf), 0);
    if (n < 0) {
      return json();
    }
    return json::parse(std::string(buf, std::min<size_t>(size_t(n), sizeof(buf))));
  }

  /// Next message of the given type on the SUB socket (indications may arrive before a response).
  json recv_type(const std::string& type)
  {
    for (int i = 0; i != 50; ++i) {
      json j = recv(sub);
      if (j.is_null()) {
        return j;
      }
      if (j.value("type", "") == type) {
        return j;
      }
    }
    return json();
  }
};

} // namespace

TEST(aurora_e3_agent, setup_subscribe_indicate_delete_release)
{
  const uint16_t base = uint16_t(20000 + (::getpid() % 20000));

  aurora::config cfg;
  cfg.enabled                = true;
  cfg.type                   = aurora::ran_type::du;
  cfg.collection_interval    = std::chrono::milliseconds{50};
  cfg.shm_key                = 0x7c000000U | (static_cast<uint32_t>(::getpid()) & 0xffffffU);
  cfg.thread_metrics_enabled = false;
  cfg.anomaly_enabled        = false;
  cfg.e3_enabled             = true;
  cfg.e3_rep_port            = base;
  cfg.e3_pub_port            = base + 1;
  cfg.e3_sub_port            = base + 2;
  ASSERT_EQ(aurora::start(cfg), 0);

  {
    zmq_peer mgr(cfg.e3_rep_port, cfg.e3_pub_port, cfg.e3_sub_port);

    // Wrong protocol version is rejected.
    zmq_peer::send(mgr.req, {{"type", "setupRequest"}, {"id", 1}, {"e3apProtocolVersion", "0.9.0"}});
    json bad = zmq_peer::recv(mgr.req);
    EXPECT_EQ(bad["responseCode"], "negative");

    zmq_peer::send(mgr.req,
                   {{"type", "setupRequest"},
                    {"id", 2},
                    {"e3apProtocolVersion", "1.0.0"},
                    {"dAppName", "aurora_e3_test"},
                    {"dAppVersion", "1.0.0"},
                    {"vendor", "test"}});
    json setup = zmq_peer::recv(mgr.req);
    ASSERT_EQ(setup["responseCode"], "positive");
    EXPECT_EQ(setup["ranIdentifier"], "OCUDU_DU");
    ASSERT_EQ(setup["ranFunctionList"].size(), 1U);
    EXPECT_EQ(setup["ranFunctionList"][0]["ranFunctionIdentifier"], e3sm::ran_function_id);
    const uint32_t dapp_id = setup["dAppIdentifier"];

    // PUB/SUB slow joiner: give both connections time to complete before publishing.
    std::this_thread::sleep_for(std::chrono::milliseconds{300});

    // Unknown RAN function (NVIDIA KPM) is rejected.
    zmq_peer::send(mgr.pub,
                   {{"type", "subscriptionRequest"},
                    {"id", 3},
                    {"dAppIdentifier", dapp_id},
                    {"ranFunctionIdentifier", 2},
                    {"telemetryIdentifierList", {1}}});
    json rej = mgr.recv_type("subscriptionResponse");
    EXPECT_EQ(rej["responseCode"], "negative");

    aurora::record_flow(aurora::flow::f1u_rlc, 1000);
    zmq_peer::send(mgr.pub,
                   {{"type", "subscriptionRequest"},
                    {"id", 4},
                    {"dAppIdentifier", dapp_id},
                    {"ranFunctionIdentifier", e3sm::ran_function_id},
                    {"telemetryIdentifierList", {1, 3, 4, 8}},
                    {"periodicity", 50000}});
    json sub = mgr.recv_type("subscriptionResponse");
    ASSERT_EQ(sub["responseCode"], "positive");
    EXPECT_EQ(sub["requestId"], 4);
    const uint32_t sub_id = sub["subscriptionId"];

    json ind = mgr.recv_type("indicationMessage");
    ASSERT_FALSE(ind.is_null());
    EXPECT_EQ(ind["dAppIdentifier"], dapp_id);
    EXPECT_EQ(ind["subscriptionId"], sub_id);
    EXPECT_EQ(ind["ranFunctionIdentifier"], e3sm::ran_function_id);
    const json& pd = ind["protocolData"];
    EXPECT_TRUE(pd.contains("timestamp_us"));
    EXPECT_EQ(pd["anomaly_label"], "normal");
    EXPECT_TRUE(pd.contains("cell"));
    EXPECT_TRUE(pd.contains("flows"));
    EXPECT_FALSE(pd.contains("ues"));

    // Indications keep coming at the subscribed periodicity, with increasing timestamps.
    json ind2 = mgr.recv_type("indicationMessage");
    ASSERT_FALSE(ind2.is_null());
    EXPECT_GT(ind2["protocolData"]["timestamp_us"].get<uint64_t>(), pd["timestamp_us"].get<uint64_t>());

    zmq_peer::send(
        mgr.pub, {{"type", "subscriptionDelete"}, {"id", 5}, {"dAppIdentifier", dapp_id}, {"subscriptionId", sub_id}});
    json del = mgr.recv_type("subscriptionResponse");
    EXPECT_EQ(del["responseCode"], "positive");

    zmq_peer::send(mgr.pub, {{"type", "releaseMessage"}, {"id", 6}, {"dAppIdentifier", dapp_id}});
    std::this_thread::sleep_for(std::chrono::milliseconds{200});

    // Released: a new subscription for the old dApp id is ignored (no response at all).
    zmq_peer::send(mgr.pub,
                   {{"type", "subscriptionRequest"},
                    {"id", 7},
                    {"dAppIdentifier", dapp_id},
                    {"ranFunctionIdentifier", e3sm::ran_function_id},
                    {"telemetryIdentifierList", {1}}});
    EXPECT_TRUE(mgr.recv_type("subscriptionResponse").is_null());
  }
  aurora::stop();
}

#endif // AURORA_E3_ENABLED

// Unit tests of the AURORA core: hook -> accumulator -> shared-memory publication semantics.
// The publisher period is set to one hour so that the tests drive publish_interval() deterministically.

#include "lib/aurora/aurora_state.h"
#include "ocudu/adt/byte_buffer.h"
#include "ocudu/aurora/aurora.h"
#include <gtest/gtest.h>
#include <array>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace ocudu;
using namespace ocudu::aurora;

namespace {

class aurora_core_test : public ::testing::Test
{
protected:
  void SetUp() override
  {
    config cfg;
    cfg.enabled                = true;
    cfg.type                   = ran_type::gnb;
    cfg.collection_interval    = std::chrono::milliseconds{3600 * 1000};
    cfg.shm_key                = 0x7a000000U | (static_cast<uint32_t>(::getpid()) & 0xffffffU);
    cfg.thread_metrics_enabled = false;
    cfg.anomaly_enabled        = false;
    ASSERT_EQ(start(cfg), 0);
    ASSERT_TRUE(is_active());
    m = std::make_unique<aurora_metrics>();
    aurora::detail::init_shm_content(*m, cfg);
  }

  void TearDown() override { stop(); }

  const aurora_metrics& publish()
  {
    aurora::detail::publish_interval(*m, *aurora::detail::state.load());
    return *m;
  }

  std::unique_ptr<aurora_metrics> m;
};

grant_info make_grant(unsigned ue, uint16_t rnti, unsigned mcs, unsigned prbs, unsigned tbs, unsigned retxs = 0)
{
  grant_info g;
  g.ue_index  = ue;
  g.rnti      = rnti;
  g.mcs       = mcs;
  g.nof_prbs  = prbs;
  g.tbs_bytes = tbs;
  g.nof_retxs = retxs;
  return g;
}

} // namespace

TEST(aurora_hist, byte_bins_match_oai_boundaries)
{
  aurora_hist_t h{};
  for (uint32_t v : {0U, 63U, 64U, 127U, 128U, 1024U, 524287U, 524288U, 1048576U, 0xffffffffU}) {
    aurora_hist_record(&h, v);
  }
  EXPECT_EQ(h.bins[0], 2U);
  EXPECT_EQ(h.bins[1], 2U);
  EXPECT_EQ(h.bins[2], 1U);
  EXPECT_EQ(h.bins[5], 1U);
  EXPECT_EQ(h.bins[13], 1U);
  EXPECT_EQ(h.bins[14], 1U);
  EXPECT_EQ(h.bins[15], 2U);
  EXPECT_EQ(h.count, 10U);
  EXPECT_EQ(h.min_val, 0U);
  EXPECT_EQ(h.max_val, 0xffffffffU);
}

TEST(aurora_hist, shift_bins)
{
  aurora_hist_t h{};
  aurora_hist_record_shift(&h, 27, 2);
  aurora_hist_record_shift(&h, 1000, 5);
  EXPECT_EQ(h.bins[6], 1U);
  EXPECT_EQ(h.bins[15], 1U);
}

TEST(aurora_lifecycle, hooks_are_noops_when_not_started)
{
  ASSERT_FALSE(is_active());
  record_flow(flow::bhtx_in, 100);
  on_pdsch_grant(make_grant(0, 0x4601, 10, 10, 100));
  rlc_add(0, 4, rlc_counter::txsdu_pkts);
  on_sched_delay(0, sched_delay::crc, std::chrono::milliseconds{1});
  on_fapi_error_indication(4, 0x80);
  on_mac_dl_slot(mac_slot_timing{});
  on_mac_ul_pdu(std::chrono::nanoseconds{1});
  SUCCEED();
}

TEST_F(aurora_core_test, shm_segment_is_created_with_role)
{
  aurora_metrics* attached = aurora_get_metrics_by_key(static_cast<key_t>(aurora::detail::state.load()->cfg.shm_key));
  ASSERT_NE(attached, nullptr);
  EXPECT_EQ(attached->ran_type, RAN_GNB);
  EXPECT_EQ(attached->collection_interval_ms, 3600U * 1000U);
  EXPECT_EQ(attached->dl_fapi_mcs_min, 0xff);
}

TEST_F(aurora_core_test, traffic_flow_bytes_and_histogram_are_interval_deltas)
{
  record_flow(flow::bhtx_in, 100);
  record_flow(flow::bhtx_in, 1500);
  record_flow(flow::mac_rlc, 64);
  const aurora_metrics& r = publish();
  EXPECT_EQ(r.bhtx_in_size, 1600U);
  EXPECT_EQ(r.hist_bhtx_in.count, 2U);
  EXPECT_EQ(r.hist_bhtx_in.min_val, 100U);
  EXPECT_EQ(r.hist_bhtx_in.max_val, 1500U);
  EXPECT_EQ(r.hist_bhtx_in.sum, 1600U);
  EXPECT_EQ(r.hist_bhtx_in.bins[1], 1U);
  EXPECT_EQ(r.hist_bhtx_in.bins[5], 1U);
  EXPECT_EQ(r.mac_rlc_size, 64U);

  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.bhtx_in_size, 0U);
  EXPECT_EQ(r2.hist_bhtx_in.count, 0U);
  EXPECT_EQ(r2.hist_bhtx_in.min_val, 0U);
}

TEST_F(aurora_core_test, dl_harq_counts_nack_and_dtx_and_max_consecutive)
{
  on_ue_created(1, 0x4601);
  on_dl_harq_feedback(1, 0x4601, 3, harq_ack_status::nack);
  on_dl_harq_feedback(1, 0x4601, 3, harq_ack_status::dtx);
  on_dl_harq_feedback(1, 0x4601, 3, harq_ack_status::ack);
  on_dl_harq_feedback(1, 0x4601, 3, harq_ack_status::nack);
  on_dl_harq_feedback(1, 0x4601, 5, harq_ack_status::ack);
  const aurora_metrics& r = publish();
  EXPECT_EQ(r.dl_harq_ack, 2U);
  EXPECT_EQ(r.dl_harq_nack, 3U);
  EXPECT_EQ(r.dl_harq_total, 5U);
  EXPECT_DOUBLE_EQ(r.dl_harq_loss_rate, 0.6);
  EXPECT_EQ(r.dl_harq_max_cons, 2U);
  EXPECT_FLOAT_EQ(r.mac_ue_stats[1].dl_bler, 0.6F);
  // Extension version 9: DTX split out of the NACK count, per UE and per interval.
  EXPECT_EQ(r.ext.ue_ext[1].rnti, 0x4601U);
  EXPECT_EQ(r.ext.ue_ext[1].dl_harq_dtx, 1U);
  EXPECT_EQ(r.ext.sched_ue[1].dl_harq_nack, 3U);
  EXPECT_EQ(publish().ext.ue_ext[1].dl_harq_dtx, 0U);
  on_ue_removed(1);
  EXPECT_EQ(publish().ext.ue_ext[1].rnti, 0U);
}

TEST_F(aurora_core_test, ul_crc_and_sinr)
{
  on_ue_created(2, 0x4602);
  on_ul_crc(2, 0x4602, true, 12.5F);
  on_ul_crc(2, 0x4602, false, std::nullopt);
  on_ul_crc(2, 0x4602, true, std::nullopt);
  on_ul_dtx(2);
  const aurora_metrics& r = publish();
  EXPECT_EQ(r.ul_crc_total, 3U);
  EXPECT_EQ(r.ul_crc_loss, 1U);
  EXPECT_NEAR(r.ul_crc_loss_rate, 1.0 / 3, 1e-9);
  EXPECT_FLOAT_EQ(r.mac_ue_stats[2].pusch_snr, 12.5F);
  EXPECT_EQ(r.mac_ue_stats[2].ulsch_dtx, 1U);
  EXPECT_EQ(r.mac_ue_stats[2].rnti, 0x4602U);
}

TEST_F(aurora_core_test, ul_phy_power_and_invalid_uci_per_ue_and_pooled)
{
  on_ue_created(1, 0x4601);
  on_ue_created(4, 0x4604);
  on_ul_power(1, ul_power_channel::pusch, -60.0F, -50.0F);
  on_ul_power(1, ul_power_channel::pusch, -70.0F, std::nullopt);
  on_ul_power(4, ul_power_channel::pusch, -80.0F, std::nullopt);
  on_ul_power(4, ul_power_channel::pucch, std::nullopt, -45.5F);
  on_ul_power(9, ul_power_channel::pusch, -10.0F, -10.0F); // Unknown UE: dropped.
  on_invalid_uci(1, invalid_uci::pucch_f0f1_harq);
  on_invalid_uci(1, invalid_uci::pucch_f0f1_harq);
  on_invalid_uci(4, invalid_uci::pusch_csi);

  const aurora_metrics&           r  = publish();
  const aurora_ul_phy_ue_stats_t& u1 = r.ext.ul_phy[1];
  EXPECT_EQ(r.ext.version, AURORA_EXT_VERSION);
  EXPECT_EQ(u1.rnti, 0x4601U);
  EXPECT_EQ(u1.pusch_rsrp.nof, 2U);
  EXPECT_NEAR(u1.pusch_rsrp.avg, -65.0F, 1e-3);
  EXPECT_NEAR(u1.pusch_rsrp.min, -70.0F, 1e-3);
  EXPECT_NEAR(u1.pusch_rsrp.max, -60.0F, 1e-3);
  EXPECT_EQ(u1.pusch_rssi.nof, 1U);
  EXPECT_EQ(u1.pucch_rsrp.nof, 0U);
  EXPECT_EQ(u1.invalid_uci.pucch_f0f1_harq, 2U);
  EXPECT_NEAR(r.ext.ul_phy[4].pucch_rssi.avg, -45.5F, 1e-3);
  EXPECT_EQ(r.ext.ul_phy[4].invalid_uci.pusch_csi, 1U);

  // Cell values pool every report: PUSCH RSRP {-60, -70, -80}.
  EXPECT_EQ(r.ext.ul_phy_pusch_rsrp.nof, 3U);
  EXPECT_NEAR(r.ext.ul_phy_pusch_rsrp.avg, -70.0F, 1e-3);
  EXPECT_NEAR(r.ext.ul_phy_pusch_rsrp.min, -80.0F, 1e-3);
  EXPECT_NEAR(r.ext.ul_phy_pusch_rsrp.max, -60.0F, 1e-3);
  EXPECT_EQ(r.ext.ul_phy_pucch_rssi.nof, 1U);
  EXPECT_EQ(r.ext.ul_phy_invalid_uci.pucch_f0f1_harq, 2U);
  EXPECT_EQ(r.ext.ul_phy_invalid_uci.pusch_csi, 1U);

  // Interval values: the next interval starts empty.
  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.ext.ul_phy[1].pusch_rsrp.nof, 0U);
  EXPECT_EQ(r2.ext.ul_phy[1].pusch_rsrp.avg, 0.0F);
  EXPECT_EQ(r2.ext.ul_phy[1].invalid_uci.pucch_f0f1_harq, 0U);
  EXPECT_EQ(r2.ext.ul_phy_pusch_rsrp.nof, 0U);

  // A removed UE leaves an empty slot.
  on_ue_removed(4);
  EXPECT_EQ(publish().ext.ul_phy[4].rnti, 0U);
}

TEST_F(aurora_core_test, sched_latency_histogram_max_and_failed_allocs)
{
  on_scheduler_slot(1, std::chrono::microseconds{10}, 50, true, false);
  on_scheduler_slot(1, std::chrono::microseconds{60}, 50, true, false);
  on_scheduler_slot(1, std::chrono::microseconds{900}, 50, false, true);
  sched_failed_allocs f;
  f.uci = 1;
  on_sched_failed_allocs(f);
  f.uci          = 2;
  f.dl_pdcch     = 4;
  f.fallback_uci = 1;
  on_sched_failed_allocs(f);
  on_ue_reconfigured(1);
  on_ue_reconfigured(2);

  const aurora_metrics& r = publish();
  EXPECT_EQ(r.sched_loop_max_us, 900U);
  EXPECT_EQ(r.ext.sched_latency_hist[0], 1U);
  EXPECT_EQ(r.ext.sched_latency_hist[1], 1U);
  EXPECT_EQ(r.ext.sched_latency_hist[9], 1U);
  EXPECT_EQ(r.ext.sched_failed.uci, 3U);
  EXPECT_EQ(r.ext.sched_failed.dl_pdcch, 4U);
  EXPECT_EQ(r.ext.sched_failed.fallback_uci, 1U);
  EXPECT_EQ(r.ext.sched_failed.ul_pdcch, 0U);
  EXPECT_EQ(r.ext.sched_ue_reconf, 2U);

  // Interval values.
  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.ext.sched_latency_hist[9], 0U);
  EXPECT_EQ(r2.ext.sched_failed.uci, 0U);
  EXPECT_EQ(r2.ext.sched_ue_reconf, 0U);
}

TEST_F(aurora_core_test, fapi_error_indications_by_code_and_message)
{
  on_fapi_error_indication(0x4, 0x80); // msg_slot_err on DL_TTI.request.
  on_fapi_error_indication(0x4, 0x80);
  on_fapi_error_indication(0x8, 0x84); // msg_tx_err on TX_Data.request.
  on_fapi_error_indication(0x40, 0x99); // Unknown code and message.

  const aurora_metrics& r = publish();
  EXPECT_EQ(r.ext.sched_err_ind.total, 4U);
  EXPECT_EQ(r.ext.sched_err_ind.by_code[4], 2U);
  EXPECT_EQ(r.ext.sched_err_ind.by_code[8], 1U);
  EXPECT_EQ(r.ext.sched_err_ind.by_code[AURORA_FAPI_ERR_CODE_OTHER], 1U);
  EXPECT_EQ(r.ext.sched_err_ind.by_msg[AURORA_FAPI_ERR_MSG_DL_TTI], 2U);
  EXPECT_EQ(r.ext.sched_err_ind.by_msg[AURORA_FAPI_ERR_MSG_TX_DATA], 1U);
  EXPECT_EQ(r.ext.sched_err_ind.by_msg[AURORA_FAPI_ERR_MSG_OTHER], 1U);
  EXPECT_EQ(publish().ext.sched_err_ind.total, 0U);
}

TEST_F(aurora_core_test, l1_fapi_slot_indication_gaps_and_timing)
{
  // Slots 10, 11, 13, 13: one missed slot (12), one repeated SLOT.indication.
  for (uint32_t slot : {10U, 11U, 13U, 13U}) {
    on_fapi_slot_indication(0, slot, 1);
  }
  const aurora_metrics&          r = publish();
  const aurora_l1_fapi_sector_t& s = r.ext.l1_fapi[0];
  EXPECT_EQ(r.ext.version, uint32_t(AURORA_EXT_VERSION));
  EXPECT_EQ(r.ext.l1_fapi_nof_sectors, 1U);
  EXPECT_EQ(s.valid, 1U);
  EXPECT_EQ(s.numerology, 1U);
  EXPECT_EQ(s.slot_ind, 4U);
  EXPECT_EQ(s.slot_missed, 1U);
  EXPECT_EQ(s.slot_non_advancing, 1U);
  EXPECT_LE(s.slot_interval_min_ns, s.slot_interval_max_ns);
  EXPECT_GT(s.slot_jitter_avg_ns, 0.0F);

  // The extended slot count wraps after 1024 HyperSFNs (numerology 1: 20480 x 1024 slots).
  on_fapi_slot_indication(3, 20480U * 1024U - 1U, 1);
  on_fapi_slot_indication(3, 0, 1);
  const aurora_l1_fapi_sector_t& w = publish().ext.l1_fapi[3];
  EXPECT_EQ(w.slot_ind, 2U);
  EXPECT_EQ(w.slot_non_advancing, 0U);
  EXPECT_EQ(w.slot_missed, 0U);
}

TEST_F(aurora_core_test, l1_fapi_error_indications_per_sector_and_pooled)
{
  on_fapi_error_indication(2, 3, 0x80);
  const aurora_metrics& r = publish();
  EXPECT_EQ(r.ext.l1_fapi_nof_sectors, 3U);
  EXPECT_EQ(r.ext.l1_fapi[0].valid, 0U);
  EXPECT_EQ(r.ext.l1_fapi[2].err_ind, 1U);
  EXPECT_EQ(r.ext.sched_err_ind.total, 1U);
  EXPECT_EQ(r.ext.sched_err_ind.by_code[3], 1U);
  EXPECT_EQ(r.ext.sched_err_ind.by_msg[AURORA_FAPI_ERR_MSG_DL_TTI], 1U);
}

TEST_F(aurora_core_test, l1_fapi_requests_and_ul_indications)
{
  on_fapi_dl_tti_request(1, {2, 3, 1, 1, 0});
  on_fapi_dl_tti_request(1, {1, 1, 0, 0, 0});
  on_fapi_ul_tti_request(1, {1, 4, 6, 0});
  on_fapi_ul_dci_request(1, 2);
  on_fapi_tx_data_request(1, 3, 4500);
  on_fapi_slot_indication(1, 12, 0);
  on_fapi_ul_indication(1, fapi_ul_ind::rx_data, 8, 1500, true);
  on_fapi_ul_indication(1, fapi_ul_ind::rx_data, 8, 0, false);
  on_fapi_ul_indication(1, fapi_ul_ind::crc, 8, 0, true);
  on_fapi_ul_indication(1, fapi_ul_ind::crc, 9, 0, false);
  on_fapi_ul_indication(1, fapi_ul_ind::uci_pucch_f0f1, 10);
  on_fapi_ul_indication(1, fapi_ul_ind::uci_pusch, 8);
  on_fapi_ul_indication(1, fapi_ul_ind::srs, 8);

  const aurora_l1_fapi_sector_t& s = publish().ext.l1_fapi[1];
  EXPECT_EQ(s.dl_tti_req, 2U);
  EXPECT_EQ(s.dl_pdus[AURORA_L1_FAPI_DL_PDCCH], 3U);
  EXPECT_EQ(s.dl_pdus[AURORA_L1_FAPI_DL_PDSCH], 4U);
  EXPECT_EQ(s.dl_pdus[AURORA_L1_FAPI_DL_SSB], 1U);
  EXPECT_EQ(s.ul_tti_req, 1U);
  EXPECT_EQ(s.ul_pdus[AURORA_L1_FAPI_UL_PUCCH], 6U);
  EXPECT_EQ(s.ul_dci_req, 1U);
  EXPECT_EQ(s.ul_dci_pdcch, 2U);
  EXPECT_EQ(s.tx_data_req, 1U);
  EXPECT_EQ(s.tx_data_pdus, 3U);
  EXPECT_EQ(s.tx_data_bytes, 4500U);
  EXPECT_EQ(s.rx_data_ind, 2U);
  EXPECT_EQ(s.rx_data_empty, 1U);
  EXPECT_EQ(s.rx_data_bytes, 1500U);
  EXPECT_EQ(s.crc_ind, 2U);
  EXPECT_EQ(s.crc_ko, 1U);
  EXPECT_EQ(s.uci_ind[AURORA_L1_FAPI_UCI_PUSCH], 1U);
  EXPECT_EQ(s.uci_ind[AURORA_L1_FAPI_UCI_PUCCH_F0F1], 1U);
  EXPECT_EQ(s.srs_ind, 1U);
  // Lag of CRC/UCI behind SLOT.indication 12: {4, 3, 2, 4}.
  EXPECT_EQ(s.ul_lag_nof, 4U);
  EXPECT_FLOAT_EQ(s.ul_lag_avg_slots, 3.25F);
  EXPECT_EQ(s.ul_lag_max_slots, 4U);

  // Lag across the SFN wrap: SLOT.indication at slot 1 (numerology 0), CRC for slot 10238.
  on_fapi_slot_indication(1, 10240U + 1U, 0);
  on_fapi_ul_indication(1, fapi_ul_ind::crc, 10238);
  const aurora_l1_fapi_sector_t& w = publish().ext.l1_fapi[1];
  EXPECT_EQ(w.ul_lag_nof, 1U);
  EXPECT_EQ(w.ul_lag_max_slots, 3U);
}

TEST_F(aurora_core_test, l1_fapi_rach_preambles_and_out_of_range_sector)
{
  on_fapi_rach_indication(0, 2, -40.0F, 12.0F);
  on_fapi_prach_preamble(0, -30.0F, int64_t{1000});
  on_fapi_prach_preamble(0, -20.0F, int64_t{3000});
  on_fapi_prach_preamble(0, std::nullopt, std::nullopt);
  // Sector 7 is beyond AURORA_MAX_RC_CELLS: dropped.
  on_fapi_rach_indication(7, 5, std::nullopt, std::nullopt);
  on_fapi_slot_indication(7, 1, 1);

  const aurora_metrics&          r = publish();
  const aurora_l1_fapi_sector_t& s = r.ext.l1_fapi[0];
  EXPECT_EQ(r.ext.l1_fapi_nof_sectors, 1U);
  EXPECT_EQ(s.rach_ind, 1U);
  EXPECT_EQ(s.prach_preambles, 2U);
  EXPECT_EQ(s.prach_pwr.nof, 2U);
  EXPECT_FLOAT_EQ(s.prach_pwr.min, -30.0F);
  EXPECT_FLOAT_EQ(s.prach_pwr.max, -20.0F);
  EXPECT_FLOAT_EQ(s.prach_pwr.avg, -25.0F);
  EXPECT_FLOAT_EQ(s.prach_rssi.avg, -40.0F);
  EXPECT_FLOAT_EQ(s.prach_snr.avg, 12.0F);
  EXPECT_FLOAT_EQ(s.prach_ta_avg_tc, 2000.0F);
  EXPECT_EQ(s.prach_ta_max_tc, 3000U);

  // Interval values: the next publication is all zeros, but the sector stays valid.
  const aurora_l1_fapi_sector_t& z = publish().ext.l1_fapi[0];
  EXPECT_EQ(z.valid, 1U);
  EXPECT_EQ(z.rach_ind, 0U);
  EXPECT_EQ(z.prach_preambles, 0U);
  EXPECT_EQ(z.prach_pwr.nof, 0U);
  EXPECT_FLOAT_EQ(z.prach_pwr.max, 0.0F);
  EXPECT_EQ(z.prach_ta_max_tc, 0U);
  EXPECT_EQ(z.slot_ind, 0U);
}

TEST_F(aurora_core_test, sched_delays_per_ue_and_pooled)
{
  on_ue_created(1, 0x4601);
  on_ue_created(4, 0x4604);
  on_sched_delay(1, sched_delay::ul_ce, std::chrono::milliseconds{1});
  on_sched_delay(1, sched_delay::ul_ce, std::chrono::milliseconds{3});
  on_sched_delay(4, sched_delay::ul_ce, std::chrono::milliseconds{8});
  on_sched_delay(4, sched_delay::srb1_flush, std::chrono::microseconds{500});
  on_sched_delay(9, sched_delay::crc, std::chrono::milliseconds{5}); // Unknown UE: dropped.

  const aurora_metrics&          r  = publish();
  const aurora_sched_ue_stats_t& u1 = r.ext.sched_ue[1];
  EXPECT_EQ(u1.rnti, 0x4601U);
  EXPECT_EQ(u1.delay[AURORA_SCHED_DELAY_UL_CE].nof, 2U);
  EXPECT_FLOAT_EQ(u1.delay[AURORA_SCHED_DELAY_UL_CE].avg_ms, 2.0F);
  EXPECT_FLOAT_EQ(u1.delay[AURORA_SCHED_DELAY_UL_CE].max_ms, 3.0F);
  EXPECT_EQ(u1.delay[AURORA_SCHED_DELAY_CRC].nof, 0U);
  EXPECT_FLOAT_EQ(r.ext.sched_ue[4].delay[AURORA_SCHED_DELAY_SRB1_FLUSH].max_ms, 0.5F);

  // Pooled over every sample: {1, 3, 8} ms.
  EXPECT_EQ(r.ext.sched_delay[AURORA_SCHED_DELAY_UL_CE].nof, 3U);
  EXPECT_FLOAT_EQ(r.ext.sched_delay[AURORA_SCHED_DELAY_UL_CE].avg_ms, 4.0F);
  EXPECT_FLOAT_EQ(r.ext.sched_delay[AURORA_SCHED_DELAY_UL_CE].max_ms, 8.0F);
  EXPECT_EQ(r.ext.sched_delay[AURORA_SCHED_DELAY_CRC].nof, 0U);

  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.ext.sched_ue[1].delay[AURORA_SCHED_DELAY_UL_CE].nof, 0U);
  EXPECT_EQ(r2.ext.sched_ue[1].delay[AURORA_SCHED_DELAY_UL_CE].max_ms, 0.0F);
  EXPECT_EQ(r2.ext.sched_delay[AURORA_SCHED_DELAY_UL_CE].nof, 0U);

  on_ue_removed(4);
  EXPECT_EQ(publish().ext.sched_ue[4].rnti, 0U);
}

TEST_F(aurora_core_test, sched_ue_harq_crc_counts_ta_and_dl_bo)
{
  on_ue_created(2, 0x4602);
  for (int i = 0; i != 3; ++i) {
    on_dl_harq_feedback(2, 0x4602, 0, harq_ack_status::ack);
  }
  on_dl_harq_feedback(2, 0x4602, 1, harq_ack_status::nack);
  on_ul_crc(2, 0x4602, true, std::nullopt);
  on_ul_crc(2, 0x4602, false, std::nullopt);
  on_ta_update(2, 123);
  on_srs_ta_update(2, -7);
  on_pucch_ta_update(2, 45);
  on_dl_buffer_state(2, 4, 100);
  on_dl_buffer_state(2, 1, 50);

  const aurora_metrics&          r = publish();
  const aurora_sched_ue_stats_t& u = r.ext.sched_ue[2];
  EXPECT_EQ(u.dl_harq_ack, 3U);
  EXPECT_EQ(u.dl_harq_nack, 1U);
  EXPECT_FLOAT_EQ(r.mac_ue_stats[2].dl_bler, 0.25F);
  EXPECT_EQ(u.ul_crc_ok, 1U);
  EXPECT_EQ(u.ul_crc_nok, 1U);
  EXPECT_EQ(u.ta_tc, 123);
  EXPECT_EQ(u.srs_ta_tc, -7);
  EXPECT_EQ(u.pucch_ta_tc, 45);
  EXPECT_EQ(u.dl_bo_bytes, 150U);
  EXPECT_EQ(u.dl_bo_srb_bytes, 50U);
  EXPECT_EQ(publish().ext.sched_ue[2].dl_harq_ack, 0U);
}

TEST_F(aurora_core_test, du_high_slot_timing_cpu_and_ul_pdus)
{
  mac_slot_timing t;
  t.slot_duration = std::chrono::microseconds{500};
  t.wall          = std::chrono::microseconds{100};
  t.sched         = std::chrono::microseconds{40};
  t.dl_tti        = std::chrono::microseconds{5};
  t.vol_ctxsw     = 1;
  on_mac_dl_slot(t);
  t.wall         = std::chrono::microseconds{400};
  t.dl_tti       = std::nullopt;
  t.slot_ind_gap = std::chrono::microseconds{500};
  t.invol_ctxsw  = 2;
  on_mac_dl_slot(t);
  on_mac_ul_pdu(std::chrono::microseconds{3});
  on_mac_ul_pdu(std::chrono::microseconds{9});
  on_mac_ul_pdu(std::chrono::microseconds{6});

  const aurora_metrics& r = publish();
  EXPECT_EQ(r.ext.duh_slots, 2U);
  EXPECT_EQ(r.ext.duh_wall.nof, 2U);
  EXPECT_FLOAT_EQ(r.ext.duh_wall.avg_us, 250.0F);
  EXPECT_FLOAT_EQ(r.ext.duh_wall.min_us, 100.0F);
  EXPECT_FLOAT_EQ(r.ext.duh_wall.max_us, 400.0F);
  // 500 us of wall-clock time over two 500 us slots.
  EXPECT_FLOAT_EQ(r.ext.duh_cpu_pct, 50.0F);
  EXPECT_EQ(r.ext.duh_dl_tti.nof, 1U);
  EXPECT_FLOAT_EQ(r.ext.duh_dl_tti.avg_us, 5.0F);
  EXPECT_EQ(r.ext.duh_slot_ind_gap.nof, 1U);
  EXPECT_EQ(r.ext.duh_tx_data.nof, 0U);
  EXPECT_EQ(r.ext.duh_vol_ctxsw, 2U);
  EXPECT_EQ(r.ext.duh_invol_ctxsw, 2U);
  EXPECT_EQ(r.ext.duh_ul_pdus, 3U);
  EXPECT_FLOAT_EQ(r.ext.duh_ul_decode.max_us, 9.0F);
  EXPECT_FLOAT_EQ(r.ext.duh_ul_decode.min_us, 3.0F);
  EXPECT_FLOAT_EQ(r.ext.duh_ul_decode.avg_us, 6.0F);

  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.ext.duh_slots, 0U);
  EXPECT_EQ(r2.ext.duh_cpu_pct, 0.0F);
  EXPECT_EQ(r2.ext.duh_ul_pdus, 0U);
}

TEST_F(aurora_core_test, fapi_dl_ul_aggregates_histograms_and_per_ue_snapshot)
{
  on_ue_created(3, 0x4603);
  on_pdsch_grant(make_grant(3, 0x4603, 10, 5, 100));
  on_pdsch_grant(make_grant(3, 0x4603, 20, 40, 300, 1));
  on_pusch_grant(make_grant(3, 0x4603, 7, 12, 50));
  const aurora_metrics& r = publish();
  EXPECT_EQ(r.fapi_dl_total_pdsch_count, 2U);
  EXPECT_EQ(r.fapi_dl_total_pdsch_size, 400U);
  EXPECT_FLOAT_EQ(r.fapi_dl_avg_pdsch, 200.0F);
  EXPECT_EQ(r.dl_fapi_mcs_min, 10);
  EXPECT_EQ(r.dl_fapi_mcs_max, 20);
  EXPECT_FLOAT_EQ(r.dl_fapi_mcs_avg, 15.0F);
  EXPECT_EQ(r.dl_fapi_prb_min, 5U);
  EXPECT_EQ(r.dl_fapi_prb_max, 40U);
  EXPECT_FLOAT_EQ(r.dl_fapi_prb_avg, 22.5F);
  EXPECT_EQ(r.dl_fapi_tbs_min, 100U);
  EXPECT_EQ(r.dl_fapi_tbs_max, 300U);
  EXPECT_FLOAT_EQ(r.dl_fapi_tbs_avg, 200.0F);
  EXPECT_EQ(r.hist_dl_fapi_mcs.bins[2], 1U);
  EXPECT_EQ(r.hist_dl_fapi_mcs.bins[5], 1U);
  EXPECT_EQ(r.hist_dl_fapi_prb.bins[0], 1U);
  EXPECT_EQ(r.hist_dl_fapi_prb.bins[1], 1U);
  EXPECT_EQ(r.fapi_ul_total_pusch_count, 1U);
  EXPECT_EQ(r.ul_fapi_mcs_min, 7);
  EXPECT_EQ(r.ul_fapi_tbs_max, 50U);
  EXPECT_EQ(r.fapi_ue_count, 1U);
  EXPECT_EQ(r.fapi_ue_metrics[3].rnti, 0x4603);
  EXPECT_EQ(r.fapi_ue_metrics[3].dl_mcs, 20);
  EXPECT_EQ(r.fapi_ue_metrics[3].dl_prb, 40U);
  EXPECT_EQ(r.fapi_ue_metrics[3].ul_tbs, 50U);
  const aurora_mac_ue_stats_t& u = r.mac_ue_stats[3];
  EXPECT_EQ(u.dl_aggr_tbs, 400U);
  EXPECT_EQ(u.dl_aggr_prb, 45U);
  EXPECT_EQ(u.dl_aggr_retx_prb, 40U);
  EXPECT_EQ(u.dl_harq_rounds[0], 1U);
  EXPECT_EQ(u.dl_harq_rounds[1], 1U);
  EXPECT_EQ(u.dl_num_harq, 2U);

  // Empty interval: OAI reset sentinels.
  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.fapi_dl_total_pdsch_count, 0U);
  EXPECT_EQ(r2.dl_fapi_mcs_min, 0xff);
  EXPECT_EQ(r2.dl_fapi_prb_min, 0xffffffffU);
  EXPECT_EQ(r2.fapi_ue_metrics[3].rnti, 0);
  EXPECT_EQ(r2.mac_ue_stats[3].dl_starvation_events, 1U);
}

TEST_F(aurora_core_test, cross_ue_aggregates_kpm_and_rc_cell)
{
  on_ue_created(0, 0x4600);
  on_ue_created(1, 0x4601);
  on_ul_crc(0, 0x4600, true, 10.0F);
  on_ul_crc(1, 0x4601, true, 30.0F);
  csi_info c0;
  c0.wb_cqi      = 7;
  c0.nof_rs         = 1;
  c0.l1_rsrp_dbm[0] = -90;
  csi_info c1;
  c1.wb_cqi      = 13;
  c1.nof_rs         = 1;
  c1.l1_rsrp_dbm[0] = -70;
  on_csi_report(0, c0);
  on_csi_report(1, c1);
  on_bsr(0, 1000);
  on_bsr(1, 3000);
  on_pdsch_grant(make_grant(0, 0x4600, 10, 25, 1000));
  on_pdsch_grant(make_grant(1, 0x4601, 10, 25, 3000));
  on_scheduler_slot(1, std::chrono::microseconds{40}, 50, true, false);
  on_scheduler_slot(1, std::chrono::microseconds{60}, 50, true, true);
  const aurora_metrics& r = publish();
  EXPECT_EQ(r.active_ue_count, 2U);
  EXPECT_FLOAT_EQ(r.sinr_min, 10.0F);
  EXPECT_FLOAT_EQ(r.sinr_max, 30.0F);
  EXPECT_FLOAT_EQ(r.sinr_avg, 20.0F);
  EXPECT_EQ(r.csi_min, 7);
  EXPECT_EQ(r.csi_max, 13);
  EXPECT_FLOAT_EQ(r.csi_avg, 10.0F);
  EXPECT_EQ(r.bsr_min, 1000U);
  EXPECT_EQ(r.bsr_max, 3000U);
  EXPECT_FLOAT_EQ(r.bsr_avg, 2000.0F);
  EXPECT_FLOAT_EQ(r.sched_loop_avg_us, 50.0F);
  EXPECT_EQ(r.sched_loop_max_us, 60U);
  EXPECT_FLOAT_EQ(r.dl_prb_utilization_pct, 50.0F);
  EXPECT_EQ(r.ue_attach_count, 2U);

  ASSERT_EQ(r.kpm_metric_count, 16U);
  EXPECT_EQ(r.kpm_metrics[0].measurement_id, 1U);
  EXPECT_STREQ(r.kpm_metrics[0].name, "RRC.ConnNumber");
  EXPECT_EQ(r.kpm_metrics[0].value, 2U);
  EXPECT_DOUBLE_EQ(r.kpm_metrics[1].value_real, 2000.0);
  // 50 PRBs used over 2 DL slots.
  EXPECT_STREQ(r.kpm_metrics[5].name, "RRU.PrbUsedDl");
  EXPECT_DOUBLE_EQ(r.kpm_metrics[5].value_real, 25.0);
  EXPECT_DOUBLE_EQ(r.kpm_metrics[7].value_real, 10.0);
  EXPECT_DOUBLE_EQ(r.kpm_metrics[11].value_real, -80.0);
  // RRU.PrbTotDl is the DL PRB usage in percent (3GPP TS 28.552), RRU.PrbUsedDl the mean PRB count.
  EXPECT_STREQ(r.kpm_metrics[13].name, "RRU.PrbTotDl");
  EXPECT_EQ(r.kpm_metrics[13].value_type, 1U);
  EXPECT_DOUBLE_EQ(r.kpm_metrics[13].value_real, 50.0);
  EXPECT_STREQ(r.kpm_metrics[15].name, "L1M.UL-dtxRatio");

  EXPECT_EQ(r.rc_cell_count, 1U);
  EXPECT_EQ(r.rc_metrics[0].cell_id, 1U);
  EXPECT_DOUBLE_EQ(r.rc_metrics[0].rsrp_avg, -80.0);
  EXPECT_DOUBLE_EQ(r.rc_metrics[0].sinr_avg, 20.0);
  EXPECT_EQ(r.rc_metrics[0].interference_level, 0U);
  EXPECT_EQ(r.rc_metrics[0].cell_load_percent, 50U);
}

TEST_F(aurora_core_test, rc_cell_load_is_rounded_and_interference_unknown_without_ues)
{
  // No active UE: no SINR to derive the interference level from.
  on_scheduler_slot(1, std::chrono::microseconds{10}, 50, true, false);
  const aurora_metrics& idle = publish();
  EXPECT_EQ(idle.rc_metrics[0].interference_level, 3U);
  EXPECT_EQ(idle.rc_metrics[0].cell_load_percent, 0U);

  // 3 PRBs used out of 50 PRBs x 10 DL slots = 0.6 %, which rounds to 1 %.
  on_ue_created(0, 0x4600);
  on_ul_crc(0, 0x4600, true, 25.0F);
  on_pdsch_grant(make_grant(0, 0x4600, 10, 3, 100));
  for (unsigned i = 0; i != 10; ++i) {
    on_scheduler_slot(1, std::chrono::microseconds{10}, 50, true, false);
  }
  const aurora_metrics& light = publish();
  EXPECT_FLOAT_EQ(light.dl_prb_utilization_pct, 0.6F);
  EXPECT_EQ(light.rc_metrics[0].cell_load_percent, 1U);
  EXPECT_EQ(light.rc_metrics[0].interference_level, 0U);
}

TEST_F(aurora_core_test, f1c_messages_are_counted_per_direction_and_procedure)
{
  auto msg = [](f1c_dir dir, f1c_proc proc, f1c_outcome outcome, std::optional<uint64_t> key, uint32_t bytes) {
    f1c_msg_info info;
    info.dir       = dir;
    info.proc      = proc;
    info.outcome   = outcome;
    info.key       = key;
    info.nof_bytes = bytes;
    return info;
  };
  on_f1c_message(msg(f1c_dir::ul, f1c_proc::f1_setup, f1c_outcome::initiating, 0, 300));
  on_f1c_message(msg(f1c_dir::dl, f1c_proc::f1_setup, f1c_outcome::successful, 0, 100));
  on_f1c_link_up();
  on_f1c_message(msg(f1c_dir::ul, f1c_proc::init_ul_rrc, f1c_outcome::initiating, std::nullopt, 80));
  on_f1c_message(msg(f1c_dir::dl, f1c_proc::dl_rrc, f1c_outcome::initiating, std::nullopt, 60));
  on_f1c_message(msg(f1c_dir::ul, f1c_proc::ul_rrc, f1c_outcome::initiating, std::nullopt, 40));
  // UE 7: setup succeeds; UE 8: setup fails; UE 9: modification never answered.
  on_f1c_message(msg(f1c_dir::dl, f1c_proc::ue_ctx_setup, f1c_outcome::initiating, 7, 500));
  on_f1c_message(msg(f1c_dir::dl, f1c_proc::ue_ctx_setup, f1c_outcome::initiating, 8, 500));
  on_f1c_message(msg(f1c_dir::ul, f1c_proc::ue_ctx_setup, f1c_outcome::successful, 7, 200));
  on_f1c_message(msg(f1c_dir::ul, f1c_proc::ue_ctx_setup, f1c_outcome::unsuccessful, 8, 50));
  on_f1c_message(msg(f1c_dir::dl, f1c_proc::ue_ctx_mod, f1c_outcome::initiating, 9, 120));
  on_f1c_message(msg(f1c_dir::ul, f1c_proc::ue_ctx_release_req, f1c_outcome::initiating, 9, 30));
  on_f1c_decode_error(f1c_dir::ul);

  const aurora_metrics& r = publish();
  EXPECT_EQ(r.f1c_dl_msgs, 5U);
  EXPECT_EQ(r.f1c_ul_msgs, 6U);
  EXPECT_EQ(r.f1c_dl_bytes, 1280U);
  EXPECT_EQ(r.f1c_ul_bytes, 700U);
  EXPECT_EQ(r.f1c_dl_bytes_max, 500U);
  EXPECT_EQ(r.f1c_ul_bytes_max, 300U);
  EXPECT_EQ(r.f1c_dl_rrc_msgs, 1U);
  EXPECT_EQ(r.f1c_ul_rrc_bytes, 40U);
  EXPECT_EQ(r.f1c_init_ul_rrc, 1U);
  EXPECT_EQ(r.f1c_ue_ctx_release_req, 1U);
  EXPECT_EQ(r.f1c_decode_errors, 1U);
  EXPECT_EQ(r.f1c_links_up, 1U);
  EXPECT_EQ(r.f1c_f1_setup.attempts, 1U);
  EXPECT_EQ(r.f1c_f1_setup.success, 1U);
  EXPECT_EQ(r.f1c_ue_ctx_setup.attempts, 2U);
  EXPECT_EQ(r.f1c_ue_ctx_setup.success, 1U);
  EXPECT_EQ(r.f1c_ue_ctx_setup.failure, 1U);
  EXPECT_EQ(r.f1c_ue_ctx_mod.attempts, 1U);
  EXPECT_EQ(r.f1c_ue_ctx_mod.success + r.f1c_ue_ctx_mod.failure, 0U);
  // Not old enough to time out yet.
  EXPECT_EQ(r.f1c_proc_timeouts, 0U);

  // Interval counters restart, the link gauge stays.
  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.f1c_dl_msgs, 0U);
  EXPECT_EQ(r2.f1c_ue_ctx_setup.attempts, 0U);
  EXPECT_EQ(r2.f1c_links_up, 1U);
  on_f1c_link_down();
  on_f1c_link_down();
  EXPECT_EQ(publish().f1c_links_up, 0U);
}

TEST_F(aurora_core_test, f1u_events_count_once_in_a_gnb)
{
  // A gNB has a CU-UP: CU-UP side events count, DU side events (the same PDUs seen by the DU) do not.
  on_f1u_event(f1u_side::cu_up, f1u_event::dl_pdu, 3);
  on_f1u_event(f1u_side::du, f1u_event::dl_pdu, 3);
  on_f1u_event(f1u_side::cu_up, f1u_event::ul_pdu);
  on_f1u_event(f1u_side::cu_up, f1u_event::dl_discard, 2);
  on_f1u_event(f1u_side::cu_up, f1u_event::dds);
  on_f1u_event(f1u_side::cu_up, f1u_event::dds_failure);
  on_f1u_event(f1u_side::cu_up, f1u_event::ul_dropped);
  const aurora_metrics& r = publish();
  EXPECT_EQ(r.f1u_dl_pdus, 3U);
  EXPECT_EQ(r.f1u_ul_pdus, 1U);
  EXPECT_EQ(r.f1u_dl_discards, 2U);
  EXPECT_EQ(r.f1u_dds, 1U);
  EXPECT_EQ(r.f1u_dds_failures, 1U);
  EXPECT_EQ(r.f1u_ul_dropped, 1U);
  EXPECT_EQ(r.f1u_dl_dropped, 0U);
}

TEST_F(aurora_core_test, ue_removal_frees_slot)
{
  on_ue_created(4, 0x4604);
  rlc_bearer_created(4, drb_rb_index(1), rlc_mode::am);
  on_ue_removed(4);
  const aurora_metrics& r = publish();
  EXPECT_EQ(r.mac_ue_stats[4].rnti, 0U);
  EXPECT_EQ(r.rlc_rb_stats[4][4].rnti, 0U);
  EXPECT_EQ(r.ue_detach_count, 1U);
  EXPECT_EQ(r.active_ue_count, 0U);
}

TEST_F(aurora_core_test, rlc_bearer_counters_and_gauges)
{
  on_ue_created(5, 0x4605);
  const unsigned rb = drb_rb_index(1);
  EXPECT_EQ(rb, 4U);
  rlc_bearer_created(5, rb, rlc_mode::um);
  rlc_add(5, rb, rlc_counter::txsdu_pkts, 3);
  rlc_add(5, rb, rlc_counter::txsdu_bytes, 3000);
  rlc_add(5, rb, rlc_counter::txpdu_dd_pkts, 1);
  rlc_set(5, rb, rlc_gauge::txbuf_occ_bytes, 2048);
  rlc_set(5, rb, rlc_gauge::txsdu_wt_us, 777);
  const aurora_metrics& r = publish();
  const aurora_rlc_radio_bearer_stats_t& s = r.rlc_rb_stats[5][rb];
  EXPECT_EQ(s.rnti, 0x4605U);
  EXPECT_EQ(s.rbid, 1);
  EXPECT_EQ(s.mode, 1U);
  EXPECT_EQ(s.txsdu_pkts, 3U);
  EXPECT_EQ(s.txsdu_bytes, 3000U);
  EXPECT_EQ(s.txbuf_occ_bytes, 2048U);
  EXPECT_EQ(s.txsdu_wt_us, 777U);
  EXPECT_NEAR(r.kpm_metrics[12].value_real, 1.0 / 3, 1e-9);

  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.rlc_rb_stats[5][rb].txsdu_pkts, 0U);
  EXPECT_EQ(r2.rlc_rb_stats[5][rb].txbuf_occ_bytes, 2048U) << "gauges persist across intervals";
}

TEST_F(aurora_core_test, pdcp_counters_latency_and_kpm_bitrate)
{
  pdcp_bearer_created(7, drb_rb_index(2), rlc_mode::am);
  pdcp_add(7, drb_rb_index(2), pdcp_counter::txsdu_bytes, 1000);
  pdcp_add(7, drb_rb_index(2), pdcp_counter::rxsdu_bytes, 400);
  pdcp_add(7, drb_rb_index(2), pdcp_counter::rxpdu_oo_pkts, 2);
  pdcp_tx_proc_latency(7, drb_rb_index(2), 3000);
  pdcp_tx_proc_latency(7, drb_rb_index(2), 5000);
  pdcp_tx_sojourn(7, drb_rb_index(2), 6000);
  const aurora_metrics& r = publish();
  const aurora_pdcp_radio_bearer_stats_t& p = r.pdcp_rb_stats[7][5];
  EXPECT_EQ(p.rnti, 8U);
  EXPECT_EQ(p.rbid, 2);
  EXPECT_EQ(p.txsdu_bytes, 1000U);
  EXPECT_EQ(p.rxpdu_oo_pkts, 2U);
  EXPECT_EQ(p.tx_proc_latency_us, 4U);
  EXPECT_EQ(p.txsdu_wt_us, 2U);
  // kbit/s over the one-hour test interval.
  EXPECT_EQ(r.kpm_metrics[8].value_type, 1U);
  EXPECT_DOUBLE_EQ(r.kpm_metrics[8].value_real, 1000 * 8.0 / 3.6e6);
  EXPECT_DOUBLE_EQ(r.kpm_metrics[9].value_real, 400 * 8.0 / 3.6e6);

  pdcp_bearer_removed(7, drb_rb_index(2));
  EXPECT_EQ(publish().pdcp_rb_stats[7][5].rnti, 0U);
}

TEST_F(aurora_core_test, rlc_drop_discard_failure_and_malformed_are_split)
{
  on_ue_created(2, 0x4602);
  const unsigned rb = drb_rb_index(1);
  rlc_bearer_created(2, rb, rlc_mode::am);
  // Queue-full drops and PDCP discards both count in the OAI txpdu_dd_pkts, and on their own.
  rlc_add(2, rb, rlc_counter::txpdu_dd_pkts, 2);
  rlc_add(2, rb, rlc_counter::tx_sdu_dropped, 2);
  rlc_add(2, rb, rlc_counter::txpdu_dd_pkts, 5);
  rlc_add(2, rb, rlc_counter::tx_sdu_discarded, 5);
  rlc_add(2, rb, rlc_counter::tx_sdu_discard_failures, 1);
  rlc_add(2, rb, rlc_counter::rxpdu_dd_pkts, 4);
  rlc_add(2, rb, rlc_counter::rxpdu_malformed_pkts, 3);
  const aurora_metrics& r = publish();
  EXPECT_GE(r.ext.version, 5U);
  EXPECT_EQ(r.rlc_rb_stats[2][rb].txpdu_dd_pkts, 7U);
  EXPECT_EQ(r.rlc_rb_stats[2][rb].rxpdu_dd_pkts, 4U);
  const aurora_rlc_rb_ext_t& x = r.ext.rlc_rb_ext[2][rb];
  EXPECT_EQ(x.rnti, 0x4602U);
  EXPECT_EQ(x.tx_sdu_dropped, 2U);
  EXPECT_EQ(x.tx_sdu_discarded, 5U);
  EXPECT_EQ(x.tx_sdu_discard_failures, 1U);
  EXPECT_EQ(x.rx_pdu_malformed, 3U);
  EXPECT_EQ(r.ext.rlc_rb_ext[2][rb + 1].rnti, 0U) << "inactive bearer slots are zeroed";

  EXPECT_EQ(publish().ext.rlc_rb_ext[2][rb].tx_sdu_dropped, 0U);
}

TEST_F(aurora_core_test, rlc_sdu_and_pull_latency_per_bearer_and_cell_histogram)
{
  on_ue_created(3, 0x4603);
  const unsigned rb = drb_rb_index(2);
  rlc_bearer_created(3, rb, rlc_mode::um);
  rlc_tx_sdu_latency(3, rb, 100);
  rlc_tx_sdu_latency(3, rb, 200);
  rlc_tx_sdu_latency(3, rb, 600);
  rlc_rx_sdu_latency(3, rb, 40);
  rlc_pull_latency(3, rb, 500);
  rlc_pull_latency(3, rb, 1500);
  rlc_pull_latency(3, rb, 9000);
  // Unknown bearers are ignored.
  rlc_pull_latency(3, rb + 1, 9000);
  const aurora_metrics& r = publish();
  const aurora_rlc_rb_ext_t& x = r.ext.rlc_rb_ext[3][rb];
  EXPECT_EQ(x.tx_sdu_lat_nof, 3U);
  EXPECT_EQ(x.tx_sdu_lat_avg_us, 300U);
  EXPECT_EQ(x.tx_sdu_lat_max_us, 600U);
  EXPECT_EQ(x.rx_sdu_lat_nof, 1U);
  EXPECT_EQ(x.rx_sdu_lat_avg_us, 40U);
  EXPECT_EQ(x.rx_sdu_lat_max_us, 40U);
  EXPECT_EQ(x.tx_pull_lat_nof, 3U);
  EXPECT_EQ(x.tx_pull_lat_avg_ns, 3666U);
  EXPECT_EQ(x.tx_pull_lat_max_ns, 9000U);
  EXPECT_EQ(r.ext.rlc_pull_lat_hist[0], 1U);
  EXPECT_EQ(r.ext.rlc_pull_lat_hist[1], 1U);
  EXPECT_EQ(r.ext.rlc_pull_lat_hist[7], 1U);
  EXPECT_EQ(r.ext.rlc_pull_lat_nof, 3U);
  EXPECT_EQ(r.ext.rlc_pull_lat_avg_ns, 3666U);
  EXPECT_EQ(r.ext.rlc_pull_lat_max_ns, 9000U);

  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.ext.rlc_rb_ext[3][rb].tx_sdu_lat_nof, 0U);
  EXPECT_EQ(r2.ext.rlc_rb_ext[3][rb].tx_sdu_lat_max_us, 0U);
  EXPECT_EQ(r2.ext.rlc_rb_ext[3][rb].tx_pull_lat_nof, 0U);
  EXPECT_EQ(r2.ext.rlc_pull_lat_hist[7], 0U);
  EXPECT_EQ(r2.ext.rlc_pull_lat_max_ns, 0U);

  // A new bearer in the slot starts from zero.
  rlc_tx_sdu_latency(3, rb, 900);
  rlc_bearer_created(3, rb, rlc_mode::am);
  EXPECT_EQ(publish().ext.rlc_rb_ext[3][rb].tx_sdu_lat_nof, 0U);
}

TEST_F(aurora_core_test, pdcp_cpu_rx_latency_and_bitrate_on_cu_up)
{
  stop();
  config cfg;
  cfg.enabled                = true;
  cfg.type                   = ran_type::cu_up;
  cfg.collection_interval    = std::chrono::milliseconds{3600 * 1000};
  cfg.shm_key                = 0x7c000000U | (static_cast<uint32_t>(::getpid()) & 0xffffffU);
  cfg.thread_metrics_enabled = false;
  cfg.anomaly_enabled        = false;
  ASSERT_EQ(start(cfg), 0);
  aurora::detail::init_shm_content(*m, cfg);
  // The publisher thread waits one hour; the CPU share and bitrates use the configured interval.
  aurora::detail::state.load()->cfg.collection_interval = std::chrono::milliseconds{100};

  const unsigned drb = drb_rb_index(1);
  const unsigned srb = srb_rb_index(1);
  pdcp_bearer_created(0, drb, rlc_mode::am);
  pdcp_bearer_created(0, srb, rlc_mode::am);
  pdcp_add(0, drb, pdcp_counter::txsdu_bytes, 12500);
  pdcp_add(0, drb, pdcp_counter::rxsdu_bytes, 2500);
  pdcp_add(0, srb, pdcp_counter::txsdu_bytes, 1000);
  pdcp_add(0, drb, pdcp_counter::rx_integrity_failed, 2);
  for (unsigned i = 0; i != 10; ++i) {
    pdcp_tx_proc_latency(0, drb, 1000000);
  }
  pdcp_rx_proc_latency(0, drb, 2000000);
  pdcp_rx_proc_latency(0, srb, 3000000);
  pdcp_tx_sojourn(0, drb, 4000);
  pdcp_tx_sojourn(0, drb, 8000);
  pdcp_rx_sojourn(0, drb, 1000);
  pdcp_rx_sojourn(0, drb, 3000);

  const aurora_metrics& r = publish();
  EXPECT_EQ(r.ran_type, RAN_CU_UP);
  // DRB bytes only, in kbit/s: 12500 B in 100 ms = 1000 kbit/s.
  EXPECT_EQ(r.kpm_metrics[8].value_type, 1U);
  EXPECT_DOUBLE_EQ(r.kpm_metrics[8].value_real, 1000.0);
  EXPECT_DOUBLE_EQ(r.kpm_metrics[9].value_real, 200.0);

  const aurora_pdcp_rb_ext_t& x = r.ext.pdcp_rb_ext[0][drb];
  EXPECT_EQ(x.rnti, 1U);
  EXPECT_FLOAT_EQ(x.tx_cpu_pct, 10.0F);
  EXPECT_FLOAT_EQ(x.rx_cpu_pct, 2.0F);
  EXPECT_EQ(x.tx_proc_nof, 10U);
  EXPECT_FLOAT_EQ(x.tx_proc_avg_ns, 1.0e6F);
  EXPECT_EQ(x.rx_proc_nof, 1U);
  EXPECT_FLOAT_EQ(x.rx_proc_avg_ns, 2.0e6F);
  EXPECT_EQ(x.tx_sdu_lat_nof, 2U);
  EXPECT_FLOAT_EQ(x.tx_sdu_lat_avg_us, 6.0F);
  EXPECT_EQ(x.tx_sdu_lat_max_us, 8U);
  EXPECT_EQ(x.rx_sdu_lat_nof, 2U);
  EXPECT_FLOAT_EQ(x.rx_sdu_lat_avg_us, 2.0F);
  EXPECT_EQ(x.rx_sdu_lat_max_us, 3U);
  EXPECT_EQ(x.rx_integrity_failed, 2U);
  EXPECT_FLOAT_EQ(r.ext.pdcp_rb_ext[0][srb].rx_cpu_pct, 3.0F);

  // Cell: CPU summed over the bearers, latencies pooled over every SDU.
  EXPECT_FLOAT_EQ(r.ext.pdcp_tx_cpu_pct, 10.0F);
  EXPECT_FLOAT_EQ(r.ext.pdcp_rx_cpu_pct, 5.0F);
  EXPECT_FLOAT_EQ(r.ext.pdcp_cpu_pct, 15.0F);
  EXPECT_EQ(r.ext.pdcp_dl_lat_nof, 2U);
  EXPECT_FLOAT_EQ(r.ext.pdcp_dl_lat_avg_us, 6.0F);
  EXPECT_EQ(r.ext.pdcp_dl_lat_max_us, 8U);
  EXPECT_EQ(r.ext.pdcp_ul_lat_nof, 2U);
  EXPECT_FLOAT_EQ(r.ext.pdcp_ul_lat_avg_us, 2.0F);
  EXPECT_EQ(r.ext.pdcp_ul_lat_max_us, 3U);

  const aurora_metrics& r2 = publish();
  EXPECT_FLOAT_EQ(r2.ext.pdcp_cpu_pct, 0.0F);
  EXPECT_EQ(r2.ext.pdcp_rb_ext[0][drb].tx_sdu_lat_max_us, 0U);
  EXPECT_EQ(r2.ext.pdcp_rb_ext[0][drb].rx_integrity_failed, 0U);
  EXPECT_EQ(r2.ext.pdcp_rb_ext[0][drb].rnti, 1U);

  pdcp_bearer_removed(0, drb);
  EXPECT_EQ(publish().ext.pdcp_rb_ext[0][drb].rnti, 0U);
}

TEST_F(aurora_core_test, gtp_tunnel_counters_loss_and_unknown_teid)
{
  ASSERT_EQ(gtp_tunnel_created(9, 0x100, 0x200), 0);
  EXPECT_EQ(gtp_tunnel_created(9, 0x101, 0x201), 1);
  gtp_tunnel_removed(9, 1);
  gtp_set_qfi(9, 0, 5);
  gtp_add(9, 0, gtp_counter::tx_pkts, 9);
  gtp_add(9, 0, gtp_counter::tx_err_pkts, 1);
  gtp_add(9, 0, gtp_counter::rx_pkts, 4);
  gtp_add(9, 0, gtp_counter::rx_bytes, 400);
  gtp_unknown_teid();
  gtp_tx_latency(9, 0, 2000);
  const aurora_metrics& r = publish();
  const aurora_gtp_tunnel_stats_t& t = r.gtp_tunnel_stats[9][0];
  EXPECT_EQ(t.rnti, 10U);
  EXPECT_EQ(t.teidgnb, 0x100U);
  EXPECT_EQ(t.teidupf, 0x200U);
  EXPECT_EQ(t.qfi, 5);
  EXPECT_EQ(t.tx_gpdupkts, 9U);
  EXPECT_FLOAT_EQ(t.tx_loss_rate, 0.1F);
  EXPECT_EQ(t.rx_bytes, 400U);
  EXPECT_EQ(t.rx_unkwn_teid_pkts, 1U);
  EXPECT_EQ(t.tx_proc_latency_us, 2U);
}

TEST_F(aurora_core_test, handover_counters_per_du_and_totals)
{
  const uint64_t du_a = 0x1'0000'0011ULL; // gNB-DU IDs are up to 36 bits.
  const uint64_t du_b = 22;
  on_handover_attempt(du_a);
  on_handover_attempt(du_a);
  on_handover_success(du_a);
  on_handover_attempt(du_b);
  on_handover_success(du_b);
  on_handover_preparation_attempt();
  on_handover_preparation_success();
  on_du_count(3);
  on_serving_cell_rsrq(-10.0F);
  on_serving_cell_rsrq(-12.0F);
  const aurora_metrics& r = publish();
  // RC cell 0: totals over DUs, cumulative.
  EXPECT_EQ(r.rc_cell_count, 1U);
  EXPECT_EQ(r.rc_metrics[0].handover_attempts, 3U);
  EXPECT_EQ(r.rc_metrics[0].handover_success, 2U);
  EXPECT_NEAR(r.rc_metrics[0].handover_success_rate, 2.0 / 3, 1e-9);
  EXPECT_DOUBLE_EQ(r.rc_metrics[0].rsrq_avg, -11.0);
  EXPECT_EQ(r.du_count, 3U);
  // Per-DU table.
  ASSERT_EQ(r.ext.ho_du_count, 2U);
  EXPECT_EQ(r.ext.ho_du[0].gnb_du_id, du_a);
  EXPECT_EQ(r.ext.ho_du[0].exec_attempts, 2U);
  EXPECT_EQ(r.ext.ho_du[0].exec_success, 1U);
  EXPECT_DOUBLE_EQ(r.ext.ho_du[0].exec_success_rate, 0.5);
  EXPECT_EQ(r.ext.ho_du[1].gnb_du_id, du_b);
  EXPECT_DOUBLE_EQ(r.ext.ho_du[1].exec_success_rate, 1.0);
  EXPECT_EQ(r.ext.ho_prep_attempts, 1U);
  EXPECT_EQ(r.ext.ho_prep_success_total, 1U);
  // Next interval: deltas reset, totals kept.
  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.ext.ho_du[0].exec_attempts, 0U);
  EXPECT_EQ(r2.ext.ho_du[0].exec_attempts_total, 2U);
  EXPECT_EQ(r2.ext.ho_prep_attempts, 0U);
  EXPECT_EQ(r2.rc_metrics[0].handover_attempts, 3U);
  EXPECT_EQ(r2.ext.ho_du_overflow, 0U);
}

TEST_F(aurora_core_test, handover_attempts_of_dus_beyond_the_table_are_counted_as_overflow)
{
  for (uint64_t du = 0; du != AURORA_MAX_HO_DUS + 1; ++du) {
    on_handover_attempt(100 + du);
  }
  on_handover_attempt(100 + AURORA_MAX_HO_DUS);
  on_handover_success(100 + AURORA_MAX_HO_DUS);
  const aurora_metrics& r = publish();
  EXPECT_EQ(r.ext.version, uint32_t(AURORA_EXT_VERSION));
  EXPECT_EQ(r.ext.ho_du_count, uint32_t(AURORA_MAX_HO_DUS));
  EXPECT_EQ(r.ext.ho_du_overflow, 2U);
  // Cumulative.
  EXPECT_EQ(publish().ext.ho_du_overflow, 2U);
}

TEST_F(aurora_core_test, rrc_reestablishments_and_connection_counts)
{
  on_rrc_reestablishment(rrc_reest_event::attempt);
  on_rrc_reestablishment(rrc_reest_event::attempt);
  on_rrc_reestablishment(rrc_reest_event::success_with_ue_ctx);
  on_rrc_reestablishment(rrc_reest_event::success_without_ue_ctx);
  for (int i = 0; i != 3; ++i) {
    on_rrc_connection_change(+1, 0);
  }
  on_rrc_connection_change(-1, +1);
  // A release that was never counted does not make the count negative.
  on_rrc_connection_change(0, -1);
  on_rrc_connection_change(0, -1);
  on_rrc_connection_change(0, +1);

  const aurora_rrc_stats_t r = publish().ext.rrc;
  EXPECT_EQ(r.reest_attempts, 2U);
  EXPECT_EQ(r.reest_success_with_ue_ctx, 1U);
  EXPECT_EQ(r.reest_success_without_ue_ctx, 1U);
  EXPECT_EQ(r.reest_attempts_total, 2U);
  EXPECT_EQ(r.conn_cur, 2U);
  EXPECT_EQ(r.conn_max, 3U);
  EXPECT_EQ(r.inactive_cur, 1U);
  EXPECT_EQ(r.inactive_max, 1U);
  EXPECT_GE(r.conn_mean, 0.0F);
  EXPECT_LE(r.conn_mean, 3.0F);
  EXPECT_LE(r.inactive_mean, 1.0F);

  // Next interval without changes: counters reset, totals kept, the means are the constant counts.
  const aurora_rrc_stats_t r2 = publish().ext.rrc;
  EXPECT_EQ(r2.reest_attempts, 0U);
  EXPECT_EQ(r2.reest_success_with_ue_ctx, 0U);
  EXPECT_EQ(r2.reest_attempts_total, 2U);
  EXPECT_EQ(r2.reest_success_without_ue_ctx_total, 1U);
  EXPECT_EQ(r2.conn_cur, 2U);
  EXPECT_EQ(r2.conn_max, 2U);
  EXPECT_FLOAT_EQ(r2.conn_mean, 2.0F);
  EXPECT_FLOAT_EQ(r2.inactive_mean, 1.0F);
}

TEST_F(aurora_core_test, rrc_connection_mean_is_time_weighted)
{
  on_rrc_connection_change(+1, 0);
  publish();
  // One UE for the first half of the interval, three for the second half.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  on_rrc_connection_change(+2, 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const aurora_rrc_stats_t r = publish().ext.rrc;
  EXPECT_EQ(r.conn_max, 3U);
  EXPECT_GT(r.conn_mean, 1.5F);
  EXPECT_LT(r.conn_mean, 2.5F);
}

TEST_F(aurora_core_test, ue_measurement_reports_last_values_and_pooled_serving_cell)
{
  const std::array<meas_neighbour, 2> neigh1 = {meas_neighbour{2, {-90.0F, -12.0F, std::nullopt}},
                                                meas_neighbour{3, {-84.0F, std::nullopt, 5.0F}}};
  on_ue_meas_report(7, 0x4601, 1, meas_quantities{-80.0F, -10.0F, 20.0F}, neigh1.data(), neigh1.size());
  const std::array<meas_neighbour, 2> neigh2 = {meas_neighbour{2, {-70.0F, std::nullopt, std::nullopt}},
                                                meas_neighbour{3, {std::nullopt, std::nullopt, 1.0F}}};
  on_ue_meas_report(7, 0x4601, 1, meas_quantities{-76.0F, std::nullopt, 10.0F}, neigh2.data(), neigh2.size());

  const aurora_metrics_ext& x = publish().ext;
  const aurora_ue_meas_t&   u = x.ue_meas[7];
  EXPECT_EQ(u.valid, 1U);
  EXPECT_EQ(u.cu_cp_ue_index, 7U);
  EXPECT_EQ(u.rnti, 0x4601U);
  EXPECT_EQ(u.serving_pci, 1U);
  EXPECT_EQ(u.nof_reports, 2U);
  // Last report.
  EXPECT_FLOAT_EQ(u.serving.rsrp_dbm, -76.0F);
  EXPECT_EQ(u.serving.valid, AURORA_MEAS_RSRP | AURORA_MEAS_SINR);
  ASSERT_EQ(u.nof_neigh, 2U);
  EXPECT_EQ(u.neigh[0].pci, 2U);
  EXPECT_FLOAT_EQ(u.neigh[0].rsrp_dbm, -70.0F);
  EXPECT_EQ(u.neigh[0].valid, AURORA_MEAS_RSRP);
  EXPECT_EQ(u.neigh[1].valid, AURORA_MEAS_SINR);
  // Pooled over both reports.
  EXPECT_EQ(x.meas_reports, 2U);
  EXPECT_EQ(x.meas_neigh_reports, 4U);
  EXPECT_EQ(x.meas_serving_rsrp.nof, 2U);
  EXPECT_FLOAT_EQ(x.meas_serving_rsrp.avg, -78.0F);
  EXPECT_FLOAT_EQ(x.meas_serving_rsrp.min, -80.0F);
  EXPECT_FLOAT_EQ(x.meas_serving_rsrp.max, -76.0F);
  EXPECT_EQ(x.meas_serving_rsrq.nof, 1U);
  EXPECT_FLOAT_EQ(x.meas_serving_sinr.avg, 15.0F);
  // Strongest neighbour: -84 then -70; margin to the serving cell: -4 then +6.
  EXPECT_EQ(x.meas_neigh_best_nof, 2U);
  EXPECT_FLOAT_EQ(x.meas_neigh_best_rsrp_avg, -77.0F);
  EXPECT_EQ(x.meas_ho_margin_nof, 2U);
  EXPECT_FLOAT_EQ(x.meas_ho_margin_rsrp_avg, 1.0F);

  // Next interval: last values kept, interval counters reset.
  const aurora_metrics_ext& x2 = publish().ext;
  EXPECT_EQ(x2.ue_meas[7].valid, 1U);
  EXPECT_EQ(x2.ue_meas[7].nof_reports, 0U);
  EXPECT_EQ(x2.meas_reports, 0U);
  EXPECT_EQ(x2.meas_serving_rsrp.nof, 0U);
  EXPECT_FLOAT_EQ(x2.meas_serving_rsrp.avg, 0.0F);
}

TEST_F(aurora_core_test, ue_measurement_neighbours_are_truncated)
{
  std::vector<meas_neighbour> neigh;
  for (uint16_t pci = 10; pci != 10 + AURORA_MAX_MEAS_NEIGH + 2; ++pci) {
    neigh.push_back(meas_neighbour{pci, {-100.0F + pci, std::nullopt, std::nullopt}});
  }
  on_ue_meas_report(1, 0x4601, 1, meas_quantities{}, neigh.data(), neigh.size());
  const aurora_metrics_ext& x = publish().ext;
  EXPECT_EQ(x.ue_meas[1].nof_neigh, AURORA_MAX_MEAS_NEIGH);
  EXPECT_EQ(x.ue_meas[1].serving.valid, 0U);
  EXPECT_EQ(x.meas_neigh_reports, AURORA_MAX_MEAS_NEIGH + 2);
  // The strongest neighbour is the last one, beyond neigh[].
  EXPECT_FLOAT_EQ(x.meas_neigh_best_rsrp_avg, -100.0F + 10 + AURORA_MAX_MEAS_NEIGH + 1);
  EXPECT_EQ(x.meas_ho_margin_nof, 0U);
}

TEST_F(aurora_core_test, cu_cp_snapshot_ues_cells_imeisvs_and_meas_slot_cleanup)
{
  on_ue_meas_report(4, 0x4601, 1, meas_quantities{-80.0F, std::nullopt, std::nullopt}, nullptr, 0);
  on_ue_meas_report(5, 0x4602, 1, meas_quantities{-81.0F, std::nullopt, std::nullopt}, nullptr, 0);

  std::array<cucp_ue_info, 3> ues;
  ues[0] = {4, 0x4601, 1, 411, 1, 0x3569000000001ULL};
  ues[1] = {6, 0x4603, 2, 412, 2, std::nullopt};
  ues[2] = {8, 0x4604, 2, 412, 1, 0x3569000000001ULL};
  std::array<cucp_cell_info, 2> cells = {cucp_cell_info{411, 0x66c000, 0x00f110, 1},
                                         cucp_cell_info{412, 0x66c001, 0x00f110, 2}};
  on_cu_cp_snapshot(ues.data(), ues.size(), cells.data(), cells.size(), nullptr, 0);

  const aurora_metrics_ext& x = publish().ext;
  ASSERT_EQ(x.cucp_ue_count, 3U);
  EXPECT_EQ(x.cucp_imeisv_count, 1U); // Two UEs share one IMEISV.
  EXPECT_EQ(x.cucp_ue[0].valid, 1U);
  EXPECT_EQ(x.cucp_ue[0].cu_cp_ue_index, 4U);
  EXPECT_EQ(x.cucp_ue[0].rnti, 0x4601U);
  EXPECT_EQ(x.cucp_ue[0].gnb_du_id, 411U);
  EXPECT_EQ(x.cucp_ue[0].rrc_state, AURORA_RRC_STATE_CONNECTED);
  EXPECT_EQ(x.cucp_ue[0].has_imeisv, 1U);
  EXPECT_EQ(x.cucp_ue[0].masked_imeisv, 0x3569000000001ULL);
  EXPECT_EQ(x.cucp_ue[1].rrc_state, AURORA_RRC_STATE_INACTIVE);
  EXPECT_EQ(x.cucp_ue[1].has_imeisv, 0U);
  EXPECT_EQ(x.cucp_ue[3].valid, 0U);
  ASSERT_EQ(x.cucp_cell_count, 2U);
  EXPECT_EQ(x.cucp_cell[1].gnb_du_id, 412U);
  EXPECT_EQ(x.cucp_cell[1].nci, 0x66c001U);
  EXPECT_EQ(x.cucp_cell[1].pci, 2U);
  EXPECT_EQ(x.cucp_cell[1].plmn, 0x00f110U);
  EXPECT_EQ(x.cucp_cell[1].valid, 1U);
  // UE 5 is gone from the CU-CP: its measurement slot is freed; UE 4 keeps its slot.
  EXPECT_EQ(x.ue_meas[4].valid, 1U);
  EXPECT_EQ(x.ue_meas[5].valid, 0U);

  // A smaller snapshot clears the entries it no longer lists.
  on_cu_cp_snapshot(ues.data(), 1, cells.data(), 1, nullptr, 0);
  const aurora_metrics_ext& x2 = publish().ext;
  EXPECT_EQ(x2.cucp_ue_count, 1U);
  EXPECT_EQ(x2.cucp_ue[1].valid, 0U);
  EXPECT_EQ(x2.cucp_imeisv_count, 1U);
  EXPECT_EQ(x2.cucp_cell[1].valid, 0U);
}

TEST_F(aurora_core_test, ngap_pdu_session_deltas_causes_and_amf_connection_changes)
{
  ngap_amf_info amf;
  amf.amf_index     = 0;
  amf.amf_name      = "open5gs-amf0";
  amf.connected     = true;
  amf.pdu_requested = 5;
  amf.pdu_setup     = 4;
  amf.pdu_failed    = 1;
  amf.cn_paging     = 2;
  amf.pdu_failed_by_cause[60] = 1; // NAS cause.
  on_amf_connection(0, false);     // Unknown to disconnected: not a transition.
  on_amf_connection(0, true);
  on_amf_connection(0, true);
  on_cu_cp_snapshot(nullptr, 0, nullptr, 0, &amf, 1);

  const aurora_metrics_ext& x = publish().ext;
  ASSERT_EQ(x.ngap_amf_count, 1U);
  const aurora_ngap_amf_t& a = x.ngap_amf[0];
  EXPECT_STREQ(a.amf_name, "open5gs-amf0");
  EXPECT_EQ(a.valid, 1U);
  EXPECT_EQ(a.connected, 1U);
  EXPECT_EQ(a.up_events, 1U);
  EXPECT_EQ(a.down_events, 0U);
  // First publication: the interval values are the totals.
  EXPECT_EQ(a.pdu_requested, 5U);
  EXPECT_EQ(a.pdu_setup, 4U);
  EXPECT_EQ(a.pdu_failed, 1U);
  EXPECT_EQ(a.pdu_failed_by_cause[AURORA_NGAP_CAUSE_NAS + 1], 1U);
  EXPECT_EQ(a.cn_paging_total, 2U);

  amf.pdu_requested = 7;
  amf.pdu_setup     = 5;
  amf.pdu_failed    = 2;
  amf.pdu_failed_by_cause[0] = 1; // Radio network cause.
  on_amf_connection(0, false);
  amf.connected = false;
  on_cu_cp_snapshot(nullptr, 0, nullptr, 0, &amf, 1);
  const aurora_ngap_amf_t& a2 = publish().ext.ngap_amf[0];
  EXPECT_EQ(a2.connected, 0U);
  EXPECT_EQ(a2.up_events, 0U);
  EXPECT_EQ(a2.down_events, 1U);
  EXPECT_EQ(a2.pdu_requested, 2U);
  EXPECT_EQ(a2.pdu_setup, 1U);
  EXPECT_EQ(a2.pdu_failed, 1U);
  EXPECT_EQ(a2.pdu_requested_total, 7U);
  EXPECT_EQ(a2.pdu_setup_total, 5U);
  EXPECT_EQ(a2.pdu_failed_total, 2U);
  EXPECT_EQ(a2.pdu_failed_by_cause[0], 1U);
  EXPECT_EQ(a2.pdu_failed_by_cause[60], 0U);
  EXPECT_EQ(a2.pdu_failed_by_cause_total[60], 1U);
  EXPECT_EQ(a2.cn_paging, 0U);
}

TEST_F(aurora_core_test, cu_cp_kpm_rrc_conn_number_is_the_rrc_connected_count)
{
  m->ran_type = RAN_CU_CP;
  on_rrc_connection_change(+1, 0);
  on_rrc_connection_change(+1, 0);
  const aurora_metrics& r = publish();
  EXPECT_STREQ(r.kpm_metrics[0].name, "RRC.ConnNumber");
  EXPECT_EQ(r.kpm_metrics[0].value, 2U);
  // A gNB keeps the MAC UE count.
  m->ran_type = RAN_GNB;
  EXPECT_EQ(publish().kpm_metrics[0].value, 0U);
}

TEST_F(aurora_core_test, full_csi_report_is_published_in_extension)
{
  on_ue_created(8, 0x4608);
  csi_info c;
  c.nof_rs         = 2;
  c.cri            = {3, 1, 0, 0};
  c.l1_rsrp_dbm    = {-95, -80, 0, 0};
  c.rsrp_from_ssb  = true;
  c.ri             = 2;
  c.li             = 1;
  c.wb_cqi         = 12;
  c.wb_cqi_tb2     = 9;
  c.nof_subbands_tb1 = 3;
  c.sb_cqi_diff_tb1  = {0, 1, 3};
  c.pmi            = csi_info::pmi_kind::typeI_single_panel;
  c.pmi_i1         = 5;
  c.pmi_i12        = 2;
  c.pmi_i2         = 1;
  on_csi_report(8, c);
  csi_info bad;
  bad.valid = false;
  on_csi_report(8, bad);

  const aurora_metrics&        r = publish();
  const aurora_csi_ue_stats_t& x = r.ext.csi[8];
  EXPECT_EQ(r.ext.version, unsigned(AURORA_EXT_VERSION));
  EXPECT_EQ(x.rnti, 0x4608U);
  EXPECT_EQ(x.nof_reports, 2U);
  EXPECT_EQ(x.nof_invalid_reports, 1U);
  EXPECT_EQ(x.nof_rs, 2);
  EXPECT_EQ(x.cri[0], 3);
  EXPECT_EQ(x.l1_rsrp_dbm[1], -80);
  EXPECT_EQ(x.l1_rsrp_best_dbm, -80);
  EXPECT_EQ(x.rsrp_from_ssb, 1);
  EXPECT_EQ(x.ri, 2);
  EXPECT_EQ(x.li, 1);
  EXPECT_EQ(x.wb_cqi_tb1, 12);
  EXPECT_EQ(x.wb_cqi_tb2, 9);
  EXPECT_EQ(x.nof_subbands_tb1, 3);
  EXPECT_EQ(x.sb_cqi_diff_tb1[2], 3);
  EXPECT_EQ(x.nof_subbands_tb2, 0);
  EXPECT_EQ(x.pmi_type, AURORA_PMI_TYPEI_SP);
  EXPECT_EQ(x.pmi_i11, 5);
  EXPECT_EQ(x.pmi_i12, 2);
  EXPECT_EQ(x.pmi_i13, AURORA_CSI_NOT_REPORTED);
  EXPECT_EQ(x.pmi_i2, 1);
  // OAI-layout mirrors.
  EXPECT_EQ(r.mac_ue_stats[8].ssb_rsrp_best, -80);
  EXPECT_EQ(r.mac_ue_stats[8].ri, 2);
  EXPECT_EQ(r.mac_ue_stats[8].pmi_x1, 5);
  // Counters are per interval; the last report persists.
  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.ext.csi[8].nof_reports, 0U);
  EXPECT_EQ(r2.ext.csi[8].ri, 2);
}

TEST_F(aurora_core_test, csi_quantities_are_not_reported_until_first_report)
{
  on_ue_created(13, 0x4613);
  const aurora_csi_ue_stats_t& x = publish().ext.csi[13];
  EXPECT_EQ(x.rnti, 0x4613U);
  EXPECT_EQ(x.ri, AURORA_CSI_NOT_REPORTED);
  EXPECT_EQ(x.wb_cqi_tb1, AURORA_CSI_NOT_REPORTED);
  EXPECT_EQ(x.pmi_i11, AURORA_CSI_NOT_REPORTED);
  EXPECT_EQ(x.pmi_type, AURORA_PMI_NONE);
  EXPECT_EQ(x.nof_rs, 0);
}

TEST_F(aurora_core_test, type2_pmi_coefficients_are_published)
{
  on_ue_created(9, 0x4609);
  csi_info c;
  c.pmi              = csi_info::pmi_kind::typeII;
  c.pmi_i1           = 4;
  c.t2_i12           = 300;
  c.t2_nof_layers    = 2;
  c.t2_i13           = {6, 2};
  c.t2_nof_coeffs    = {8, 8};
  c.t2_i14[1][7]     = 7;
  c.t2_i21[0][3]     = 5;
  c.t2_i22[1][0]     = 1;
  on_csi_report(9, c);
  const aurora_csi_ue_stats_t& x = publish().ext.csi[9];
  EXPECT_EQ(x.pmi_type, AURORA_PMI_TYPEII);
  EXPECT_EQ(x.pmi_i11, 4);
  EXPECT_EQ(x.t2_i12, 300);
  EXPECT_EQ(x.t2_nof_layers, 2);
  EXPECT_EQ(x.t2_i13[1], 2);
  EXPECT_EQ(x.t2_i14[1][7], 7);
  EXPECT_EQ(x.t2_i21[0][3], 5);
  EXPECT_EQ(x.t2_i22[1][0], 1);
}

TEST_F(aurora_core_test, ul_failure_timer_counts_milliseconds_since_rlf)
{
  on_ue_created(12, 0x4612);
  on_ul_failure(12, true);
  std::this_thread::sleep_for(std::chrono::milliseconds{120});
  const aurora_metrics& r = publish();
  EXPECT_EQ(r.mac_ue_stats[12].ul_failure, 1);
  EXPECT_GE(r.mac_ue_stats[12].ul_failure_timer, 120U);
  EXPECT_LT(r.mac_ue_stats[12].ul_failure_timer, 2000U);
  on_ul_failure(12, false);
  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.mac_ue_stats[12].ul_failure, 0);
  EXPECT_EQ(r2.mac_ue_stats[12].ul_failure_timer, 0U);
}

TEST_F(aurora_core_test, events_of_unknown_or_removed_ues_do_not_create_ghost_slots)
{
  // Never created: global counters move, no per-UE slot appears.
  on_pdsch_grant(make_grant(10, 0x4610, 5, 5, 50));
  on_ul_crc(10, 0x4610, true, 3.0F);
  rlc_add(10, drb_rb_index(1), rlc_counter::txsdu_pkts, 1);
  pdcp_add(10, drb_rb_index(1), pdcp_counter::txsdu_pkts, 1);
  const aurora_metrics& r = publish();
  EXPECT_EQ(r.fapi_dl_total_pdsch_count, 1U);
  EXPECT_EQ(r.ul_crc_total, 1U);
  EXPECT_EQ(r.mac_ue_stats[10].rnti, 0U);
  EXPECT_EQ(r.rlc_rb_stats[10][4].rnti, 0U);
  EXPECT_EQ(r.pdcp_rb_stats[10][4].rnti, 0U);
  EXPECT_EQ(r.active_ue_count, 0U);

  // Removed: late events do not resurrect the slot.
  on_ue_created(11, 0x4611);
  rlc_bearer_created(11, drb_rb_index(1), rlc_mode::am);
  on_ue_removed(11);
  on_pdsch_grant(make_grant(11, 0x4611, 5, 5, 50));
  rlc_add(11, drb_rb_index(1), rlc_counter::txsdu_pkts, 1);
  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.mac_ue_stats[11].rnti, 0U);
  EXPECT_EQ(r2.rlc_rb_stats[11][4].rnti, 0U);
}

TEST_F(aurora_core_test, aliased_ue_indexes_do_not_clobber_each_other)
{
  // UE 5 and UE 105 share slot 5; only the owner may update or free it.
  on_ue_created(5, 0x4605);
  on_ue_removed(105);
  on_pdsch_grant(make_grant(105, 0x4699, 5, 5, 50));
  on_pdsch_grant(make_grant(5, 0x4605, 7, 7, 70));
  const aurora_metrics& r = publish();
  EXPECT_EQ(r.mac_ue_stats[5].rnti, 0x4605U);
  EXPECT_EQ(r.mac_ue_stats[5].dl_aggr_tbs, 70U);
}

TEST_F(aurora_core_test, ue_creation_resets_leftovers_of_previous_slot_owner)
{
  on_ue_created(6, 0x4606);
  on_pdsch_grant(make_grant(6, 0x4606, 5, 5, 500));
  on_ue_removed(6);
  on_ue_created(6, 0x4607);
  const aurora_metrics& r = publish();
  EXPECT_EQ(r.mac_ue_stats[6].rnti, 0x4607U);
  EXPECT_EQ(r.mac_ue_stats[6].dl_aggr_tbs, 0U);
}

TEST_F(aurora_core_test, gtp_tunnel_removal_by_another_ue_is_ignored)
{
  ASSERT_EQ(gtp_tunnel_created(3, 0x10, 0x20), 0);
  gtp_tunnel_removed(103, 0);
  gtp_add(3, 0, gtp_counter::rx_pkts, 2);
  EXPECT_EQ(publish().gtp_tunnel_stats[3][0].rx_pkts, 2U);
}

TEST_F(aurora_core_test, rusage_and_timestamp)
{
  uint64_t t0 = m->timestamp_us;
  const aurora_metrics& r = publish();
  EXPECT_GT(r.ru_maxrss_kb, 0U);
  EXPECT_GE(r.timestamp_us, t0);
}

TEST_F(aurora_core_test, bufpool_gauges_and_central_cache_low_water_mark)
{
  // Smaller than the default pool: when another test already created the pool, the call keeps the existing one.
  init_byte_buffer_segment_pool(1024, 256);
  const uint64_t capacity = get_byte_buffer_segment_pool_capacity();

  const aurora_metrics& r0 = publish();
  EXPECT_EQ(r0.ext.bufpool_capacity_segments, capacity);
  EXPECT_LE(r0.ext.bufpool_free_segments_approx, capacity);
  EXPECT_LE(r0.ext.bufpool_central_cache_segments, r0.ext.bufpool_free_segments_approx);
  EXPECT_LE(r0.ext.bufpool_central_cache_min_segments, r0.ext.bufpool_central_cache_segments);
  const uint64_t free0 = r0.ext.bufpool_free_segments_approx;

  // Hold enough segments to drain the local cache of this thread and take batches from the central cache.
  constexpr unsigned           nof_buffers = 300;
  std::vector<byte_buffer>     held;
  const std::array<uint8_t, 8> payload{};
  for (unsigned i = 0; i != nof_buffers; ++i) {
    held.emplace_back(byte_buffer::create(payload).value());
  }
  const aurora_metrics& r1 = publish();
  EXPECT_EQ(r1.ext.bufpool_capacity_segments, capacity);
  EXPECT_LE(r1.ext.bufpool_free_segments_approx + nof_buffers, free0 + 64U);
  EXPECT_LE(r1.ext.bufpool_central_cache_min_segments, r1.ext.bufpool_central_cache_segments);
  const uint64_t min1 = r1.ext.bufpool_central_cache_min_segments;

  // Releasing the segments raises the gauges, but not the low-water mark.
  held.clear();
  const aurora_metrics& r2 = publish();
  EXPECT_GE(r2.ext.bufpool_free_segments_approx, r1.ext.bufpool_free_segments_approx);
  EXPECT_EQ(r2.ext.bufpool_central_cache_min_segments, std::min(min1, r2.ext.bufpool_central_cache_segments));
}

extern "C" void aurora_thread_registry_init(const aurora_thread_config_t* cfg);

namespace {

void load_whitelist(const char* list)
{
  aurora_thread_config_t cfg{};
  cfg.enabled = 1;
  std::snprintf(cfg.whitelist, sizeof(cfg.whitelist), "%s", list);
  aurora_thread_registry_init(&cfg);
}

} // namespace

TEST(aurora_thread_whitelist, default_list_fits_limits_and_matches_ocudu_thread_names)
{
  const std::string list = default_thread_whitelist();
  ASSERT_LT(list.size(), size_t(AURORA_THREAD_WHITELIST_MAX)) << "whitelist would be truncated";
  unsigned nof_patterns = 1;
  for (char c : list) {
    nof_patterns += c == ',';
  }
  ASSERT_LE(nof_patterns, 64U) << "registry keeps at most 64 patterns";

  load_whitelist(list.c_str());
  for (const char* name : {"gnb",          "odu",           "ocu",           "ocucp",         "ocuup",
                           "odu_low",      "main_pool#0",   "main_pool#15",  "phy_worker",    "radio",
                           "split6",       "ru_timing",     "ru_txrx_#0",    "ru_dummy",      "lower_phy#0",
                           "lower_phy_tx#1", "lower_phy_rx#0", "lower_phy_ul#0", "io_broker_epoll", "ws_server",
                           "tracer_worker", "rx_symb_print", "SRSIQDump",     "ULPhyTap",      "ZMQbg/Reaper",
                           "ZMQbg/IO/0",   "aurora_reset",  "async_thread",  "lower_phy_prach", "low_rx",
                           "ru_rx_#0",     "ru_emu_#3",     "radio_util_samp", "rx_power_analyz", "mac_sched#0",
                           "mac_sched#1",  "pdcp",          "cu_cp"}) {
    EXPECT_TRUE(aurora_thread_name_matches(name)) << name;
  }
  for (const char* name :
       {"main_pool", "phy_worker#0", "foo", "gnb_extra", "lower_phy_x", "aurora_thr_proc", "mac_sched", "pdcp#0"}) {
    EXPECT_FALSE(aurora_thread_name_matches(name)) << name;
  }
}

TEST(aurora_thread_whitelist, multi_line_yaml_whitespace_is_trimmed)
{
  load_whitelist("  main_pool#* ,\n    radio\t,\r\n ws_server\n");
  EXPECT_TRUE(aurora_thread_name_matches("main_pool#2"));
  EXPECT_TRUE(aurora_thread_name_matches("radio"));
  EXPECT_TRUE(aurora_thread_name_matches("ws_server"));
  EXPECT_FALSE(aurora_thread_name_matches("radio2"));
}

TEST_F(aurora_core_test, du_cells_are_published_per_pci_with_their_ues)
{
  on_ue_created(0, 0x4601, 103);
  on_ue_created(1, 0x4602, 104);
  on_ue_created(2, 0x4603, 104);
  on_ue_created(3, 0x4604);

  sched_cell_slot a;
  a.pci              = 103;
  a.nof_dl_prbs      = 100;
  a.nof_ul_prbs      = 100;
  a.is_dl_slot       = true;
  a.decision_latency = std::chrono::microseconds{20};
  a.dl_grants        = 2;
  a.dl_retx_grants   = 1;
  a.dl_prbs          = 50;
  a.dl_tbs_bytes     = 1000;
  a.dl_mcs_sum       = 40;
  on_sched_cell_slot(a);
  a.decision_latency = std::chrono::microseconds{40};
  on_sched_cell_slot(a);

  sched_cell_slot b;
  b.pci          = 104;
  b.nof_dl_prbs  = 50;
  b.nof_ul_prbs  = 50;
  b.is_ul_slot   = true;
  b.ul_grants    = 1;
  b.ul_prbs      = 25;
  b.ul_tbs_bytes = 300;
  b.ul_mcs_sum   = 9;
  on_sched_cell_slot(b);

  const aurora_metrics& r = publish();
  ASSERT_EQ(r.ext.du_cell_count, 2U);
  const aurora_du_cell_t& c0 = r.ext.du_cell[0];
  EXPECT_EQ(c0.pci, 103U);
  EXPECT_EQ(c0.valid, 1U);
  EXPECT_EQ(c0.sched_slots, 2U);
  EXPECT_EQ(c0.dl_slots, 2U);
  EXPECT_EQ(c0.ul_slots, 0U);
  EXPECT_FLOAT_EQ(c0.sched_latency_avg_us, 30.0F);
  EXPECT_EQ(c0.sched_latency_max_us, 40U);
  EXPECT_EQ(c0.dl_grants, 4U);
  EXPECT_EQ(c0.dl_retx_grants, 2U);
  EXPECT_EQ(c0.dl_prbs, 100U);
  EXPECT_EQ(c0.dl_tbs_bytes, 2000U);
  EXPECT_FLOAT_EQ(c0.dl_mcs_avg, 20.0F);
  EXPECT_FLOAT_EQ(c0.dl_prb_util_pct, 50.0F);
  EXPECT_EQ(c0.nof_ues, 1U);
  const aurora_du_cell_t& c1 = r.ext.du_cell[1];
  EXPECT_EQ(c1.pci, 104U);
  EXPECT_EQ(c1.ul_grants, 1U);
  EXPECT_FLOAT_EQ(c1.ul_mcs_avg, 9.0F);
  EXPECT_FLOAT_EQ(c1.ul_prb_util_pct, 50.0F);
  EXPECT_EQ(c1.nof_ues, 2U);
  EXPECT_EQ(r.ext.ue_pci[0], 103U);
  EXPECT_EQ(r.ext.ue_pci[2], 104U);
  EXPECT_EQ(r.ext.ue_pci[3], AURORA_UE_PCI_UNKNOWN);
  EXPECT_EQ(r.ext.ue_pci[4], AURORA_UE_PCI_UNKNOWN);

  // Interval counters restart; the cells stay.
  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.ext.du_cell_count, 2U);
  EXPECT_EQ(r2.ext.du_cell[0].dl_grants, 0U);
  EXPECT_EQ(r2.ext.du_cell[0].nof_dl_prbs, 100U);
}

TEST_F(aurora_core_test, f1c_traffic_is_counted_per_du_association)
{
  int du1 = on_f1c_du_open();
  int du2 = on_f1c_du_open();
  ASSERT_EQ(du1, 0);
  ASSERT_EQ(du2, 1);
  on_f1c_du_id(du1, 11);
  on_f1c_du_id(du2, 22);
  on_f1c_du_message(du1, f1c_dir::ul, f1c_proc::f1_setup, 300);
  on_f1c_du_message(du1, f1c_dir::dl, f1c_proc::f1_setup, 100);
  on_f1c_du_link_up(du1);
  on_f1c_du_message(du1, f1c_dir::dl, f1c_proc::dl_rrc, 60);
  on_f1c_du_message(du2, f1c_dir::ul, f1c_proc::init_ul_rrc, 80);

  const aurora_metrics& r = publish();
  ASSERT_EQ(r.ext.f1c_du_count, 2U);
  EXPECT_EQ(r.ext.f1c_du[0].gnb_du_id, 11U);
  EXPECT_EQ(r.ext.f1c_du[0].links_up, 1U);
  EXPECT_EQ(r.ext.f1c_du[0].dl_msgs, 2U);
  EXPECT_EQ(r.ext.f1c_du[0].ul_msgs, 1U);
  EXPECT_EQ(r.ext.f1c_du[0].dl_bytes, 160U);
  EXPECT_EQ(r.ext.f1c_du[0].dl_rrc_msgs, 1U);
  EXPECT_EQ(r.ext.f1c_du[1].gnb_du_id, 22U);
  EXPECT_EQ(r.ext.f1c_du[1].links_up, 0U);
  EXPECT_EQ(r.ext.f1c_du[1].ul_rrc_msgs, 1U);

  // A closed association frees its slot for the next one.
  on_f1c_du_close(du1);
  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.ext.f1c_du[0].valid, 0U);
  EXPECT_EQ(r2.ext.f1c_du_count, 2U);
  EXPECT_EQ(on_f1c_du_open(), 0);
  EXPECT_EQ(on_f1c_du_open(), 2);
  on_f1c_du_message(-1, f1c_dir::dl, f1c_proc::other, 10);
  on_f1c_du_message(int(AURORA_MAX_F1C_DUS), f1c_dir::dl, f1c_proc::other, 10);
}

TEST_F(aurora_core_test, cu_up_ues_link_to_cu_cp_ues_through_the_e1ap_id)
{
  on_e1ap_cu_cp_ue(5, 1000);
  on_e1ap_cu_cp_ue(6, 1001);
  on_e1ap_cu_up_ue(0, 1001);
  on_e1ap_cu_up_ue(1, 1000);
  on_e1ap_cu_up_ue(2, 4242); // no CU-CP UE with that E1AP ID

  const aurora_metrics& r = publish();
  EXPECT_EQ(r.ext.cu_up_ue_cucp_index[0], 7U);
  EXPECT_EQ(r.ext.cu_up_ue_cucp_index[1], 6U);
  EXPECT_EQ(r.ext.cu_up_ue_cucp_index[2], 0U);
  EXPECT_EQ(r.ext.cu_up_ue_cucp_index[3], 0U);

  // A newer E1AP ID in the same table entry replaces the old link.
  on_e1ap_cu_cp_ue(8, 1001 + max_nof_ues);
  const aurora_metrics& r2 = publish();
  EXPECT_EQ(r2.ext.cu_up_ue_cucp_index[0], 0U);
}

// Unit tests of the aurora_reader per-UE output: rows built from a synthetic shared-memory snapshot, the long-format
// CSV and the aurora_ue InfluxDB points.

#include "aurora_reader_influx.h"
#include "aurora_reader_ue.h"
#include <gtest/gtest.h>
#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace {

std::unique_ptr<aurora_metrics> make_two_ue_snapshot()
{
  auto m                    = std::make_unique<aurora_metrics>();
  m->collection_interval_ms = 100;
  m->ext.version            = AURORA_EXT_VERSION;
  m->ext.size               = sizeof(aurora_metrics_ext);

  m->mac_ue_stats[1].rnti        = 0x4601;
  m->mac_ue_stats[1].dl_mcs1     = 27;
  m->mac_ue_stats[1].dl_aggr_tbs = 12500; // 1000 kbit/s over 100 ms.
  m->mac_ue_stats[1].dl_bler     = 0.25F;
  m->ext.ul_phy[1].rnti           = 0x4601;
  m->ext.ul_phy[1].pusch_rsrp.nof = 2;
  m->ext.ul_phy[1].pusch_rsrp.avg = -71.5F;
  m->ext.sched_ue[1].rnti         = 0x4601;
  m->ext.sched_ue[1].dl_harq_ack  = 3;
  m->ext.sched_ue[1].ta_tc        = 123;
  m->ext.sched_ue[1].delay[AURORA_SCHED_DELAY_CRC].nof    = 2;
  m->ext.sched_ue[1].delay[AURORA_SCHED_DELAY_CRC].avg_ms = 1.5F;
  m->ext.sched_ue[1].delay[AURORA_SCHED_DELAY_CRC].max_ms = 2.0F;

  m->mac_ue_stats[7].rnti = 0x4607;
  return m;
}

/// Splits CSV fields (a trailing separator yields an empty last field) or lines (a trailing newline does not).
std::vector<std::string> split(const std::string& s, char sep)
{
  std::vector<std::string> out;
  std::stringstream        ss(s);
  std::string              item;
  while (std::getline(ss, item, sep)) {
    out.push_back(item);
  }
  if (sep != '\n' && !s.empty() && s.back() == sep) {
    out.emplace_back();
  }
  return out;
}

std::string field(const aurora_ue_row_t& row, const char* name)
{
  int                nof   = 0;
  const char* const* names = aurora_ue_field_names(&nof);
  for (int i = 0; i != nof; ++i) {
    if (std::string(names[i]) == name) {
      return row.values[i];
    }
  }
  ADD_FAILURE() << "no field " << name;
  return {};
}

} // namespace

TEST(aurora_reader_ue, one_row_per_active_ue_with_joined_extension_data)
{
  auto            m = make_two_ue_snapshot();
  aurora_ue_row_t rows[MAX_NO_UEs];
  ASSERT_EQ(aurora_ue_collect(m.get(), rows), 2);
  EXPECT_EQ(rows[0].ue_slot, 1U);
  EXPECT_EQ(rows[0].rnti, 0x4601U);
  EXPECT_EQ(field(rows[0], "dl_mcs"), "27");
  EXPECT_EQ(field(rows[0], "dl_brate_kbps"), "1000.00");
  EXPECT_EQ(field(rows[0], "dl_bler"), "0.2500");
  EXPECT_EQ(field(rows[0], "pusch_rsrp"), "-71.50");
  EXPECT_EQ(field(rows[0], "pucch_rsrp"), "");
  EXPECT_EQ(field(rows[0], "dl_harq_ack"), "3");
  EXPECT_EQ(field(rows[0], "ta_tc"), "123");
  EXPECT_EQ(field(rows[0], "crc_delay_nof"), "2");
  EXPECT_EQ(field(rows[0], "crc_delay_avg_ms"), "1.500");
  EXPECT_EQ(field(rows[0], "ce_delay_avg_ms"), "");
  // The second UE has no UL L1 or scheduler extension entry.
  EXPECT_EQ(rows[1].rnti, 0x4607U);
  EXPECT_EQ(field(rows[1], "pusch_rsrp"), "");
  EXPECT_EQ(field(rows[1], "dl_harq_ack"), "");
}

TEST(aurora_reader_ue, older_producer_leaves_extension_fields_empty)
{
  auto m         = make_two_ue_snapshot();
  m->ext.version = 3;
  aurora_ue_row_t rows[MAX_NO_UEs];
  ASSERT_EQ(aurora_ue_collect(m.get(), rows), 2);
  EXPECT_EQ(field(rows[0], "pusch_rsrp"), "-71.50");
  EXPECT_EQ(field(rows[0], "dl_harq_ack"), "");
  EXPECT_EQ(field(rows[0], "crc_delay_nof"), "");
}

TEST(aurora_reader_ue, csv_rows_have_the_header_column_count)
{
  auto            m = make_two_ue_snapshot();
  aurora_ue_row_t rows[MAX_NO_UEs];
  int             n = aurora_ue_collect(m.get(), rows);

  char*  buf = nullptr;
  size_t len = 0;
  FILE*  fp  = open_memstream(&buf, &len);
  ASSERT_NE(fp, nullptr);
  aurora_ue_write_csv_header(fp);
  for (int i = 0; i != n; ++i) {
    aurora_ue_write_csv_row(fp, 1234, &rows[i]);
  }
  fclose(fp);
  std::vector<std::string> lines = split(std::string(buf, len), '\n');
  free(buf);
  ASSERT_EQ(lines.size(), 3U);
  size_t nof_cols = split(lines[0], ',').size();
  EXPECT_EQ(lines[0].rfind("timestamp_us,ue_slot,rnti,", 0), 0U);
  EXPECT_EQ(split(lines[1], ',').size(), nof_cols);
  EXPECT_EQ(split(lines[2], ',').size(), nof_cols);
  EXPECT_EQ(lines[1].rfind("1234,1,17921,", 0), 0U);
}

TEST(aurora_reader_ue, influx_points_are_tagged_with_rnti_and_ue_slot)
{
  // Local UDP listener standing in for Telegraf.
  int rx = ::socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(rx, 0);
  sockaddr_in addr{};
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::bind(rx, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  socklen_t addr_len = sizeof(addr);
  ASSERT_EQ(::getsockname(rx, reinterpret_cast<sockaddr*>(&addr), &addr_len), 0);
  timeval tv{2, 0};
  ::setsockopt(rx, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  std::string url = "udp://127.0.0.1:" + std::to_string(ntohs(addr.sin_port));
  ASSERT_EQ(aurora_influx_open(url.c_str()), 0);
  aurora_influx_add_tag("source", "aurora");

  auto            m = make_two_ue_snapshot();
  aurora_ue_row_t rows[MAX_NO_UEs];
  int             n = aurora_ue_collect(m.get(), rows);
  for (int i = 0; i != n; ++i) {
    char tags[64];
    char fields[8192];
    ASSERT_EQ(aurora_ue_format_point(&rows[i], tags, sizeof(tags), fields, sizeof(fields)), 0);
    EXPECT_EQ(aurora_influx_send_point("aurora_ue", tags, fields, 1234), 0);
  }
  EXPECT_EQ(aurora_influx_flush_points(), 0);

  char    buf[65536];
  ssize_t len = ::recv(rx, buf, sizeof(buf), 0);
  ASSERT_GT(len, 0);
  std::vector<std::string> lines = split(std::string(buf, size_t(len)), '\n');
  ASSERT_GE(lines.size(), 2U);
  EXPECT_EQ(lines[0].rfind("aurora_ue,source=aurora,rnti=17921,ue_slot=1 MAC_DL_mcs=27,", 0), 0U);
  EXPECT_NE(lines[0].find("MAC_UL_crc_delay_avg_ms=1.500"), std::string::npos);
  EXPECT_EQ(lines[0].find("MAC_UL_pucch_rsrp="), std::string::npos);
  EXPECT_EQ(lines[0].substr(lines[0].size() - 8), " 1234000");
  EXPECT_EQ(lines[1].rfind("aurora_ue,source=aurora,rnti=17927,ue_slot=7 ", 0), 0U);

  aurora_influx_close();
  ::close(rx);
}

TEST(aurora_reader_ue, appended_fields_export_mac_fapi_csi_ul_phy_and_dtx)
{
  auto m                                  = make_two_ue_snapshot();
  m->mac_ue_stats[1].dl_mcs2              = 1;
  m->mac_ue_stats[1].dl_aggr_bytes_sdus   = 9000;
  m->mac_ue_stats[1].dl_harq_rounds[5]    = 2;
  m->mac_ue_stats[1].pucch_consec_dtx     = 3;
  m->fapi_ue_metrics[1].rnti              = 0x4601;
  m->fapi_ue_metrics[1].ul_prb            = 51;
  aurora_csi_ue_stats_t& c                = m->ext.csi[1];
  c.rnti                                  = 0x4601;
  c.ri                                    = 2;
  c.li                                    = AURORA_CSI_NOT_REPORTED;
  c.wb_cqi_tb1                            = 12;
  c.wb_cqi_tb2                            = AURORA_CSI_NOT_REPORTED;
  c.nof_subbands_tb1                      = 4;
  c.sb_cqi_diff_tb1[0]                    = 1;
  c.sb_cqi_diff_tb1[3]                    = 2;
  c.pmi_type                              = AURORA_PMI_TYPEI_SP;
  c.pmi_i11                               = 5;
  c.pmi_i2                                = 3;
  c.nof_rs                                = 1;
  c.l1_rsrp_best_dbm                      = -80;
  m->ext.ul_phy[1].pusch_rsrp.min         = -75.0F;
  m->ext.ul_phy[1].pusch_rsrp.max         = -68.0F;
  m->ext.ul_phy[1].invalid_uci.pusch_harq = 4;
  m->ext.ue_ext[1].rnti                   = 0x4601;
  m->ext.ue_ext[1].dl_harq_dtx            = 6;

  aurora_ue_row_t rows[MAX_NO_UEs];
  ASSERT_EQ(aurora_ue_collect(m.get(), rows), 2);
  EXPECT_EQ(field(rows[0], "dl_mcs_table"), "1");
  EXPECT_EQ(field(rows[0], "dl_sdu_bytes"), "9000");
  EXPECT_EQ(field(rows[0], "dl_harq_round5"), "2");
  EXPECT_EQ(field(rows[0], "pucch_consec_dtx"), "3");
  EXPECT_EQ(field(rows[0], "fapi_ul_prb"), "51");
  EXPECT_EQ(field(rows[0], "csi_ri"), "2");
  EXPECT_EQ(field(rows[0], "csi_li"), "");
  EXPECT_EQ(field(rows[0], "csi_wb_cqi_tb1"), "12");
  EXPECT_EQ(field(rows[0], "csi_wb_cqi_tb2"), "");
  EXPECT_EQ(field(rows[0], "csi_sb_cqi_diff_avg"), "0.750");
  EXPECT_EQ(field(rows[0], "csi_pmi_i11"), "5");
  EXPECT_EQ(field(rows[0], "csi_pmi_i2"), "3");
  EXPECT_EQ(field(rows[0], "csi_l1_rsrp_best_dbm"), "-80");
  EXPECT_EQ(field(rows[0], "pusch_rsrp_nof"), "2");
  EXPECT_EQ(field(rows[0], "pusch_rsrp_min"), "-75.00");
  EXPECT_EQ(field(rows[0], "pusch_rsrp_max"), "-68.00");
  EXPECT_EQ(field(rows[0], "pucch_rsrp_min"), "");
  EXPECT_EQ(field(rows[0], "invalid_harq_pusch"), "4");
  EXPECT_EQ(field(rows[0], "dl_harq_dtx"), "6");
  // No grant, no CSI report, no ue_ext entry for the second UE.
  EXPECT_EQ(field(rows[1], "fapi_ul_prb"), "");
  EXPECT_EQ(field(rows[1], "csi_ri"), "");
  EXPECT_EQ(field(rows[1], "dl_harq_dtx"), "");

  // An extension version 8 producer has no ue_ext.
  m->ext.version = 8;
  ASSERT_EQ(aurora_ue_collect(m.get(), rows), 2);
  EXPECT_EQ(field(rows[0], "dl_harq_dtx"), "");
  EXPECT_EQ(field(rows[0], "csi_ri"), "2");
}

TEST(aurora_reader_ue, cucp_meas_and_handover_du_points)
{
  auto m = make_two_ue_snapshot();
  EXPECT_EQ(aurora_ue_has_cucp(m.get()), 1);
  aurora_ue_meas_t& u = m->ext.ue_meas[5];
  u.valid             = 1;
  u.cu_cp_ue_index    = 5;
  u.rnti              = 0x4601;
  u.serving_pci       = 1;
  u.nof_reports       = 2;
  u.serving.valid     = AURORA_MEAS_RSRP;
  u.serving.rsrp_dbm  = -90.0F;
  u.nof_neigh         = 2;
  u.neigh[0]          = {-95.0F, 0, 0, 2, AURORA_MEAS_RSRP, 0};
  u.neigh[1]          = {-85.0F, -10.0F, 0, 3, AURORA_MEAS_RSRP | AURORA_MEAS_RSRQ, 0};

  char tags[160];
  char fields[8192];
  EXPECT_EQ(aurora_ue_format_meas_point(&m->ext.ue_meas[0], 0, tags, sizeof(tags), fields, sizeof(fields)), 0);
  ASSERT_EQ(aurora_ue_format_meas_point(&u, 5, tags, sizeof(tags), fields, sizeof(fields)), 1);
  EXPECT_STREQ(tags, "ue_slot=5,cu_cp_ue_index=5,rnti=17921,serving_pci=1");
  EXPECT_STREQ(fields,
               "nof_reports=2,serving_rsrp_dbm=-90.00,nof_neigh=2,neigh0_pci=2,neigh0_rsrp_dbm=-95.00,neigh1_pci=3,"
               "neigh1_rsrp_dbm=-85.00,neigh1_rsrq_db=-10.00,best_neigh_pci=3,best_neigh_rsrp_dbm=-85.00,"
               "ho_margin_rsrp_db=5.00");

  aurora_cucp_ue_t c{};
  c.valid          = 1;
  c.rnti           = 0x4601;
  c.pci            = 1;
  c.gnb_du_id      = 7;
  c.rrc_state      = AURORA_RRC_STATE_CONNECTED;
  c.cu_cp_ue_index = 5;
  c.has_imeisv     = 1;
  c.masked_imeisv  = 3534900000000001ULL;
  ASSERT_EQ(aurora_ue_format_cucp_point(&c, tags, sizeof(tags), fields, sizeof(fields)), 1);
  EXPECT_STREQ(tags, "cu_cp_ue_index=5,rnti=17921,pci=1,gnb_du_id=7");
  EXPECT_STREQ(fields, "rrc_state=1,connected=1,inactive=0,masked_imeisv=\"3534900000000001\"");

  aurora_du_ho_stats_t d{};
  EXPECT_EQ(aurora_ho_du_format_point(&d, tags, sizeof(tags), fields, sizeof(fields)), 0);
  d.valid               = 1;
  d.gnb_du_id           = 17;
  d.exec_attempts       = 2;
  d.exec_attempts_total = 4;
  d.exec_success_total  = 3;
  d.exec_success_rate   = 0.75;
  ASSERT_EQ(aurora_ho_du_format_point(&d, tags, sizeof(tags), fields, sizeof(fields)), 1);
  EXPECT_STREQ(tags, "gnb_du_id=17");
  EXPECT_STREQ(fields,
               "exec_attempts=2,exec_success=0,exec_attempts_total=4,exec_success_total=3,exec_success_rate=0.7500");
  char small[8];
  EXPECT_EQ(aurora_ho_du_format_point(&d, tags, sizeof(tags), small, sizeof(small)), -1);
}

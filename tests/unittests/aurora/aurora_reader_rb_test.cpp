// Unit tests of the aurora_reader per-bearer output: aurora_rlc_rb / aurora_pdcp_rb InfluxDB points built from a
// synthetic shared-memory snapshot.

#include "aurora_reader_influx.h"
#include "aurora_reader_rb.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <arpa/inet.h>
#include <memory>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace {

std::unique_ptr<aurora_metrics> make_snapshot()
{
  auto m                    = std::make_unique<aurora_metrics>();
  m->collection_interval_ms = 100;
  m->ext.version            = AURORA_EXT_VERSION;
  m->ext.size               = sizeof(aurora_metrics_ext);

  // UE slot 2: SRB1 (AM) and DRB1 (UM).
  aurora_rlc_radio_bearer_stats_t& srb = m->rlc_rb_stats[2][1];
  srb.rnti                             = 0x4602;
  srb.rbid                             = 1;
  srb.mode                             = 0;
  m->ext.rlc_rb_ext[2][1].rnti         = 0x4602;
  aurora_rlc_radio_bearer_stats_t& drb = m->rlc_rb_stats[2][4];
  drb.rnti                             = 0x4602;
  drb.rbid                             = 1;
  drb.mode                             = 1;
  drb.txsdu_pkts                       = 10;
  drb.txsdu_bytes                      = 12500; // 1 Mbps over 100 ms.
  drb.txpdu_pkts                       = 20;
  drb.txpdu_bytes                      = 13000;
  aurora_rlc_rb_ext_t& drb_ext         = m->ext.rlc_rb_ext[2][4];
  drb_ext.rnti                         = 0x4602;
  drb_ext.tx_sdu_dropped               = 3;
  drb_ext.tx_pull_lat_nof              = 2;
  drb_ext.tx_pull_lat_avg_ns           = 1500;
  drb_ext.tx_pull_lat_max_ns           = 2000;

  // PDCP of CU UE index 0 (key 1), DRB1.
  aurora_pdcp_radio_bearer_stats_t& p = m->pdcp_rb_stats[0][4];
  p.rnti                              = 1;
  p.rbid                              = 1;
  p.rxsdu_bytes                       = 2500;
  aurora_pdcp_rb_ext_t& pe            = m->ext.pdcp_rb_ext[0][4];
  pe.rnti                             = 1;
  pe.rx_cpu_pct                       = 2.5F;
  pe.rx_sdu_lat_nof                   = 4;
  pe.rx_sdu_lat_avg_us                = 12.5F;
  pe.rx_sdu_lat_max_us                = 30;
  return m;
}

std::vector<std::string> split(const std::string& s, char sep)
{
  std::vector<std::string> out;
  std::stringstream        ss(s);
  std::string              item;
  while (std::getline(ss, item, sep)) {
    out.push_back(item);
  }
  return out;
}

bool has(const std::string& fields, const std::string& kv)
{
  for (const std::string& f : split(fields, ',')) {
    if (f == kv) {
      return true;
    }
  }
  return false;
}

bool has_key(const std::string& fields, const std::string& key)
{
  for (const std::string& f : split(fields, ',')) {
    if (f.rfind(key + "=", 0) == 0) {
      return true;
    }
  }
  return false;
}

} // namespace

TEST(aurora_reader_rb, rlc_points_carry_tags_throughput_sizes_and_extension_fields)
{
  auto                       m    = make_snapshot();
  static aurora_rlc_rb_rec_t recs[AURORA_RB_MAX_RECS];
  ASSERT_EQ(aurora_rb_collect_rlc(m.get(), recs), 2);

  char tags[128];
  char fields[2048];
  ASSERT_EQ(aurora_rb_format_rlc_point(&recs[0], 100, tags, sizeof(tags), fields, sizeof(fields)), 0);
  EXPECT_STREQ(tags, "ue_slot=2,rnti=17922,rb=srb,rbid=1,mode=am");
  EXPECT_FALSE(has_key(fields, "avg_tx_sdu_bytes")) << "no SDUs, no mean size";
  EXPECT_TRUE(has(fields, "pull_lat_nof=0"));
  EXPECT_FALSE(has_key(fields, "pull_lat_avg_ns"));

  ASSERT_EQ(aurora_rb_format_rlc_point(&recs[1], 100, tags, sizeof(tags), fields, sizeof(fields)), 0);
  EXPECT_STREQ(tags, "ue_slot=2,rnti=17922,rb=drb,rbid=1,mode=um");
  EXPECT_TRUE(has(fields, "txsdu_bytes=12500"));
  EXPECT_TRUE(has(fields, "thp_dl_mbps=1.0000"));
  EXPECT_TRUE(has(fields, "avg_tx_sdu_bytes=1250.00"));
  EXPECT_TRUE(has(fields, "avg_tx_pdu_bytes=650.00"));
  EXPECT_TRUE(has(fields, "tx_sdu_dropped=3"));
  EXPECT_TRUE(has(fields, "pull_lat_avg_ns=1500.00"));
  EXPECT_TRUE(has(fields, "pull_lat_max_ns=2000"));
}

TEST(aurora_reader_rb, older_producer_has_no_extension_fields)
{
  auto m         = make_snapshot();
  m->ext.version = 4;
  static aurora_rlc_rb_rec_t recs[AURORA_RB_MAX_RECS];
  ASSERT_EQ(aurora_rb_collect_rlc(m.get(), recs), 2);
  EXPECT_EQ(recs[1].has_ext, 0);
  char tags[128];
  char fields[2048];
  ASSERT_EQ(aurora_rb_format_rlc_point(&recs[1], 100, tags, sizeof(tags), fields, sizeof(fields)), 0);
  EXPECT_TRUE(has(fields, "txsdu_bytes=12500"));
  EXPECT_FALSE(has_key(fields, "tx_sdu_dropped"));
}

TEST(aurora_reader_rb, small_field_buffer_is_reported)
{
  auto                       m = make_snapshot();
  static aurora_rlc_rb_rec_t recs[AURORA_RB_MAX_RECS];
  ASSERT_EQ(aurora_rb_collect_rlc(m.get(), recs), 2);
  char tags[128];
  char fields[32];
  EXPECT_EQ(aurora_rb_format_rlc_point(&recs[1], 100, tags, sizeof(tags), fields, sizeof(fields)), -1);
}

TEST(aurora_reader_rb, pdcp_points_are_sent_as_aurora_pdcp_rb)
{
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

  auto                        m = make_snapshot();
  static aurora_pdcp_rb_rec_t recs[AURORA_RB_MAX_RECS];
  ASSERT_EQ(aurora_rb_collect_pdcp(m.get(), recs), 1);
  char tags[128];
  char fields[2048];
  ASSERT_EQ(aurora_rb_format_pdcp_point(&recs[0], 100, tags, sizeof(tags), fields, sizeof(fields)), 0);
  EXPECT_TRUE(has(fields, "ul_mbps=0.2000"));
  EXPECT_TRUE(has(fields, "rx_cpu_pct=2.5000"));
  EXPECT_TRUE(has(fields, "rx_sdu_lat_avg_us=12.50"));
  EXPECT_TRUE(has(fields, "rx_sdu_lat_max_us=30"));
  EXPECT_EQ(aurora_influx_send_point("aurora_pdcp_rb", tags, fields, 1234), 0);
  EXPECT_EQ(aurora_influx_flush_points(), 0);

  char    buf[8192];
  ssize_t len = ::recv(rx, buf, sizeof(buf), 0);
  ASSERT_GT(len, 0);
  std::string line(buf, size_t(len));
  EXPECT_EQ(line.rfind("aurora_pdcp_rb,ue_slot=0,rnti=1,rb=drb,rbid=1,mode=am PDCP_DL_txpdu_pkts=0,", 0), 0U);
  EXPECT_NE(line.find(" 1234000\n"), std::string::npos);

  aurora_influx_close();
  ::close(rx);
}

TEST(aurora_reader_rb, gtp_points_carry_tunnel_and_qfi_tags)
{
  auto                          m = make_snapshot();
  aurora_gtp_tunnel_stats_t&    g = m->gtp_tunnel_stats[3][1];
  g.rnti                          = 4;
  g.qfi                           = 9;
  g.teidgnb                       = 0x100;
  g.rx_bytes                      = 25000; // 2 Mbps from the UPF over 100 ms.
  g.tx_bytes                      = 12500; // 1 Mbps towards the UPF.
  g.tx_loss_rate                  = 0.5F;
  static aurora_gtp_rec_t recs[AURORA_RB_MAX_RECS];
  ASSERT_EQ(aurora_rb_collect_gtp(m.get(), recs), 1);
  char tags[128];
  char fields[2048];
  ASSERT_EQ(aurora_rb_format_gtp_point(&recs[0], 100, tags, sizeof(tags), fields, sizeof(fields)), 0);
  EXPECT_STREQ(tags, "ue_slot=3,rnti=4,tunnel=1,qfi=9");
  EXPECT_TRUE(has(fields, "teidgnb=256"));
  EXPECT_TRUE(has(fields, "dl_mbps=2.0000"));
  EXPECT_TRUE(has(fields, "ul_mbps=1.0000"));
  EXPECT_TRUE(has(fields, "tx_loss_rate=0.500000"));
}

TEST(aurora_reader_rb, bearer_csv_rows_keep_the_header_column_count_and_every_key_has_a_column)
{
  auto m = make_snapshot();
  // Every optional field present: averages need a sample count.
  m->ext.rlc_rb_ext[2][4].tx_sdu_lat_nof = 1;
  m->ext.rlc_rb_ext[2][4].rx_sdu_lat_nof = 1;
  m->rlc_rb_stats[2][4].rxsdu_pkts       = 1;
  m->rlc_rb_stats[2][4].rxpdu_pkts       = 1;
  m->ext.pdcp_rb_ext[0][4].tx_proc_nof   = 1;
  m->ext.pdcp_rb_ext[0][4].rx_proc_nof   = 1;
  m->ext.pdcp_rb_ext[0][4].tx_sdu_lat_nof = 1;
  m->gtp_tunnel_stats[3][1].rnti          = 4;

  static aurora_rlc_rb_rec_t  rlc[AURORA_RB_MAX_RECS];
  static aurora_pdcp_rb_rec_t pdcp[AURORA_RB_MAX_RECS];
  static aurora_gtp_rec_t     gtp[AURORA_RB_MAX_RECS];
  int                         nof_rlc  = aurora_rb_collect_rlc(m.get(), rlc);
  int                         nof_pdcp = aurora_rb_collect_pdcp(m.get(), pdcp);
  int                         nof_gtp  = aurora_rb_collect_gtp(m.get(), gtp);
  ASSERT_EQ(nof_rlc + nof_pdcp + nof_gtp, 4);

  int                nof_cols = 0;
  const char* const* cols     = aurora_rb_csv_columns(&nof_cols);
  auto               check_keys = [&](const std::string& list) {
    for (const std::string& kv : split(list, ',')) {
      std::string key   = kv.substr(0, kv.find('='));
      bool        found = false;
      for (int c = 0; c != nof_cols; ++c) {
        found |= key == cols[c];
      }
      EXPECT_TRUE(found) << "no bearer CSV column for " << key;
    }
  };

  char*  buf = nullptr;
  size_t len = 0;
  FILE*  fp  = open_memstream(&buf, &len);
  ASSERT_NE(fp, nullptr);
  aurora_rb_write_csv_header(fp);
  char tags[128];
  char fields[2048];
  for (int b = 0; b != nof_rlc; ++b) {
    ASSERT_EQ(aurora_rb_format_rlc_point(&rlc[b], 100, tags, sizeof(tags), fields, sizeof(fields)), 0);
    check_keys(tags);
    check_keys(fields);
    aurora_rb_write_csv_row(fp, 1234, "rlc", tags, fields);
  }
  for (int b = 0; b != nof_pdcp; ++b) {
    ASSERT_EQ(aurora_rb_format_pdcp_point(&pdcp[b], 100, tags, sizeof(tags), fields, sizeof(fields)), 0);
    check_keys(tags);
    check_keys(fields);
    aurora_rb_write_csv_row(fp, 1234, "pdcp", tags, fields);
  }
  for (int b = 0; b != nof_gtp; ++b) {
    ASSERT_EQ(aurora_rb_format_gtp_point(&gtp[b], 100, tags, sizeof(tags), fields, sizeof(fields)), 0);
    check_keys(tags);
    check_keys(fields);
    aurora_rb_write_csv_row(fp, 1234, "gtp", tags, fields);
  }
  fclose(fp);
  std::vector<std::string> lines = split(std::string(buf, len), '\n');
  free(buf);
  ASSERT_EQ(lines.size(), 5U);
  auto count = [](const std::string& l) { return std::count(l.begin(), l.end(), ','); };
  for (size_t i = 1; i != lines.size(); ++i) {
    EXPECT_EQ(count(lines[i]), count(lines[0])) << lines[i];
  }
  // SRB1 and DRB1 share rbid 1; the rb column tells them apart.
  EXPECT_EQ(lines[1].rfind("1234,rlc,2,17922,srb,1,am,,,", 0), 0U);
  EXPECT_EQ(lines[2].rfind("1234,rlc,2,17922,drb,1,um,,,", 0), 0U);
  EXPECT_EQ(lines[4].rfind("1234,gtp,3,4,,,,1,0,", 0), 0U);
}

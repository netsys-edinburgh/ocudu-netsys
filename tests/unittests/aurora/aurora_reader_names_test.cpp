// Unit tests of the aurora_reader InfluxDB field names (<LAYER>[_<DIR>]_<kpi>) and of the serving_cell_pci tag.

#include "aurora_reader_influx.h"
#include "aurora_reader_names.h"
#include <gtest/gtest.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace {

std::string name(const char* measurement, const char* field, int strip_layer = 1)
{
  char out[256];
  return aurora_influx_field_name(measurement, field, strip_layer, out, sizeof(out));
}

// Local UDP listener standing in for Telegraf; returns its socket and sets url.
int open_listener(std::string& url)
{
  int rx = ::socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in addr{};
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ::bind(rx, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  socklen_t addr_len = sizeof(addr);
  ::getsockname(rx, reinterpret_cast<sockaddr*>(&addr), &addr_len);
  timeval tv{2, 0};
  ::setsockopt(rx, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  url = "udp://127.0.0.1:" + std::to_string(ntohs(addr.sin_port));
  return rx;
}

std::string receive(int rx)
{
  char    buf[8192];
  ssize_t len = ::recv(rx, buf, sizeof(buf), 0);
  return len > 0 ? std::string(buf, size_t(len)) : std::string();
}

} // namespace

TEST(aurora_reader_names, layer_and_explicit_direction_prefix_the_kpi)
{
  EXPECT_EQ(name("aurora_mac", "mac_dl_mcs_avg"), "MAC_DL_mcs_avg");
  EXPECT_EQ(name("aurora_mac", "mac_ul_mcs_avg"), "MAC_UL_mcs_avg");
  EXPECT_EQ(name("aurora_aerial", "dl_mbps"), "PHY_DL_throughput_mbps");
  EXPECT_EQ(name("aurora_pdcp", "pdcp_dl_mbps"), "PDCP_DL_throughput_mbps");
  EXPECT_EQ(name("aurora_phy", "ul_phy_pusch_snr_avg"), "PHY_UL_pusch_snr_avg");
  EXPECT_EQ(name("aurora_ue", "dl_brate_kbps"), "MAC_DL_throughput_kbps");
  EXPECT_EQ(name("aurora_rlc_rb", "thp_dl_mbps"), "RLC_DL_throughput_mbps");
}

TEST(aurora_reader_names, direction_follows_channel_and_side)
{
  EXPECT_EQ(name("aurora_ue", "pusch_snr"), "MAC_UL_pusch_snr");
  EXPECT_EQ(name("aurora_mac", "cqi_avg"), "MAC_DL_cqi_avg");
  EXPECT_EQ(name("aurora_pdcp_rb", "txpdu_pkts"), "PDCP_DL_txpdu_pkts");
  EXPECT_EQ(name("aurora_rlc_rb", "rxpdu_pkts"), "RLC_UL_rxpdu_pkts");
  EXPECT_EQ(name("aurora_gtp_tunnel", "rx_bytes"), "GTPU_DL_rx_bytes");
  EXPECT_EQ(name("aurora_gtp_tunnel", "tx_bytes"), "GTPU_UL_tx_bytes");
  EXPECT_EQ(name("aurora_l1_fapi", "l1_fapi_crc_ind"), "FAPI_UL_crc_ind");
  EXPECT_EQ(name("aurora_sched", "sched_latency_avg_us"), "MAC_sched_latency_avg_us");
}

TEST(aurora_reader_names, aerial_fields_map_to_fapi_fronthaul_and_platform)
{
  EXPECT_EQ(name("aurora_aerial", "nic_tx_failed"), "FH_DL_tx_failed");
  EXPECT_EQ(name("aurora_aerial", "fapi_l1l2_crc_ind"), "FAPI_UL_l1_l1l2_crc_ind");
  EXPECT_EQ(name("aurora_aerial", "power_gpu_w"), "PLATFORM_power_gpu_w");
  EXPECT_EQ(name("aurora_infra", "infra_host_cpu_user_pct"), "PLATFORM_host_cpu_user_pct");
}

TEST(aurora_reader_names, kpm_direction_comes_from_the_kpm_name)
{
  EXPECT_EQ(name("aurora_kpm", "DRB.UEThpDl"), "KPM_DL_DRB.UEThp");
  EXPECT_EQ(name("aurora_kpm", "RRU.PrbUsedUl"), "KPM_UL_RRU.PrbUsed");
  EXPECT_EQ(name("aurora_kpm", "RRC.ConnMean"), "KPM_RRC.ConnMean");
}

TEST(aurora_reader_names, measurements_without_a_layer_keep_the_field)
{
  EXPECT_EQ(name("aurora_anomaly", "anomaly_label"), "anomaly_label");
}

TEST(aurora_reader_names, header_keeps_the_layer_word_on_a_collision)
{
  std::string url;
  int         rx = open_listener(url);
  ASSERT_EQ(aurora_influx_open(url.c_str()), 0);
  ASSERT_EQ(aurora_influx_set_header("timestamp_us,bsr_avg,mac_bsr_avg,mac_cqi_avg,cqi_avg", nullptr, nullptr, 0), 0);
  EXPECT_EQ(aurora_influx_send_row("1234,1,2,3,4"), 0);
  std::string text = receive(rx);
  EXPECT_NE(text.find("aurora_mac MAC_UL_bsr_avg=1,MAC_UL_mac_bsr_avg=2,MAC_DL_mac_cqi_avg=3,MAC_DL_cqi_avg=4 "),
            std::string::npos)
      << text;
  aurora_influx_close();
  ::close(rx);
}

TEST(aurora_reader_names, serving_cell_pci_tags_rows_and_points)
{
  std::string url;
  int         rx = open_listener(url);
  ASSERT_EQ(aurora_influx_open(url.c_str()), 0);
  aurora_influx_add_tag("ran_component", "du");
  ASSERT_EQ(aurora_influx_set_header("timestamp_us,pdcp_dl_mbps", nullptr, nullptr, 0), 0);

  aurora_influx_set_serving_cell_pci(103);
  EXPECT_EQ(aurora_influx_send_row("1234,5.5"), 0);
  EXPECT_NE(receive(rx).find("aurora_pdcp,ran_component=du,serving_cell_pci=103 PDCP_DL_throughput_mbps=5.5 1234000"),
            std::string::npos);

  EXPECT_EQ(aurora_influx_send_point("aurora_ue", "rnti=17921", "dl_mcs=27,ul_mcs=20", 1234), 0);
  EXPECT_EQ(aurora_influx_flush_points(), 0);
  EXPECT_EQ(receive(rx), "aurora_ue,ran_component=du,serving_cell_pci=103,rnti=17921 MAC_DL_mcs=27,MAC_UL_mcs=20 1234000\n");

  aurora_influx_set_serving_cell_pci(-1);
  EXPECT_EQ(aurora_influx_send_row("1235,6"), 0);
  EXPECT_NE(receive(rx).find("aurora_pdcp,ran_component=du PDCP_DL_throughput_mbps=6 1235000"), std::string::npos);

  aurora_influx_close();
  ::close(rx);
}

TEST(aurora_reader_names, quoted_string_values_keep_their_commas)
{
  std::string url;
  int         rx = open_listener(url);
  ASSERT_EQ(aurora_influx_open(url.c_str()), 0);
  EXPECT_EQ(aurora_influx_send_point("aurora_cucp_ue", "pci=103", "state=\"a,b=c\",ue_count=2", 1), 0);
  EXPECT_EQ(aurora_influx_flush_points(), 0);
  EXPECT_EQ(receive(rx), "aurora_cucp_ue,pci=103 CUCP_state=\"a,b=c\",CUCP_ue_count=2 1000\n");
  aurora_influx_close();
  ::close(rx);
}

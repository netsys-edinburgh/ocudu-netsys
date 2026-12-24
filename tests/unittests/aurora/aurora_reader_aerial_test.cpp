// Unit tests of the aurora_reader Aerial L1 scrape: configuration parsing, the Prometheus text parser, the per-scrape
// delta step, the aerial_* CSV columns and their InfluxDB mapping (measurement aurora_aerial, tag cell).

#include "aurora_reader_aerial.h"
#include "aurora_reader_influx.h"
#include <gtest/gtest.h>
#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace {

using cell_list = char[AURORA_AERIAL_MAX_CELLS][AURORA_AERIAL_CELL_LABEL_LEN];

std::vector<std::string> split(const std::string& s, char sep)
{
  std::vector<std::string> out;
  std::string              item;
  std::istringstream       is(s);
  while (std::getline(is, item, sep)) {
    out.push_back(item);
  }
  // getline drops a trailing empty field.
  if (!s.empty() && s.back() == sep) {
    out.emplace_back();
  }
  return out;
}

std::string capture(void (*fn)(FILE*, const void*), const void* arg)
{
  char*  buf = nullptr;
  size_t len = 0;
  FILE*  fp  = open_memstream(&buf, &len);
  fn(fp, arg);
  fclose(fp);
  std::string s(buf, len);
  free(buf);
  return s;
}

struct table_ctx {
  const cell_list*              cells;
  int                           nof_cells;
  const aurora_aerial_values_t* v;
};

// Column name to CSV text of one row. The leading ',' of the writers is dropped.
std::map<std::string, std::string> columns(const cell_list& cells, int nof_cells, const aurora_aerial_values_t* v)
{
  table_ctx   ctx{&cells, nof_cells, v};
  std::string header = capture(
      [](FILE* fp, const void* a) {
        auto* c = static_cast<const table_ctx*>(a);
        aurora_aerial_write_header(fp, *c->cells, c->nof_cells);
      },
      &ctx);
  std::string row = capture(
      [](FILE* fp, const void* a) {
        auto* c = static_cast<const table_ctx*>(a);
        aurora_aerial_write_row(fp, c->v, c->nof_cells);
      },
      &ctx);
  std::vector<std::string> names  = split(header.substr(1), ',');
  std::vector<std::string> values = split(row.substr(1), ',');
  EXPECT_EQ(names.size(), values.size());
  std::map<std::string, std::string> out;
  for (size_t i = 0; i != names.size() && i != values.size(); ++i) {
    out[names[i]] = values[i];
  }
  return out;
}

const char* scrape_1 = "# HELP aerial_cuphy_pdsch_tx_tb_total total\n"
                       "# TYPE aerial_cuphy_pdsch_tx_tb_total counter\n"
                       "aerial_cuphy_pdsch_tx_tb_total{cell=\"1\"} 100\n"
                       "aerial_cuphy_pdsch_tx_tb_bytes_total{cell=\"1\"} 1000000\n"
                       "aerial_cuphycp_pusch_rx_tb_total{cell=\"1\"} 50\n"
                       "aerial_cuphycp_pusch_rx_tb_crc_error_total{cell=\"1\"} 5\n"
                       "aerial_cuphycp_slots_total{cell=\"1\",type=\"DL\"} 2000\n"
                       "aerial_cuphycp_uplane_lost_prb_total{cell=\"1\",channel=\"pusch\"} 7\n"
                       "aerial_cuphy_pdsch_tx_tb_total{cell=\"2\"} 999\n";

const char* scrape_2 = "aerial_cuphy_pdsch_tx_tb_total{cell=\"1\"} 150 1700000000000\n"
                       "aerial_cuphy_pdsch_tx_tb_bytes_total{cell=\"1\"} 1250000\n"
                       "aerial_cuphycp_pusch_rx_tb_total{cell=\"1\"} 70\n"
                       "aerial_cuphycp_pusch_rx_tb_crc_error_total{cell=\"1\"} 7\n"
                       "aerial_cuphycp_slots_total{cell=\"1\",type=\"DL\"} 4000\n"
                       "aerial_cuphycp_uplane_lost_prb_total{cell=\"1\",channel=\"pusch\"} 3\n"
                       "aerial_cuphy_pdsch_tx_tb_total{cell=\"2\"} NaN\n";

} // namespace

TEST(aurora_reader_aerial, cell_list_rejects_underscores_and_empty_entries)
{
  cell_list cells{};
  EXPECT_EQ(aurora_aerial_parse_cells("1,2", cells, AURORA_AERIAL_MAX_CELLS), 2);
  EXPECT_STREQ(cells[1], "2");
  // Cell labels must not contain '_': InfluxDB splits aerial_c<L>_<field> at the first one.
  EXPECT_EQ(aurora_aerial_parse_cells("a_b", cells, AURORA_AERIAL_MAX_CELLS), -1);
  EXPECT_EQ(aurora_aerial_parse_cells("1,,2", cells, AURORA_AERIAL_MAX_CELLS), -1);
  EXPECT_EQ(aurora_aerial_parse_cells("", cells, AURORA_AERIAL_MAX_CELLS), -1);
}

TEST(aurora_reader_aerial, url_defaults_to_port_80_and_metrics_path)
{
  char host[64], port[16], path[64];
  ASSERT_EQ(aurora_aerial_parse_url("http://127.0.0.1", host, sizeof(host), port, sizeof(port), path, sizeof(path)), 0);
  EXPECT_STREQ(host, "127.0.0.1");
  EXPECT_STREQ(port, "80");
  EXPECT_STREQ(path, "/metrics");
  ASSERT_EQ(
      aurora_aerial_parse_url("http://l1:8081/metrics", host, sizeof(host), port, sizeof(port), path, sizeof(path)), 0);
  EXPECT_STREQ(port, "8081");
  EXPECT_EQ(aurora_aerial_parse_url("https://l1:8081/", host, sizeof(host), port, sizeof(port), path, sizeof(path)),
            -1);
}

TEST(aurora_reader_aerial, counters_become_per_scrape_deltas_of_the_selected_cells)
{
  cell_list cells{};
  ASSERT_EQ(aurora_aerial_parse_cells("1", cells, AURORA_AERIAL_MAX_CELLS), 1);

  static aurora_aerial_raw_t raw1, raw2;
  EXPECT_GT(aurora_aerial_parse(scrape_1, strlen(scrape_1), cells, 1, &raw1), 0);
  EXPECT_GT(aurora_aerial_parse(scrape_2, strlen(scrape_2), cells, 1, &raw2), 0);

  // First scrape: no previous one, so counters stay empty.
  static aurora_aerial_values_t v;
  aurora_aerial_compute(nullptr, &raw1, 0, 2.5, 1, -1.0, &v);
  auto first = columns(cells, 1, &v);
  EXPECT_EQ(first["aerial_scrape_ok"], "1");
  EXPECT_EQ(first["aerial_c1_pdsch_tb"], "");

  // Second scrape, 1000 ms later.
  aurora_aerial_compute(&raw1, &raw2, 1000, 2.5, 1, -1.0, &v);
  auto col = columns(cells, 1, &v);
  EXPECT_EQ(col["aerial_c1_pdsch_tb"], "50");
  EXPECT_EQ(col["aerial_c1_pdsch_tb_bytes"], "250000");
  EXPECT_EQ(col["aerial_c1_dl_mbps"], "2");
  EXPECT_EQ(col["aerial_c1_pusch_tb"], "20");
  EXPECT_EQ(col["aerial_c1_pusch_tb_crc_err"], "2");
  EXPECT_EQ(col["aerial_c1_pusch_bler"], "0.100");
  EXPECT_EQ(col["aerial_c1_dl_slots"], "2000");
  // A counter that went back (L1 restart) is left empty, not negative.
  EXPECT_EQ(col["aerial_c1_pusch_lost_prbs"], "");
  // Cell 2 was not selected: no column.
  EXPECT_EQ(col.count("aerial_c2_pdsch_tb"), 0U);
}

TEST(aurora_reader_aerial, header_and_row_have_the_same_column_count_and_no_node_column_starts_with_c)
{
  cell_list cells{};
  ASSERT_EQ(aurora_aerial_parse_cells("1,2,3", cells, AURORA_AERIAL_MAX_CELLS), 3);
  auto col = columns(cells, 3, nullptr);
  EXPECT_EQ(col.size(), size_t(AURORA_AERIAL_NODE_COLS + 3 * AURORA_AERIAL_CELL_COLS));
  for (const auto& kv : col) {
    EXPECT_EQ(kv.second, "") << kv.first;
    ASSERT_EQ(kv.first.rfind("aerial_", 0), 0U) << kv.first;
    bool per_cell = kv.first.rfind("aerial_c1_", 0) == 0 || kv.first.rfind("aerial_c2_", 0) == 0 ||
                    kv.first.rfind("aerial_c3_", 0) == 0;
    if (!per_cell) {
      EXPECT_NE(kv.first[7], 'c') << "node column read as a cell column by InfluxDB: " << kv.first;
    }
  }
}

TEST(aurora_reader_aerial, influx_maps_cell_columns_to_aurora_aerial_with_cell_tag)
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
  ASSERT_EQ(aurora_influx_set_header("timestamp_us,aerial_scrape_ok,aerial_c1_pdsch_tb,aerial_c12_dl_mbps",
                                     nullptr,
                                     nullptr,
                                     0),
            0);
  EXPECT_EQ(aurora_influx_send_row("1234,1,50,2.5"), 0);

  char    buf[4096];
  ssize_t len = ::recv(rx, buf, sizeof(buf), 0);
  ASSERT_GT(len, 0);
  std::string text(buf, size_t(len));
  EXPECT_NE(text.find("aurora_aerial PHY_scrape_ok=1 "), std::string::npos) << text;
  EXPECT_NE(text.find("aurora_aerial,cell=1 PHY_DL_pdsch_tb=50 "), std::string::npos) << text;
  EXPECT_NE(text.find("aurora_aerial,cell=12 PHY_DL_throughput_mbps=2.5 "), std::string::npos) << text;

  aurora_influx_close();
  ::close(rx);
}

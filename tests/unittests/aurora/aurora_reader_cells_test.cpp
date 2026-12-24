// Unit tests of the aurora_reader per-cell (DU) and per-DU (CU) points (aurora_du_cell, aurora_cu_du).

#include "aurora_reader_cells.h"
#include <gtest/gtest.h>
#include <cstring>
#include <memory>
#include <string>

namespace {

std::unique_ptr<aurora_metrics> make_metrics()
{
  auto m = std::make_unique<aurora_metrics>();
  std::memset(m.get(), 0, sizeof(aurora_metrics));
  m->ext.version = AURORA_EXT_VERSION;
  m->ext.size    = sizeof(aurora_metrics_ext);
  for (uint32_t& p : m->ext.ue_pci) {
    p = AURORA_UE_PCI_UNKNOWN;
  }
  return m;
}

bool has(const char* fields, const std::string& kv)
{
  std::string f = std::string(",") + fields + ",";
  return f.find("," + kv + ",") != std::string::npos;
}

} // namespace

TEST(aurora_reader_cells, du_cells_and_ue_pci)
{
  auto m                   = make_metrics();
  m->ext.du_cell_count     = 2;
  m->ext.du_cell[0]        = aurora_du_cell_t{};
  m->ext.du_cell[0].pci    = 103;
  m->ext.du_cell[0].valid  = 1;
  m->ext.du_cell[0].dl_tbs_bytes = 125000; // 10 Mbps over 100 ms
  m->ext.du_cell[0].nof_ues      = 1;
  m->ext.du_cell[1].pci          = 104;
  m->ext.du_cell[1].valid        = 1;
  m->ext.ue_pci[3]               = 104;

  aurora_cells_t c;
  aurora_cells_collect(m.get(), &c);
  ASSERT_TRUE(c.present);
  EXPECT_EQ(c.nof_du_cells, 2U);
  EXPECT_EQ(aurora_cells_du_serving_pci(&c), -1); // two cells
  EXPECT_EQ(aurora_cells_ue_pci(&c, 3), 104);
  EXPECT_EQ(aurora_cells_ue_pci(&c, 4), -1);

  char tags[64], fields[2048];
  ASSERT_EQ(aurora_cells_format_du_cell(&c, 0, 100, tags, sizeof(tags), fields, sizeof(fields)), 0);
  EXPECT_STREQ(tags, "pci=103");
  EXPECT_TRUE(has(fields, "dl_mbps=10.0000")) << fields;
  EXPECT_TRUE(has(fields, "nof_ues=1")) << fields;
  EXPECT_EQ(aurora_cells_format_du_cell(&c, 2, 100, tags, sizeof(tags), fields, sizeof(fields)), -1);

  m->ext.du_cell_count = 1;
  aurora_cells_collect(m.get(), &c);
  EXPECT_EQ(aurora_cells_du_serving_pci(&c), 103);
}

TEST(aurora_reader_cells, cu_dus_join_f1c_cells_ues_and_cu_up_traffic)
{
  auto m                = make_metrics();
  m->ext.f1c_du_count   = 1;
  m->ext.f1c_du[0].gnb_du_id = 11;
  m->ext.f1c_du[0].valid     = 1;
  m->ext.f1c_du[0].links_up  = 1;
  m->ext.f1c_du[0].dl_msgs   = 4;
  m->ext.cucp_cell_count     = 3;
  m->ext.cucp_cell[0]        = {11, 1, 1, 103, 1};
  m->ext.cucp_cell[1]        = {22, 2, 1, 201, 1};
  m->ext.cucp_cell[2]        = {22, 3, 1, 202, 1};
  m->ext.cucp_ue_count       = 2;
  m->ext.cucp_ue[0].valid          = 1;
  m->ext.cucp_ue[0].cu_cp_ue_index = 5;
  m->ext.cucp_ue[0].gnb_du_id      = 11;
  m->ext.cucp_ue[1].valid          = 1;
  m->ext.cucp_ue[1].cu_cp_ue_index = 6;
  m->ext.cucp_ue[1].gnb_du_id      = 22;
  m->ext.cu_up_ue_cucp_index[0]    = 6; // CU-UP slot 0 -> CU-CP UE 5 (DU 11)
  m->ext.cu_up_ue_cucp_index[1]    = 7; // CU-UP slot 1 -> CU-CP UE 6 (DU 22)
  m->ext.cu_up_ue_cucp_index[2]    = 9; // no such CU-CP UE
  m->pdcp_rb_stats[0][4].rnti        = 1;
  m->pdcp_rb_stats[0][4].txsdu_bytes = 250000; // 20 Mbps
  m->pdcp_rb_stats[0][4].rxsdu_bytes = 12500;
  m->gtp_tunnel_stats[0][0].rnti     = 1;
  m->gtp_tunnel_stats[0][0].rx_bytes = 250000;
  m->gtp_tunnel_stats[0][0].tx_bytes = 12500;
  m->pdcp_rb_stats[1][4].rnti        = 2;
  m->pdcp_rb_stats[1][4].txsdu_bytes = 1000;
  m->pdcp_rb_stats[2][4].rnti        = 3;
  m->pdcp_rb_stats[2][4].txsdu_bytes = 99999;

  aurora_cells_t c;
  aurora_cells_collect(m.get(), &c);
  ASSERT_EQ(c.nof_cu_dus, 2U);
  const aurora_cu_du_t& d11 = c.cu_du[0];
  EXPECT_EQ(d11.gnb_du_id, 11U);
  EXPECT_TRUE(d11.has_f1c);
  EXPECT_EQ(d11.pci, 103);
  EXPECT_EQ(d11.nof_ues, 1U);
  EXPECT_EQ(d11.nof_cu_up_ues, 1U);
  EXPECT_EQ(d11.pdcp_dl_bytes, 250000U);
  EXPECT_EQ(d11.gtp_ul_bytes, 12500U);
  const aurora_cu_du_t& d22 = c.cu_du[1];
  EXPECT_EQ(d22.gnb_du_id, 22U);
  EXPECT_FALSE(d22.has_f1c);
  EXPECT_EQ(d22.pci, -1); // two cells
  EXPECT_EQ(d22.pdcp_dl_bytes, 1000U);

  char tags[64], fields[2048];
  ASSERT_EQ(aurora_cells_format_cu_du(&c, 0, 100, tags, sizeof(tags), fields, sizeof(fields)), 0);
  EXPECT_STREQ(tags, "gnb_du_id=11,pci=103");
  EXPECT_TRUE(has(fields, "pdcp_dl_mbps=20.0000")) << fields;
  EXPECT_TRUE(has(fields, "gtp_dl_mbps=20.0000")) << fields;
  EXPECT_TRUE(has(fields, "f1c_dl_msgs=4")) << fields;
  EXPECT_TRUE(has(fields, "cucp_ues=1")) << fields;
  ASSERT_EQ(aurora_cells_format_cu_du(&c, 1, 100, tags, sizeof(tags), fields, sizeof(fields)), 0);
  EXPECT_STREQ(tags, "gnb_du_id=22");
  EXPECT_EQ(std::string(fields).find("f1c_"), std::string::npos);
}

TEST(aurora_reader_cells, older_producer_has_no_cells)
{
  auto m         = make_metrics();
  m->ext.version = 9;
  aurora_cells_t c;
  aurora_cells_collect(m.get(), &c);
  EXPECT_FALSE(c.present);
  EXPECT_EQ(aurora_cells_du_serving_pci(&c), -1);
  EXPECT_EQ(aurora_cells_ue_pci(&c, 0), -1);
}

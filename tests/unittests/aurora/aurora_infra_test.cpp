// Unit tests of the infra sidecar host collectors: hwmon power/temperature/fan sensors, RAPL energy-to-power with
// counter wrap, host NIC filtering of /proc/1/net/dev, and the ethtool counter mapping (mocked SIOCETHTOOL).

extern "C" {
#include "aurora_infra.h"
}
#include <gtest/gtest.h>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <linux/ethtool.h>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

class fake_host : public ::testing::Test
{
protected:
  void SetUp() override
  {
    char tmpl[] = "/tmp/aurora_infra_test_XXXXXX";
    ASSERT_NE(::mkdtemp(tmpl), nullptr);
    root = tmpl;
    cfg  = aurora_infra_default_config();
    std::snprintf(cfg.host_proc_prefix, sizeof(cfg.host_proc_prefix), "%s", root.c_str());
    std::snprintf(cfg.host_sys_prefix, sizeof(cfg.host_sys_prefix), "%s", root.c_str());
  }

  void TearDown() override
  {
    aurora_infra_ethtool_shutdown();
    fs::remove_all(root);
  }

  void put(const std::string& rel, const std::string& content)
  {
    fs::path p = fs::path(root) / rel;
    fs::create_directories(p.parent_path());
    std::ofstream(p) << content << "\n";
  }

  std::string           root;
  aurora_infra_config_t cfg{};
};

} // namespace

TEST_F(fake_host, hwmon_power_meter_labels_module_power_and_sensors)
{
  put("sys/class/hwmon/hwmon0/name", "power_meter");
  put("sys/class/hwmon/hwmon0/power1_average", "150000000");
  put("sys/class/hwmon/hwmon0/device/power1_oem_info", "Module Power Socket 0");
  put("sys/class/hwmon/hwmon0/power2_average", "50000000");
  put("sys/class/hwmon/hwmon0/device/power2_oem_info", "Grace Power Socket 0");
  put("sys/class/hwmon/hwmon1/name", "mlx5");
  put("sys/class/hwmon/hwmon1/temp1_input", "45000");
  put("sys/class/hwmon/hwmon1/temp1_label", "asic");
  put("sys/class/hwmon/hwmon1/temp1_crit", "105000");
  put("sys/class/hwmon/hwmon1/temp2_input", "52000");
  put("sys/class/hwmon/hwmon1/fan1_input", "1200");
  // RAPL is ignored when hwmon has a power meter.
  put("sys/class/powercap/intel-rapl:0/energy_uj", "1000");

  EXPECT_EQ(aurora_infra_power_init(&cfg), 5);
  aurora_host_power_t pwr{};
  aurora_host_hwmon_t hw{};
  aurora_infra_power_collect(1000000, &pwr, &hw);

  EXPECT_EQ(pwr.source, uint32_t(AURORA_HOST_POWER_SRC_HWMON));
  ASSERT_EQ(pwr.num, 2U);
  EXPECT_STREQ(pwr.s[0].label, "Module Power Socket 0");
  EXPECT_EQ(pwr.s[0].power_mw, 150000U);
  EXPECT_EQ(pwr.s[1].power_mw, 50000U);
  // Node power is the module power only: the Grace socket is part of the module.
  EXPECT_EQ(pwr.node_power_mw, 150000U);

  ASSERT_EQ(hw.num_temps, 2U);
  EXPECT_STREQ(hw.temps[0].label, "asic");
  EXPECT_EQ(hw.temps[0].milli_c, 45000);
  EXPECT_EQ(hw.temps[0].crit_milli_c, 105000);
  EXPECT_STREQ(hw.temps[1].label, "mlx5 temp2");
  EXPECT_EQ(hw.temps[1].crit_milli_c, 0);
  EXPECT_EQ(hw.max_temp_mc, 52000);
  ASSERT_EQ(hw.num_fans, 1U);
  EXPECT_EQ(hw.fans[0].rpm, 1200U);
}

TEST_F(fake_host, hwmon_without_module_label_sums_every_sensor)
{
  put("sys/class/hwmon/hwmon0/name", "acpi_pm");
  put("sys/class/hwmon/hwmon0/power1_input", "20000000");
  put("sys/class/hwmon/hwmon0/power2_input", "30000000");
  put("sys/class/hwmon/hwmon0/power2_label", "psu2");

  EXPECT_EQ(aurora_infra_power_init(&cfg), 2);
  aurora_host_power_t pwr{};
  aurora_host_hwmon_t hw{};
  aurora_infra_power_collect(1000000, &pwr, &hw);
  EXPECT_STREQ(pwr.s[0].label, "acpi_pm power1");
  EXPECT_STREQ(pwr.s[1].label, "psu2");
  EXPECT_EQ(pwr.node_power_mw, 50000U);
  EXPECT_EQ(hw.num_temps, 0U);
  EXPECT_EQ(hw.max_temp_mc, 0);
}

TEST_F(fake_host, rapl_packages_power_from_energy_delta_with_wrap)
{
  put("sys/class/powercap/intel-rapl:0/name", "package-0");
  put("sys/class/powercap/intel-rapl:0/max_energy_range_uj", "262143328850");
  put("sys/class/powercap/intel-rapl:0/energy_uj", "262143000000");
  // Sub-zones are not packages.
  put("sys/class/powercap/intel-rapl:0:0/energy_uj", "5");
  put("sys/class/powercap/intel-rapl:1/name", "package-1");
  put("sys/class/powercap/intel-rapl:1/max_energy_range_uj", "262143328850");
  put("sys/class/powercap/intel-rapl:1/energy_uj", "1000000");

  EXPECT_EQ(aurora_infra_power_init(&cfg), 2);
  aurora_host_power_t pwr{};
  aurora_host_hwmon_t hw{};
  aurora_infra_power_collect(10000000, &pwr, &hw);
  EXPECT_EQ(pwr.source, uint32_t(AURORA_HOST_POWER_SRC_RAPL));
  ASSERT_EQ(pwr.num, 2U);
  EXPECT_STREQ(pwr.s[0].label, "package-0");
  // One sample: no power yet.
  EXPECT_EQ(pwr.s[0].valid, 0);
  EXPECT_EQ(pwr.node_power_mw, 0U);

  // Package 0 wraps: 328850 uJ to the end of the range plus 50000000 uJ, over 1 s.
  put("sys/class/powercap/intel-rapl:0/energy_uj", "50000000");
  put("sys/class/powercap/intel-rapl:1/energy_uj", "31000000");
  aurora_infra_power_collect(11000000, &pwr, &hw);
  EXPECT_EQ(pwr.s[0].valid, 1);
  EXPECT_EQ(pwr.s[0].power_mw, 50328U);
  EXPECT_EQ(pwr.s[1].power_mw, 30000U);
  EXPECT_EQ(pwr.node_power_mw, 80328U);
}

TEST_F(fake_host, host_net_reads_init_netns_and_skips_container_ifaces_and_vfs)
{
  put("proc/1/net/dev",
      "Inter-|   Receive                                                |  Transmit\n"
      " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier "
      "compressed\n"
      "    lo: 100 1 0 0 0 0 0 0 100 1 0 0 0 0 0 0\n"
      "  eth0: 1000 10 1 2 0 0 0 0 2000 20 3 4 0 0 0 0\n"
      "vethab12: 5 1 0 0 0 0 0 0 5 1 0 0 0 0 0 0\n"
      "enp1s0f0v3: 7 1 0 0 0 0 0 0 7 1 0 0 0 0 0 0\n"
      "enp1s0f0: 9000 90 0 5 0 0 0 0 8000 80 0 6 0 0 0 0");
  // The pod's own namespace, which must not be read.
  put("proc/net/dev", "h\nh\n  podeth0: 1 1 0 0 0 0 0 0 1 1 0 0 0 0 0 0");
  put("sys/class/net/enp1s0f0v3/device/physfn/x", "");
  put("sys/class/net/enp1s0f0/carrier_changes", "4");

  aurora_host_net_t net{};
  ASSERT_EQ(aurora_infra_procfs_collect_host_net(&cfg, &net), 0);
  ASSERT_EQ(net.num_nics, 2U);
  EXPECT_STREQ(net.nics[0].name, "eth0");
  EXPECT_EQ(net.nics[0].rx_packets, 10U);
  EXPECT_EQ(net.nics[0].tx_drops, 4U);
  EXPECT_STREQ(net.nics[1].name, "enp1s0f0");
  EXPECT_EQ(net.nics[1].rx_drops, 5U);
  EXPECT_EQ(net.nics[1].tx_bytes, 8000U);
  EXPECT_EQ(net.nics[1].carrier_changes, 4U);

  // "-" disables the name filter; VFs stay skipped.
  std::snprintf(cfg.nic_filter, sizeof(cfg.nic_filter), "-");
  ASSERT_EQ(aurora_infra_procfs_collect_host_net(&cfg, &net), 0);
  ASSERT_EQ(net.num_nics, 3U);
  EXPECT_STREQ(net.nics[1].name, "vethab12");
}

namespace {

// Fake driver: one NIC "fh0" exposing a fixed string set and a mutable stats array.
struct fake_driver {
  std::vector<std::string> names;
  std::vector<uint64_t>    stats;
  int                      gstats_calls = 0;
};
fake_driver drv;

int fake_ioctl(int /*fd*/, const char* ifname, void* cmd)
{
  if (std::strcmp(ifname, "fh0") != 0) {
    return -1;
  }
  uint32_t op;
  std::memcpy(&op, cmd, sizeof(op));
  switch (op) {
    case ETHTOOL_GSSET_INFO: {
      auto* s = static_cast<ethtool_sset_info*>(cmd);
      s->data[0] = uint32_t(drv.names.size());
      return 0;
    }
    case ETHTOOL_GSTRINGS: {
      auto* s = static_cast<ethtool_gstrings*>(cmd);
      for (size_t i = 0; i != drv.names.size() && i < s->len; ++i) {
        std::strncpy(reinterpret_cast<char*>(s->data) + i * ETH_GSTRING_LEN, drv.names[i].c_str(), ETH_GSTRING_LEN);
      }
      return 0;
    }
    case ETHTOOL_GSTATS: {
      auto* s = static_cast<ethtool_stats*>(cmd);
      for (size_t i = 0; i != drv.stats.size() && i < s->n_stats; ++i) {
        s->data[i] = drv.stats[i];
      }
      ++drv.gstats_calls;
      return 0;
    }
    default:
      return -1;
  }
}

} // namespace

TEST_F(fake_host, ethtool_maps_mlx5_and_ice_names_resolves_bdf_and_polls)
{
  drv.names = {"rx_packets", "rx_bytes_phy", "rx_discards_phy", "rx_crc_errors.nic", "link_down_events_phy",
               "rx_out_of_buffer", "tx_pause_ctrl_phy"};
  drv.stats = {11, 1000, 3, 7, 1, 9, 2};
  drv.gstats_calls = 0;
  put("sys/bus/pci/devices/0000:01:00.0/net/fh0/ifindex", "5");
  std::snprintf(cfg.ethtool_nics, sizeof(cfg.ethtool_nics), "0000:01:00.0, bad0");

  ASSERT_EQ(aurora_infra_ethtool_init(&cfg, fake_ioctl), 2);
  aurora_host_ethtool_t eth{};
  aurora_infra_ethtool_collect(&eth);
  ASSERT_EQ(eth.num, 2U);
  const aurora_host_ethtool_nic_t& n = eth.nics[0];
  EXPECT_STREQ(n.name, "fh0");
  EXPECT_EQ(n.valid, 1);
  EXPECT_EQ(n.rx_pkts, 11U);
  EXPECT_EQ(n.rx_bytes, 1000U);
  EXPECT_EQ(n.rx_discards, 3U);
  // ice alias used when the mlx5 name is absent.
  EXPECT_EQ(n.rx_crc_err, 7U);
  EXPECT_EQ(n.link_down_events, 1U);
  EXPECT_EQ(n.rx_out_of_buffer, 9U);
  EXPECT_EQ(n.tx_pause, 2U);
  EXPECT_EQ(n.tx_bytes, 0U);
  EXPECT_EQ(n.fec_corrected_bits, 0U);
  // The unknown NIC keeps its slot, invalid.
  EXPECT_STREQ(eth.nics[1].name, "bad0");
  EXPECT_EQ(eth.nics[1].valid, 0);

  drv.stats[1] = 5000;
  aurora_infra_ethtool_collect(&eth);
  EXPECT_EQ(eth.nics[0].rx_bytes, 5000U);
  EXPECT_EQ(drv.gstats_calls, 2);
}

TEST_F(fake_host, ethtool_is_off_without_nics)
{
  cfg.ethtool_nics[0] = '\0';
  EXPECT_EQ(aurora_infra_ethtool_init(&cfg, fake_ioctl), 0);
  aurora_host_ethtool_t eth{};
  aurora_infra_ethtool_collect(&eth);
  EXPECT_EQ(eth.num, 0U);
}

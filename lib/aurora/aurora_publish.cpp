// AURORA publisher: once per collection interval, drain the private accumulators into the shared-memory
// `aurora_metrics` and recompute the derived aggregates (OAI aurora_reset_thread() +
// aurora_recompute_ue_aggregates() + aurora_update_mac_ue_all_stats()).
//
// Semantics difference vs OAI: OAI producers wrote the shared segment live and a separate timer zeroed it, so values
// were partial intervals (and several fields raced the ~1 Hz dump_mac_stats() producer, see the comments in OAI
// aurora.c). Here every field is written once per interval with the totals of the interval that just ended, and
// `timestamp_us` is written last. As in OAI there is no lock: a reader sampling while the publisher runs (a few
// microseconds per interval) can see a mix of two consecutive intervals; readers should poll right after
// `timestamp_us` changes.

#include "aurora_state.h"
#include "anomaly/anomaly_module.h"
#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <algorithm>
#include <cmath>
#include <ctime>
#include <sys/resource.h>

using namespace ocudu;
using namespace aurora;
using namespace aurora::detail;

uint64_t detail::monotonic_ns()
{
  timespec ts{};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000000000ULL + uint64_t(ts.tv_nsec);
}

namespace {

constexpr int   mcs_hist_shift = 2;
constexpr int   prb_hist_shift = 5;
constexpr float no_samples     = 0.0F;

uint64_t& flow_size(aurora_metrics& m, flow f)
{
  switch (f) {
    case flow::bhtx_in:
      return m.bhtx_in_size;
    case flow::bhtx_out:
      return m.bhtx_out_size;
    case flow::bhrx_in:
      return m.bhrx_in_size;
    case flow::bhrx_out:
      return m.bhrx_out_size;
    case flow::mhtx_in:
      return m.mhtx_in_size;
    case flow::mhtx_out:
      return m.mhtx_out_size;
    case flow::mhrx_in:
      return m.mhrx_in_size;
    case flow::mhrx_out:
      return m.mhrx_out_size;
    case flow::f1u_rlc:
      return m.f1u_rlc_size;
    case flow::rlc_f1:
      return m.rlc_f1_size;
    case flow::rlc_mac:
      return m.rlc_mac_size;
    case flow::mac_rlc:
      return m.mac_rlc_size;
    default:
      return m.mac_dl_bo;
  }
}

aurora_hist_t& flow_hist(aurora_metrics& m, flow f)
{
  aurora_hist_t* h[] = {&m.hist_bhtx_in,
                        &m.hist_bhtx_out,
                        &m.hist_bhrx_in,
                        &m.hist_bhrx_out,
                        &m.hist_mhtx_in,
                        &m.hist_mhtx_out,
                        &m.hist_mhrx_in,
                        &m.hist_mhrx_out,
                        &m.hist_f1u_rlc,
                        &m.hist_rlc_f1,
                        &m.hist_rlc_mac,
                        &m.hist_mac_rlc,
                        &m.hist_mac_dl_bo};
  return *h[static_cast<unsigned>(f)];
}

void publish_flows(aurora_metrics& m, global_state& st)
{
  for (unsigned i = 0; i != static_cast<unsigned>(flow::nof_flows); ++i) {
    auto f            = static_cast<flow>(i);
    flow_size(m, f)   = take(st.flows[i].bytes);
    st.flows[i].hist.drain(flow_hist(m, f));
  }
}

void publish_harq_crc(aurora_metrics& m, global_state& st)
{
  m.dl_harq_ack       = take(st.dl_harq_ack);
  m.dl_harq_nack      = take(st.dl_harq_nack);
  m.dl_harq_total     = m.dl_harq_ack + m.dl_harq_nack;
  m.dl_harq_loss_rate = m.dl_harq_total != 0 ? double(m.dl_harq_nack) / double(m.dl_harq_total) : 0.0;
  m.dl_harq_max_cons  = take(st.dl_harq_max_cons);

  uint64_t ok        = take(st.ul_crc_ok);
  m.ul_crc_loss      = take(st.ul_crc_ko);
  m.ul_crc_total     = ok + m.ul_crc_loss;
  m.ul_crc_loss_rate = m.ul_crc_total != 0 ? double(m.ul_crc_loss) / double(m.ul_crc_total) : 0.0;
}

/// Drains a per-grant stat; returns (count, sum, min, max) with OAI "no sample" sentinels for min.
struct drained_stat {
  uint32_t count;
  uint64_t sum;
  uint32_t min_val;
  uint32_t max_val;
  float    avg() const { return count != 0 ? float(double(sum) / count) : no_samples; }
};

drained_stat drain(stat_acc& s)
{
  drained_stat d{};
  d.count   = take(s.count);
  d.sum     = take(s.sum);
  d.min_val = take(s.min_val, u32_max);
  d.max_val = take(s.max_val);
  return d;
}

void publish_fapi(aurora_metrics& m, global_state& st)
{
  drained_stat dmcs = drain(st.pdsch_mcs), dprb = drain(st.pdsch_prb), dtbs = drain(st.pdsch_tbs);
  drained_stat umcs = drain(st.pusch_mcs), uprb = drain(st.pusch_prb), utbs = drain(st.pusch_tbs);

  m.fapi_dl_total_pdsch_count = dtbs.count;
  m.fapi_dl_total_pdsch_size  = dtbs.sum;
  m.fapi_dl_avg_pdsch         = dtbs.avg();
  // OAI reset values when no PDU was scheduled: min = type max, max = 0, avg = 0.
  m.dl_fapi_mcs_min = dmcs.count != 0 ? uint8_t(dmcs.min_val) : 0xff;
  m.dl_fapi_mcs_max = uint8_t(dmcs.max_val);
  m.dl_fapi_mcs_avg = dmcs.avg();
  m.dl_fapi_prb_min = dprb.count != 0 ? dprb.min_val : u32_max;
  m.dl_fapi_prb_max = dprb.max_val;
  m.dl_fapi_prb_avg = dprb.avg();
  m.dl_fapi_tbs_min = dtbs.count != 0 ? dtbs.min_val : u32_max;
  m.dl_fapi_tbs_max = dtbs.max_val;
  m.dl_fapi_tbs_avg = m.fapi_dl_avg_pdsch;

  m.fapi_ul_total_pusch_count = utbs.count;
  m.fapi_ul_total_pusch_size  = utbs.sum;
  m.fapi_ul_avg_pusch         = utbs.avg();
  m.ul_fapi_mcs_min           = umcs.count != 0 ? uint8_t(umcs.min_val) : 0xff;
  m.ul_fapi_mcs_max           = uint8_t(umcs.max_val);
  m.ul_fapi_mcs_avg           = umcs.avg();
  m.ul_fapi_prb_min           = uprb.count != 0 ? uprb.min_val : u32_max;
  m.ul_fapi_prb_max           = uprb.max_val;
  m.ul_fapi_prb_avg           = uprb.avg();
  m.ul_fapi_tbs_min           = utbs.count != 0 ? utbs.min_val : u32_max;
  m.ul_fapi_tbs_max           = utbs.max_val;
  m.ul_fapi_tbs_avg           = m.fapi_ul_avg_pusch;

  st.hist_dl_mcs.drain(m.hist_dl_fapi_mcs);
  st.hist_dl_prb.drain(m.hist_dl_fapi_prb);
  st.hist_ul_mcs.drain(m.hist_ul_fapi_mcs);
  st.hist_ul_prb.drain(m.hist_ul_fapi_prb);
}

/// Totals gathered while filling the per-UE MAC table, consumed by the aggregate/KPM/RC step.
struct ue_totals {
  unsigned active_ues = 0;
  float    sinr_min = 1e38F, sinr_max = -1e38F, sinr_sum = 0;
  uint32_t csi_min = 255, csi_max = 0;
  float    csi_sum = 0;
  uint32_t ri_min = 255, ri_max = 0;
  float    ri_sum = 0;
  int32_t  ta_min = INT32_MAX, ta_max = INT32_MIN;
  float    ta_sum = 0;
  int32_t  srs_ta_min = INT32_MAX, srs_ta_max = INT32_MIN;
  float    srs_ta_sum = 0;
  int32_t  pucch_ta_min = INT32_MAX, pucch_ta_max = INT32_MIN;
  float    pucch_ta_sum = 0;
  uint32_t bsr_min = u32_max, bsr_max = 0;
  float    bsr_sum   = 0;
  double   rsrp_sum  = 0;
  uint64_t dl_prbs   = 0, ul_prbs = 0;
  uint64_t dl_tbs    = 0, ul_tbs = 0;
  uint64_t ul_dtx    = 0, ul_harq = 0;
  uint32_t fapi_ues  = 0;
  // UL L1 measurements pooled over every report of every UE (milli-dB).
  struct db_pool {
    uint64_t n = 0;
    int64_t  sum_mdb = 0;
    int32_t  min_mdb = INT32_MAX, max_mdb = INT32_MIN;
  };
  db_pool              pusch_rsrp, pusch_rssi, pucch_rsrp, pucch_rssi;
  aurora_invalid_uci_t invalid_uci{};
  // Scheduler delays pooled over every sample of every UE (us).
  struct delay_pool {
    uint64_t n = 0, sum_us = 0;
    uint32_t max_us = 0;
  };
  std::array<delay_pool, AURORA_SCHED_DELAY_KINDS> sched_delay;
};

static_assert(static_cast<unsigned>(sched_delay::nof_kinds) == AURORA_SCHED_DELAY_KINDS, "sched delay kinds differ");
static_assert(sched_lat_hist_bins == AURORA_SCHED_LAT_BINS, "sched latency histogram bins differ");
static_assert(sched_lat_hist_bin_width.count() == AURORA_SCHED_LAT_BIN_US, "sched latency histogram bin width differs");

/// Moves one interval of the per-UE scheduler delays into `o` (ms) and adds them to the cell pool.
void publish_sched_delays(aurora_sched_ue_stats_t& o, mac_ue_acc& u, ue_totals& t)
{
  for (unsigned k = 0; k != AURORA_SCHED_DELAY_KINDS; ++k) {
    stat_acc& a   = u.sched_delay_us[k];
    uint32_t  mx  = take(a.max_val);
    take(a.min_val, u32_max);
    uint64_t  sum = take(a.sum);
    uint32_t  n   = take(a.count);
    o.delay[k]    = aurora_delay_t{};
    if (n == 0) {
      continue;
    }
    o.delay[k].nof    = n;
    o.delay[k].avg_ms = float(double(sum) / n / 1000.0);
    o.delay[k].max_ms = float(mx) / 1000.0F;
    t.sched_delay[k].n += n;
    t.sched_delay[k].sum_us += sum;
    t.sched_delay[k].max_us = std::max(t.sched_delay[k].max_us, mx);
  }
}

void publish_sched_cell(aurora_metrics_ext& x, global_state& st, const ue_totals& t)
{
  for (unsigned k = 0; k != AURORA_SCHED_DELAY_KINDS; ++k) {
    const ue_totals::delay_pool& p = t.sched_delay[k];
    x.sched_delay[k]               = aurora_delay_t{};
    if (p.n != 0) {
      x.sched_delay[k].nof    = uint32_t(std::min<uint64_t>(p.n, u32_max));
      x.sched_delay[k].avg_ms = float(double(p.sum_us) / double(p.n) / 1000.0);
      x.sched_delay[k].max_ms = float(p.max_us) / 1000.0F;
    }
  }
  for (unsigned i = 0; i != AURORA_SCHED_LAT_BINS; ++i) {
    x.sched_latency_hist[i] = take(st.sched_lat_hist[i]);
  }
  x.sched_failed.dl_pdcch        = take(st.failed_dl_pdcch);
  x.sched_failed.ul_pdcch        = take(st.failed_ul_pdcch);
  x.sched_failed.common_dl_pdcch = take(st.failed_common_dl_pdcch);
  x.sched_failed.common_ul_pdcch = take(st.failed_common_ul_pdcch);
  x.sched_failed.uci             = take(st.failed_uci);
  x.sched_failed.fallback_uci    = take(st.failed_fallback_uci);
  x.sched_ue_reconf              = take(st.ue_reconf);
  x.sched_err_ind.total          = take(st.fapi_err_total);
  for (unsigned i = 0; i != AURORA_FAPI_ERR_CODES; ++i) {
    x.sched_err_ind.by_code[i] = take(st.fapi_err_code[i]);
  }
  for (unsigned i = 0; i != AURORA_FAPI_ERR_MSGS; ++i) {
    x.sched_err_ind.by_msg[i] = take(st.fapi_err_msg[i]);
  }
}

/// Moves one interval of a ns latency accumulator into `out` (us).
aurora_lat_t drain_lat(stat_acc& a)
{
  aurora_lat_t out{};
  uint32_t     mx  = take(a.max_val);
  uint32_t     mn  = take(a.min_val, u32_max);
  uint64_t     sum = take(a.sum);
  uint32_t     n   = take(a.count);
  if (n == 0) {
    return out;
  }
  out.nof    = n;
  out.avg_us = float(double(sum) / n / 1000.0);
  // A hook racing with the drain can leave min unset for a counted sample; fall back to the mean.
  out.min_us = mn != u32_max ? float(mn) / 1000.0F : out.avg_us;
  out.max_us = float(mx) / 1000.0F;
  return out;
}

void publish_du_high(aurora_metrics_ext& x, global_state& st)
{
  // Keep the wall-clock sum before it is converted: the CPU usage needs it at full resolution.
  uint64_t wall_sum_ns = get(st.duh_lat_ns[duh_wall].sum);
  x.duh_wall           = drain_lat(st.duh_lat_ns[duh_wall]);
  x.duh_dequeue        = drain_lat(st.duh_lat_ns[duh_dequeue]);
  x.duh_sched          = drain_lat(st.duh_lat_ns[duh_sched]);
  x.duh_dl_tti         = drain_lat(st.duh_lat_ns[duh_dl_tti]);
  x.duh_tx_data        = drain_lat(st.duh_lat_ns[duh_tx_data]);
  x.duh_ul_tti         = drain_lat(st.duh_lat_ns[duh_ul_tti]);
  x.duh_slot_ind_gap   = drain_lat(st.duh_lat_ns[duh_slot_ind_gap]);
  x.duh_rlc_pull       = drain_lat(st.duh_lat_ns[duh_rlc_pull]);
  x.duh_slots          = x.duh_wall.nof;
  x.duh_vol_ctxsw      = take(st.duh_vol_ctxsw);
  x.duh_invol_ctxsw    = take(st.duh_invol_ctxsw);
  uint64_t slot_dur_ns = get(st.duh_slot_dur_ns);
  x.duh_cpu_pct        = (x.duh_slots != 0 && slot_dur_ns != 0)
                             ? float(100.0 * double(wall_sum_ns) / (double(x.duh_slots) * double(slot_dur_ns)))
                             : 0.0F;
  x.duh_ul_decode      = drain_lat(st.mac_ul_decode_ns);
  x.duh_ul_pdus        = x.duh_ul_decode.nof;
}

/// Moves one interval of a dB accumulator into `out` (dB) and adds it to the cell pool.
void drain_db(db_acc& a, aurora_ul_power_t& out, ue_totals::db_pool& pool)
{
  uint32_t n   = take(a.count);
  int64_t  sum = take(a.sum_mdb);
  int32_t  mn  = take(a.min_mdb, std::numeric_limits<int32_t>::max());
  int32_t  mx  = take(a.max_mdb, std::numeric_limits<int32_t>::min());
  out          = aurora_ul_power_t{};
  if (n == 0) {
    return;
  }
  // A hook racing with the drain can leave min/max unset for a counted sample; fall back to the mean.
  float avg = float(double(sum) / n / 1000.0);
  out.nof   = n;
  out.avg   = avg;
  out.min   = mn != std::numeric_limits<int32_t>::max() ? float(mn) / 1000.0F : avg;
  out.max   = mx != std::numeric_limits<int32_t>::min() ? float(mx) / 1000.0F : avg;
  pool.n += n;
  pool.sum_mdb += sum;
  pool.min_mdb = std::min(pool.min_mdb, int32_t(out.min * 1000.0F));
  pool.max_mdb = std::max(pool.max_mdb, int32_t(out.max * 1000.0F));
}

static_assert(sizeof(aurora_l1_fapi_sector_t) % 8 == 0, "aurora_l1_fapi_sector_t must keep 8-byte alignment");
static_assert(fapi_nof_dl_pdu_types == AURORA_L1_FAPI_DL_PDU_TYPES, "DL PDU types differ between hooks and SHM");
static_assert(fapi_nof_ul_pdu_types == AURORA_L1_FAPI_UL_PDU_TYPES, "UL PDU types differ between hooks and SHM");

/// Moves one interval of a dB accumulator into `out` (dB).
aurora_ul_power_t drain_db(db_acc& a)
{
  aurora_ul_power_t  out{};
  ue_totals::db_pool unused;
  drain_db(a, out, unused);
  return out;
}

/// Moves one interval of a plain stat accumulator into (nof, avg, min, max). min falls back to avg on a drain race.
struct fapi_stat {
  uint32_t nof = 0;
  float    avg = 0;
  uint32_t min = 0;
  uint32_t max = 0;
};
fapi_stat drain_fapi_stat(stat_acc& a)
{
  fapi_stat out;
  uint32_t     mx  = take(a.max_val);
  uint32_t     mn  = take(a.min_val, u32_max);
  uint64_t     sum = take(a.sum);
  uint32_t     n   = take(a.count);
  if (n == 0) {
    return out;
  }
  out.nof = n;
  out.avg = float(double(sum) / n);
  out.min = mn != u32_max ? mn : uint32_t(out.avg);
  out.max = mx;
  return out;
}

void publish_l1_fapi(aurora_metrics_ext& x, global_state& st)
{
  x.l1_fapi_nof_sectors = 0;
  for (unsigned i = 0; i != max_rc_cells; ++i) {
    fapi_sector_acc&         f = st.fapi_sectors[i];
    aurora_l1_fapi_sector_t& o = x.l1_fapi[i];
    o                          = aurora_l1_fapi_sector_t{};
    o.valid                    = get(f.valid);
    if (o.valid == 0) {
      continue;
    }
    x.l1_fapi_nof_sectors = i + 1;
    o.numerology          = get(f.numerology);
    o.slot_ind            = take(f.slot_ind);
    o.slot_missed         = take(f.slot_missed);
    o.slot_non_advancing  = take(f.slot_non_advancing);
    fapi_stat iv        = drain_fapi_stat(f.slot_interval_ns);
    o.slot_interval_min_ns = iv.min;
    o.slot_interval_max_ns = iv.max;
    o.slot_interval_avg_ns = iv.avg;
    fapi_stat jt        = drain_fapi_stat(f.slot_jitter_ns);
    o.slot_jitter_avg_ns   = jt.avg;
    o.slot_jitter_max_ns   = jt.max;
    o.dl_tti_req           = take(f.dl_tti_req);
    o.ul_tti_req           = take(f.ul_tti_req);
    o.ul_dci_req           = take(f.ul_dci_req);
    o.tx_data_req          = take(f.tx_data_req);
    for (unsigned k = 0; k != AURORA_L1_FAPI_DL_PDU_TYPES; ++k) {
      o.dl_pdus[k] = take(f.dl_pdus[k]);
    }
    for (unsigned k = 0; k != AURORA_L1_FAPI_UL_PDU_TYPES; ++k) {
      o.ul_pdus[k] = take(f.ul_pdus[k]);
    }
    o.ul_dci_pdcch    = take(f.ul_dci_pdcch);
    o.tx_data_pdus    = take(f.tx_data_pdus);
    o.tx_data_bytes   = take(f.tx_data_bytes);
    o.rx_data_ind     = take(f.rx_data_ind);
    o.rx_data_empty   = take(f.rx_data_empty);
    o.rx_data_bytes   = take(f.rx_data_bytes);
    o.crc_ind         = take(f.crc_ind);
    o.crc_ko          = take(f.crc_ko);
    for (unsigned k = 0; k != AURORA_L1_FAPI_UCI_KINDS; ++k) {
      o.uci_ind[k] = take(f.uci_ind[k]);
    }
    o.srs_ind         = take(f.srs_ind);
    o.rach_ind        = take(f.rach_ind);
    o.prach_preambles = take(f.prach_preambles);
    o.prach_pwr       = drain_db(f.prach_pwr);
    o.prach_rssi      = drain_db(f.prach_rssi);
    o.prach_snr       = drain_db(f.prach_snr);
    fapi_stat ta   = drain_fapi_stat(f.prach_ta_tc);
    o.prach_ta_avg_tc = ta.avg;
    o.prach_ta_max_tc = ta.max;
    fapi_stat lag   = drain_fapi_stat(f.ul_lag_slots);
    o.ul_lag_nof       = lag.nof;
    o.ul_lag_avg_slots = lag.avg;
    o.ul_lag_max_slots = lag.max;
    o.err_ind          = take(f.err_ind);
  }
}

void publish_ul_phy_ue(aurora_ul_phy_ue_stats_t& o, mac_ue_acc& u, uint32_t rnti, ue_totals& t)
{
  o.rnti = rnti;
  drain_db(u.pusch_rsrp, o.pusch_rsrp, t.pusch_rsrp);
  drain_db(u.pusch_rssi, o.pusch_rssi, t.pusch_rssi);
  drain_db(u.pucch_rsrp, o.pucch_rsrp, t.pucch_rsrp);
  drain_db(u.pucch_rssi, o.pucch_rssi, t.pucch_rssi);
  auto c = [&u](invalid_uci k) { return take(u.invalid_uci_cnt[static_cast<unsigned>(k)]); };
  o.invalid_uci.pucch_f0f1_harq   = c(invalid_uci::pucch_f0f1_harq);
  o.invalid_uci.pucch_f2f3f4_harq = c(invalid_uci::pucch_f2f3f4_harq);
  o.invalid_uci.pusch_harq        = c(invalid_uci::pusch_harq);
  o.invalid_uci.pucch_f2f3f4_csi  = c(invalid_uci::pucch_f2f3f4_csi);
  o.invalid_uci.pusch_csi         = c(invalid_uci::pusch_csi);
  t.invalid_uci.pucch_f0f1_harq += o.invalid_uci.pucch_f0f1_harq;
  t.invalid_uci.pucch_f2f3f4_harq += o.invalid_uci.pucch_f2f3f4_harq;
  t.invalid_uci.pusch_harq += o.invalid_uci.pusch_harq;
  t.invalid_uci.pucch_f2f3f4_csi += o.invalid_uci.pucch_f2f3f4_csi;
  t.invalid_uci.pusch_csi += o.invalid_uci.pusch_csi;
}

void publish_ul_phy_cell(aurora_metrics_ext& x, const ue_totals& t)
{
  auto out = [](const ue_totals::db_pool& p) {
    aurora_ul_power_t o{};
    if (p.n != 0) {
      o.nof = uint32_t(std::min<uint64_t>(p.n, u32_max));
      o.avg = float(double(p.sum_mdb) / double(p.n) / 1000.0);
      o.min = float(p.min_mdb) / 1000.0F;
      o.max = float(p.max_mdb) / 1000.0F;
    }
    return o;
  };
  x.ul_phy_pusch_rsrp  = out(t.pusch_rsrp);
  x.ul_phy_pusch_rssi  = out(t.pusch_rssi);
  x.ul_phy_pucch_rsrp  = out(t.pucch_rsrp);
  x.ul_phy_pucch_rssi  = out(t.pucch_rssi);
  x.ul_phy_invalid_uci = t.invalid_uci;
}

void publish_mac_ue(aurora_metrics& m, mac_ue_acc& u, unsigned slot, ue_totals& t, uint64_t now_ns, unsigned interval_ms)
{
  aurora_mac_ue_stats_t&    o = m.mac_ue_stats[slot];
  aurora_fapi_ue_metrics_t& f = m.fapi_ue_metrics[slot];
  std::memset(&f, 0, sizeof(f));

  aurora_csi_ue_stats_t&    csi    = m.ext.csi[slot];
  aurora_ul_phy_ue_stats_t& ul_phy = m.ext.ul_phy[slot];
  aurora_sched_ue_stats_t&  sched  = m.ext.sched_ue[slot];
  aurora_ue_ext_t&          ux     = m.ext.ue_ext[slot];
  if (!get(u.active)) {
    std::memset(&o, 0, sizeof(o));
    std::memset(&csi, 0, sizeof(csi));
    std::memset(&ul_phy, 0, sizeof(ul_phy));
    std::memset(&sched, 0, sizeof(sched));
    std::memset(&ux, 0, sizeof(ux));
    return;
  }
  if (take(u.reset_starvation, false)) {
    u.dl_starvation_events = 0;
    u.ul_starvation_events = 0;
  }
  uint16_t rnti = get(u.rnti);
  // The reader treats rnti == 0 as an unused slot; keep the slot visible even before the C-RNTI is known.
  o.rnti = rnti != 0 ? rnti : slot + 1;

  // OCUDU extension: full last CSI report + interval report counters.
  {
    std::lock_guard<std::mutex> lock(u.csi_mutex);
    csi = u.csi_snapshot;
  }
  csi.rnti                = o.rnti;
  csi.nof_reports         = take(u.csi_reports);
  csi.nof_invalid_reports = take(u.csi_invalid_reports);

  // OCUDU extension: UL L1 measurements.
  publish_ul_phy_ue(ul_phy, u, o.rnti, t);

  // OCUDU extension: scheduler delays.
  sched.rnti = o.rnti;
  publish_sched_delays(sched, u, t);

  o.dl_aggr_tbs        = take(u.dl_tbs);
  o.ul_aggr_tbs        = take(u.ul_tbs);
  o.dl_curr_tbs        = o.dl_aggr_tbs;
  o.ul_curr_tbs        = o.ul_aggr_tbs;
  o.dl_aggr_bytes_sdus = take(u.dl_sdu_bytes);
  o.ul_aggr_bytes_sdus = take(u.ul_sdu_bytes);
  o.dl_sched_rb        = take(u.dl_prbs);
  o.ul_sched_rb        = take(u.ul_prbs);
  o.dl_aggr_prb        = uint32_t(o.dl_sched_rb);
  o.ul_aggr_prb        = uint32_t(o.ul_sched_rb);
  o.dl_aggr_sdus       = take(u.dl_sdus);
  o.ul_aggr_sdus       = take(u.ul_sdus);
  o.dl_aggr_retx_prb   = take(u.dl_retx_prbs);
  o.ul_aggr_retx_prb   = take(u.ul_retx_prbs);

  uint32_t dl_rounds_used = 0, ul_rounds_used = 0;
  for (unsigned r = 0; r != max_harq_rounds; ++r) {
    o.dl_harq_rounds[r] = take(u.dl_rounds[r]);
    o.ul_harq_rounds[r] = take(u.ul_rounds[r]);
    if (o.dl_harq_rounds[r] != 0) {
      dl_rounds_used = r + 1;
    }
    if (o.ul_harq_rounds[r] != 0) {
      ul_rounds_used = r + 1;
    }
    if (r < dl_harq_round_nb) {
      o.dl_harq[r] = o.dl_harq_rounds[r];
      o.ul_harq[r] = o.ul_harq_rounds[r];
    }
  }
  // OAI: number of HARQ rounds configured. OCUDU: highest round actually used this interval.
  o.dl_num_harq    = dl_rounds_used;
  o.ul_num_harq    = ul_rounds_used;
  o.dl_harq_errors = take(u.dl_harq_errors);
  o.ul_harq_errors = take(u.ul_harq_errors);
  o.ulsch_dtx      = take(u.ulsch_dtx);

  uint32_t dl_ok = take(u.dl_ok), dl_nok = take(u.dl_nok), ul_ok = take(u.ul_ok), ul_nok = take(u.ul_nok);
  o.dl_bler = (dl_ok + dl_nok) != 0 ? float(dl_nok) / float(dl_ok + dl_nok) : 0.0F;
  o.ul_bler = (ul_ok + ul_nok) != 0 ? float(ul_nok) / float(ul_ok + ul_nok) : 0.0F;
  sched.dl_harq_ack  = dl_ok;
  sched.dl_harq_nack = dl_nok;
  sched.ul_crc_ok    = ul_ok;
  sched.ul_crc_nok   = ul_nok;
  ux.rnti            = o.rnti;
  ux.dl_harq_dtx     = take(u.dl_dtx);

  o.pusch_snr       = get(u.pusch_snr);
  o.pucch_snr       = get(u.pucch_snr);
  o.rsrp_avg        = get(u.rsrp_dbm);
  o.wb_cqi          = uint8_t(get(u.wb_cqi));
  o.ri              = uint8_t(get(u.ri));
  o.pmi_x1          = uint8_t(get(u.pmi_x1));
  o.pmi_x2          = uint8_t(get(u.pmi_x2));
  o.ssb_rsrp_best   = int16_t(get(u.ssb_rsrp));
  o.csirs_rsrp_best = int16_t(get(u.csirs_rsrp));
  o.sinr_csi_x10    = 0; // L1-SINR CSI reporting not supported by OCUDU (see AURORA_PORT_NOT_POSSIBLE.md).
  o.dl_mcs1         = uint8_t(get(u.dl_mcs));
  o.ul_mcs1         = uint8_t(get(u.ul_mcs));
  o.dl_mcs2         = uint8_t(get(u.dl_mcs_table));
  o.ul_mcs2         = uint8_t(get(u.ul_mcs_table));
  o.dl_max_mcs      = uint8_t(get(u.dl_max_mcs));
  o.phr             = int8_t(get(u.phr));
  o.bsr             = get(u.bsr);
  o.frame           = uint16_t(get(u.frame));
  o.slot            = uint16_t(get(u.slot));
  o.pusch_consec_dtx = uint16_t(get(u.pusch_kos));
  o.pucch_consec_dtx = uint16_t(get(u.pucch_kos));
  o.ul_failure       = get(u.ul_failure) ? 1 : 0;
  // OAI: slots since UL failure declared. OCUDU: same quantity expressed in ms (numerology independent).
  o.ul_failure_timer = o.ul_failure != 0 ? uint32_t((now_ns - get(u.ul_failure_since_ns)) / 1000000ULL) : 0;

  // Starvation: intervals where the active UE got zero bytes scheduled (cumulative, as OAI).
  if (o.dl_curr_tbs == 0) {
    ++u.dl_starvation_events;
  }
  if (o.ul_curr_tbs == 0) {
    ++u.ul_starvation_events;
  }
  o.dl_starvation_events = u.dl_starvation_events;
  o.ul_starvation_events = u.ul_starvation_events;

  // Group 7: last scheduled DL/UL PDU of this interval.
  bool dl_g = take(u.dl_granted, false), ul_g = take(u.ul_granted, false);
  if (dl_g || ul_g) {
    f.rnti = uint16_t(o.rnti);
    ++t.fapi_ues;
    if (dl_g) {
      f.dl_mcs = uint8_t(get(u.dl_mcs));
      f.dl_prb = get(u.dl_prb_last);
      f.dl_tbs = get(u.dl_tbs_last);
    }
    if (ul_g) {
      f.ul_mcs = uint8_t(get(u.ul_mcs));
      f.ul_prb = get(u.ul_prb_last);
      f.ul_tbs = get(u.ul_tbs_last);
    }
  }

  ++t.active_ues;
  t.sinr_min = std::min(t.sinr_min, o.pusch_snr);
  t.sinr_max = std::max(t.sinr_max, o.pusch_snr);
  t.sinr_sum += o.pusch_snr;
  t.csi_min = std::min<uint32_t>(t.csi_min, o.wb_cqi);
  t.csi_max = std::max<uint32_t>(t.csi_max, o.wb_cqi);
  t.csi_sum += o.wb_cqi;
  t.ri_min = std::min<uint32_t>(t.ri_min, o.ri);
  t.ri_max = std::max<uint32_t>(t.ri_max, o.ri);
  t.ri_sum += o.ri;
  int32_t ta_v = get(u.ta_update), srs_ta_v = get(u.srs_ta), pucch_ta_v = get(u.pucch_ta);
  sched.ta_tc       = ta_v;
  sched.srs_ta_tc   = srs_ta_v;
  sched.pucch_ta_tc = pucch_ta_v;
  uint64_t bo = 0, bo_srb = 0;
  for (unsigned lcid = 0; lcid != max_lcids; ++lcid) {
    uint32_t v = get(u.dl_bo[lcid]);
    bo += v;
    // LCIDs 0..2 are SRB0..SRB2, as per TS 38.321, Table 6.2.1-1.
    if (lcid <= 2) {
      bo_srb += v;
    }
  }
  sched.dl_bo_bytes     = uint32_t(std::min<uint64_t>(bo, u32_max));
  sched.dl_bo_srb_bytes = uint32_t(std::min<uint64_t>(bo_srb, u32_max));
  t.ta_min = std::min(t.ta_min, ta_v);
  t.ta_max = std::max(t.ta_max, ta_v);
  t.ta_sum += float(ta_v);
  t.srs_ta_min = std::min(t.srs_ta_min, srs_ta_v);
  t.srs_ta_max = std::max(t.srs_ta_max, srs_ta_v);
  t.srs_ta_sum += float(srs_ta_v);
  t.pucch_ta_min = std::min(t.pucch_ta_min, pucch_ta_v);
  t.pucch_ta_max = std::max(t.pucch_ta_max, pucch_ta_v);
  t.pucch_ta_sum += float(pucch_ta_v);
  t.bsr_min = std::min(t.bsr_min, o.bsr);
  t.bsr_max = std::max(t.bsr_max, o.bsr);
  t.bsr_sum += float(o.bsr);
  t.rsrp_sum += o.rsrp_avg;
  t.dl_prbs += o.dl_aggr_prb;
  t.ul_prbs += o.ul_aggr_prb;
  t.dl_tbs += o.dl_curr_tbs;
  t.ul_tbs += o.ul_curr_tbs;
  t.ul_dtx += o.ulsch_dtx;
  t.ul_harq += uint64_t(ul_ok) + ul_nok + o.ulsch_dtx;
  (void)interval_ms;
}

/// Interval count, mean and maximum of a sum_max_acc, reset for the next interval.
struct sum_max_sample {
  uint32_t nof = 0;
  uint64_t sum = 0;
  uint64_t max = 0;

  explicit sum_max_sample(sum_max_acc& a) : nof(take(a.count)), sum(take(a.sum)), max(take(a.max_val)) {}
  uint32_t avg_u32() const { return nof != 0 ? uint32_t(std::min<uint64_t>(sum / nof, u32_max)) : 0; }
  float    avg_f() const { return nof != 0 ? float(double(sum) / nof) : 0.0F; }
  uint32_t max_u32() const { return uint32_t(std::min<uint64_t>(max, u32_max)); }
};

void publish_rlc_cell(aurora_metrics_ext& x, global_state& st)
{
  for (unsigned i = 0; i != AURORA_RLC_PULL_LAT_BINS; ++i) {
    x.rlc_pull_lat_hist[i] = take(st.rlc_pull_hist[i]);
  }
  sum_max_sample pull(st.rlc_pull_ns);
  x.rlc_pull_lat_nof    = pull.nof;
  x.rlc_pull_lat_avg_ns = pull.avg_u32();
  x.rlc_pull_lat_max_ns = pull.max_u32();
}

void publish_rlc(aurora_metrics& m, global_state& st)
{
  for (unsigned ue = 0; ue != max_nof_ues; ++ue) {
    uint16_t rnti     = get(st.mac_ues[ue].rnti);
    uint32_t ue_key   = rnti != 0 ? rnti : ue + 1;
    for (unsigned rb = 0; rb != max_rbs_per_ue; ++rb) {
      rlc_bearer_acc&                  a = st.rlc[ue][rb];
      aurora_rlc_radio_bearer_stats_t& o = m.rlc_rb_stats[ue][rb];
      aurora_rlc_rb_ext_t&             e = m.ext.rlc_rb_ext[ue][rb];
      if (!get(a.active)) {
        std::memset(&o, 0, sizeof(o));
        std::memset(&e, 0, sizeof(e));
        continue;
      }
      auto c = [&a](rlc_counter x) { return take(a.c[static_cast<unsigned>(x)]); };
      auto g = [&a](rlc_gauge x) { return get(a.g[static_cast<unsigned>(x)]); };
      o.rnti                   = ue_key;
      o.rbid                   = uint8_t(rb < first_drb_rb_index ? rb : rb - (first_drb_rb_index - 1));
      o.mode                   = get(a.mode);
      o.txpdu_pkts             = c(rlc_counter::txpdu_pkts);
      o.txpdu_bytes            = c(rlc_counter::txpdu_bytes);
      o.txsdu_pkts             = c(rlc_counter::txsdu_pkts);
      o.txsdu_bytes            = c(rlc_counter::txsdu_bytes);
      o.rxpdu_pkts             = c(rlc_counter::rxpdu_pkts);
      o.rxpdu_bytes            = c(rlc_counter::rxpdu_bytes);
      o.rxsdu_pkts             = c(rlc_counter::rxsdu_pkts);
      o.rxsdu_bytes            = c(rlc_counter::rxsdu_bytes);
      o.rxpdu_lost_pkts        = c(rlc_counter::rxpdu_lost_pkts);
      o.rxpdu_dd_pkts          = c(rlc_counter::rxpdu_dd_pkts);
      o.rxpdu_ow_pkts          = c(rlc_counter::rxpdu_ow_pkts);
      o.txpdu_retx_pkts        = uint32_t(c(rlc_counter::txpdu_retx_pkts));
      o.txpdu_retx_bytes       = uint32_t(c(rlc_counter::txpdu_retx_bytes));
      o.txpdu_dd_pkts          = uint32_t(c(rlc_counter::txpdu_dd_pkts));
      o.txpdu_dd_bytes         = uint32_t(c(rlc_counter::txpdu_dd_bytes));
      o.txpdu_segmented        = uint32_t(c(rlc_counter::txpdu_segmented));
      o.tx_window_stall_events = uint32_t(c(rlc_counter::tx_window_stall_events));
      o.txsdu_wt_us            = g(rlc_gauge::txsdu_wt_us);
      o.rxsdu_wt_us            = g(rlc_gauge::rxsdu_wt_us);
      o.txbuf_occ_bytes        = g(rlc_gauge::txbuf_occ_bytes);
      o.rxbuf_occ_bytes        = g(rlc_gauge::rxbuf_occ_bytes);
      o.retransmit_list_depth  = uint16_t(g(rlc_gauge::retransmit_list_depth));
      o.pdcp_rlc_q_depth       = g(rlc_gauge::tx_sdu_queue_depth);
      o.rlc_pdcp_q_depth       = g(rlc_gauge::rx_sdu_queue_depth);

      e.rnti                    = ue_key;
      e.tx_sdu_dropped          = uint32_t(c(rlc_counter::tx_sdu_dropped));
      e.tx_sdu_discarded        = uint32_t(c(rlc_counter::tx_sdu_discarded));
      e.tx_sdu_discard_failures = uint32_t(c(rlc_counter::tx_sdu_discard_failures));
      e.rx_pdu_malformed        = uint32_t(c(rlc_counter::rxpdu_malformed_pkts));
      sum_max_sample tx_lat(a.tx_sdu_lat_us);
      e.tx_sdu_lat_nof    = tx_lat.nof;
      e.tx_sdu_lat_avg_us = tx_lat.avg_u32();
      e.tx_sdu_lat_max_us = tx_lat.max_u32();
      sum_max_sample pull(a.pull_lat_ns);
      e.tx_pull_lat_nof    = pull.nof;
      e.tx_pull_lat_avg_ns = pull.avg_u32();
      e.tx_pull_lat_max_ns = pull.max_u32();
      sum_max_sample rx_lat(a.rx_sdu_lat_us);
      e.rx_sdu_lat_nof    = rx_lat.nof;
      e.rx_sdu_lat_avg_us = rx_lat.avg_u32();
      e.rx_sdu_lat_max_us = rx_lat.max_u32();
    }
  }
  publish_rlc_cell(m.ext, st);
}

/// Returns the share of the collection interval spent on \p busy_ns, in percent of one core.
float cpu_pct(uint64_t busy_ns, unsigned interval_ms)
{
  return interval_ms != 0 ? float(double(busy_ns) * 100.0 / (double(interval_ms) * 1.0e6)) : 0.0F;
}

/// PDCP totals of the interval over the bearers: DRB SDU bytes (DRB.PdcpSduBitrate KPMs), crypto time, SDU latencies.
struct pdcp_totals {
  uint64_t drb_tx_sdu_bytes = 0;
  uint64_t drb_rx_sdu_bytes = 0;
  uint64_t tx_proc_ns       = 0;
  uint64_t rx_proc_ns       = 0;
  uint32_t dl_lat_nof       = 0;
  uint64_t dl_lat_sum_ns    = 0;
  uint64_t dl_lat_max_ns    = 0;
  uint32_t ul_lat_nof       = 0;
  uint64_t ul_lat_sum_ns    = 0;
  uint64_t ul_lat_max_ns    = 0;
};

void publish_pdcp_cell(aurora_metrics_ext& x, const pdcp_totals& t, unsigned interval_ms)
{
  x.pdcp_tx_cpu_pct    = cpu_pct(t.tx_proc_ns, interval_ms);
  x.pdcp_rx_cpu_pct    = cpu_pct(t.rx_proc_ns, interval_ms);
  x.pdcp_cpu_pct       = x.pdcp_tx_cpu_pct + x.pdcp_rx_cpu_pct;
  x.pdcp_dl_lat_nof    = t.dl_lat_nof;
  x.pdcp_dl_lat_avg_us = t.dl_lat_nof != 0 ? float(double(t.dl_lat_sum_ns) / t.dl_lat_nof / 1000.0) : 0.0F;
  x.pdcp_dl_lat_max_us = uint32_t(std::min<uint64_t>(t.dl_lat_max_ns / 1000U, u32_max));
  x.pdcp_ul_lat_nof    = t.ul_lat_nof;
  x.pdcp_ul_lat_avg_us = t.ul_lat_nof != 0 ? float(double(t.ul_lat_sum_ns) / t.ul_lat_nof / 1000.0) : 0.0F;
  x.pdcp_ul_lat_max_us = uint32_t(std::min<uint64_t>(t.ul_lat_max_ns / 1000U, u32_max));
}

void publish_pdcp(aurora_metrics& m, global_state& st, pdcp_totals& t)
{
  const unsigned interval_ms = unsigned(st.cfg.collection_interval.count());
  for (unsigned ue = 0; ue != max_nof_ues; ++ue) {
    for (unsigned rb = 0; rb != max_rbs_per_ue; ++rb) {
      pdcp_bearer_acc&                  a = st.pdcp[ue][rb];
      aurora_pdcp_radio_bearer_stats_t& o = m.pdcp_rb_stats[ue][rb];
      aurora_pdcp_rb_ext_t&             e = m.ext.pdcp_rb_ext[ue][rb];
      if (!get(a.active)) {
        std::memset(&o, 0, sizeof(o));
        std::memset(&e, 0, sizeof(e));
        continue;
      }
      auto c            = [&a](pdcp_counter x) { return take(a.c[static_cast<unsigned>(x)]); };
      o.rnti            = ue + 1; // CU-side UE key (no RNTI in CU-UP), see aurora_shm.h.
      o.rbid            = uint8_t(rb < first_drb_rb_index ? rb : rb - (first_drb_rb_index - 1));
      o.mode            = get(a.mode);
      o.txpdu_pkts      = c(pdcp_counter::txpdu_pkts);
      o.txpdu_bytes     = c(pdcp_counter::txpdu_bytes);
      o.txsdu_pkts      = c(pdcp_counter::txsdu_pkts);
      o.txsdu_bytes     = c(pdcp_counter::txsdu_bytes);
      o.rxpdu_pkts      = c(pdcp_counter::rxpdu_pkts);
      o.rxpdu_bytes     = c(pdcp_counter::rxpdu_bytes);
      o.rxsdu_pkts      = c(pdcp_counter::rxsdu_pkts);
      o.rxsdu_bytes     = c(pdcp_counter::rxsdu_bytes);
      o.rxpdu_lost_pkts = c(pdcp_counter::rxpdu_lost_pkts);
      o.rxpdu_dd_pkts   = c(pdcp_counter::rxpdu_dd_pkts);
      o.rxpdu_oo_pkts   = c(pdcp_counter::rxpdu_oo_pkts);
      uint32_t n           = take(a.latency_count);
      uint64_t lat         = take(a.latency_sum_ns);
      uint32_t ns          = take(a.sojourn_count);
      uint64_t soj         = take(a.sojourn_sum_ns);
      uint64_t avg_proc_ns = n != 0 ? lat / n : 0;
      uint64_t avg_soj_ns  = ns != 0 ? soj / ns : 0;
      o.tx_proc_latency_us = uint32_t(avg_proc_ns / 1000U);
      // OAI: always 0 (no PDCP TX queue). OCUDU queues SDUs in the crypto / UE executors.
      o.txsdu_wt_us = avg_soj_ns > avg_proc_ns ? uint32_t((avg_soj_ns - avg_proc_ns) / 1000U) : 0;

      uint64_t       soj_max = take(a.sojourn_max_ns);
      sum_max_sample rx_proc(a.rx_proc_ns);
      sum_max_sample rx_soj(a.rx_sojourn_ns);
      e.rnti                = o.rnti;
      e.tx_cpu_pct          = cpu_pct(lat, interval_ms);
      e.rx_cpu_pct          = cpu_pct(rx_proc.sum, interval_ms);
      e.tx_proc_nof         = n;
      e.tx_proc_avg_ns      = n != 0 ? float(double(lat) / n) : 0.0F;
      e.rx_proc_nof         = rx_proc.nof;
      e.rx_proc_avg_ns      = rx_proc.avg_f();
      e.rx_sdu_lat_nof      = rx_soj.nof;
      e.rx_sdu_lat_avg_us   = rx_soj.avg_f() / 1000.0F;
      e.rx_sdu_lat_max_us   = uint32_t(std::min<uint64_t>(rx_soj.max / 1000U, u32_max));
      e.tx_sdu_lat_max_us   = uint32_t(std::min<uint64_t>(soj_max / 1000U, u32_max));
      e.rx_integrity_failed = uint32_t(c(pdcp_counter::rx_integrity_failed));
      e.tx_sdu_lat_nof      = ns;
      e.tx_sdu_lat_avg_us   = ns != 0 ? float(double(soj) / ns / 1000.0) : 0.0F;

      // DRB.PdcpSduBitrateDl/Ul count user-plane bytes only.
      if (rb >= first_drb_rb_index) {
        t.drb_tx_sdu_bytes += o.txsdu_bytes;
        t.drb_rx_sdu_bytes += o.rxsdu_bytes;
      }
      t.tx_proc_ns += lat;
      t.rx_proc_ns += rx_proc.sum;
      t.dl_lat_nof += ns;
      t.dl_lat_sum_ns += soj;
      t.dl_lat_max_ns = std::max(t.dl_lat_max_ns, soj_max);
      t.ul_lat_nof += rx_soj.nof;
      t.ul_lat_sum_ns += rx_soj.sum;
      t.ul_lat_max_ns = std::max(t.ul_lat_max_ns, rx_soj.max);
    }
  }
  publish_pdcp_cell(m.ext, t, interval_ms);
}

void publish_gtp(aurora_metrics& m, global_state& st)
{
  uint64_t unknown = take(st.gtp_unknown_teid);
  for (unsigned ue = 0; ue != max_nof_ues; ++ue) {
    for (unsigned t = 0; t != max_gtp_tunnels; ++t) {
      gtp_tunnel_acc&            a = st.gtp[ue][t];
      aurora_gtp_tunnel_stats_t& o = m.gtp_tunnel_stats[ue][t];
      if (!get(a.active) || get(a.owner) == u32_max) {
        std::memset(&o, 0, sizeof(o));
        continue;
      }
      auto c        = [&a](gtp_counter x) { return take(a.c[static_cast<unsigned>(x)]); };
      o.rnti        = ue + 1;
      o.teidgnb     = get(a.teid_local);
      o.teidupf     = get(a.teid_peer);
      o.qfi         = uint8_t(get(a.qfi));
      o.tx_pkts     = c(gtp_counter::tx_pkts);
      o.tx_bytes    = c(gtp_counter::tx_bytes);
      o.tx_gpdupkts = o.tx_pkts;
      o.tx_err_pkts = c(gtp_counter::tx_err_pkts);
      o.rx_pkts     = c(gtp_counter::rx_pkts);
      o.rx_bytes    = c(gtp_counter::rx_bytes);
      o.rx_gpdupkts = o.rx_pkts;
      o.rx_err_pkts = c(gtp_counter::rx_err_pkts);
      // Unknown-TEID packets cannot be attributed to a UE; reported on the first active tunnel.
      o.rx_unkwn_teid_pkts = c(gtp_counter::rx_unkwn_teid_pkts) + unknown;
      unknown              = 0;
      uint32_t n           = take(a.latency_count);
      uint64_t lat         = take(a.latency_sum_ns);
      o.tx_proc_latency_us = n != 0 ? uint32_t(lat / n / 1000U) : 0;
      // Reserved in OAI as well: no peer timestamps / no per-tunnel queue.
      o.delay_us     = 0;
      o.jitter_us    = 0;
      o.tx_buf_occ   = 0;
      o.rx_buf_occ   = 0;
      o.tx_loss_rate = (o.tx_pkts + o.tx_err_pkts) != 0 ? float(o.tx_err_pkts) / float(o.tx_pkts + o.tx_err_pkts) : 0;
      o.rx_loss_rate = (o.rx_pkts + o.rx_err_pkts) != 0 ? float(o.rx_err_pkts) / float(o.rx_pkts + o.rx_err_pkts) : 0;
    }
  }
}

void set_kpm(aurora_kpm_metric_t& k, uint32_t id, const char* name, bool is_real, uint64_t ival, double rval)
{
  k.measurement_id = id;
  std::strncpy(k.name, name, sizeof(k.name) - 1);
  k.name[sizeof(k.name) - 1] = '\0';
  k.value_type               = is_real ? 1 : 0;
  k.value                    = ival;
  k.value_real               = rval;
}

void publish_aggregates(aurora_metrics& m,
                        global_state&   st,
                        const ue_totals& t,
                        uint64_t        pdcp_tx_sdu_bytes,
                        uint64_t        pdcp_rx_sdu_bytes)
{
  const unsigned n = t.active_ues;
  m.active_ue_count = n;
  m.sinr_min        = n != 0 ? t.sinr_min : 0;
  m.sinr_max        = n != 0 ? t.sinr_max : 0;
  m.sinr_avg        = n != 0 ? t.sinr_sum / n : 0;
  m.csi_min         = n != 0 ? uint8_t(t.csi_min) : 0;
  m.csi_max         = n != 0 ? uint8_t(t.csi_max) : 0;
  m.csi_avg         = n != 0 ? t.csi_sum / n : 0;
  m.ri_min          = n != 0 ? uint8_t(t.ri_min) : 0;
  m.ri_max          = n != 0 ? uint8_t(t.ri_max) : 0;
  m.ri_avg          = n != 0 ? t.ri_sum / n : 0;
  m.ta_min          = n != 0 ? int16_t(t.ta_min) : 0;
  m.ta_max          = n != 0 ? int16_t(t.ta_max) : 0;
  m.ta_avg          = n != 0 ? t.ta_sum / n : 0;
  m.srs_ta_min      = n != 0 ? int16_t(t.srs_ta_min) : 0;
  m.srs_ta_max      = n != 0 ? int16_t(t.srs_ta_max) : 0;
  m.srs_ta_avg      = n != 0 ? t.srs_ta_sum / n : 0;
  m.pucch_ta_min    = n != 0 ? int16_t(t.pucch_ta_min) : 0;
  m.pucch_ta_max    = n != 0 ? int16_t(t.pucch_ta_max) : 0;
  m.pucch_ta_avg    = n != 0 ? t.pucch_ta_sum / n : 0;
  m.bsr_min         = n != 0 ? t.bsr_min : 0;
  m.bsr_max         = n != 0 ? t.bsr_max : 0;
  m.bsr_avg         = n != 0 ? t.bsr_sum / n : 0;
  m.fapi_ue_count   = t.fapi_ues;

  // Cell health. OAI hardcoded a 106-PRB carrier; OCUDU reports the real cell bandwidth and slot counts.
  uint32_t nof_prbs  = get(st.nof_cell_prbs);
  uint32_t slots     = take(st.sched_slots);
  uint32_t dl_slots  = take(st.dl_slots);
  uint32_t ul_slots  = take(st.ul_slots);
  uint64_t lat_sum   = take(st.sched_latency_sum_us);
  m.sched_loop_avg_us = slots != 0 ? float(double(lat_sum) / slots) : 0;
  m.sched_loop_max_us = take(st.sched_latency_max_us);
  m.dl_prb_utilization_pct =
      (nof_prbs != 0 && dl_slots != 0) ? float(double(t.dl_prbs) * 100.0 / (double(nof_prbs) * dl_slots)) : 0;
  m.ul_prb_utilization_pct =
      (nof_prbs != 0 && ul_slots != 0) ? float(double(t.ul_prbs) * 100.0 / (double(nof_prbs) * ul_slots)) : 0;
  m.f1u_dl_loss_rate = (m.f1u_rlc_size > m.rlc_mac_size && m.f1u_rlc_size > 0)
                           ? float(double(m.f1u_rlc_size - m.rlc_mac_size) / double(m.f1u_rlc_size))
                           : 0;
  m.ue_attach_count = take(st.ue_attach);
  m.ue_detach_count = take(st.ue_detach);
  m.du_count        = get(st.du_count);

  // Group 8: KPM.
  double sinr_avg = n != 0 ? double(t.sinr_sum) / n : 0.0;
  double rsrp_avg = n != 0 ? t.rsrp_sum / n : 0.0;
  uint64_t rlc_dd = 0, rlc_tx = 0;
  for (unsigned ue = 0; ue != max_nof_ues; ++ue) {
    for (unsigned rb = first_drb_rb_index; rb != max_rbs_per_ue; ++rb) {
      rlc_dd += m.rlc_rb_stats[ue][rb].txpdu_dd_pkts;
      rlc_tx += m.rlc_rb_stats[ue][rb].txsdu_pkts;
    }
  }
  aurora_kpm_metric_t* k = m.kpm_metrics;
  set_kpm(k[0], 1, "RRC.ConnNumber", false, n, 0);
  set_kpm(k[1], 2, "DRB.UEThpDl", true, 0, n != 0 ? double(t.dl_tbs) / n : 0);
  set_kpm(k[2], 3, "DRB.UEThpUl", true, 0, n != 0 ? double(t.ul_tbs) / n : 0);
  set_kpm(k[3], 4, "CARR.PDSCHMCSSched", true, 0, m.dl_fapi_mcs_avg);
  set_kpm(k[4], 5, "CARR.PUSCHMCSSched", true, 0, m.ul_fapi_mcs_avg);
  // 3GPP TS 28.552 names (clause 5.1.1.2.5): mean number of PRBs used per DL/UL slot. OAI published the PRB sum
  // of the interval as CARR.PRBUsageDl/Ul.
  set_kpm(k[5], 6, "RRU.PrbUsedDl", true, 0, dl_slots != 0 ? double(t.dl_prbs) / dl_slots : 0);
  set_kpm(k[6], 7, "RRU.PrbUsedUl", true, 0, ul_slots != 0 ? double(t.ul_prbs) / ul_slots : 0);
  set_kpm(k[7], 8, "CARR.AverageCQI", true, 0, n != 0 ? double(t.csi_sum) / n : 0);
  // kbit/s over the DRBs: bytes per ms times 8. OAI published the byte count of the interval.
  const double interval_ms = double(st.cfg.collection_interval.count());
  const double dl_kbps     = interval_ms > 0 ? double(pdcp_tx_sdu_bytes) * 8.0 / interval_ms : 0;
  const double ul_kbps     = interval_ms > 0 ? double(pdcp_rx_sdu_bytes) * 8.0 / interval_ms : 0;
  set_kpm(k[8], 9, "DRB.PdcpSduBitrateDl", true, 0, dl_kbps);
  set_kpm(k[9], 10, "DRB.PdcpSduBitrateUl", true, 0, ul_kbps);
  set_kpm(k[10], 11, "L1M.UL-sinrAvg", true, 0, sinr_avg);
  set_kpm(k[11], 12, "L1M.DL-rsrpAvg", true, 0, rsrp_avg);
  set_kpm(k[12], 13, "DRB.RlcPacketDropRateDl", true, 0, rlc_tx != 0 ? double(rlc_dd) / double(rlc_tx) : 0);
  // 3GPP TS 28.552 defines RRU.PrbTotDl/Ul as the total PRB usage in percent; the PRB counts are RRU.PrbUsedDl/Ul.
  set_kpm(k[13], 14, "RRU.PrbTotDl", true, 0, m.dl_prb_utilization_pct);
  set_kpm(k[14], 15, "RRU.PrbTotUl", true, 0, m.ul_prb_utilization_pct);
  set_kpm(k[15], 16, "L1M.UL-dtxRatio", true, 0, t.ul_harq != 0 ? double(t.ul_dtx) / double(t.ul_harq) : 0);
  m.kpm_metric_count = 16;

  // Group 11: RC cell 0 = serving cell (MAC-derived) + handover totals (OCUDU counts HO executions per source DU;
  // the per-DU breakdown is in ext.ho_du[]).
  uint32_t rsrq_n   = take(st.rsrq_count);
  float    rsrq_sum = take(st.rsrq_sum, 0.0F);
  uint32_t ho_att = 0, ho_succ = 0;
  for (const auto& d : st.ho_dus) {
    if (get(d.used)) {
      ho_att += get(d.attempts_total);
      ho_succ += get(d.success_total);
    }
  }
  bool has_mac    = (m.ran_type == RAN_GNB || m.ran_type == RAN_DU);
  m.rc_cell_count = (has_mac || ho_att != 0) ? 1 : 0;
  std::memset(m.rc_metrics, 0, sizeof(m.rc_metrics));
  aurora_rc_stats_t& rc    = m.rc_metrics[0];
  rc.cell_id               = get(st.cell_pci);
  rc.handover_attempts     = ho_att;
  rc.handover_success      = ho_succ;
  rc.handover_success_rate = ho_att != 0 ? double(ho_succ) / double(ho_att) : 0.0;
  rc.rsrp_avg              = rsrp_avg;
  rc.rsrq_avg              = rsrq_n != 0 ? double(rsrq_sum) / rsrq_n : 0.0;
  rc.sinr_avg              = sinr_avg;
  // Rounded, so that a light load does not read as 0 %.
  rc.cell_load_percent = uint32_t(std::lround(std::min(100.0F, m.dl_prb_utilization_pct)));
  // Without active UEs there is no SINR to derive the interference level from.
  rc.interference_level = n == 0 ? 3 : (sinr_avg >= 20.0 ? 0 : (sinr_avg >= 5.0 ? 1 : 2));
}

void publish_handover_ext(aurora_metrics_ext& x, global_state& st)
{
  unsigned n = 0;
  std::memset(x.ho_du, 0, sizeof(x.ho_du));
  for (auto& d : st.ho_dus) {
    if (!get(d.used) || n == AURORA_MAX_HO_DUS) {
      continue;
    }
    aurora_du_ho_stats_t& o = x.ho_du[n++];
    o.gnb_du_id             = get(d.gnb_du_id);
    o.valid                 = 1;
    o.exec_attempts         = take(d.attempts);
    o.exec_success          = take(d.success);
    o.exec_attempts_total   = get(d.attempts_total);
    o.exec_success_total    = get(d.success_total);
    o.exec_success_rate =
        o.exec_attempts_total != 0 ? double(o.exec_success_total) / double(o.exec_attempts_total) : 0.0;
  }
  x.ho_du_count            = n;
  x.ho_prep_attempts       = take(st.ho_prep_attempts);
  x.ho_prep_success        = take(st.ho_prep_success);
  x.ho_prep_attempts_total = get(st.ho_prep_attempts_total);
  x.ho_prep_success_total  = get(st.ho_prep_success_total);
  x.ho_du_overflow         = get(st.ho_du_overflow);
}

void publish_rrc_ext(aurora_metrics_ext& x, global_state& st, uint64_t now_ns)
{
  rrc_acc&                    r = st.rrc;
  aurora_rrc_stats_t&         o = x.rrc;
  std::lock_guard<std::mutex> lock(r.mutex);
  o.reest_attempts                     = r.reest[0];
  o.reest_success_with_ue_ctx          = r.reest[1];
  o.reest_success_without_ue_ctx       = r.reest[2];
  o.reest_attempts_total               = r.reest_total[0];
  o.reest_success_with_ue_ctx_total    = r.reest_total[1];
  o.reest_success_without_ue_ctx_total = r.reest_total[2];
  r.reest                              = {};

  r.close_segment(now_ns);
  const double span_ns = now_ns > r.iv_start_ns ? double(now_ns - r.iv_start_ns) : 0.0;
  o.conn_cur           = uint32_t(r.conn_cur);
  o.inactive_cur       = uint32_t(r.inactive_cur);
  o.conn_max           = r.conn_max;
  o.inactive_max       = r.inactive_max;
  o.conn_mean          = span_ns > 0 ? float(r.conn_area / span_ns) : float(r.conn_cur);
  o.inactive_mean      = span_ns > 0 ? float(r.inactive_area / span_ns) : float(r.inactive_cur);
  // The next interval starts with the current counts.
  r.conn_area = r.inactive_area = 0;
  r.iv_start_ns                 = now_ns;
  r.conn_max                    = uint32_t(r.conn_cur);
  r.inactive_max                = uint32_t(r.inactive_cur);
}

void drain_meas_pool(meas_pool& p, aurora_ul_power_t& out)
{
  out = aurora_ul_power_t{};
  if (p.n != 0) {
    out.nof = p.n;
    out.avg = float(p.sum / p.n);
    out.min = p.min;
    out.max = p.max;
  }
  p = meas_pool{};
}

void publish_meas_ext(aurora_metrics_ext& x, global_state& st)
{
  meas_acc&                   a = st.meas;
  std::lock_guard<std::mutex> lock(a.mutex);
  for (unsigned i = 0; i != max_nof_ues; ++i) {
    ue_meas_slot& u = a.ues[i];
    if (!u.valid) {
      x.ue_meas[i] = aurora_ue_meas_t{};
      continue;
    }
    x.ue_meas[i]             = u.last;
    x.ue_meas[i].nof_reports = u.nof_reports;
    u.nof_reports            = 0;
  }
  drain_meas_pool(a.serving_rsrp, x.meas_serving_rsrp);
  drain_meas_pool(a.serving_rsrq, x.meas_serving_rsrq);
  drain_meas_pool(a.serving_sinr, x.meas_serving_sinr);
  aurora_ul_power_t best, margin;
  drain_meas_pool(a.neigh_best_rsrp, best);
  drain_meas_pool(a.ho_margin_rsrp, margin);
  x.meas_neigh_best_nof      = best.nof;
  x.meas_neigh_best_rsrp_avg = best.avg;
  x.meas_ho_margin_nof       = margin.nof;
  x.meas_ho_margin_rsrp_avg  = margin.avg;
  x.meas_reports             = a.reports;
  x.meas_neigh_reports       = a.neigh_reports;
  a.reports = a.neigh_reports = 0;
}

/// Interval increase of a cumulative counter; a counter that went down (AMF context recreated) restarts from 0.
uint32_t delta(uint32_t total, uint32_t prev)
{
  return total >= prev ? total - prev : total;
}

void publish_cucp_ext(aurora_metrics_ext& x, global_state& st)
{
  cucp_acc&                   c = st.cucp;
  std::lock_guard<std::mutex> lock(c.mutex);
  x.cucp_ue_count     = c.nof_ues;
  x.cucp_imeisv_count = c.imeisv_count;
  for (unsigned i = 0; i != max_nof_ues; ++i) {
    x.cucp_ue[i] = i < c.nof_ues ? c.ues[i] : aurora_cucp_ue_t{};
  }
  x.cucp_cell_count = c.nof_cells;
  for (unsigned i = 0; i != AURORA_MAX_CUCP_CELLS; ++i) {
    x.cucp_cell[i] = i < c.nof_cells ? c.cells[i] : aurora_cucp_cell_t{};
  }

  // Transitions of AMFs missing from the snapshot are dropped.
  std::array<uint32_t, AURORA_MAX_AMFS> up{}, down{};
  for (unsigned k = 0; k != AURORA_MAX_AMFS; ++k) {
    up[k]   = take(c.amf_up[k]);
    down[k] = take(c.amf_down[k]);
  }
  x.ngap_amf_count = c.nof_amfs;
  for (unsigned i = 0; i != AURORA_MAX_AMFS; ++i) {
    aurora_ngap_amf_t& o = x.ngap_amf[i];
    o                    = aurora_ngap_amf_t{};
    if (i >= c.nof_amfs) {
      continue;
    }
    const amf_snapshot& a    = c.amfs[i];
    const unsigned      slot = a.amf_index % AURORA_MAX_AMFS;
    std::memcpy(o.amf_name, a.name, sizeof(o.amf_name));
    o.amf_name[sizeof(o.amf_name) - 1] = '\0';
    o.valid                            = 1;
    o.amf_index                        = a.amf_index;
    o.connected                        = a.connected ? 1 : 0;
    o.up_events                        = up[slot];
    o.down_events                      = down[slot];
    up[slot] = down[slot] = 0;

    // The interval values are the increase since the previous publication of the same AMF.
    cucp_acc::prev_totals& p = c.prev[slot];
    if (!p.valid || std::strncmp(p.name, a.name, sizeof(p.name)) != 0) {
      p       = cucp_acc::prev_totals{};
      p.valid = true;
      std::memcpy(p.name, a.name, sizeof(p.name));
    }
    const amf_counters& t = a.totals;
    o.pdu_requested_total = t.pdu_requested;
    o.pdu_setup_total     = t.pdu_setup;
    o.pdu_failed_total    = t.pdu_failed;
    o.cn_paging_total     = t.cn_paging;
    o.pdu_requested       = delta(t.pdu_requested, p.totals.pdu_requested);
    o.pdu_setup           = delta(t.pdu_setup, p.totals.pdu_setup);
    o.pdu_failed          = delta(t.pdu_failed, p.totals.pdu_failed);
    o.cn_paging           = delta(t.cn_paging, p.totals.cn_paging);
    for (unsigned k = 0; k != AURORA_NGAP_NOF_CAUSES; ++k) {
      o.pdu_failed_by_cause_total[k] = t.pdu_failed_by_cause[k];
      o.pdu_failed_by_cause[k]       = delta(t.pdu_failed_by_cause[k], p.totals.pdu_failed_by_cause[k]);
    }
    p.totals = t;
  }
}

static_assert(ngap_nof_causes == AURORA_NGAP_NOF_CAUSES, "NGAP cause count differs between hooks and SHM");
static_assert(static_cast<unsigned>(rrc_reest_event::nof_events) == 3, "aurora_rrc_stats_t has 3 reest counters");

void publish_f1c_proc(aurora_f1c_proc_stats_t& out, f1c_proc_acc& acc)
{
  out.attempts           = take(acc.attempts);
  out.success            = take(acc.success);
  out.failure            = take(acc.failure);
  const drained_stat lat = drain(acc.latency_us);
  out.latency_max_us     = lat.max_val;
  out.latency_avg_us     = lat.count != 0 ? lat.avg() : 0;
}

void publish_f1(aurora_metrics& m, global_state& st)
{
  f1c_acc& f          = st.f1c;
  m.f1c_dl_msgs       = take(f.msgs[0]);
  m.f1c_ul_msgs       = take(f.msgs[1]);
  m.f1c_dl_bytes      = take(f.bytes[0]);
  m.f1c_ul_bytes      = take(f.bytes[1]);
  m.f1c_dl_bytes_max  = take(f.bytes_max[0]);
  m.f1c_ul_bytes_max  = take(f.bytes_max[1]);
  m.f1c_dl_rrc_msgs   = take(f.rrc_msgs[0]);
  m.f1c_ul_rrc_msgs   = take(f.rrc_msgs[1]);
  m.f1c_dl_rrc_bytes  = take(f.rrc_bytes[0]);
  m.f1c_ul_rrc_bytes  = take(f.rrc_bytes[1]);
  m.f1c_decode_errors = take(f.decode_errors);
  m.f1c_init_ul_rrc   = take(f.init_ul_rrc);
  m.f1c_paging        = take(f.paging);
  m.f1c_ue_ctx_release_req = take(f.ue_ctx_release_req);
  m.f1c_resets             = take(f.resets);
  m.f1c_error_indications  = take(f.error_indications);
  m.f1c_links_up           = get(f.links_up);

  // Requests left without outcome for too long count as timeouts and stop being tracked.
  {
    const uint64_t              now_ns     = monotonic_ns();
    const uint64_t              timeout_ns = uint64_t{AURORA_F1C_PROC_TIMEOUT_MS} * 1000000U;
    std::lock_guard<std::mutex> lock(f.pending_mutex);
    for (f1c_pending_request& p : f.pending) {
      if (p.valid && now_ns >= p.start_ns + timeout_ns) {
        p.valid = false;
        add(f.timeouts, 1U);
      }
    }
  }
  m.f1c_proc_timeouts = take(f.timeouts);

  publish_f1c_proc(m.f1c_f1_setup, f.procs[0]);
  publish_f1c_proc(m.f1c_ue_ctx_setup, f.procs[1]);
  publish_f1c_proc(m.f1c_ue_ctx_mod, f.procs[2]);
  publish_f1c_proc(m.f1c_ue_ctx_release, f.procs[3]);

  auto ev = [&st](f1u_event e) { return take(st.f1u.events[static_cast<unsigned>(e)]); };
  m.f1u_dl_pdus      = ev(f1u_event::dl_pdu);
  m.f1u_ul_pdus      = ev(f1u_event::ul_pdu);
  m.f1u_dl_dropped   = uint32_t(ev(f1u_event::dl_dropped));
  m.f1u_ul_dropped   = uint32_t(ev(f1u_event::ul_dropped));
  m.f1u_dl_discards  = uint32_t(ev(f1u_event::dl_discard));
  m.f1u_dds          = uint32_t(ev(f1u_event::dds));
  m.f1u_dds_failures = uint32_t(ev(f1u_event::dds_failure));
}

static_assert(sizeof(aurora_du_cell_t) % 8 == 0, "aurora_du_cell_t must keep 8-byte alignment");
static_assert(sizeof(aurora_f1c_du_t) % 8 == 0, "aurora_f1c_du_t must keep 8-byte alignment");

/// Version 10, DU: the cells the DU schedules and the PCell of every MAC UE slot.
void publish_du_cells(aurora_metrics_ext& x, global_state& st)
{
  for (unsigned slot = 0; slot != max_nof_ues; ++slot) {
    const mac_ue_acc& u = st.mac_ues[slot];
    x.ue_pci[slot]      = get(u.active) ? get(u.pcell_pci) : AURORA_UE_PCI_UNKNOWN;
  }
  x.du_cell_count = 0;
  for (unsigned i = 0; i != AURORA_MAX_DU_CELLS; ++i) {
    du_cell_acc&      c = st.du_cells[i];
    aurora_du_cell_t& o = x.du_cell[i];
    const uint32_t    key = get(c.pci_plus1);
    if (key == 0) {
      std::memset(&o, 0, sizeof(o));
      continue;
    }
    x.du_cell_count        = i + 1;
    o.pci                  = uint16_t(key - 1);
    o.valid                = 1;
    o.nof_dl_prbs          = get(c.nof_dl_prbs);
    o.nof_ul_prbs          = get(c.nof_ul_prbs);
    o.sched_slots          = take(c.sched_slots);
    o.dl_slots             = take(c.dl_slots);
    o.ul_slots             = take(c.ul_slots);
    const uint64_t lat_sum = take(c.sched_latency_sum_us);
    o.sched_latency_max_us = uint32_t(take(c.sched_latency_max_us));
    o.sched_latency_avg_us = o.sched_slots != 0 ? float(double(lat_sum) / o.sched_slots) : 0.0F;
    o.dl_grants            = take(c.dl_grants);
    o.ul_grants            = take(c.ul_grants);
    o.dl_retx_grants       = take(c.dl_retx_grants);
    o.ul_retx_grants       = take(c.ul_retx_grants);
    o.dl_prbs              = take(c.dl_prbs);
    o.ul_prbs              = take(c.ul_prbs);
    o.dl_tbs_bytes         = take(c.dl_tbs_bytes);
    o.ul_tbs_bytes         = take(c.ul_tbs_bytes);
    const uint64_t dl_mcs  = take(c.dl_mcs_sum);
    const uint64_t ul_mcs  = take(c.ul_mcs_sum);
    o.dl_mcs_avg           = o.dl_grants != 0 ? float(double(dl_mcs) / o.dl_grants) : 0.0F;
    o.ul_mcs_avg           = o.ul_grants != 0 ? float(double(ul_mcs) / o.ul_grants) : 0.0F;
    const double dl_cap    = double(o.nof_dl_prbs) * o.dl_slots;
    const double ul_cap    = double(o.nof_ul_prbs) * o.ul_slots;
    o.dl_prb_util_pct      = dl_cap > 0 ? float(std::min(100.0, 100.0 * double(o.dl_prbs) / dl_cap)) : 0.0F;
    o.ul_prb_util_pct      = ul_cap > 0 ? float(std::min(100.0, 100.0 * double(o.ul_prbs) / ul_cap)) : 0.0F;
    o.nof_ues              = 0;
    for (unsigned slot = 0; slot != max_nof_ues; ++slot) {
      o.nof_ues += x.ue_pci[slot] == uint32_t(o.pci) ? 1U : 0U;
    }
  }
}

/// Version 10, CU: the CU-CP UE of every CU-UP UE slot and the F1-C traffic per DU association.
void publish_cu_dus(aurora_metrics_ext& x, global_state& st)
{
  for (unsigned slot = 0; slot != max_nof_ues; ++slot) {
    const uint64_t id_plus1     = get(st.cu_up_e1ap_plus1[slot]);
    x.cu_up_ue_cucp_index[slot] = 0;
    if (id_plus1 == 0) {
      continue;
    }
    const e1ap_cucp_link& l = st.cucp_e1ap[(id_plus1 - 1) % max_nof_ues];
    if (l.e1ap_id_plus1.load(std::memory_order_acquire) == id_plus1) {
      x.cu_up_ue_cucp_index[slot] = get(l.cu_cp_ue_index) + 1;
    }
  }
  x.f1c_du_count = 0;
  for (unsigned i = 0; i != AURORA_MAX_F1C_DUS; ++i) {
    f1c_du_acc&      d = st.f1c_dus[i];
    aurora_f1c_du_t& o = x.f1c_du[i];
    if (!get(d.used)) {
      std::memset(&o, 0, sizeof(o));
      continue;
    }
    x.f1c_du_count = i + 1;
    o.gnb_du_id    = get(d.gnb_du_id);
    o.valid        = 1;
    o.links_up     = get(d.link_up);
    o.dl_msgs      = take(d.msgs[0]);
    o.ul_msgs      = take(d.msgs[1]);
    o.dl_bytes     = take(d.bytes[0]);
    o.ul_bytes     = take(d.bytes[1]);
    o.dl_rrc_msgs  = take(d.rrc_msgs[0]);
    o.ul_rrc_msgs  = take(d.rrc_msgs[1]);
  }
}

void publish_rusage(aurora_metrics& m)
{
  static rusage prev{};
  rusage        cur{};
  if (::getrusage(RUSAGE_SELF, &cur) != 0) {
    return;
  }
  auto us = [](const timeval& tv) { return uint64_t(tv.tv_sec) * 1000000ULL + uint64_t(tv.tv_usec); };
  m.ru_utime_us  = us(cur.ru_utime) - us(prev.ru_utime);
  m.ru_stime_us  = us(cur.ru_stime) - us(prev.ru_stime);
  m.ru_maxrss_kb = uint64_t(cur.ru_maxrss);
  m.ru_minflt    = uint64_t(cur.ru_minflt - prev.ru_minflt);
  m.ru_majflt    = uint64_t(cur.ru_majflt - prev.ru_majflt);
  m.ru_inblock   = uint64_t(cur.ru_inblock - prev.ru_inblock);
  m.ru_oublock   = uint64_t(cur.ru_oublock - prev.ru_oublock);
  m.ru_nvcsw     = uint64_t(cur.ru_nvcsw - prev.ru_nvcsw);
  m.ru_nivcsw    = uint64_t(cur.ru_nivcsw - prev.ru_nivcsw);
  prev           = cur;
}

} // namespace

void detail::init_shm_content(aurora_metrics& out, const config& cfg)
{
  std::memset(&out, 0, sizeof(out));
  out.ran_type               = static_cast<ran_type_t>(cfg.type);
  out.collection_interval_ms = uint32_t(cfg.collection_interval.count());
  out.dl_fapi_mcs_min        = 0xff;
  out.ul_fapi_mcs_min        = 0xff;
  out.dl_fapi_prb_min = out.ul_fapi_prb_min = u32_max;
  out.dl_fapi_tbs_min = out.ul_fapi_tbs_min = u32_max;
  out.timestamp_us                          = aurora_get_current_timestamp_us();
  out.ext.version                           = AURORA_EXT_VERSION;
  out.ext.size                              = sizeof(aurora_metrics_ext);
  out.seq                                   = 0; /* even: stable */
}

static_assert(AURORA_ANOMALY_LABEL_LEN == ANOMALY_LABEL_LEN, "anomaly label length differs between SHM and module");

void detail::publish_interval(aurora_metrics& m, global_state& st)
{
  // Seqlock: readers attached to this segment must not trust a snapshot sampled while we're writing it
  // (see the seqlock comment on `struct aurora_metrics::seq` in aurora_shm.h). Everything below, through
  // the final m.timestamp_us write, is this interval's write-in-progress window.
  aurora_seq_begin_write(&m);

  const uint64_t now_ns = monotonic_ns();

  // Anomaly label of this interval, as last set by the anomaly-injector sidecar ("normal" until then).
  anomaly_module_get_label(m.ext.anomaly_label, sizeof(m.ext.anomaly_label));

  publish_flows(m, st);
  publish_harq_crc(m, st);
  publish_fapi(m, st);

  ue_totals t;
  for (unsigned slot = 0; slot != max_nof_ues; ++slot) {
    publish_mac_ue(m, st.mac_ues[slot], slot, t, now_ns, unsigned(st.cfg.collection_interval.count()));
  }
  publish_ul_phy_cell(m.ext, t);
  publish_l1_fapi(m.ext, st);
  publish_sched_cell(m.ext, st, t);
  publish_du_high(m.ext, st);
  publish_rlc(m, st);
  pdcp_totals pdcp;
  publish_pdcp(m, st, pdcp);
  publish_gtp(m, st);
  publish_aggregates(m, st, t, pdcp.drb_tx_sdu_bytes, pdcp.drb_rx_sdu_bytes);
  publish_handover_ext(m.ext, st);
  publish_rrc_ext(m.ext, st, now_ns);
  publish_meas_ext(m.ext, st);
  publish_cucp_ext(m.ext, st);
  // Without a MAC (CU, CU-CP) there are no MAC UEs: report the RRC_CONNECTED count of the CU-CP instead.
  if (m.ran_type == RAN_CU || m.ran_type == RAN_CU_CP) {
    m.kpm_metrics[0].value = m.ext.rrc.conn_cur;
  }
  publish_f1(m, st);
  publish_du_cells(m.ext, st);
  publish_cu_dus(m.ext, st);
  publish_rusage(m);
  detail::publish_bufpool(m.ext);

  if (st.cfg.thread_metrics_enabled) {
    // Collect the interval that just ended, publish it whole, then start the next one.
    aurora_thread_collect_now();
    std::memcpy(&m.thread_stats, &st.thread_buf, sizeof(m.thread_stats));
    aurora_thread_reset_interval_stats(&st.thread_buf);
  }
  m.timestamp_us = aurora_get_current_timestamp_us();

  aurora_seq_end_write(&m); // stable again -- readers polling timestamp_us may now sample this interval
}

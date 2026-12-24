// AURORA producer hooks: cheap relaxed-atomic updates of the private accumulators (see aurora_state.h).

#include "anomaly/anomaly_module.h"
#include "aurora_state.h"
#include <algorithm>
#include <cmath>
#include <utility>

using namespace ocudu;
using namespace aurora;
using namespace aurora::detail;

namespace {

/// Bytes histogram bin index, identical to OAI aurora_get_hist_bin().
unsigned byte_hist_bin(uint32_t val)
{
  if (val < 64) {
    return 0;
  }
  // bin i >= 1 covers [2^(i+5), 2^(i+6)).
  unsigned bin = 0;
  for (uint32_t v = val >> 6; v != 0; v >>= 1) {
    ++bin;
  }
  return std::min(bin, nof_hist_bins - 1);
}

global_state* st()
{
  return is_active() ? state.load(std::memory_order_acquire) : nullptr;
}

/// True if the accumulator slot is active and currently owned by this UE index (slots are shared modulo
/// max_nof_ues; late events of removed UEs must not resurrect or pollute a slot).
template <typename Acc>
bool owned_by(const Acc& acc, unsigned ue_index)
{
  return get(acc.active) && get(acc.owner) == ue_index;
}

mac_ue_acc* mac_ue(unsigned ue_index)
{
  global_state* s = st();
  if (s == nullptr) {
    return nullptr;
  }
  mac_ue_acc& u = s->mac_ues[ue_slot(ue_index)];
  return owned_by(u, ue_index) ? &u : nullptr;
}

/// Zeroes every per-interval counter and gauge of a MAC UE slot.
void reset_mac_ue(mac_ue_acc& u)
{
  for (auto* a : {&u.dl_tbs, &u.ul_tbs, &u.dl_sdu_bytes, &u.ul_sdu_bytes, &u.dl_prbs, &u.ul_prbs, &u.ul_failure_since_ns}) {
    set(*a, uint64_t{0});
  }
  for (auto* a : {&u.dl_sdus,       &u.ul_sdus,    &u.dl_retx_prbs, &u.ul_retx_prbs, &u.dl_harq_errors, &u.ul_harq_errors,
                  &u.ulsch_dtx,     &u.dl_ok,      &u.dl_nok,       &u.ul_ok,        &u.ul_nok,         &u.wb_cqi,
                  &u.ri,            &u.pmi_x1,     &u.pmi_x2,       &u.dl_mcs,       &u.ul_mcs,         &u.dl_mcs_table,
                  &u.ul_mcs_table,  &u.dl_max_mcs, &u.dl_prb_last,  &u.ul_prb_last,  &u.dl_tbs_last,    &u.ul_tbs_last,
                  &u.bsr,           &u.frame,      &u.slot,         &u.pusch_kos,    &u.pucch_kos,      &u.dl_dtx}) {
    set(*a, 0U);
  }
  for (auto& r : u.dl_rounds) {
    set(r, 0U);
  }
  for (auto& r : u.ul_rounds) {
    set(r, 0U);
  }
  for (auto& c : u.cons_nack) {
    set(c, 0U);
  }
  for (auto& bo : u.dl_bo) {
    set(bo, 0U);
  }
  for (auto* a : {&u.ssb_rsrp, &u.csirs_rsrp, &u.phr, &u.ta_update, &u.srs_ta, &u.pucch_ta}) {
    set(*a, int32_t{0});
  }
  for (auto* a : {&u.pusch_snr, &u.pucch_snr, &u.rsrp_dbm}) {
    set(*a, 0.0F);
  }
  for (auto* a : {&u.pusch_rsrp, &u.pusch_rssi, &u.pucch_rsrp, &u.pucch_rssi}) {
    a->reset();
  }
  for (auto& c : u.invalid_uci_cnt) {
    set(c, 0U);
  }
  for (auto& d : u.sched_delay_us) {
    d.reset();
  }
  set(u.ul_failure, false);
  set(u.dl_granted, false);
  set(u.ul_granted, false);
  set(u.csi_reports, 0U);
  set(u.csi_invalid_reports, 0U);
  // No CSI report received yet: every reportable quantity "not reported".
  aurora_csi_ue_stats_t none{};
  none.ri = none.li = none.wb_cqi_tb1 = none.wb_cqi_tb2 = AURORA_CSI_NOT_REPORTED;
  none.pmi_two_port = none.pmi_i11 = none.pmi_i12 = none.pmi_i13 = none.pmi_i2 = AURORA_CSI_NOT_REPORTED;
  std::lock_guard<std::mutex> lock(u.csi_mutex);
  u.csi_snapshot = none;
}

/// Refreshes the C-RNTI of an owned UE slot (it changes e.g. on reestablishment).
void touch_ue(mac_ue_acc& u, uint16_t rnti)
{
  if (rnti != 0) {
    set(u.rnti, rnti);
  }
}

} // namespace

void detail::hist_acc::record(uint32_t val, int shift)
{
  unsigned bin = shift < 0 ? byte_hist_bin(val) : std::min<unsigned>(val >> shift, nof_hist_bins - 1);
  add(bins[bin], 1U);
  add(count, 1U);
  add(sum, uint64_t{val});
  atomic_min(min_val, val);
  atomic_max(max_val, val);
}

void detail::hist_acc::drain(aurora_hist_t& out)
{
  // min/max first: a concurrent record() then lands in this interval's count with, at worst, its min/max in the
  // next interval, never with a count of zero and a sentinel min.
  uint32_t mn = take(min_val, u32_max);
  out.max_val = take(max_val);
  for (unsigned i = 0; i != nof_hist_bins; ++i) {
    out.bins[i] = take(bins[i]);
  }
  out.sum     = take(sum);
  out.count   = take(count);
  out.min_val = (out.count != 0 && mn != u32_max) ? mn : 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// Group 1.

void aurora::record_flow(flow f, uint64_t nof_bytes) noexcept
{
  global_state* s = st();
  if (s == nullptr || f >= flow::nof_flows) {
    return;
  }
  flow_acc& acc = s->flows[static_cast<unsigned>(f)];
  add(acc.bytes, nof_bytes);
  acc.hist.record(static_cast<uint32_t>(std::min<uint64_t>(nof_bytes, u32_max)));
}

// ---------------------------------------------------------------------------------------------------------------------
// MAC / scheduler.

void aurora::on_ue_created(unsigned ue_index, uint16_t rnti, unsigned pcell_pci) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  mac_ue_acc& u = s->mac_ues[ue_slot(ue_index)];
  set(u.active, false);
  reset_mac_ue(u);
  set(u.reset_starvation, true);
  set(u.rnti, rnti);
  set(u.pcell_pci, uint32_t(pcell_pci));
  set(u.owner, uint32_t(ue_index));
  u.active.store(true, std::memory_order_release);
  add(s->ue_attach, 1U);
}

void aurora::on_ue_removed(unsigned ue_index) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  unsigned slot = ue_slot(ue_index);
  if (owned_by(s->mac_ues[slot], ue_index)) {
    set(s->mac_ues[slot].active, false);
    set(s->mac_ues[slot].rnti, uint16_t{0});
  }
  for (auto& rb : s->rlc[slot]) {
    if (owned_by(rb, ue_index)) {
      set(rb.active, false);
    }
  }
  add(s->ue_detach, 1U);
}

static void on_grant(const grant_info& g, bool is_dl)
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  mac_ue_acc* up = mac_ue(g.ue_index);
  mac_ue_acc& u  = up != nullptr ? *up : s->scratch_ue;
  touch_ue(u, g.rnti);
  set(u.frame, uint32_t(g.sfn));
  set(u.slot, uint32_t(g.slot_index));
  unsigned round = std::min(g.nof_retxs, max_harq_rounds - 1);
  if (is_dl) {
    s->pdsch_mcs.record(g.mcs);
    s->pdsch_prb.record(g.nof_prbs);
    s->pdsch_tbs.record(g.tbs_bytes);
    s->hist_dl_mcs.record(g.mcs, 2);
    s->hist_dl_prb.record(g.nof_prbs, 5);
    add(u.dl_tbs, uint64_t{g.tbs_bytes});
    add(u.dl_prbs, uint64_t{g.nof_prbs});
    if (g.nof_retxs > 0) {
      add(u.dl_retx_prbs, uint32_t(g.nof_prbs));
    }
    add(u.dl_rounds[round], 1U);
    set(u.dl_mcs, uint32_t(g.mcs));
    set(u.dl_mcs_table, uint32_t(g.mcs_table));
    set(u.dl_prb_last, uint32_t(g.nof_prbs));
    set(u.dl_tbs_last, uint32_t(g.tbs_bytes));
    set(u.dl_granted, true);
  } else {
    s->pusch_mcs.record(g.mcs);
    s->pusch_prb.record(g.nof_prbs);
    s->pusch_tbs.record(g.tbs_bytes);
    s->hist_ul_mcs.record(g.mcs, 2);
    s->hist_ul_prb.record(g.nof_prbs, 5);
    add(u.ul_tbs, uint64_t{g.tbs_bytes});
    add(u.ul_prbs, uint64_t{g.nof_prbs});
    if (g.nof_retxs > 0) {
      add(u.ul_retx_prbs, uint32_t(g.nof_prbs));
    }
    add(u.ul_rounds[round], 1U);
    set(u.ul_mcs, uint32_t(g.mcs));
    set(u.ul_mcs_table, uint32_t(g.mcs_table));
    set(u.ul_prb_last, uint32_t(g.nof_prbs));
    set(u.ul_tbs_last, uint32_t(g.tbs_bytes));
    set(u.ul_granted, true);
  }
}

void aurora::on_pdsch_grant(const grant_info& grant) noexcept
{
  on_grant(grant, true);
}

void aurora::on_pusch_grant(const grant_info& grant) noexcept
{
  on_grant(grant, false);
}

void aurora::on_dl_harq_feedback(unsigned ue_index, uint16_t rnti, unsigned harq_id, harq_ack_status status) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  if (status == harq_ack_status::ack) {
    add(s->dl_harq_ack, uint64_t{1});
  } else {
    // OAI counts NACK and DTX together as "nack".
    add(s->dl_harq_nack, uint64_t{1});
  }
  mac_ue_acc* u = mac_ue(ue_index);
  if (u == nullptr) {
    return;
  }
  touch_ue(*u, rnti);
  std::atomic<uint32_t>& cons = u->cons_nack[harq_id % max_harq_ids];
  if (status == harq_ack_status::ack) {
    add(u->dl_ok, 1U);
    set(cons, 0U);
    return;
  }
  add(u->dl_nok, 1U);
  if (status == harq_ack_status::dtx) {
    add(u->dl_dtx, 1U);
  }
  uint32_t n = cons.fetch_add(1, std::memory_order_relaxed) + 1;
  atomic_max(s->dl_harq_max_cons, n);
}

void aurora::on_ul_crc(unsigned ue_index, uint16_t rnti, bool crc_ok, std::optional<float> sinr_db) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  add(crc_ok ? s->ul_crc_ok : s->ul_crc_ko, uint64_t{1});
  mac_ue_acc* u = mac_ue(ue_index);
  if (u == nullptr) {
    return;
  }
  touch_ue(*u, rnti);
  add(crc_ok ? u->ul_ok : u->ul_nok, 1U);
  if (sinr_db.has_value() && std::isfinite(*sinr_db)) {
    set(u->pusch_snr, *sinr_db);
  }
}

void aurora::on_ul_dtx(unsigned ue_index) noexcept
{
  if (mac_ue_acc* u = mac_ue(ue_index)) {
    add(u->ulsch_dtx, 1U);
  }
}

void aurora::on_harq_max_retx_failure(unsigned ue_index, bool is_dl) noexcept
{
  if (mac_ue_acc* u = mac_ue(ue_index)) {
    add(is_dl ? u->dl_harq_errors : u->ul_harq_errors, 1U);
  }
}

void aurora::on_pucch_snr(unsigned ue_index, float snr_db) noexcept
{
  if (mac_ue_acc* u = mac_ue(ue_index); u != nullptr && std::isfinite(snr_db)) {
    set(u->pucch_snr, snr_db);
  }
}

void aurora::on_ul_power(unsigned             ue_index,
                         ul_power_channel     channel,
                         std::optional<float> rsrp_dbfs,
                         std::optional<float> rssi_dbfs) noexcept
{
  if (!rsrp_dbfs.has_value() && !rssi_dbfs.has_value()) {
    return;
  }
  mac_ue_acc* u = mac_ue(ue_index);
  if (u == nullptr) {
    return;
  }
  const bool pusch = channel == ul_power_channel::pusch;
  if (rsrp_dbfs.has_value() && std::isfinite(*rsrp_dbfs)) {
    (pusch ? u->pusch_rsrp : u->pucch_rsrp).record(*rsrp_dbfs);
  }
  if (rssi_dbfs.has_value() && std::isfinite(*rssi_dbfs)) {
    (pusch ? u->pusch_rssi : u->pucch_rssi).record(*rssi_dbfs);
  }
}

void aurora::on_invalid_uci(unsigned ue_index, invalid_uci kind) noexcept
{
  auto k = static_cast<unsigned>(kind);
  if (k >= static_cast<unsigned>(invalid_uci::nof_kinds)) {
    return;
  }
  if (mac_ue_acc* u = mac_ue(ue_index)) {
    add(u->invalid_uci_cnt[k], 1U);
  }
}

void aurora::on_ta_update(unsigned ue_index, int ta_tc) noexcept
{
  if (mac_ue_acc* u = mac_ue(ue_index)) {
    set(u->ta_update, int32_t(ta_tc));
  }
}

void aurora::on_srs_ta_update(unsigned ue_index, int ta_tc) noexcept
{
  if (mac_ue_acc* u = mac_ue(ue_index)) {
    set(u->srs_ta, int32_t(ta_tc));
  }
}

void aurora::on_pucch_ta_update(unsigned ue_index, int ta_tc) noexcept
{
  if (mac_ue_acc* u = mac_ue(ue_index)) {
    set(u->pucch_ta, int32_t(ta_tc));
  }
}

void aurora::on_csi_report(unsigned ue_index, const csi_info& csi) noexcept
{
  mac_ue_acc* u = mac_ue(ue_index);
  if (u == nullptr) {
    return;
  }
  add(u->csi_reports, 1U);
  if (!csi.valid) {
    add(u->csi_invalid_reports, 1U);
    return;
  }

  // OAI-layout fields (Group 12).
  if (csi.wb_cqi) {
    set(u->wb_cqi, uint32_t(*csi.wb_cqi));
  }
  if (csi.ri) {
    set(u->ri, uint32_t(*csi.ri));
  }
  if (csi.pmi_i1) {
    set(u->pmi_x1, uint32_t(*csi.pmi_i1));
  }
  if (csi.pmi_i2) {
    set(u->pmi_x2, uint32_t(*csi.pmi_i2));
  }
  std::optional<float> best = csi.l1_rsrp_best_dbm();
  if (best) {
    set(u->rsrp_dbm, *best);
    set(csi.rsrp_from_ssb ? u->ssb_rsrp : u->csirs_rsrp, int32_t(std::lround(*best)));
  }

  // Full report (OCUDU extension).
  constexpr uint8_t     nr = AURORA_CSI_NOT_REPORTED;
  aurora_csi_ue_stats_t c{};
  c.nof_rs        = uint8_t(std::min(csi.nof_rs, csi_info::max_rs));
  c.rsrp_from_ssb = csi.rsrp_from_ssb ? 1 : 0;
  for (unsigned i = 0; i != c.nof_rs; ++i) {
    c.cri[i]         = csi.cri[i];
    c.l1_rsrp_dbm[i] = csi.l1_rsrp_dbm[i];
  }
  c.l1_rsrp_best_dbm = best ? int16_t(std::lround(*best)) : 0;
  c.ri               = csi.ri ? uint8_t(*csi.ri) : nr;
  c.li               = csi.li ? uint8_t(*csi.li) : nr;
  c.wb_cqi_tb1       = csi.wb_cqi ? uint8_t(*csi.wb_cqi) : nr;
  c.wb_cqi_tb2       = csi.wb_cqi_tb2 ? uint8_t(*csi.wb_cqi_tb2) : nr;
  c.nof_subbands_tb1 = uint8_t(std::min(csi.nof_subbands_tb1, csi_info::max_subbands));
  c.nof_subbands_tb2 = uint8_t(std::min(csi.nof_subbands_tb2, csi_info::max_subbands));
  for (unsigned i = 0; i != c.nof_subbands_tb1; ++i) {
    c.sb_cqi_diff_tb1[i] = csi.sb_cqi_diff_tb1[i];
  }
  for (unsigned i = 0; i != c.nof_subbands_tb2; ++i) {
    c.sb_cqi_diff_tb2[i] = csi.sb_cqi_diff_tb2[i];
  }
  c.pmi_type      = static_cast<uint8_t>(csi.pmi);
  c.pmi_two_port  = csi.pmi == csi_info::pmi_kind::two_port ? uint8_t(csi.pmi_two_port) : nr;
  c.pmi_i11       = csi.pmi_i1 ? uint8_t(*csi.pmi_i1) : nr;
  c.pmi_i12       = csi.pmi_i12 ? uint8_t(*csi.pmi_i12) : nr;
  c.pmi_i13       = csi.pmi_i13 ? uint8_t(*csi.pmi_i13) : nr;
  c.pmi_i2        = csi.pmi_i2 ? uint8_t(*csi.pmi_i2) : nr;
  c.t2_i12        = uint16_t(csi.t2_i12);
  c.t2_nof_layers = uint8_t(std::min(csi.t2_nof_layers, csi_info::max_t2_layers));
  for (unsigned l = 0; l != c.t2_nof_layers; ++l) {
    c.t2_i13[l]        = csi.t2_i13[l];
    c.t2_nof_coeffs[l] = uint8_t(std::min<unsigned>(csi.t2_nof_coeffs[l], csi_info::max_t2_coeffs));
    for (unsigned k = 0; k != c.t2_nof_coeffs[l]; ++k) {
      c.t2_i14[l][k] = csi.t2_i14[l][k];
      c.t2_i21[l][k] = csi.t2_i21[l][k];
      c.t2_i22[l][k] = csi.t2_i22[l][k];
    }
  }
  std::lock_guard<std::mutex> lock(u->csi_mutex);
  u->csi_snapshot = c;
}

void aurora::on_bsr(unsigned ue_index, uint32_t nof_bytes) noexcept
{
  if (mac_ue_acc* u = mac_ue(ue_index)) {
    set(u->bsr, nof_bytes);
  }
}

void aurora::on_phr(unsigned ue_index, int ph_db) noexcept
{
  if (mac_ue_acc* u = mac_ue(ue_index)) {
    set(u->phr, int32_t(ph_db));
  }
}

void aurora::on_dl_buffer_state(unsigned ue_index, unsigned lcid, uint32_t nof_bytes) noexcept
{
  mac_ue_acc* u = mac_ue(ue_index);
  if (u == nullptr) {
    return;
  }
  set(u->dl_bo[lcid % max_lcids], nof_bytes);
  uint64_t total = 0;
  for (const auto& bo : u->dl_bo) {
    total += get(bo);
  }
  record_flow(flow::mac_dl_bo, total);
}

void aurora::on_mac_dl_sdu(unsigned ue_index, uint32_t nof_bytes) noexcept
{
  record_flow(flow::rlc_mac, nof_bytes);
  if (mac_ue_acc* u = mac_ue(ue_index)) {
    add(u->dl_sdu_bytes, uint64_t{nof_bytes});
    add(u->dl_sdus, 1U);
  }
}

void aurora::on_mac_ul_sdu(unsigned ue_index, uint32_t nof_bytes) noexcept
{
  record_flow(flow::mac_rlc, nof_bytes);
  if (mac_ue_acc* u = mac_ue(ue_index)) {
    add(u->ul_sdu_bytes, uint64_t{nof_bytes});
    add(u->ul_sdus, 1U);
  }
}

void aurora::on_dl_max_mcs(unsigned ue_index, unsigned mcs) noexcept
{
  if (mac_ue_acc* u = mac_ue(ue_index)) {
    set(u->dl_max_mcs, uint32_t(mcs));
  }
}

void aurora::on_consecutive_ul_ko(unsigned ue_index, unsigned pusch_kos, unsigned pucch_kos) noexcept
{
  if (mac_ue_acc* u = mac_ue(ue_index)) {
    set(u->pusch_kos, uint32_t(pusch_kos));
    set(u->pucch_kos, uint32_t(pucch_kos));
  }
}

void aurora::on_ul_failure(unsigned ue_index, bool declared) noexcept
{
  mac_ue_acc* u = mac_ue(ue_index);
  if (u == nullptr) {
    return;
  }
  if (declared && !get(u->ul_failure)) {
    set(u->ul_failure_since_ns, monotonic_ns());
  }
  set(u->ul_failure, declared);
}

void aurora::on_scheduler_slot(unsigned                  pci,
                               std::chrono::microseconds decision_latency,
                               unsigned                  nof_cell_prbs,
                               bool                      is_dl_slot,
                               bool                      is_ul_slot) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  anomaly_module_hook_mac();
  set(s->cell_pci, uint32_t(pci));
  set(s->nof_cell_prbs, uint32_t(nof_cell_prbs));
  add(s->sched_slots, 1U);
  if (is_dl_slot) {
    add(s->dl_slots, 1U);
  }
  if (is_ul_slot) {
    add(s->ul_slots, 1U);
  }
  auto lat = static_cast<uint64_t>(std::max<int64_t>(decision_latency.count(), 0));
  add(s->sched_latency_sum_us, lat);
  atomic_max(s->sched_latency_max_us, lat);
  auto bin = std::min<uint64_t>(lat / static_cast<uint64_t>(sched_lat_hist_bin_width.count()), sched_lat_hist_bins - 1);
  add(s->sched_lat_hist[bin], 1U);
}

/// Returns the du_cells entry of cell `pci`, claiming a free one for a new cell; nullptr when every entry is taken.
static du_cell_acc* du_cell(global_state& s, unsigned pci)
{
  const uint32_t key = uint32_t(pci) + 1;
  for (du_cell_acc& c : s.du_cells) {
    uint32_t cur = c.pci_plus1.load(std::memory_order_acquire);
    if (cur == 0 && c.pci_plus1.compare_exchange_strong(cur, key, std::memory_order_acq_rel)) {
      return &c;
    }
    if (cur == key) {
      return &c;
    }
  }
  return nullptr;
}

void aurora::on_sched_cell_slot(const sched_cell_slot& slot) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  du_cell_acc* c = du_cell(*s, slot.pci);
  if (c == nullptr) {
    return;
  }
  set(c->nof_dl_prbs, uint32_t(slot.nof_dl_prbs));
  set(c->nof_ul_prbs, uint32_t(slot.nof_ul_prbs));
  add(c->sched_slots, 1U);
  if (slot.is_dl_slot) {
    add(c->dl_slots, 1U);
  }
  if (slot.is_ul_slot) {
    add(c->ul_slots, 1U);
  }
  auto lat = static_cast<uint64_t>(std::max<int64_t>(slot.decision_latency.count(), 0));
  add(c->sched_latency_sum_us, lat);
  atomic_max(c->sched_latency_max_us, lat);
  add(c->dl_grants, uint32_t(slot.dl_grants));
  add(c->ul_grants, uint32_t(slot.ul_grants));
  add(c->dl_retx_grants, uint32_t(slot.dl_retx_grants));
  add(c->ul_retx_grants, uint32_t(slot.ul_retx_grants));
  add(c->dl_prbs, uint64_t(slot.dl_prbs));
  add(c->ul_prbs, uint64_t(slot.ul_prbs));
  add(c->dl_tbs_bytes, slot.dl_tbs_bytes);
  add(c->ul_tbs_bytes, slot.ul_tbs_bytes);
  add(c->dl_mcs_sum, uint64_t(slot.dl_mcs_sum));
  add(c->ul_mcs_sum, uint64_t(slot.ul_mcs_sum));
}

void aurora::on_sched_failed_allocs(const sched_failed_allocs& failed) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  add(s->failed_dl_pdcch, uint32_t(failed.dl_pdcch));
  add(s->failed_ul_pdcch, uint32_t(failed.ul_pdcch));
  add(s->failed_common_dl_pdcch, uint32_t(failed.common_dl_pdcch));
  add(s->failed_common_ul_pdcch, uint32_t(failed.common_ul_pdcch));
  add(s->failed_uci, uint32_t(failed.uci));
  add(s->failed_fallback_uci, uint32_t(failed.fallback_uci));
}

void aurora::on_sched_delay(unsigned ue_index, sched_delay kind, std::chrono::microseconds delay) noexcept
{
  auto k = static_cast<unsigned>(kind);
  if (k >= static_cast<unsigned>(sched_delay::nof_kinds)) {
    return;
  }
  if (mac_ue_acc* u = mac_ue(ue_index)) {
    auto us = std::min<int64_t>(std::max<int64_t>(delay.count(), 0), u32_max);
    u->sched_delay_us[k].record(uint32_t(us));
  }
}

void aurora::on_ue_reconfigured(unsigned ue_index) noexcept
{
  if (global_state* s = st()) {
    (void)ue_index;
    add(s->ue_reconf, 1U);
  }
}

void aurora::on_fapi_error_indication(unsigned error_code, unsigned message_id) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  // SCF error codes 0..12 keep their own counter, anything else (vendor or future codes) is "other".
  unsigned code = error_code <= 12 ? error_code : AURORA_FAPI_ERR_CODE_OTHER;
  unsigned msg  = AURORA_FAPI_ERR_MSG_OTHER;
  // SCF FAPI message type IDs of DL_TTI.request, UL_TTI.request, UL_DCI.request and TX_Data.request.
  switch (message_id) {
    case 0x80:
      msg = AURORA_FAPI_ERR_MSG_DL_TTI;
      break;
    case 0x81:
      msg = AURORA_FAPI_ERR_MSG_UL_TTI;
      break;
    case 0x83:
      msg = AURORA_FAPI_ERR_MSG_UL_DCI;
      break;
    case 0x84:
      msg = AURORA_FAPI_ERR_MSG_TX_DATA;
      break;
    default:
      break;
  }
  add(s->fapi_err_total, 1U);
  add(s->fapi_err_code[code], 1U);
  add(s->fapi_err_msg[msg], 1U);
}

namespace {

void record_ns(stat_acc& a, std::chrono::nanoseconds d)
{
  a.record(uint32_t(std::min<int64_t>(std::max<int64_t>(d.count(), 0), u32_max)));
}

} // namespace

void aurora::on_mac_dl_slot(const mac_slot_timing& timing) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  record_ns(s->duh_lat_ns[duh_wall], timing.wall);
  record_ns(s->duh_lat_ns[duh_dequeue], timing.dequeue);
  record_ns(s->duh_lat_ns[duh_sched], timing.sched);
  const std::pair<duh_stage, const std::optional<std::chrono::nanoseconds>*> optional_stages[] = {
      {duh_dl_tti, &timing.dl_tti},
      {duh_tx_data, &timing.tx_data},
      {duh_ul_tti, &timing.ul_tti},
      {duh_slot_ind_gap, &timing.slot_ind_gap},
      {duh_rlc_pull, &timing.rlc_pull}};
  for (const auto& stage : optional_stages) {
    if (stage.second->has_value()) {
      record_ns(s->duh_lat_ns[stage.first], **stage.second);
    }
  }
  add(s->duh_vol_ctxsw, timing.vol_ctxsw);
  add(s->duh_invol_ctxsw, timing.invol_ctxsw);
  set(s->duh_slot_dur_ns, uint64_t(std::max<int64_t>(timing.slot_duration.count(), 0)));
}

void aurora::on_mac_ul_pdu(std::chrono::nanoseconds decode) noexcept
{
  if (global_state* s = st()) {
    record_ns(s->mac_ul_decode_ns, decode);
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// L1 FAPI P7 boundary.

namespace {

/// Returns the accumulator of a FAPI sector, or nullptr when AURORA is inactive or the sector is out of range.
fapi_sector_acc* fapi_sector(unsigned sector)
{
  global_state* s = st();
  if (s == nullptr || sector >= max_rc_cells) {
    return nullptr;
  }
  fapi_sector_acc& f = s->fapi_sectors[sector];
  if (get(f.valid) == 0) {
    set(f.valid, 1U);
  }
  return &f;
}

/// Wraps a slot difference into [-modulus/2, modulus/2).
int64_t wrap_slot_diff(int64_t diff, int64_t modulus)
{
  diff %= modulus;
  if (diff >= modulus / 2) {
    diff -= modulus;
  } else if (diff < -modulus / 2) {
    diff += modulus;
  }
  return diff;
}

/// Number of slots of a slot_point at a numerology (1024 SFNs).
int64_t slots_per_sfn_cycle(unsigned numerology)
{
  return int64_t{10240} << std::min(numerology, 6U);
}

uint32_t clamp_u32(int64_t v)
{
  return uint32_t(std::min<int64_t>(std::max<int64_t>(v, 0), u32_max));
}

} // namespace

void aurora::on_fapi_slot_indication(unsigned sector, uint32_t slot_count, unsigned numerology) noexcept
{
  fapi_sector_acc* f = fapi_sector(sector);
  if (f == nullptr) {
    return;
  }
  const uint64_t now = monotonic_ns();
  add(f->slot_ind, 1U);
  set(f->numerology, uint32_t(numerology));
  const uint64_t prev    = f->last_slot_count.exchange(slot_count, std::memory_order_relaxed);
  const uint64_t prev_ns = f->last_slot_ns.exchange(now, std::memory_order_relaxed);
  if (prev == std::numeric_limits<uint64_t>::max()) {
    return;
  }
  // The extended slot count wraps after 1024 HyperSFNs.
  const int64_t d = wrap_slot_diff(int64_t(slot_count) - int64_t(prev), slots_per_sfn_cycle(numerology) * 1024);
  if (d > 1) {
    add(f->slot_missed, uint32_t(d - 1));
  } else if (d <= 0) {
    add(f->slot_non_advancing, 1U);
  }
  const int64_t dt = int64_t(now - prev_ns);
  f->slot_interval_ns.record(clamp_u32(dt));
  const int64_t nominal = int64_t{1000000} >> std::min(numerology, 6U);
  const int64_t jitter  = dt - nominal * std::max<int64_t>(d, 1);
  f->slot_jitter_ns.record(clamp_u32(jitter < 0 ? -jitter : jitter));
}

void aurora::on_fapi_dl_tti_request(unsigned                                          sector,
                                    const std::array<uint16_t, fapi_nof_dl_pdu_types>& nof_pdus) noexcept
{
  if (fapi_sector_acc* f = fapi_sector(sector)) {
    add(f->dl_tti_req, 1U);
    for (unsigned i = 0; i != fapi_nof_dl_pdu_types; ++i) {
      if (nof_pdus[i] != 0) {
        add(f->dl_pdus[i], uint32_t(nof_pdus[i]));
      }
    }
  }
}

void aurora::on_fapi_ul_tti_request(unsigned                                          sector,
                                    const std::array<uint16_t, fapi_nof_ul_pdu_types>& nof_pdus) noexcept
{
  if (fapi_sector_acc* f = fapi_sector(sector)) {
    add(f->ul_tti_req, 1U);
    for (unsigned i = 0; i != fapi_nof_ul_pdu_types; ++i) {
      if (nof_pdus[i] != 0) {
        add(f->ul_pdus[i], uint32_t(nof_pdus[i]));
      }
    }
  }
}

void aurora::on_fapi_ul_dci_request(unsigned sector, unsigned nof_pdcch) noexcept
{
  if (fapi_sector_acc* f = fapi_sector(sector)) {
    add(f->ul_dci_req, 1U);
    add(f->ul_dci_pdcch, uint32_t(nof_pdcch));
  }
}

void aurora::on_fapi_tx_data_request(unsigned sector, unsigned nof_pdus, uint64_t nof_bytes) noexcept
{
  if (fapi_sector_acc* f = fapi_sector(sector)) {
    add(f->tx_data_req, 1U);
    add(f->tx_data_pdus, uint32_t(nof_pdus));
    add(f->tx_data_bytes, nof_bytes);
  }
}

void aurora::on_fapi_ul_indication(unsigned    sector,
                                   fapi_ul_ind kind,
                                   uint32_t    slot_count,
                                   uint32_t    nof_bytes,
                                   bool        ok) noexcept
{
  fapi_sector_acc* f = fapi_sector(sector);
  if (f == nullptr) {
    return;
  }
  switch (kind) {
    case fapi_ul_ind::rx_data:
      add(f->rx_data_ind, 1U);
      add(f->rx_data_bytes, uint64_t{nof_bytes});
      if (!ok) {
        add(f->rx_data_empty, 1U);
      }
      return;
    case fapi_ul_ind::srs:
      add(f->srs_ind, 1U);
      return;
    case fapi_ul_ind::crc:
      add(f->crc_ind, 1U);
      if (!ok) {
        add(f->crc_ko, 1U);
      }
      break;
    case fapi_ul_ind::uci_pusch:
    case fapi_ul_ind::uci_pucch_f0f1:
    case fapi_ul_ind::uci_pucch_f234:
      add(f->uci_ind[unsigned(kind) - unsigned(fapi_ul_ind::uci_pusch)], 1U);
      break;
  }
  // CRC/UCI lag behind the last SLOT.indication: the L1 slot advance plus its UL processing time.
  const uint64_t last = get(f->last_slot_count);
  if (last == std::numeric_limits<uint64_t>::max()) {
    return;
  }
  const int64_t cyc = slots_per_sfn_cycle(get(f->numerology));
  const int64_t lag = wrap_slot_diff(int64_t(last % uint64_t(cyc)) - int64_t(slot_count), cyc);
  f->ul_lag_slots.record(clamp_u32(lag));
}

void aurora::on_fapi_rach_indication(unsigned             sector,
                                     unsigned             nof_preambles,
                                     std::optional<float> rssi_dbfs,
                                     std::optional<float> snr_db) noexcept
{
  if (fapi_sector_acc* f = fapi_sector(sector)) {
    add(f->rach_ind, 1U);
    add(f->prach_preambles, uint32_t(nof_preambles));
    if (rssi_dbfs) {
      f->prach_rssi.record(*rssi_dbfs);
    }
    if (snr_db) {
      f->prach_snr.record(*snr_db);
    }
  }
}

void aurora::on_fapi_prach_preamble(unsigned sector, std::optional<float> pwr_dbfs, std::optional<int64_t> ta_tc) noexcept
{
  if (fapi_sector_acc* f = fapi_sector(sector)) {
    if (pwr_dbfs) {
      f->prach_pwr.record(*pwr_dbfs);
    }
    if (ta_tc) {
      f->prach_ta_tc.record(clamp_u32(*ta_tc));
    }
  }
}

void aurora::on_fapi_error_indication(unsigned sector, unsigned error_code, unsigned message_id) noexcept
{
  if (fapi_sector_acc* f = fapi_sector(sector)) {
    add(f->err_ind, 1U);
  }
  on_fapi_error_indication(error_code, message_id);
}

// ---------------------------------------------------------------------------------------------------------------------
// CU-CP.

static du_ho_acc* du_ho(global_state& s, uint64_t du_id)
{
  std::lock_guard<std::mutex> lock(s.ho_dus_mutex);
  for (auto& d : s.ho_dus) {
    if (get(d.used) && get(d.gnb_du_id) == du_id) {
      return &d;
    }
  }
  for (auto& d : s.ho_dus) {
    if (!get(d.used)) {
      set(d.gnb_du_id, du_id);
      d.used.store(true, std::memory_order_release);
      return &d;
    }
  }
  return nullptr;
}

void aurora::on_handover_attempt(uint64_t source_gnb_du_id) noexcept
{
  if (global_state* s = st()) {
    if (du_ho_acc* d = du_ho(*s, source_gnb_du_id)) {
      add(d->attempts, 1U);
      add(d->attempts_total, 1U);
    } else {
      add(s->ho_du_overflow, 1U);
    }
  }
}

void aurora::on_handover_success(uint64_t source_gnb_du_id) noexcept
{
  if (global_state* s = st()) {
    if (du_ho_acc* d = du_ho(*s, source_gnb_du_id)) {
      add(d->success, 1U);
      add(d->success_total, 1U);
    }
  }
}

void aurora::on_handover_preparation_attempt() noexcept
{
  if (global_state* s = st()) {
    add(s->ho_prep_attempts, 1U);
    add(s->ho_prep_attempts_total, 1U);
  }
}

void aurora::on_handover_preparation_success() noexcept
{
  if (global_state* s = st()) {
    add(s->ho_prep_success, 1U);
    add(s->ho_prep_success_total, 1U);
  }
}

void aurora::on_du_count(unsigned nof_dus) noexcept
{
  if (global_state* s = st()) {
    set(s->du_count, uint32_t(nof_dus));
  }
}

void aurora::on_serving_cell_rsrq(float rsrq_db) noexcept
{
  global_state* s = st();
  if (s == nullptr || !std::isfinite(rsrq_db)) {
    return;
  }
  float cur = get(s->rsrq_sum);
  while (!s->rsrq_sum.compare_exchange_weak(cur, cur + rsrq_db, std::memory_order_relaxed)) {
  }
  add(s->rsrq_count, 1U);
}

std::chrono::milliseconds aurora::collection_interval() noexcept
{
  global_state* s = st();
  return s != nullptr ? s->cfg.collection_interval : std::chrono::milliseconds{0};
}

void aurora::on_rrc_reestablishment(rrc_reest_event event) noexcept
{
  global_state* s = st();
  auto          e = static_cast<unsigned>(event);
  if (s == nullptr || e >= rrc_acc::nof_reest) {
    return;
  }
  std::lock_guard<std::mutex> lock(s->rrc.mutex);
  ++s->rrc.reest[e];
  ++s->rrc.reest_total[e];
}

void aurora::on_rrc_connection_change(int delta_connected, int delta_inactive) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  rrc_acc&                    r = s->rrc;
  std::lock_guard<std::mutex> lock(r.mutex);
  r.close_segment(monotonic_ns());
  // A release of a UE that was counted before AURORA started must not drive the count negative.
  r.conn_cur     = std::max(0, r.conn_cur + delta_connected);
  r.inactive_cur = std::max(0, r.inactive_cur + delta_inactive);
  r.conn_max     = std::max(r.conn_max, uint32_t(r.conn_cur));
  r.inactive_max = std::max(r.inactive_max, uint32_t(r.inactive_cur));
}

namespace {

aurora_meas_cell_t to_meas_cell(uint16_t pci, const meas_quantities& q)
{
  aurora_meas_cell_t c{};
  c.pci = pci;
  if (q.rsrp_dbm.has_value() && std::isfinite(*q.rsrp_dbm)) {
    c.rsrp_dbm = *q.rsrp_dbm;
    c.valid |= AURORA_MEAS_RSRP;
  }
  if (q.rsrq_db.has_value() && std::isfinite(*q.rsrq_db)) {
    c.rsrq_db = *q.rsrq_db;
    c.valid |= AURORA_MEAS_RSRQ;
  }
  if (q.sinr_db.has_value() && std::isfinite(*q.sinr_db)) {
    c.sinr_db = *q.sinr_db;
    c.valid |= AURORA_MEAS_SINR;
  }
  return c;
}

} // namespace

void aurora::on_ue_meas_report(unsigned               cu_cp_ue_index,
                               uint16_t               rnti,
                               uint16_t               serving_pci,
                               const meas_quantities& serving,
                               const meas_neighbour*  neighbours,
                               size_t                 nof_neighbours) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  if (neighbours == nullptr) {
    nof_neighbours = 0;
  }
  meas_acc&                   a = s->meas;
  std::lock_guard<std::mutex> lock(a.mutex);
  ue_meas_slot&               u = a.ues[ue_slot(cu_cp_ue_index)];
  if (!u.valid || u.last.cu_cp_ue_index != cu_cp_ue_index) {
    // New UE in the slot: nothing of the previous owner is kept.
    u             = ue_meas_slot{};
    u.valid       = true;
  }
  aurora_ue_meas_t& m = u.last;
  m.valid             = 1;
  m.cu_cp_ue_index    = cu_cp_ue_index;
  m.rnti              = rnti;
  m.serving_pci       = serving_pci;
  m.serving           = to_meas_cell(serving_pci, serving);
  m.nof_neigh         = uint16_t(std::min<size_t>(nof_neighbours, AURORA_MAX_MEAS_NEIGH));
  std::fill(std::begin(m.neigh), std::end(m.neigh), aurora_meas_cell_t{});
  ++u.nof_reports;

  ++a.reports;
  a.neigh_reports += uint32_t(nof_neighbours);
  if (m.serving.valid & AURORA_MEAS_RSRP) {
    a.serving_rsrp.record(m.serving.rsrp_dbm);
  }
  if (m.serving.valid & AURORA_MEAS_RSRQ) {
    a.serving_rsrq.record(m.serving.rsrq_db);
  }
  if (m.serving.valid & AURORA_MEAS_SINR) {
    a.serving_sinr.record(m.serving.sinr_db);
  }

  // Strongest neighbour over every entry of the report, not only the ones kept in neigh[].
  std::optional<float> best;
  for (size_t i = 0; i != nof_neighbours; ++i) {
    aurora_meas_cell_t c = to_meas_cell(neighbours[i].pci, neighbours[i].meas);
    if (i < AURORA_MAX_MEAS_NEIGH) {
      m.neigh[i] = c;
    }
    if (c.valid & AURORA_MEAS_RSRP) {
      best = best.has_value() ? std::max(*best, c.rsrp_dbm) : c.rsrp_dbm;
    }
  }
  if (best.has_value()) {
    a.neigh_best_rsrp.record(*best);
    if (m.serving.valid & AURORA_MEAS_RSRP) {
      a.ho_margin_rsrp.record(*best - m.serving.rsrp_dbm);
    }
  }
}

void aurora::on_cu_cp_snapshot(const cucp_ue_info*   ues,
                               size_t                nof_ues,
                               const cucp_cell_info* cells,
                               size_t                nof_cells,
                               const ngap_amf_info*  amfs,
                               size_t                nof_amfs) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  nof_ues   = ues != nullptr ? std::min<size_t>(nof_ues, max_nof_ues) : 0;
  nof_cells = cells != nullptr ? std::min<size_t>(nof_cells, AURORA_MAX_CUCP_CELLS) : 0;
  nof_amfs  = amfs != nullptr ? std::min<size_t>(nof_amfs, AURORA_MAX_AMFS) : 0;

  // Distinct masked IMEISVs. At most max_nof_ues entries, at the collection rate.
  std::array<uint64_t, max_nof_ues> imeisvs;
  size_t                            nof_imeisvs = 0;
  for (size_t i = 0; i != nof_ues; ++i) {
    if (ues[i].masked_imeisv.has_value()) {
      imeisvs[nof_imeisvs++] = *ues[i].masked_imeisv;
    }
  }
  std::sort(imeisvs.begin(), imeisvs.begin() + nof_imeisvs);
  const auto distinct_imeisvs =
      uint32_t(std::unique(imeisvs.begin(), imeisvs.begin() + nof_imeisvs) - imeisvs.begin());

  {
    cucp_acc&                   c = s->cucp;
    std::lock_guard<std::mutex> lock(c.mutex);
    c.nof_ues      = uint32_t(nof_ues);
    c.imeisv_count = distinct_imeisvs;
    for (size_t i = 0; i != nof_ues; ++i) {
      aurora_cucp_ue_t& o = c.ues[i];
      o                   = aurora_cucp_ue_t{};
      o.valid             = 1;
      o.cu_cp_ue_index    = ues[i].cu_cp_ue_index;
      o.rnti              = ues[i].rnti;
      o.pci               = ues[i].pci;
      o.gnb_du_id         = ues[i].gnb_du_id;
      o.rrc_state         = ues[i].rrc_state;
      o.has_imeisv        = ues[i].masked_imeisv.has_value() ? 1 : 0;
      o.masked_imeisv     = ues[i].masked_imeisv.value_or(0);
    }
    c.nof_cells = uint32_t(nof_cells);
    for (size_t i = 0; i != nof_cells; ++i) {
      aurora_cucp_cell_t& o = c.cells[i];
      o                     = aurora_cucp_cell_t{};
      o.valid               = 1;
      o.gnb_du_id           = cells[i].gnb_du_id;
      o.nci                 = cells[i].nci;
      o.plmn                = cells[i].plmn_bcd;
      o.pci                 = cells[i].pci;
    }
    c.nof_amfs = uint32_t(nof_amfs);
    for (size_t i = 0; i != nof_amfs; ++i) {
      amf_snapshot& o = c.amfs[i];
      o               = amf_snapshot{};
      o.amf_index     = amfs[i].amf_index;
      const size_t n  = std::min(amfs[i].amf_name.size(), sizeof(o.name) - 1);
      std::copy_n(amfs[i].amf_name.data(), n, o.name);
      o.connected                  = amfs[i].connected;
      o.totals.pdu_requested       = amfs[i].pdu_requested;
      o.totals.pdu_setup           = amfs[i].pdu_setup;
      o.totals.pdu_failed          = amfs[i].pdu_failed;
      o.totals.cn_paging           = amfs[i].cn_paging;
      o.totals.pdu_failed_by_cause = amfs[i].pdu_failed_by_cause;
    }
  }

  // Free the measurement slots of the UEs that are gone.
  std::lock_guard<std::mutex> lock(s->meas.mutex);
  for (ue_meas_slot& u : s->meas.ues) {
    if (!u.valid) {
      continue;
    }
    bool present = false;
    for (size_t i = 0; i != nof_ues && !present; ++i) {
      present = ues[i].cu_cp_ue_index == u.last.cu_cp_ue_index;
    }
    if (!present) {
      u = ue_meas_slot{};
    }
  }
}

void aurora::on_amf_connection(unsigned amf_index, bool connected) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  const unsigned slot = amf_index % AURORA_MAX_AMFS;
  const uint32_t prev = s->cucp.amf_state[slot].exchange(connected ? 2U : 1U, std::memory_order_relaxed);
  if (connected && prev != 2U) {
    add(s->cucp.amf_up[slot], 1U);
  } else if (!connected && prev == 2U) {
    add(s->cucp.amf_down[slot], 1U);
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// RLC.

void aurora::rlc_bearer_created(unsigned ue_index, unsigned rb_index, rlc_mode mode) noexcept
{
  global_state* s = st();
  if (s == nullptr || rb_index >= max_rbs_per_ue) {
    return;
  }
  rlc_bearer_acc& rb = s->rlc[ue_slot(ue_index)][rb_index];
  set(rb.active, false);
  for (auto& c : rb.c) {
    set(c, uint64_t{0});
  }
  for (auto& g : rb.g) {
    set(g, 0U);
  }
  rb.tx_sdu_lat_us.reset();
  rb.rx_sdu_lat_us.reset();
  rb.pull_lat_ns.reset();
  set(rb.mode, static_cast<uint32_t>(mode));
  set(rb.owner, uint32_t(ue_index));
  rb.active.store(true, std::memory_order_release);
}

static rlc_bearer_acc* rlc_bearer(unsigned ue_index, unsigned rb_index)
{
  global_state* s = st();
  if (s == nullptr || rb_index >= max_rbs_per_ue) {
    return nullptr;
  }
  rlc_bearer_acc& rb = s->rlc[ue_slot(ue_index)][rb_index];
  return owned_by(rb, ue_index) ? &rb : nullptr;
}

void aurora::rlc_add(unsigned ue_index, unsigned rb_index, rlc_counter c, uint64_t value) noexcept
{
  if (c >= rlc_counter::nof_counters) {
    return;
  }
  if (rlc_bearer_acc* rb = rlc_bearer(ue_index, rb_index)) {
    add(rb->c[static_cast<unsigned>(c)], value);
  }
}

void aurora::rlc_set(unsigned ue_index, unsigned rb_index, rlc_gauge g, uint32_t value) noexcept
{
  if (g >= rlc_gauge::nof_gauges) {
    return;
  }
  if (rlc_bearer_acc* rb = rlc_bearer(ue_index, rb_index)) {
    set(rb->g[static_cast<unsigned>(g)], value);
  }
}

void aurora::rlc_tx_sdu_latency(unsigned ue_index, unsigned rb_index, uint32_t latency_us) noexcept
{
  if (rlc_bearer_acc* rb = rlc_bearer(ue_index, rb_index)) {
    rb->tx_sdu_lat_us.record(latency_us);
  }
}

void aurora::rlc_rx_sdu_latency(unsigned ue_index, unsigned rb_index, uint32_t latency_us) noexcept
{
  if (rlc_bearer_acc* rb = rlc_bearer(ue_index, rb_index)) {
    rb->rx_sdu_lat_us.record(latency_us);
  }
}

void aurora::rlc_pull_latency(unsigned ue_index, unsigned rb_index, uint32_t latency_ns) noexcept
{
  global_state* s = st();
  if (s == nullptr || rb_index >= max_rbs_per_ue) {
    return;
  }
  rlc_bearer_acc& rb = s->rlc[ue_slot(ue_index)][rb_index];
  if (!owned_by(rb, ue_index)) {
    return;
  }
  rb.pull_lat_ns.record(latency_ns);
  unsigned bin = std::min(latency_ns / 1000U, uint32_t(AURORA_RLC_PULL_LAT_BINS - 1));
  add(s->rlc_pull_hist[bin], 1U);
  s->rlc_pull_ns.record(latency_ns);
}

void aurora::rlc_hook_anomaly() noexcept
{
  if (is_active()) {
    anomaly_module_hook_rlc();
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// PDCP.

void aurora::pdcp_bearer_created(unsigned ue_index, unsigned rb_index, rlc_mode mode) noexcept
{
  global_state* s = st();
  if (s == nullptr || rb_index >= max_rbs_per_ue) {
    return;
  }
  pdcp_bearer_acc& rb = s->pdcp[ue_slot(ue_index)][rb_index];
  set(rb.active, false);
  for (auto& c : rb.c) {
    set(c, uint64_t{0});
  }
  set(rb.latency_sum_ns, uint64_t{0});
  set(rb.sojourn_sum_ns, uint64_t{0});
  set(rb.latency_count, 0U);
  set(rb.sojourn_count, 0U);
  set(rb.sojourn_max_ns, uint64_t{0});
  rb.rx_proc_ns.reset();
  rb.rx_sojourn_ns.reset();
  set(rb.mode, static_cast<uint32_t>(mode));
  set(rb.owner, uint32_t(ue_index));
  rb.active.store(true, std::memory_order_release);
}

static pdcp_bearer_acc* pdcp_bearer(unsigned ue_index, unsigned rb_index)
{
  global_state* s = st();
  if (s == nullptr || rb_index >= max_rbs_per_ue) {
    return nullptr;
  }
  pdcp_bearer_acc& rb = s->pdcp[ue_slot(ue_index)][rb_index];
  return owned_by(rb, ue_index) ? &rb : nullptr;
}

void aurora::pdcp_bearer_removed(unsigned ue_index, unsigned rb_index) noexcept
{
  if (pdcp_bearer_acc* rb = pdcp_bearer(ue_index, rb_index)) {
    set(rb->active, false);
  }
}

void aurora::pdcp_add(unsigned ue_index, unsigned rb_index, pdcp_counter c, uint64_t value) noexcept
{
  if (c >= pdcp_counter::nof_counters) {
    return;
  }
  if (pdcp_bearer_acc* rb = pdcp_bearer(ue_index, rb_index)) {
    add(rb->c[static_cast<unsigned>(c)], value);
  }
}

void aurora::pdcp_tx_proc_latency(unsigned ue_index, unsigned rb_index, uint64_t proc_latency_ns) noexcept
{
  if (pdcp_bearer_acc* rb = pdcp_bearer(ue_index, rb_index)) {
    add(rb->latency_sum_ns, proc_latency_ns);
    add(rb->latency_count, 1U);
  }
}

void aurora::pdcp_tx_sojourn(unsigned ue_index, unsigned rb_index, uint64_t sojourn_ns) noexcept
{
  if (pdcp_bearer_acc* rb = pdcp_bearer(ue_index, rb_index)) {
    add(rb->sojourn_sum_ns, sojourn_ns);
    add(rb->sojourn_count, 1U);
    atomic_max(rb->sojourn_max_ns, sojourn_ns);
  }
}

void aurora::pdcp_rx_proc_latency(unsigned ue_index, unsigned rb_index, uint64_t proc_latency_ns) noexcept
{
  if (pdcp_bearer_acc* rb = pdcp_bearer(ue_index, rb_index)) {
    rb->rx_proc_ns.record(proc_latency_ns);
  }
}

void aurora::pdcp_rx_sojourn(unsigned ue_index, unsigned rb_index, uint64_t sojourn_ns) noexcept
{
  if (pdcp_bearer_acc* rb = pdcp_bearer(ue_index, rb_index)) {
    rb->rx_sojourn_ns.record(sojourn_ns);
  }
}

void aurora::pdcp_hook_anomaly() noexcept
{
  if (is_active()) {
    anomaly_module_hook_pdcp();
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// GTP-U.

int aurora::gtp_tunnel_created(unsigned ue_index, uint32_t local_teid, uint32_t peer_teid) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return -1;
  }
  for (unsigned i = 0; i != max_gtp_tunnels; ++i) {
    gtp_tunnel_acc& t        = s->gtp[ue_slot(ue_index)][i];
    bool            expected = false;
    // Claim a free slot; it becomes visible to hooks/publisher only once owner and identity are set.
    if (!t.active.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
      continue;
    }
    set(t.owner, u32_max);
    for (auto& c : t.c) {
      set(c, uint64_t{0});
    }
    set(t.latency_sum_ns, uint64_t{0});
    set(t.latency_count, 0U);
    set(t.teid_local, local_teid);
    set(t.teid_peer, peer_teid);
    set(t.qfi, 0U);
    t.owner.store(uint32_t(ue_index), std::memory_order_release);
    return static_cast<int>(i);
  }
  return -1;
}

static gtp_tunnel_acc* gtp_tunnel(unsigned ue_index, unsigned tunnel_index)
{
  global_state* s = st();
  if (s == nullptr || tunnel_index >= max_gtp_tunnels) {
    return nullptr;
  }
  gtp_tunnel_acc& t = s->gtp[ue_slot(ue_index)][tunnel_index];
  return owned_by(t, ue_index) ? &t : nullptr;
}

void aurora::gtp_tunnel_removed(unsigned ue_index, unsigned tunnel_index) noexcept
{
  if (gtp_tunnel_acc* t = gtp_tunnel(ue_index, tunnel_index)) {
    set(t->owner, u32_max);
    t->active.store(false, std::memory_order_release);
  }
}

void aurora::gtp_set_qfi(unsigned ue_index, unsigned tunnel_index, uint8_t qfi) noexcept
{
  if (gtp_tunnel_acc* t = gtp_tunnel(ue_index, tunnel_index)) {
    set(t->qfi, uint32_t(qfi));
  }
}

void aurora::gtp_add(unsigned ue_index, unsigned tunnel_index, gtp_counter c, uint64_t value) noexcept
{
  if (c >= gtp_counter::nof_counters) {
    return;
  }
  if (gtp_tunnel_acc* t = gtp_tunnel(ue_index, tunnel_index)) {
    add(t->c[static_cast<unsigned>(c)], value);
  }
}

void aurora::gtp_unknown_teid() noexcept
{
  if (global_state* s = st()) {
    add(s->gtp_unknown_teid, uint64_t{1});
  }
}

void aurora::gtp_tx_latency(unsigned ue_index, unsigned tunnel_index, uint64_t proc_latency_ns) noexcept
{
  if (gtp_tunnel_acc* t = gtp_tunnel(ue_index, tunnel_index)) {
    add(t->latency_sum_ns, proc_latency_ns);
    add(t->latency_count, 1U);
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// F1-C (F1AP).
// ---------------------------------------------------------------------------------------------------------------------

namespace {

/// Index in f1c_acc::procs of the request/response procedures, -1 for the others.
int f1c_proc_index(f1c_proc proc)
{
  switch (proc) {
    case f1c_proc::f1_setup:
      return 0;
    case f1c_proc::ue_ctx_setup:
      return 1;
    case f1c_proc::ue_ctx_mod:
      return 2;
    case f1c_proc::ue_ctx_release:
      return 3;
    default:
      return -1;
  }
}

void f1c_track_request(f1c_acc& f, unsigned proc, uint64_t key, uint64_t now_ns)
{
  std::lock_guard<std::mutex> lock(f.pending_mutex);
  f1c_pending_request*        free_entry = nullptr;
  for (f1c_pending_request& p : f.pending) {
    if (p.valid && p.proc == proc && p.key == key) {
      // Repeated request: restart the measurement.
      p.start_ns = now_ns;
      return;
    }
    if (!p.valid && free_entry == nullptr) {
      free_entry = &p;
    }
  }
  // When the table is full the request is not timed.
  if (free_entry != nullptr) {
    *free_entry = {true, proc, key, now_ns};
  }
}

std::optional<uint64_t> f1c_complete_request(f1c_acc& f, unsigned proc, uint64_t key, uint64_t now_ns)
{
  std::lock_guard<std::mutex> lock(f.pending_mutex);
  for (f1c_pending_request& p : f.pending) {
    if (p.valid && p.proc == proc && p.key == key) {
      p.valid = false;
      return now_ns >= p.start_ns ? now_ns - p.start_ns : 0;
    }
  }
  return std::nullopt;
}

} // namespace

void aurora::on_f1c_message(const f1c_msg_info& msg) noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return;
  }
  f1c_acc&       f = s->f1c;
  const unsigned d = static_cast<unsigned>(msg.dir);
  add(f.msgs[d], uint64_t{1});
  add(f.bytes[d], uint64_t{msg.nof_bytes});
  atomic_max(f.bytes_max[d], msg.nof_bytes);

  const bool initiating = msg.outcome == f1c_outcome::initiating;
  switch (msg.proc) {
    case f1c_proc::ul_rrc:
    case f1c_proc::dl_rrc:
      add(f.rrc_msgs[d], uint64_t{1});
      add(f.rrc_bytes[d], uint64_t{msg.nof_bytes});
      break;
    case f1c_proc::init_ul_rrc:
      add(f.init_ul_rrc, 1U);
      break;
    case f1c_proc::paging:
      add(f.paging, 1U);
      break;
    case f1c_proc::ue_ctx_release_req:
      add(f.ue_ctx_release_req, 1U);
      break;
    case f1c_proc::reset:
      if (initiating) {
        add(f.resets, 1U);
      }
      break;
    case f1c_proc::error_indication:
      add(f.error_indications, 1U);
      break;
    default:
      break;
  }

  const int p = f1c_proc_index(msg.proc);
  if (p < 0) {
    return;
  }
  f1c_proc_acc&  pa  = f.procs[p];
  const uint64_t now = monotonic_ns();
  if (initiating) {
    add(pa.attempts, 1U);
    if (msg.key) {
      f1c_track_request(f, unsigned(p), *msg.key, now);
    }
    return;
  }
  add(msg.outcome == f1c_outcome::successful ? pa.success : pa.failure, 1U);
  if (msg.key) {
    if (std::optional<uint64_t> latency_ns = f1c_complete_request(f, unsigned(p), *msg.key, now)) {
      pa.latency_us.record(uint32_t(std::min<uint64_t>(*latency_ns / 1000U, u32_max)));
    }
  }
}

void aurora::on_f1c_decode_error(f1c_dir /* dir */) noexcept
{
  if (global_state* s = st()) {
    add(s->f1c.decode_errors, 1U);
  }
}

void aurora::on_f1c_link_up() noexcept
{
  if (global_state* s = st()) {
    add(s->f1c.links_up, 1U);
  }
}

void aurora::on_f1c_link_down() noexcept
{
  if (global_state* s = st()) {
    uint32_t cur = s->f1c.links_up.load(std::memory_order_relaxed);
    while (cur != 0 && !s->f1c.links_up.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed)) {
    }
  }
}

static f1c_du_acc* f1c_du(int du_slot)
{
  global_state* s = st();
  if (s == nullptr || du_slot < 0 || du_slot >= int(AURORA_MAX_F1C_DUS)) {
    return nullptr;
  }
  return &s->f1c_dus[unsigned(du_slot)];
}

int aurora::on_f1c_du_open() noexcept
{
  global_state* s = st();
  if (s == nullptr) {
    return -1;
  }
  for (unsigned i = 0; i != AURORA_MAX_F1C_DUS; ++i) {
    f1c_du_acc& d    = s->f1c_dus[i];
    bool        used = false;
    if (d.used.compare_exchange_strong(used, true, std::memory_order_acq_rel)) {
      set(d.gnb_du_id, uint64_t{0});
      set(d.link_up, 0U);
      for (unsigned dir = 0; dir != 2; ++dir) {
        set(d.msgs[dir], uint64_t{0});
        set(d.bytes[dir], uint64_t{0});
        set(d.rrc_msgs[dir], uint64_t{0});
      }
      return int(i);
    }
  }
  return -1;
}

void aurora::on_f1c_du_close(int du_slot) noexcept
{
  if (f1c_du_acc* d = f1c_du(du_slot)) {
    set(d->link_up, 0U);
    d->used.store(false, std::memory_order_release);
  }
}

void aurora::on_f1c_du_id(int du_slot, uint64_t gnb_du_id) noexcept
{
  if (f1c_du_acc* d = f1c_du(du_slot)) {
    set(d->gnb_du_id, gnb_du_id);
  }
}

void aurora::on_f1c_du_link_up(int du_slot) noexcept
{
  if (f1c_du_acc* d = f1c_du(du_slot)) {
    set(d->link_up, 1U);
  }
}

void aurora::on_f1c_du_message(int du_slot, f1c_dir dir, f1c_proc proc, uint32_t nof_bytes) noexcept
{
  f1c_du_acc* d = f1c_du(du_slot);
  if (d == nullptr) {
    return;
  }
  const unsigned i = static_cast<unsigned>(dir) & 1U;
  add(d->msgs[i], uint64_t{1});
  add(d->bytes[i], uint64_t(nof_bytes));
  if (proc == f1c_proc::dl_rrc || proc == f1c_proc::ul_rrc || proc == f1c_proc::init_ul_rrc) {
    add(d->rrc_msgs[i], uint64_t{1});
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// E1AP UE links (CU-UP UE -> CU-CP UE).
// ---------------------------------------------------------------------------------------------------------------------

void aurora::on_e1ap_cu_cp_ue(unsigned cu_cp_ue_index, uint64_t cu_cp_ue_e1ap_id) noexcept
{
  if (global_state* s = st()) {
    e1ap_cucp_link& l = s->cucp_e1ap[cu_cp_ue_e1ap_id % max_nof_ues];
    set(l.cu_cp_ue_index, uint32_t(cu_cp_ue_index));
    l.e1ap_id_plus1.store(cu_cp_ue_e1ap_id + 1, std::memory_order_release);
  }
}

void aurora::on_e1ap_cu_up_ue(unsigned cu_up_ue_index, uint64_t cu_cp_ue_e1ap_id) noexcept
{
  if (global_state* s = st()) {
    set(s->cu_up_e1ap_plus1[ue_slot(cu_up_ue_index)], cu_cp_ue_e1ap_id + 1);
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// F1-U (NR-U).
// ---------------------------------------------------------------------------------------------------------------------

void aurora::on_f1u_event(f1u_side side, f1u_event event, uint32_t count) noexcept
{
  global_state* s = st();
  if (s == nullptr || event >= f1u_event::nof_events) {
    return;
  }
  // Count every NR-U PDU once: on the CU-UP side when this process has a CU-UP, on the DU side otherwise.
  const ran_type t         = s->cfg.type;
  const bool     has_cu_up = t == ran_type::gnb || t == ran_type::cu || t == ran_type::cu_up;
  if (side == f1u_side::du && has_cu_up) {
    return;
  }
  add(s->f1u.events[static_cast<unsigned>(event)], uint64_t{count});
}

# AURORA in OCUDU

Port of the OAI `openair2/AURORA` RAN metrics framework and `openair2/ANOMALY` fault injector.

Every OCUDU application (`gnb`, `odu`, `ocu`, `ocucp`, `ocuup`) can publish a live snapshot of RAN, process,
thread and (through the reader sidecar) host/container metrics into a System V shared-memory segment. The segment
holds `struct aurora_metrics` (`lib/aurora/aurora_shm.h`). Its layout is byte-identical to the OAI one, so existing
consumers attach unchanged.

## Enabling

Add an `aurora` section to the application YAML (see `configs/aurora.yml`):

```yaml
aurora:
  enable: true
  collection_interval_ms: 100      # publication period
  shm_key: 0xDEADBEEF              # unique per process on the host
  ran_type: auto                   # auto = from the application (gnb/du/cu/cu_cp/cu_up)
  thread_metrics_enabled: true
  thread_metrics_backend: auto     # auto (eBPF, fallback procfs) | ebpf | procfs
  thread_metrics_whitelist: ""     # empty = OCUDU default list (see below)
  anomaly_enabled: true            # TCP control server on 127.0.0.1:(47010 + ran_type)
  # cpus: 15                       # aurora_reset publisher CPUs (default: expert_execution main_pool_cpus)
```

The same options are available on the command line, for example `gnb ... aurora --enable true --shm_key 0x1234`.

**Use a different `shm_key` for every process on a host** (e.g. DU, CU-CP and CU-UP).
- AURORA refuses to start if another live process is attached to a segment with the same key, and logs an error.
- A stale segment left behind by a crashed process is replaced.
- The segment is created with mode `0644`; readers attach it read-only.

## E3 interface (dApps)

With `e3_enable: true`, each process also runs an E3 agent. The agent serves the same snapshot to dApps of the NVIDIA
dApp framework (aerial-sample-apps E3 Manager) as RAN function `100` (`AURORA_KPM`), next to the cuBB `NVIDIA_L1`
agent. See [`e3/README.md`](e3/README.md) for the service model, the telemetry identifiers and the E3 Manager
configuration.

## Reading

`build/utils/aurora_reader/aurora_reader`:

```bash
aurora_reader [app_config.yml] [--shm-key HEX] [--ran-type gnb|du|cu|cu_cp|cu_up] [--interval MS]
              [--output FILE.csv] [--samples N] [--once] [--csv-ho-dus N] [--csv-cucp-cells N]
              [--ue-output FILE.csv] [--rb-output FILE.csv]
              [--infra-enabled yes --infra-backend auto|procfs|ebpf --infra-container NAME
               --infra-pod-uid UID --infra-proc-name COMM
               --infra-host-proc /host --infra-host-sys /host --infra-nics IF|BDF,... --infra-nic-filter P,...]
```

- It reads `shm_key`, `collection_interval_ms` and `ran_type` from the `aurora:` section of the given YAML.
- The RAN type defaults to the one published by the process, so `--ran-type` is optional.
- The CSV columns and per-role column gating are unchanged from OAI.
- `--csv-ho-dus N` (1..16, default 4) sets the number of per-DU handover column blocks `ho_du<k>_*`, and
  `--csv-cucp-cells N` (1..16, default 4) the number of served cell blocks `cucp_cell<k>_*`. SHM and E3 always carry
  all 16. The defaults keep the column positions of earlier CSV files; a larger value adds columns in the middle of
  the row, so files written with different values do not line up.
- Container auto-discovery for the infra sidecar matches the OCUDU docker-compose names: `ocudu_gnb`, `ocudu_cu`,
  `ocudu_du`, `ocudu_cu_cp` and `ocudu_cu_up`.

## Sidecar container (`docker/aurora_reader/`)

Build from the repository root:

```bash
docker build -f docker/aurora_reader/Dockerfile -t ocudu/aurora_reader .
```

- **Base image.** Multi-stage on Debian bookworm, which ships libbpf 1.1, bpftool and clang, so the eBPF infra backend
  is built in. The runtime image is about 176 MB.
- **What gets built.** Only `lib/aurora` and `aurora_reader`, through the standalone superproject
  `docker/aurora_reader/CMakeLists.txt`.
- **Build context.** `Dockerfile.dockerignore` limits it to the four source directories (about 4 MB), even with a build
  tree in the repo.

With docker-compose, run from `docker/`:

```bash
docker compose -f docker-compose.yml -f aurora_reader/docker-compose.aurora.yml up
```

- The override joins the gNB IPC namespace (`ipc: service:gnb`, with `gnb` set to `ipc: shareable`). It also runs the
  sidecar with `pid: host` and privileged mode, and mounts the host `/proc`, `/sys`, the docker socket, BTF and tracefs
  for the infra backends.
- CSV files go to `docker/aurora-data/`.
- The gNB config must contain `aurora: { enable: true, shm_key: ... }` with the same key as `AURORA_SHM_KEY`.
- For split deployments, add one sidecar per RAN container, each with its own `ipc: service:<name>`,
  `AURORA_SHM_KEY` and `AURORA_INFRA_CONTAINER`.

The entrypoint (`aurora-sidecar`) builds the `aurora_reader` command line from environment variables:
- `AURORA_CONFIG`, `AURORA_SHM_KEY`, `AURORA_RAN_TYPE`, `AURORA_INTERVAL_MS`, `AURORA_SAMPLES`, `AURORA_OUTPUT`;
- `AURORA_INFRA`, `AURORA_INFRA_BACKEND`, `AURORA_INFRA_CONTAINER`, `AURORA_INFRA_INTERVAL`, `AURORA_HOST_PREFIX`;
- `AURORA_INFRA_POD_UID` and `AURORA_INFRA_PROC_NAME` (Kubernetes: the RAN container is the one in the pod's cgroup
  whose process has this name, e.g. `odu` or `ocu`; set the UID from the downward API `metadata.uid`). The pod
  cgroup is found under `<AURORA_HOST_PREFIX>/sys/fs/cgroup` for both the cgroupfs and the systemd cgroup driver;
- `AURORA_INFRA_GPU` (`yes`: NVIDIA GPU metrics through `nvidia-smi`, needs `AURORA_INFRA=yes` and the NVIDIA
  runtime with `NVIDIA_DRIVER_CAPABILITIES` including `utility`);
- `AURORA_AERIAL_URL`, `AURORA_AERIAL_CELLS`, `AURORA_AERIAL_INTERVAL` and `AURORA_AERIAL_TIMEOUT` (Aerial L1
  Prometheus scrape, see [Aerial L1 scrape](#aerial-l1-scrape));
- `AURORA_INFRA_NICS` and `AURORA_INFRA_NIC_FILTER`, read by `aurora_reader` itself (see [Platform metrics](#platform-metrics));
- `AURORA_WAIT_S`.

`AURORA_WARMUP_S` (or `--warmup <s>`) is read by `aurora_reader` itself: the samples of the first `<s>` seconds after
the RAN process' first publication are dropped, from CSV and InfluxDB alike (e.g. until the cell is up and the UEs are
attached again after a restart; `anomaly-ctl` relies on it).

It waits until the RAN process has created its segment, so the start order does not matter. Arguments given to the
container are passed to `aurora_reader` unchanged, e.g. `docker run ... ocudu/aurora_reader --once`.

### InfluxDB output

`aurora_reader` can send every sample to InfluxDB instead of, or as well as, the CSV file, through a Telegraf in the
same pod (`inputs.socket_listener` with `data_format = "influx"`, `outputs.influxdb_v2`). Telegraf batches the writes,
retries while InfluxDB is unreachable and holds the token.

| Option | Environment | Default |
|--------|-------------|---------|
| `--output-mode csv\|influx\|both` | `AURORA_OUTPUT_MODE` | `csv` |
| `--influx-url udp://host:port\|tcp://host:port\|unix:///path` | `AURORA_INFLUX_URL` | `udp://127.0.0.1:8094` |
| `--influx-tag k=v` (repeatable) | `AURORA_INFLUX_TAGS=k=v,k=v` | none |
| `--influx-per-bearer`, `--no-influx-per-bearer` | | on |
| `--influx-per-ue`, `--no-influx-per-ue` | | on |
| `--ue-output FILE` (per-UE CSV) | `AURORA_UE_OUTPUT` | none |
| `--rb-output FILE` (per-bearer CSV) | `AURORA_RB_OUTPUT` | none |

- One point per sample and measurement, timestamped with `timestamp_us` (nanosecond precision in the line protocol).
  The fields are the CSV columns, with the same values; empty and non-finite values are left out.
- Every point carries `source=aurora`, `ran_component=<gnb|du|cu|cu-cp|cu-up>`, the extra tags and
  `serving_cell_pci`: the PCI of the cell the DU (or gNB) schedules, or of the only cell served to a CU-CP. A CU-CP
  with several cells leaves the tag out (its per-UE points carry the UE's PCell as `pci`). `--serving-cell-pci <n>`
  (`AURORA_SERVING_CELL_PCI`) sets it instead.
- Field keys read `<LAYER>[_<DIR>]_<kpi>` (see `utils/aurora_reader/aurora_reader_names.h`); the CSV keeps the column
  names. `LAYER` is the RAN layer or source: `PHY`, `FH` (Aerial NIC), `FAPI`, `MAC`, `DUHIGH`, `RLC`, `PDCP`, `F1U`,
  `F1AP`, `GTPU`, `NGAP`, `RRC`, `CUCP`, `HO`, `MEAS`, `KPM`, `RC`, or `PLATFORM` (host, container, process, threads,
  flows, buffer pools, GPU power). `DIR` is `DL` or `UL` for a KPI of one link direction: an explicit `dl`/`ul` in the
  column name, else the channel or side (PDSCH, CQI, RI, PMI: DL; PUSCH, PUCCH, PRACH, SRS, BSR, PHR, TA, CRC, UCI:
  UL; PDCP and RLC tx: DL, rx: UL; GTP-U on N3 rx: DL, tx: UL; fronthaul tx: DL, rx: UL). `kpi` is the rest of the
  column name without its layer word; `mbps` reads `throughput_mbps`. E.g. `mac_dl_mcs_avg` is `MAC_DL_mcs_avg`,
  Aerial `dl_mbps` is `PHY_DL_throughput_mbps`, `pdcp_dl_mbps` is `PDCP_DL_throughput_mbps`, KPM `DRB.UEThpDl` is
  `KPM_DL_DRB.UEThp`. Where two columns differ only by the layer word (`bsr_avg`, `mac_bsr_avg`), the one with it keeps
  it (`MAC_UL_bsr_avg`, `MAC_UL_mac_bsr_avg`). `aurora_anomaly` keeps `anomaly_label`.
- Several cells or DUs: a DU with several cells, or a CU-CP with several cells, leaves `serving_cell_pci` out of its
  aggregate points (they sum every cell). The DU then sends one `aurora_du_cell` point per cell (tag `pci`) and tags
  every `aurora_ue` point with the UE's PCell (`pci`); the CU sends one `aurora_cu_du` point per DU (tag `gnb_du_id`).
  The CU joins the PDCP and GTP-U traffic of a CU-UP UE to its DU through the gNB-CU-CP UE E1AP ID, which needs the
  CU-CP and the CU-UP in one process (`ran_type` cu or gnb); a CU-UP-only process reports no DU.
- Measurements, by CSV column prefix (the last column gives the field key before the renaming above):

| Measurement | Columns | Extra tag | Field key |
|-------------|---------|-----------|-----------|
| `aurora_flow` | Group 1 flows (`bhtx_in_*` ... `mac_dl_bo*`) | `flow` | column suffix (`bytes`, `pkts`, ...) |
| `aurora_thread` | `THREAD_<name>_*` | `thread` (name; `<name>_<tid>` for a repeated name) | metric (`total_events`, ...) |
| `aurora_kpm` | `kpm_*` | | KPM name (`RRU.PrbTotDl`, ...) |
| `aurora_f1c`, `aurora_f1u`, `aurora_rlc`, `aurora_pdcp`, `aurora_gtp`, `aurora_handover`, `aurora_rc`, `aurora_csi`, `aurora_rusage`, `aurora_infra`, `aurora_phy`, `aurora_sched`, `aurora_du_high`, `aurora_rrc`, `aurora_meas`, `aurora_cucp`, `aurora_ngap` | `f1c_`, `f1u_`, `rlc_`, `pdcp_`, `gtp_`, `ho_`, `rc_`/`rc0_`, `csi_`, `ru_`, `infra_`, `ul_phy_`, `sched_`, `duh_`, `rrc_`, `meas_`, `cucp_`, `ngap_` | | column name |
| `aurora_l1_fapi` | `l1_fapi_*`, see [L1 FAPI boundary metrics](#l1-fapi-boundary-metrics) | | column name |
| `aurora_bufpool` | `bufpool_*`, see [Platform metrics](#platform-metrics) | | column name |
| `aurora_aerial` | `aerial_c<L>_*` (per Aerial cell) and `aerial_*` (node), see [Aerial L1 scrape](#aerial-l1-scrape) | `cell` (per-cell columns only) | column name without `aerial_` / `aerial_c<L>_` |
| `aurora_anomaly` | `anomaly_label` (string field, set by the anomaly-injector sidecar) | | column name |
| `aurora_mac` | every other column (HARQ, CRC, SINR/CQI/BSR, FAPI, MAC aggregates, ...) | | column name |
| `aurora_ue` | per-UE rows, see [Per-UE output](#per-ue-output) (not CSV columns) | `rnti`, `ue_slot` | field name |
| `aurora_rlc_rb`, `aurora_pdcp_rb` | per-bearer rows, see [Per-bearer output](#per-bearer-output) (not CSV columns) | `ue_slot`, `rnti`, `rb`, `rbid`, `mode` | field name |
| `aurora_gtp_tunnel` | per-tunnel rows, see [Per-bearer output](#per-bearer-output) (not CSV columns) | `ue_slot`, `rnti`, `tunnel`, `qfi` | field name |
| `aurora_ue_meas`, `aurora_cucp_ue` | CU-CP per-UE rows, see [CU-CP per-UE output](#cu-cp-per-ue-output) (not CSV columns) | see there | field name |
| `aurora_handover_du` | one point per `ext.ho_du[]` entry, all 16 (the CSV keeps `--csv-ho-dus` blocks) | `gnb_du_id` | `exec_attempts`, `exec_success`, `exec_attempts_total`, `exec_success_total`, `exec_success_rate` |
| `aurora_du_cell` | one point per cell the DU schedules (`ext.du_cell[]`, Version 10); not CSV columns | `pci` | `MAC_[DL\|UL_]*`: grants, retransmitted grants, PRBs, TB bytes and throughput, MCS average, PRB use, scheduler slots and decision latency, MAC UEs of the cell |
| `aurora_cu_du` | one point per DU connected to the CU-CP (F1-C association, served cells, CU-CP UEs; Version 10); not CSV columns | `gnb_du_id`, `pci` (DU with one cell) | `F1AP_*` (messages, bytes, RRC messages, link up), `CUCP_ues`, `CUCP_cu_up_ues`, `PDCP_[DL\|UL]_*` and `GTPU_[DL\|UL]_*` of the DU's UEs |

- UDP sends are split into datagrams of at most 32 kB at line boundaries. A stream (TCP, Unix) connection that drops
  is reopened at most once per second; rows that cannot be sent are dropped and counted, and the counts are printed
  at exit.
- Set `omit_hostname = true` in Telegraf, otherwise it adds its own `host` tag.

### Per-UE output

The main CSV reduces every per-UE quantity to min/max/avg over the UEs. `aurora_reader` also writes one row per active
UE (`mac_ue_stats[i].rnti != 0`) and interval:

- `--ue-output <file>`: long-format CSV `timestamp_us,ue_slot,rnti,<fields>`. The main CSV does not change.
- InfluxDB output (`--output-mode influx|both`): measurement `aurora_ue`, tags `rnti` and `ue_slot` plus the common
  tags, one point per UE and interval. `--no-influx-per-ue` turns the per-UE measurements off, e.g. to bound the
  series cardinality with many UEs.

| Fields | Source |
|--------|--------|
| `dl_mcs`, `ul_mcs`, `dl_brate_kbps`, `ul_brate_kbps` (TBS bytes x 8 / interval), `dl_prbs`, `ul_prbs`, `bsr`, `phr`, `wb_cqi`, `ri`, `pusch_snr`, `pucch_snr`, `dl_bler`, `ul_bler`, `dl_harq_round0..3`, `ul_harq_round0..3`, `ul_failure` | `mac_ue_stats[i]` |
| `csi_reports`, `csi_invalid_reports` | `ext.csi[i]` |
| `pusch_rsrp`, `pusch_rssi`, `pucch_rsrp`, `pucch_rssi` (interval average, dBFS) | `ext.ul_phy[i]`, version 3 |
| `dl_harq_ack`, `dl_harq_nack`, `ul_crc_ok`, `ul_crc_nok`, `ta_tc`, `srs_ta_tc`, `pucch_ta_tc`, `dl_bo_bytes`, `dl_bo_srb_bytes`, `<delay>_{nof,avg_ms,max_ms}` | `ext.sched_ue[i]`, version 4, see [Scheduler and DU-high metrics](#scheduler-and-du-high-metrics) |
| `dl_mcs_table`, `ul_mcs_table`, `dl_max_mcs`, `dl_tbs_bytes`, `ul_tbs_bytes`, `dl_sdu_bytes`, `ul_sdu_bytes`, `dl_retx_prbs`, `ul_retx_prbs` (interval), `dl_harq_round4..7`, `ul_harq_round4..7`, `dl_harq_errors`, `ul_harq_errors`, `ulsch_dtx`, `pusch_consec_dtx`, `pucch_consec_dtx` | `mac_ue_stats[i]` |
| `fapi_dl_mcs`, `fapi_dl_prb`, `fapi_dl_tbs`, `fapi_ul_mcs`, `fapi_ul_prb`, `fapi_ul_tbs`: last PDU scheduled in the interval (0 for a direction without a grant); empty for a UE without a grant | `fapi_ue_metrics[i]` |
| `csi_ri`, `csi_li`, `csi_wb_cqi_tb1`, `csi_wb_cqi_tb2`, `csi_sb_cqi_diff_avg` (mean TB1 subband differential CQI), `csi_pmi_type` (`AURORA_PMI_*`), `csi_pmi_i11` (Type-I SP and Type-II), `csi_pmi_i2` (Type-I SP), `csi_l1_rsrp_best_dbm`: last CSI report; a quantity the report did not carry is empty | `ext.csi[i]` |
| `pusch_rsrp_{nof,min,max}`, `pusch_rssi_*`, `pucch_rsrp_*`, `pucch_rssi_*` (dBFS; min/max empty when nof is 0), `invalid_harq_pucch_f0f1`, `invalid_harq_pucch_f2f3f4`, `invalid_harq_pusch`, `invalid_csi_pucch_f2f3f4`, `invalid_csi_pusch` | `ext.ul_phy[i]`, version 3 |
| `dl_harq_dtx` (DTX HARQ-ACKs, a subset of `dl_harq_nack`) | `ext.ue_ext[i]`, version 9 |

The columns of each row are listed in the order above; columns added later are appended at the end of the row, so
the earlier columns of a per-UE CSV keep their position.

A field is empty in the CSV, and left out of the InfluxDB point, when the producer does not publish it (older
extension version, entry of another RNTI, or no sample in the interval).

### Per-bearer output

The main CSV reduces the RLC and PDCP bearers and the GTP-U tunnels to min/max/avg or sums. With InfluxDB output,
`aurora_reader` also sends one point per active bearer or tunnel (`rnti != 0`) and interval. `--no-influx-per-bearer`
turns this off (on by default). `--rb-output <file>` writes the same points as a long-format CSV, one row per bearer or
tunnel and interval: `timestamp_us,kind,<tags>,<fields>` with `kind` `rlc`, `pdcp` or `gtp`, the tag columns
`ue_slot,rnti,rb,rbid,mode,tunnel,qfi` and the union of the fields of the three kinds in a fixed order. A column that
does not apply to the kind of the row, or that the point leaves out, is empty.

- `aurora_rlc_rb`: `rlc_rb_stats[i][rb]`, and `ext.rlc_rb_ext[i][rb]` from version 5. `rnti` is the RLC UE key
  (C-RNTI, or DU UE index + 1).
- `aurora_pdcp_rb`: `pdcp_rb_stats[i][rb]`, and `ext.pdcp_rb_ext[i][rb]` from version 5. `rnti` is the PDCP UE key
  (CU UE index + 1).
- Tags: `ue_slot`, `rnti`, `rb` (`srb` for slots 0..3, else `drb`), `rbid`, `mode` (`am`, `um`, `tm`).
- `aurora_gtp_tunnel`: `gtp_tunnel_stats[i][t]`. Tags `ue_slot`, `rnti` (CU UE index + 1), `tunnel` (`t`), `qfi`.
- The layers are separate measurements because the DU and the CU-UP are separate processes with different UE keys.
  The PDCP and GTP-U `ue_slot`/`rnti` is the CU-UP UE index, which does not join the DU C-RNTI of `aurora_ue` and
  `aurora_rlc_rb`.
- SRB1 and DRB1 both have `rbid` 1; the `rb` tag tells them apart.

| Measurement | Fields |
|-------------|--------|
| `aurora_rlc_rb` | `txpdu_pkts`, `txpdu_bytes`, `txsdu_pkts`, `txsdu_bytes`, `rxpdu_pkts`, `rxpdu_bytes`, `rxsdu_pkts`, `rxsdu_bytes`, `rxpdu_lost_pkts`, `rxpdu_dd_pkts`, `rxpdu_ow_pkts`, `txpdu_retx_pkts`, `txpdu_retx_bytes`, `txpdu_dd_pkts`, `txpdu_segmented`, `txsdu_wt_us`, `rxsdu_wt_us`, `txbuf_occ_bytes`, `rxbuf_occ_bytes`, `retransmit_list_depth`, `tx_window_stall_events`, `dl_q_depth`, `ul_q_depth`; derived `thp_dl_mbps`, `thp_ul_mbps` (SDU bytes x 8 / interval), `avg_tx_sdu_bytes`, `avg_tx_pdu_bytes`, `avg_rx_sdu_bytes`, `avg_rx_pdu_bytes`; version 5 `tx_sdu_dropped`, `tx_sdu_discarded`, `tx_sdu_discard_failures`, `rx_pdu_malformed`, `tx_sdu_lat_{nof,avg_us,max_us}`, `pull_lat_{nof,avg_ns,max_ns}`, `rx_sdu_lat_{nof,avg_us,max_us}` |
| `aurora_pdcp_rb` | `txpdu_pkts`, `txpdu_bytes`, `txsdu_pkts`, `txsdu_bytes`, `rxpdu_pkts`, `rxpdu_bytes`, `rxsdu_pkts`, `rxsdu_bytes`, `rxpdu_lost_pkts`, `rxpdu_dd_pkts`, `rxpdu_oo_pkts`, `tx_proc_latency_us`, `txsdu_wt_us`; derived `dl_mbps`, `ul_mbps`; version 5 `tx_cpu_pct`, `rx_cpu_pct`, `tx_proc_{nof,avg_ns}`, `rx_proc_{nof,avg_ns}`, `tx_sdu_lat_{nof,avg_us,max_us}`, `rx_sdu_lat_{nof,avg_us,max_us}`, `rx_integrity_failed` |
| `aurora_gtp_tunnel` | `teidgnb`, `teidupf`, `tx_pkts`, `tx_bytes`, `tx_gpdupkts`, `tx_err_pkts`, `rx_pkts`, `rx_bytes`, `rx_gpdupkts`, `rx_err_pkts`, `rx_unkwn_teid_pkts`, `tx_proc_latency_us`, `tx_loss_rate`, `rx_loss_rate`; derived `dl_mbps` (TX bytes), `ul_mbps` (RX bytes) |

Mean sizes and latency averages are left out when their count is 0.

### CU-CP per-UE output

With InfluxDB output and extension version 6, `aurora_reader` sends one point per valid CU-CP UE entry and interval
(`--no-influx-per-ue` turns them off). The CU-CP `rnti` is the C-RNTI in the PCell DU; `ue_slot` is the CU-CP UE
index modulo 100, not the DU slot of `aurora_ue`.

| Measurement | Tags | Fields |
|-------------|------|--------|
| `aurora_ue_meas` | `ue_slot`, `cu_cp_ue_index`, `rnti`, `serving_pci` | `nof_reports` (interval), `serving_{rsrp_dbm,rsrq_db,sinr_db}`, `nof_neigh`, `neigh<k>_pci`, `neigh<k>_{rsrp_dbm,rsrq_db,sinr_db}` (k < 8, report order), `best_neigh_pci`, `best_neigh_rsrp_dbm`, `ho_margin_rsrp_db` (best neighbour - serving RSRP). A quantity the UE did not report is left out |
| `aurora_cucp_ue` | `cu_cp_ue_index`, `rnti`, `pci`, `gnb_du_id` | `rrc_state` (`AURORA_RRC_STATE_*`), `connected`, `inactive` (0/1), `masked_imeisv` (string; only when NGAP provided it; it identifies the device) |

## OCUDU extension (`struct aurora_metrics_ext`)

The extension is appended as the last member of `struct aurora_metrics`, so the OAI prefix stays byte-identical.
Check `ext.version` (`AURORA_EXT_VERSION`) and `ext.size` before using it.

| Field | Content |
|-------|---------|
| `ext.csi[100]` | Full last CSI report per UE, with interval report counters (total / invalid). It carries every quantity OCUDU's CSI decoder supports (`csi_report_data`). |
| `ext.ho_du[16]` | Handover executions per source gNB-DU ID: interval and cumulative attempts/successes, plus the success rate. |
| `ext.ho_prep_*` | N2 handover preparations (CU-CP level). |
| `ext.anomaly_label` | Version 2. Anomaly label set by the anomaly-injector sidecar, see [Anomaly label](#anomaly-label). |
| `ext.ul_phy[100]` | Version 3. UL L1 measurements per UE over the interval, see [UL L1 measurements](#ul-l1-measurements). |
| `ext.ul_phy_*` | Version 3. The same, pooled over every report of every UE. |
| `ext.sched_latency_hist[10]`, `ext.sched_failed`, `ext.sched_ue_reconf`, `ext.sched_err_ind` | Version 4. Scheduler decision latency histogram, failed allocations, UE reconfigurations and FAPI ERROR.indications, see [Scheduler and DU-high metrics](#scheduler-and-du-high-metrics). |
| `ext.sched_ue[100]`, `ext.sched_delay[9]` | Version 4. Per-UE scheduler delays, HARQ-ACK/CRC counts, TA and DL buffer occupancy; the delays pooled over every sample of every UE. |
| `ext.duh_*` | Version 4. DU-high MAC DL slot processing per stage, CPU usage and UL MAC PDU decode. |
| `ext.rlc_rb_ext[100][36]`, `ext.rlc_pull_lat_*` | Version 5. RLC per bearer: SDU drops, discards, discard failures, malformed PDUs, TX/RX SDU latency and MAC pull duration; the pull duration pooled over every bearer, with a histogram. See [RLC and PDCP metrics](#rlc-and-pdcp-metrics). |
| `ext.pdcp_rb_ext[100][36]`, `ext.pdcp_*` | Version 5. PDCP per bearer: crypto CPU use and processing time per direction, TX/RX SDU latency, integrity failures; CPU use summed and latencies pooled over every bearer. |
| `ext.rrc` | Version 6. CU-CP RRC re-establishments and RRC_CONNECTED / RRC_INACTIVE counts, see [CU-CP metrics](#cu-cp-metrics). |
| `ext.ue_meas[100]`, `ext.meas_*` | Version 6. Last RRC measurement report per CU-CP UE (serving and up to 8 neighbour cells); the serving cell quantities pooled over every report. |
| `ext.cucp_ue[100]`, `ext.cucp_ue_count`, `ext.cucp_imeisv_count` | Version 6. CU-CP UEs: RNTI, PCI, gNB-DU ID, RRC state, masked IMEISV. |
| `ext.cucp_cell[16]` | Version 6. Served cells of the DUs: gNB-DU ID, NCI, PCI, PLMN. |
| `ext.ngap_amf[4]` | Version 6. AMFs: connection state and changes, PDU sessions requested / set up / failed and failures per NGAP cause. |
| `ext.l1_fapi[4]`, `ext.l1_fapi_nof_sectors` | Version 7. L1 FAPI P7 boundary per sector: SLOT.indication gaps and timing, P7 requests and PDUs per type, UL indications, RACH.indication, CRC/UCI lag and ERROR.indications, see [L1 FAPI boundary metrics](#l1-fapi-boundary-metrics). |
| `ext.bufpool_*` | Version 8. byte_buffer segment pool: capacity, free, central cache and its lowest value since start, see [Platform metrics](#platform-metrics). |
| `ext.ue_ext[100]` | Version 9. Per-UE counters that `mac_ue_stats` and `sched_ue` lack: `dl_harq_dtx` (interval DTX HARQ-ACKs, a subset of `sched_ue[].dl_harq_nack`, which keeps the OAI NACK + DTX meaning). Indexed like `mac_ue_stats`. |
| `ext.ho_du_overflow` | Version 9. Cumulative HO execution attempts of source DUs that found no free `ext.ho_du[]` entry (more than 16 DUs). CSV column `ho_du_overflow` (after the platform columns, with the handover columns' role gating), E3 `handover.ho_du_overflow`. |

The CSI quantities in `ext.csi[100]` are:
- CRI/SSBRI and L1-RSRP lists;
- RI, LI;
- wideband CQI for TB1 and TB2;
- subband differential CQIs;
- PMI for the two-port, Type-I single-panel (i1,1, i1,2, i1,3, i2) and Type-II (i1,1, i1,2, and per layer i1,3, i1,4,
  i2,1, i2,2) codebooks.

Quantities missing from the last report read `0xFF` (`AURORA_CSI_NOT_REPORTED`).

RC cell 0 `handover_*` is the total over all DUs. `aurora_reader` appends the extension CSV columns (`csi_*`,
`ul_failure_*`, `ul_phy_*`, `ho_*`, `sched_*`, `duh_*`, then the `rlc_*` and `pdcp_*` columns of
[RLC and PDCP metrics](#rlc-and-pdcp-metrics), then the CU-CP columns of [CU-CP metrics](#cu-cp-metrics), then the
`l1_fapi_*` columns of [L1 FAPI boundary metrics](#l1-fapi-boundary-metrics), then the `bufpool_*` and new `infra_*`
columns of [Platform metrics](#platform-metrics)) after all
OAI columns, then `anomaly_label` as the last column, and
prints the tables with `--once`.

### UL L1 measurements

These come from the FAPI indications of the L1, so they work with any FAPI L1, including the NVIDIA Aerial L1 (cuPHY)
through the Aerial plugin. They do not depend on OCUDU's own upper PHY.

| Quantity | Source |
|----------|--------|
| `pusch_rsrp`, `pusch_rssi` | CRC.indication, per PUSCH. Reported from `ocudu_scheduler_adapter::cell_handler::handle_crc`, because the scheduler does not receive the RSSI. |
| `pucch_rsrp`, `pucch_rssi` | UCI.indication, PUCCH format 0/1 and 2/3/4 PDUs. Reported from `uci_cell_decoder::decode_uci`. |
| `invalid_uci` | UCI.indication with failed detection or CRC: HARQ-ACK on PUCCH F0/F1, PUCCH F2/F3/F4 or PUSCH, and CSI on PUCCH F2/F3/F4 or PUSCH. Same classes as the scheduler metrics `nof_*_invalid_{harqs,csis}`. Reported from `cell_event_manager::handle_uci_pdu`. |

- Powers are in dBFS, the OCUDU FAPI convention. Each is `{nof, avg, min, max}` over the interval; all four are 0
  when `nof` is 0. The cell values pool every report, so a UE with more reports weighs more.
- The L1 must report the quantities. The Aerial plugin enables the RSSI and RSRP measurement TLVs in CONFIG.request,
  and converts Aerial's dBm values to dBFS with its calibration value.
- Not covered: OCUDU upper-PHY metrics (`upper_phy_metrics`: LDPC, channel estimation, per-stage latency and CPU,
  PHY BLER/EVM), the PHY USDT probes and ACC100 counters. None of them exist when Aerial runs the L1. The Aerial L1
  telemetry is served by the cuBB `NVIDIA_L1` E3 agent.

### Scheduler and DU-high metrics

Version 4. They come from the MAC and the scheduler of the DU process, on the FAPI boundary towards the L1, so they
work with any FAPI L1, including the NVIDIA Aerial L1 through the Aerial plugin. All values are per interval.

| Quantity | Source |
|----------|--------|
| `sched_latency_avg_us`, `sched_latency_max_us` (CSV) | Top-level `sched_loop_avg_us` / `sched_loop_max_us`: scheduler decision latency of `cell_scheduler::run_slot`. |
| `sched_latency_hist` | The same latency in 10 bins of 50 us (`[50k, 50k+50)` us, last bin open), as the scheduler metrics `latency_histogram`. Reported from `aurora_sched_tap`. |
| `sched_failed` | `sched_result::failed_attempts` of every slot: DL/UL PDCCH (and the common-SearchSpace subsets), UCI (`nof_failed_uci_allocs`) and fallback UCI. |
| `sched_ue_reconf` | UE reconfigurations applied by the scheduler (`cell_event_manager::handle_ue_reconfiguration`), the `ue_reconf` scheduler event. |
| `sched_err_ind` | FAPI ERROR.indications from the L1 (`fapi_to_mac_error_indication_fastpath_translator`), counted before the slot check: total, by SCF error code (codes 0..12, index 15 for any other) and by message type (DL_TTI, UL_TTI, UL_DCI, TX_Data, other). |
| `sched_ue[i].delay[]`, `sched_delay[]` | Per-UE delays of the scheduler UE metrics, from `cell_metrics_handler`: PHR MAC CE (`ce`), CRC.indication (`crc`), HARQ-ACK on PUSCH and PUCCH, SR to PUSCH grant, PDSCH and PUSCH scheduling distance, SRB0/SRB1 DL buffer flush. `{nof, avg_ms, max_ms}`, slots converted with the cell numerology. The cell values pool every sample of every UE. |
| `sched_ue[i]` counters | `dl_harq_ack`, `dl_harq_nack` (NACK and DTX), `ul_crc_ok`, `ul_crc_nok`: the counts behind `mac_ue_stats[i].dl_bler`/`ul_bler`. `ta_tc`, `srs_ta_tc`, `pucch_ta_tc`: last TA offset (Tc) of each UL reference. `dl_bo_bytes`: last DL buffer occupancy summed over LCIDs, `dl_bo_srb_bytes` over SRB0..SRB2 only. |
| `duh_wall`, `duh_dequeue`, `duh_sched`, `duh_dl_tti`, `duh_tx_data`, `duh_ul_tti`, `duh_slot_ind_gap`, `duh_rlc_pull` | `mac_dl_cell_metric_handler::handle_slot_completion`, every slot: SLOT.indication dequeue to end of slot, SLOT.indication queueing, scheduler, DL_TTI.request, TX_Data.request and UL_TTI.request build, time between consecutive SLOT.indications, RLC pull. `{nof, avg_us, min_us, max_us}`; a stage that did not take place in a slot is not sampled. |
| `duh_slots`, `duh_cpu_pct`, `duh_vol_ctxsw`, `duh_invol_ctxsw` | Slots processed, wall-clock time over `slots x slot duration` in percent, context switches of the slot processing. |
| `duh_ul_pdus`, `duh_ul_decode` | UL MAC PDUs (CRC-OK PUSCH transport blocks) and their decode time in `pdu_rx_handler::handle_rx_pdu`. |

- The delays (`sched_ue[].delay`, `sched_delay`) need the scheduler metrics (`metrics.layers.enable_sched: true`), and
  the `duh_*` slot stages need the MAC metrics (`metrics.layers.enable_mac: true`): AURORA reads the values those
  handlers compute. The other version 4 fields do not depend on the metrics configuration.
- With several cells in one process, the scheduler and `duh_*` values pool every cell.

CSV columns (all under the MAC gate, InfluxDB measurements `aurora_sched` and `aurora_du_high`):

| Columns | Content |
|---------|---------|
| `sched_latency_avg_us`, `sched_latency_max_us`, `sched_latency_hist_0` .. `_9` | Decision latency and histogram |
| `sched_failed_{dl_pdcch,ul_pdcch,common_dl_pdcch,common_ul_pdcch,uci_allocs,fallback_uci}`, `sched_ue_reconf_count` | Failed allocations, UE reconfigurations |
| `sched_err_ind_total`, `sched_err_ind_{out_of_sync,slot_err,invalid_sfn,ul_dci_err,tx_err,other}`, `sched_err_ind_{dl_tti,ul_tti,ul_dci,tx_data,other_msg}` | ERROR.indications by code (`other` sums every other code) and by message |
| `sched_<delay>_{nof,avg_ms,max_ms}`, `<delay>` in `ce_delay`, `crc_delay`, `pusch_harq_delay`, `pucch_harq_delay`, `sr_to_pusch_delay`, `pdsch_distance`, `pusch_distance`, `srb0_flush_delay`, `srb1_flush_delay` | Delays pooled over every UE |
| `duh_<stage>_{nof,avg_us,min_us,max_us}`, `duh_slots`, `duh_vol_ctxsw`, `duh_invol_ctxsw`, `duh_cpu_pct`, `duh_ul_pdus`, `duh_ul_decode_{avg,min,max}_us` | DU-high slot processing |

With a producer older than version 4, the version 4 columns read 0.

### RLC and PDCP metrics

Version 5. RLC runs in the DU (or gNB) process, PDCP in the CU-UP (or CU, gNB) process. Both are mirrored from the
OCUDU metrics containers whether or not RLC/PDCP metrics reporting is enabled. All values are per interval.

| Quantity | Source |
|----------|--------|
| `rlc_rb_ext.tx_sdu_dropped` | `rlc_tx_metrics_high_container::metrics_add_lost_sdus`: SDUs dropped on a full TX SDU queue (OCUDU `num_dropped_sdus`). |
| `rlc_rb_ext.tx_sdu_discarded` | `metrics_add_discard`: SDUs discarded on PDCP request (`num_discarded_sdus`). The OAI `txpdu_dd_pkts` keeps the sum of drops and discards, so `DRB.RlcPacketDropRateDl` does not change. |
| `rlc_rb_ext.tx_sdu_discard_failures` | `metrics_add_discard_failure`: PDCP discard requests that found no SDU to discard (`num_discard_failures`). |
| `rlc_rb_ext.rx_pdu_malformed` | `rlc_rx_metrics_container::metrics_add_malformed_pdus` (`num_malformed_pdus`). The OAI `rxpdu_dd_pkts` keeps malformed and duplicate PDUs together. |
| `rlc_rb_ext.tx_sdu_lat_*` | `metrics_add_sdu_latency_us`: SDU arrival to the MAC pull of its last byte, in us (OCUDU `sum_sdu_latency_us`). Not the same as `txsdu_wt_us`, the age of the head-of-line SDU when the buffer state is computed. |
| `rlc_rb_ext.rx_sdu_lat_*` | `metrics_add_sdu_latency`: first received segment to delivery of the SDU to PDCP, in us. |
| `rlc_rb_ext.tx_pull_lat_*`, `ext.rlc_pull_lat_{nof,avg_ns,max_ns}`, `ext.rlc_pull_lat_hist[8]` | `metrics_add_pdu_latency_ns`: duration of one `pull_pdu` call of the MAC, in ns (OCUDU `sum_pdu_latency_ns`, `max_pdu_latency_ns`). The histogram has the OCUDU bins: bin i holds [i, i+1) us, bin 7 holds 7 us and more; it pools every bearer. |
| `pdcp_rb_ext.tx_cpu_pct`, `tx_proc_*` | TX header, ciphering and integrity time (`pdcp_tx_metrics::add_crypto_processing_latency`). `cpu_pct` = time / collection interval x 100, so 100 is one core. |
| `pdcp_rb_ext.rx_cpu_pct`, `rx_proc_*` | RX deciphering and integrity verification time (`pdcp_rx_metrics::add_crypto_processing_latency`, called from the security engine threads). |
| `pdcp_rb_ext.tx_sdu_lat_*` | TX SDU sojourn: arrival at PDCP to hand-over to the lower layer (`add_pdu_latency_ns`, the same samples as `txsdu_wt_us`). |
| `pdcp_rb_ext.rx_sdu_lat_*` | RX SDU latency: PDU reception to delivery of the SDU to the upper layer (`pdcp_rx_metrics::add_sdu_latency_ns`). |
| `pdcp_rb_ext.rx_integrity_failed` | RX PDUs that failed integrity verification (`add_integrity_failed_pdus`). |
| `ext.pdcp_tx_cpu_pct`, `pdcp_rx_cpu_pct`, `pdcp_cpu_pct` | The CPU percentages summed over every bearer; `pdcp_cpu_pct` is the sum of both directions. |
| `ext.pdcp_dl_lat_*`, `ext.pdcp_ul_lat_*` | TX SDU sojourn (DL) and RX SDU latency (UL), `{nof, avg_us, max_us}` pooled over every SDU of every bearer. |

- While AURORA runs, RLC measures the pull duration and the UM TX SDU latency even when RLC metrics are off: two
  `steady_clock::now()` calls per MAC pull.
- **KPM unit change.** `DRB.PdcpSduBitrateDl` and `DRB.PdcpSduBitrateUl` (KPM 9 and 10) are real values in kbit/s
  (SDU bytes x 8 / interval in ms) over the DRBs only. Before version 5 they were integer byte counts of the
  interval over every bearer, SRBs included. They are computed on every role with PDCP, so they are also set on the
  CU and CU-UP of a split deployment.

CSV columns. RLC columns are under the MAC gate (gNB, DU), PDCP columns under the PDCP gate (gNB, CU, CU-CP, CU-UP).
InfluxDB measurements `aurora_rlc` and `aurora_pdcp`.

| Columns | Content |
|---------|---------|
| `rlc_txsdu_pkts`, `rlc_rxsdu_pkts`, `rlc_txpdu_pkts`, `rlc_rxpdu_pkts` | Packet counts summed over the bearers (every version) |
| `rlc_dl_mbps`, `rlc_ul_mbps` | TX / RX SDU bytes of the DRBs x 8 / interval (every version) |
| `rlc_tx_sdu_dropped`, `rlc_tx_sdu_discarded`, `rlc_tx_discard_failures`, `rlc_rx_pdu_malformed` | Sums over the bearers |
| `rlc_pdu_integrity_pct` | 100 x (1 - malformed / received PDUs); empty without received PDUs |
| `rlc_tx_sdu_lat_avg_us`, `rlc_tx_sdu_lat_max_us`, `rlc_rx_sdu_lat_avg_us`, `rlc_rx_sdu_lat_max_us` | Count-weighted mean and maximum over the bearers; empty without samples |
| `rlc_pull_lat_nof`, `rlc_pull_lat_avg_ns`, `rlc_pull_lat_max_ns`, `rlc_pull_lat_hist_0` .. `_7` | MAC pull duration over every bearer |
| `pdcp_tx_cpu_pct`, `pdcp_rx_cpu_pct`, `pdcp_cpu_pct` | Crypto CPU use, % of one core |
| `pdcp_dl_mbps`, `pdcp_ul_mbps` | TX / RX SDU bytes of the DRBs x 8 / interval (every version) |
| `pdcp_dl_mbps_per_cpu_pct`, `pdcp_ul_mbps_per_cpu_pct` | Throughput per CPU %: `pdcp_dl_mbps / pdcp_tx_cpu_pct`, `pdcp_ul_mbps / pdcp_rx_cpu_pct`; empty when the CPU use is 0 |
| `pdcp_dl_lat_avg_us`, `pdcp_ul_lat_avg_us`, `pdcp_lat_diff_us` | Pooled DL and UL SDU latency and their difference (DL - UL); empty without samples |
| `pdcp_rx_integrity_failed` | Sum over the bearers |
| `pdcp_thp_asymmetry` | (DL - UL) / (DL + UL) Mbps, in [-1, 1]; empty without traffic |
| `pdcp_dl_active`, `pdcp_ul_active`, `pdcp_fully_active` | 1 when DRB SDU bytes flowed in DL, in UL, in both (every version) |
| `kpm_DRB.PdcpSduBitrateDl`, `kpm_DRB.PdcpSduBitrateUl` | CU and CU-UP only, as the last columns before `anomaly_label`. The gNB has them at their OAI position. |

With a producer older than version 5, the version 5 columns are empty.

### CU-CP metrics

Version 6. They come from the CU-CP of the process (`gnb`, `ocu`, `ocucp`). They are off the slot path: the hooks run
on the CU-CP executor and take a mutex.

| Quantity | Source |
|----------|--------|
| `rrc.reest_*` | `rrc_du_metrics_aggregator`: RRC Reestablishment Request received, completed with the UE context, fallen back to RRC setup (OCUDU `attempted_rrc_connection_reestablishments`, `successful_rrc_connection_reestablishments_with{,out}_ue_context`). Interval and cumulative. |
| `rrc.conn_*`, `rrc.inactive_*` | The same aggregator: RRC setup (+1 connected), release, suspend to RRC_INACTIVE (-1 connected, +1 inactive) and resume. `_cur` is the count at the end of the interval, `_mean` the time-weighted mean over the interval, `_max` the largest count of the interval. OCUDU computes the same quantities, but reading them resets them (`collect_metrics()`), so AURORA keeps its own. Summed over every DU of the CU-CP. |
| `ue_meas[]`, `meas_*` | `cu_cp_impl::handle_measurement_report`: the SSB results of the serving cell and of the neighbour cells with a PCI, converted to SS-RSRP (dBm), SS-RSRQ (dB) and SS-SINR (dB). Same values as the OCUDU `ue_measurements` export. Slot = CU-CP UE index % 100; a slot is freed when the UE leaves the CU-CP. |
| `cucp_ue[]`, `cucp_cell[]`, `ngap_amf[]` | A CU-CP timer at the AURORA collection interval reads the UE manager, the DU configuration contexts (F1 Setup and gNB-DU Configuration Update) and the NGAP metrics of every AMF. It does not need `enable_rrc_metrics` / `enable_ngap_metrics`, and it does not reset any OCUDU metric. |
| `ngap_amf[].connected`, `up_events`, `down_events` | `connected` from the NGAP connection handler; the transitions from `amf_connection_manager::set_amf_connected`, so a flap within one interval is counted. |
| `ngap_amf[].pdu_*`, `cn_paging*` | OCUDU NGAP metrics (`pdu_session_metrics` summed over every S-NSSAI, `nof_cn_initiated_paging_requests`). They are cumulative; the interval values are the increase since the previous publication. |
| `ngap_amf[].pdu_failed_by_cause[75]` | Failed PDU session setups per NGAP cause, indexed as OCUDU `cause_to_index()`: radio network 0..56, transport 57..58, NAS 59..62, protocol 63..69, misc 70..74 (`AURORA_NGAP_CAUSE_*`). |

- The masked IMEISV of `cucp_ue[]` is a device identifier. It is published to the SysV segment and to E3 (stream
  31). The CSV only has the count of distinct IMEISVs.
- On the CU and CU-CP, which have no MAC UEs, KPM `RRC.ConnNumber` is `rrc.conn_cur`.
- The RRC counts start at 0 when AURORA starts. A UE released or suspended after that but set up before does not
  make them negative; it is not counted either. If a DU is removed while it has RRC_INACTIVE UEs, OCUDU does not
  report a release for them and the inactive count stays high, as in the OCUDU metrics.
- The UE, cell and AMF tables are at most one collection interval old.

CSV columns, under the CU-CP gate (gNB, CU, CU-CP), after the RLC and PDCP columns. Empty with a producer older than
version 6.

| Columns | Content |
|---------|---------|
| `rrc_reest_attempts`, `rrc_reest_success_ctx`, `rrc_reest_success_noctx` and their `_total` | RRC re-establishments, interval and cumulative |
| `rrc_conn_cur`, `rrc_conn_mean`, `rrc_conn_max`, `rrc_inactive_cur`, `rrc_inactive_mean`, `rrc_inactive_max` | RRC_CONNECTED and RRC_INACTIVE UEs |
| `meas_reports`, `meas_ues` | Measurement reports of the interval, and UEs that sent one |
| `meas_serving_{rsrp,rsrq,sinr}_{nof,avg,min,max}` | Serving cell SS-RSRP (dBm), SS-RSRQ and SS-SINR (dB) over every report |
| `meas_neigh_reports` | Neighbour cell entries over every report |
| `meas_neigh_best_rsrp_avg`, `meas_neigh_best_minus_serving_rsrp_avg` | Mean over the reports of the strongest neighbour RSRP, and of strongest neighbour minus serving RSRP (handover margin) |
| `cucp_ues`, `cucp_ues_connected`, `cucp_ues_inactive`, `cucp_dus_with_ues`, `cucp_active_imeisvs` | UEs of the CU-CP, by RRC state; DUs with UEs; distinct masked IMEISVs |
| `cucp_cells`, `cucp_cell<k>_du_id`, `cucp_cell<k>_nci`, `cucp_cell<k>_pci` | Served cells; `--csv-cucp-cells` blocks (default 4) |
| `ngap_amfs`, `ngap_amfs_connected`, `ngap_amf_up_events`, `ngap_amf_down_events` | AMFs, connected AMFs, connection changes |
| `ngap_pdu_requested`, `ngap_pdu_setup`, `ngap_pdu_failed` and their `_total` | PDU sessions, summed over the AMFs |
| `ngap_pdu_setup_success_rate` | `ngap_pdu_setup_total / ngap_pdu_requested_total`; empty without requests |
| `ngap_pdu_failed_cause_{radio_network,transport,nas,protocol,misc}` | Failed PDU session setups of the interval per cause group |
| `ngap_cn_paging` | CN-initiated paging requests of the interval |

Per-UE measurements, per-neighbour values, the UE table and the per-cause detail are only in SHM and E3.

### L1 FAPI boundary metrics

Version 7. They come from the MAC-side FAPI P7 translators of the DU process (`lib/fapi_adaptor/mac/p7`), one block
per FAPI sector (sector id = DU cell index, at most 4). The Aerial plugin feeds these translators, so they describe the
NVIDIA Aerial GPU L1 (cuPHY) as the DU sees it over nvIPC, and they work with any other FAPI L1. All values are per
interval, except `valid` and `numerology`; times use the DU monotonic clock in the translator, not the vendor
`time_point` of SLOT.indication.

| Quantity | Source |
|----------|--------|
| `slot_ind`, `slot_missed`, `slot_non_advancing` | SLOT.indication. `slot_missed` adds `gap - 1` when the extended slot count advances by more than one; `slot_non_advancing` counts indications that repeat or go back. The count wraps after 1024 HyperSFNs |
| `slot_interval_{avg,min,max}_ns`, `slot_jitter_{avg,max}_ns` | Time between consecutive SLOT.indications, and `abs(interval - nominal slot x slots advanced)` with nominal slot = 1 ms >> numerology |
| `dl_tti_req`, `dl_pdus[]` | DL_TTI.request sent to the L1, PDUs per type: PDCCH, PDSCH, CSI-RS, SSB, PRS |
| `ul_tti_req`, `ul_pdus[]` | UL_TTI.request, PDUs per type: PRACH, PUSCH, PUCCH, SRS |
| `ul_dci_req`, `ul_dci_pdcch` | UL_DCI.request and its PDCCH PDUs (only sent when not empty) |
| `tx_data_req`, `tx_data_pdus`, `tx_data_bytes` | TX_Data.request and its payload: what L2 handed to the L1 |
| `rx_data_ind`, `rx_data_empty`, `rx_data_bytes` | RX_Data.indication, counted before the MAC drops the empty (not decoded) TBs |
| `crc_ind`, `crc_ko` | CRC.indication and TB CRC failures |
| `uci_ind[]` | UCI.indication per kind: PUSCH, PUCCH format 0/1, PUCCH format 2/3/4 |
| `srs_ind` | SRS.indication |
| `rach_ind`, `prach_preambles`, `prach_pwr`, `prach_rssi`, `prach_snr`, `prach_ta_{avg,max}_tc` | RACH.indication, counted before the occasion index check: occasions, preambles, preamble power (dBFS), occasion average RSSI (dBFS) and SNR (dB), preamble TA in Tc units |
| `ul_lag_{nof,avg_slots,max_slots}` | For every CRC/UCI.indication: slot of the last SLOT.indication minus the reported slot, wrapped over 1024 SFNs, negative values clamped to 0. Its constant part is the L1 slot advance; trends and the max show UL processing lateness |
| `err_ind` | ERROR.indications of the sector. The breakdown by code and message is pooled over the sectors in `ext.sched_err_ind` (`sched_err_ind_*` columns) |

- The Aerial plugin omits PRACH occasions without a detection and does not fill the per-preamble SNR, so only
  detections are visible. It also maps Aerial vendor error codes above 0xc to `MSG_SLOT_ERR`.
- `l1_fapi_*` versus `fapi_dl_total_pdsch_*`: the latter count scheduler grants, the former what was sent to the L1.

CSV columns, under the MAC gate (gNB, DU), after the CU-CP columns. Pooled over the valid sectors: counts summed,
averages weighted by their sample counts (`slot_ind` for the slot timing, `prach_preambles` for the TA), min/max over
the sectors. All 0 with a producer older than version 7.

| Columns | Content |
|---------|---------|
| `l1_fapi_sectors` | Valid sectors |
| `l1_fapi_slot_ind`, `l1_fapi_slot_missed`, `l1_fapi_slot_non_advancing`, `l1_fapi_slot_interval_{avg,min,max}_ns`, `l1_fapi_slot_jitter_{avg,max}_ns` | SLOT.indication |
| `l1_fapi_{dl_tti,ul_tti,ul_dci,tx_data}_req` | P7 requests |
| `l1_fapi_dl_{pdcch,pdsch,csi_rs,ssb,prs}_pdus`, `l1_fapi_ul_{prach,pusch,pucch,srs}_pdus`, `l1_fapi_ul_dci_pdcch_pdus`, `l1_fapi_tx_data_pdus`, `l1_fapi_tx_data_bytes` | PDUs per type and TX_Data payload |
| `l1_fapi_rx_data_ind`, `l1_fapi_rx_data_empty`, `l1_fapi_rx_data_bytes`, `l1_fapi_crc_ind`, `l1_fapi_crc_ko`, `l1_fapi_uci_{pusch,pucch_f0f1,pucch_f234}_ind`, `l1_fapi_srs_ind` | UL indications |
| `l1_fapi_rach_ind`, `l1_fapi_prach_preambles`, `l1_fapi_prach_{pwr,rssi,snr}_{nof,avg,min,max}`, `l1_fapi_prach_ta_{avg,max}_tc` | RACH.indication |
| `l1_fapi_ul_ind_lag_{avg,max}_slots` | CRC/UCI lag behind SLOT.indication |
| `l1_fapi_err_ind` | ERROR.indications |

Per-sector values are only in SHM and E3 (stream 33).

### Aerial L1 scrape

The Aerial GPU L1 keeps most of its counters to itself: they are on the Prometheus endpoint of `cuphycontroller`
(`aerial_metrics_backend_address`, `127.0.0.1:8081` in the campus5g-ng Aerial bundles) and never reach the DU process,
so they are not in the shared memory. `aurora_reader --aerial-metrics-url http://127.0.0.1:8081/metrics` scrapes that
page in a separate thread every `--aerial-interval` ms (default 1000, timeout `--aerial-timeout`, default 300 ms) with
a plain HTTP/1.1 GET, keeps a fixed set of families and turns counters into per-scrape deltas. Each sample takes the
newest scrape not taken yet, so a scrape appears in exactly one CSV row and one InfluxDB point; the other rows have
empty `aerial_*` fields. The reader needs the L1's network namespace (same pod or host network) to reach
`127.0.0.1:8081`.

| Option | Environment | Default |
|--------|-------------|---------|
| `--aerial-metrics-url <url>` | `AURORA_AERIAL_METRICS_URL` | off |
| `--aerial-cells <L>,...` | `AURORA_AERIAL_CELLS` | `1` (Aerial `cell` label values, at most 8, `[A-Za-z0-9]`) |
| `--aerial-interval <ms>` | `AURORA_AERIAL_INTERVAL` (sidecar) | 1000 |
| `--aerial-timeout <ms>` | `AURORA_AERIAL_TIMEOUT` (sidecar) | 300 |

The columns are appended before `anomaly_label`, node columns first, then one block per cell of `--aerial-cells`:

| Columns | Content |
|---------|---------|
| `aerial_scrape_ok`, `aerial_scrape_ms`, `aerial_dt_ms` | Scrape status, HTTP exchange time, time since the previous good scrape |
| `aerial_nic_*` | Fronthaul NIC drops/failures and TX scheduling errors (summed over queues); TX scheduling jitter and wander (max) |
| `aerial_fapi_l2l1_*`, `aerial_fapi_l1l2_*` | FAPI messages per type as counted by the L1 |
| `aerial_power_*_w`, `aerial_phy_mbps`, `aerial_energy_per_mbit_mj`, `aerial_gpu_energy_per_mbit_mj` | Node power sensors reported by Aerial, L1 throughput and energy per Mbit (the GPU variant uses `infra_gpu0_power_mw` when `--infra-enabled` runs) |
| `aerial_c<L>_{pdsch,pusch}_tb`, `..._tb_bytes`, `aerial_c<L>_{dl,ul}_mbps`, `aerial_c<L>_pusch_tb_crc_err`, `aerial_c<L>_pusch_bler` | Transport blocks, throughput and PUSCH CRC errors |
| `aerial_c<L>_{dl,ul}_slots`, `aerial_c<L>_prach_preambles` | Processed slots and PRACH preambles |
| `aerial_c<L>_{ul,srs}_uplane_{early,ontime,late}`, `aerial_c<L>_ul_uplane_late_pct`, `aerial_c<L>_{pusch,prach,srs}_lost_prbs` | U-plane arrival timing and PRBs expected but not received |
| `aerial_c<L>_{cplane,uplane}_tx_{pkts,bytes}`, `aerial_c<L>_uplane_rx_{pkts,bytes}` | Fronthaul C/U-plane traffic |
| `aerial_c<L>_{pdsch,pusch,pucch,prach}_proc_avg_us`, `aerial_c<L>_{pdsch,pusch}_ues_per_slot_avg` | Mean L1 processing time per channel and UEs per slot |

A counter is empty on the first scrape and when it went back (L1 restart). The columns are fixed when the header is
written, so the scrape starts before the first row; `--once` does not scrape.

### Platform metrics

**byte_buffer segment pool (extension version 8).** The publisher samples the segment pool used by MAC, RLC, PDCP,
F1-U and GTP-U (`include/ocudu/adt/byte_buffer.h`) once per interval, in every role. Nothing runs in the slot path.

| SHM field | CSV column | Content |
|-----------|------------|---------|
| `ext.bufpool_capacity_segments` | `bufpool_capacity` | Segments in the pool (`buffer_pool: nof_segments`) |
| `ext.bufpool_free_segments_approx` | `bufpool_free` | Central cache plus the publishing thread's local cache. Segments in the local caches of other worker threads count as used |
| `ext.bufpool_central_cache_segments` | `bufpool_central` | Central cache, the same value as the `buffer_pool` metrics of the application |
| `ext.bufpool_central_cache_min_segments` | `bufpool_central_min` | Lowest `bufpool_central` seen at a publish since the process started (cumulative) |
| | `bufpool_used_pct` | `100 * (1 - free / capacity)` |

The CSV columns come after the `l1_fapi_*` columns, for every role; all 0 with a producer older than version 8. E3
stream 34 (`bufpool`) carries the four fields.

**Infra sidecar host metrics.** With `--infra-enabled yes`, the infra collector of `aurora_reader` also reads the
following at `--infra-host-interval` (default `--infra-interval`, 100 ms). They are in the in-process infra store,
not in SHM or E3. The CSV columns come after the `bufpool_*` columns and go to InfluxDB `aurora_infra`. At start,
`aurora_reader` prints the label or interface behind each indexed column to stderr; the host NIC map is printed again
whenever it changes. `<proc>` and `<sys>` are the `--infra-host-proc` and `--infra-host-sys` prefixes (default
`/host`).

| CSV columns | Source | Content |
|-------------|--------|---------|
| `infra_host_power_mw`, `infra_host_power_src` | hwmon, else RAPL | Node power (mW). Sum of the `Module Power*` sensors if any (GH200 module: CPU + GPU + memory), else of every sensor. Source: 0 none, 1 hwmon, 2 RAPL |
| `infra_host_pwr{0..7}_mw` | `<sys>/sys/class/hwmon/hwmon*/power<N>_average` (else `_input`), or `<sys>/sys/class/powercap/intel-rapl:<N>/energy_uj` | Each power sensor (mW). Labels: `power<N>_label`, else `device/power<N>_oem_info` (ACPI power meter, e.g. `Grace Power Socket 0`), else `<chip> power<N>`. RAPL packages are used only when hwmon has no power input; power is the energy delta over the poll interval, with wrap at `max_energy_range_uj` |
| `infra_host_temp_max_mc`, `infra_host_temp{0..7}_mc` | hwmon `temp<N>_input` | Highest valid hwmon temperature and the first 8 inputs (m°C), e.g. Grace CPU, mlx5 ASIC and transceiver. At most 16 are collected |
| `infra_host_fan{0..3}_rpm` | hwmon `fan<N>_input` | Fans |
| `infra_host_thermal{1..7}_mc` | `/sys/class/thermal/thermal_zone<N>` | Thermal zones 1..7 (zone 0 is `infra_host_thermal0_mc`) |
| `infra_host_nic0_{rx,tx}_pkts`, `infra_host_nic0_{rx,tx}_drops`, `infra_host_nic{1..3}_{rx_bytes,tx_bytes,rx_pkts,tx_pkts,rx_errs,tx_errs,rx_drops,tx_drops,carrier_changes}` | `<proc>/proc/1/net/dev` | Host NICs 0..3, cumulative. The older `infra_host_nic0_*` columns keep their place |
| `infra_fh{0..3}_{rx_bytes,tx_bytes,rx_pkts,tx_pkts,rx_discards,tx_discards,rx_oob,rx_crc,rx_symerr,rx_lenerr,rx_pause,tx_pause,link_down,fec_corr}` | `ETHTOOL_GSTATS` (`ethtool -S`) | Fronthaul NIC driver counters, cumulative as the driver reports them, 0 when the counter or the NIC is missing |

- **Host NICs.** The host NIC list now comes from `/proc/1/net/dev` under `--infra-host-proc`: the host init network
  namespace. Earlier versions read `/proc/net/dev`, a link to the reader's own namespace, so in a pod `nic0` was the
  pod's `eth0`. The reader falls back to `/proc/net/dev` when `/proc/1/net/dev` is unreadable. Interfaces whose name
  starts with a `--infra-nic-filter` prefix are skipped. The default is
  `veth,cali,kube-,flannel,docker,br-,cni,lxc,tunl,vxlan,genev,tap,virbr`, and `-` turns the filter off. SR-IOV VFs
  (`device/physfn`) and VF representors (`phys_port_name` with `vf`) are always skipped, so the VFs of the fronthaul
  port do not fill the 8 slots. `carrier_changes` is read from `--infra-host-sys`, which is the host's view when it
  is a bind mount of the host `/sys`.
- **Fronthaul NICs.** `--infra-nics` (env `AURORA_INFRA_NICS`) takes at most 4 interface names or PCI BDFs (e.g. the
  `fh_pci` of the Aerial L1, `0000:01:00.0`). A BDF is resolved through `<sys>/sys/bus/pci/devices/<bdf>/net/`. The
  default is empty: collection off.
  - At start the reader joins `<proc>/proc/1/ns/net`, creates one socket and returns to its own namespace. The socket
    keeps the host namespace, so a poll is one `SIOCETHTOOL` per NIC and needs no `setns()`. Joining needs
    `CAP_SYS_ADMIN` and the host `/proc`; without them the socket stays in the reader's namespace, which works only
    with `hostNetwork`.
  - Counter names, first match wins: mlx5 (`rx_bytes_phy`, `rx_discards_phy`, `rx_out_of_buffer`,
    `rx_crc_errors_phy`, `rx_symbol_err_phy`, `rx_in_range_len_errors_phy`, `rx_pause_ctrl_phy`, `tx_pause_ctrl_phy`,
    `link_down_events_phy`, `rx_corrected_bits_phy`, ...), then ice/E810 (`*.nic`, `port.*`), then generic names
    (`rx_bytes`, `rx_packets`, `rx_crc_errors`, `rx_missed_errors`). mlx5 `*_phy` counters are port counters, so on a
    bifurcated port they include the traffic Aerial/DPDK handles.
  - Compare with `ethtool -S <if>` on the host.
- **Deployment.** These metrics need `AURORA_INFRA=yes`, the host `/proc` and `/sys` mounted read-only at `/host/proc`
  and `/host/sys`, and, for the fronthaul NICs, `CAP_SYS_ADMIN` on the reader container. hwmon and the GSTATS ioctl
  need no capability. RAPL `energy_uj` is root-only on recent kernels. On GH200, check the power meter labels with
  `grep . /sys/class/hwmon/*/name /sys/class/hwmon/*/device/power*_oem_info`.

## Semantics vs. OAI

OAI producers wrote the segment live, and a separate thread zeroed it every interval. A reader could therefore observe
a half-filled interval, and several ~1 Hz producers raced the 100 ms reset.

In OCUDU, hooks update process-private relaxed atomics instead. The `aurora_reset` thread folds them into the segment
once per interval, so the segment always holds the last *completed* interval and `timestamp_us` changes exactly once
per interval.

The following stay the same as OAI:

| Kind of value | Fields |
|---------------|--------|
| Interval deltas | Flows, HARQ, CRC, FAPI, histograms, per-UE MAC/RLC/PDCP/GTP counters, rusage |
| Gauges | SNR, CQI, BSR, PHR, buffer occupancy, HOL delay |
| Cumulative | Handover attempts/success, starvation events |

**UE key.** OCUDU has no RNTI in RLC/PDCP/F1-U/GTP-U.

- Per-UE arrays are indexed by `ue_index % 100`. On the DU/gNB side this is `du_ue_index`; on the CU-UP/CU-CP side it
  is `cu_up_ue_index` or `cu_cp_ue_index`.
- MAC and RLC rows carry the C-RNTI.
- PDCP and GTP rows carry `ue_index + 1`, because readers treat 0 as an empty slot.

## Where each group comes from

| Group | OCUDU source |
|-------|--------------|
| 1 bhtx_in/out | `gtpu_demux_impl` N3 queue push / dequeue |
| 1 bhrx_in/out | NG-U `udp_network_gateway_impl` queue push / `sendmmsg` |
| 1 mhtx_in/out, mhrx_in/out | CU-UP `f1u_bearer_impl` (`handle_sdu`, `handle_pdu` / `handle_pdu_impl`) |
| 1 f1u_rlc, rlc_f1 | DU `f1u_bearer_impl` (`handle_pdu_impl`, `handle_sdu`) |
| 1 rlc_mac, mac_rlc | MAC `dl_sch_pdu_assembler` (`on_new_tx_sdu`), `pdu_rx_handler::handle_sdu` |
| 1 mac_dl_bo | scheduler DL buffer-state indication, summed over LCIDs per UE |
| 2 HARQ | `cell_event_manager::handle_harq_ind` (ACK / NACK / DTX per HARQ process) |
| 3 CRC | `cell_event_manager::handle_ue_crc` |
| ext UL L1 (`ul_phy_*`) | FAPI CRC.indication / UCI.indication, see [UL L1 measurements](#ul-l1-measurements) |
| ext scheduler / DU-high (`sched_*`, `duh_*`) | scheduler tap, `cell_metrics_handler`, `cell_event_manager`, FAPI ERROR.indication translator, `mac_dl_cell_metric_handler`, `pdu_rx_handler`, see [Scheduler and DU-high metrics](#scheduler-and-du-high-metrics) |
| 5, 6, 7 FAPI | `lib/scheduler/logging/aurora_sched_tap.cpp`: every PDSCH/PUSCH UE grant of each slot result |
| 4, 8, 11, 12 aggregates | publisher (`aurora_publish.cpp`) from per-UE MAC state |
| 11 sched loop / PRB use | `cell_scheduler::run_slot` decision latency, real cell PRB count and DL/UL slot count (OAI assumed 106 PRBs) |
| 11 handover | CU-CP `mobility_manager_metrics_aggregator`: per source gNB-DU ID in `ext.ho_du[]` (totals in RC cell 0); N2 preparations in `ext.ho_prep_*` |
| 11 du_count | CU-CP `du_processor_repository` add/remove |
| 11 rsrq_avg | CU-CP serving-cell SS-RSRQ from measurement reports (always 0 in OAI) |
| ext buffer pool (`bufpool_*`) | publisher: `byte_buffer` segment pool central cache and capacity, see [Platform metrics](#platform-metrics) |
| ext L1 FAPI (`l1_fapi_*`) | MAC-side FAPI P7 translators: SLOT/ERROR/RX_Data/CRC/UCI/SRS/RACH.indication and DL_TTI/UL_TTI/UL_DCI/TX_Data.request, see [L1 FAPI boundary metrics](#l1-fapi-boundary-metrics) |
| ext CU-CP (`rrc_*`, `meas_*`, `cucp_*`, `ngap_*`) | `rrc_du_metrics_aggregator`, `cu_cp_impl::handle_measurement_report`, a CU-CP snapshot timer, `amf_connection_manager`, see [CU-CP metrics](#cu-cp-metrics) |
| 12 per-UE MAC | scheduler events (CSI, BSR, PHR, PUCCH SNR, UE create/remove), HARQ manager failures, MAC RLF detector |
| 13 RLC | RLC metrics containers (always mirrored, independent of RLC metrics reporting), TX buffer state, RX window scan; version 5 drops, discards, malformed PDUs, SDU and pull latency, see [RLC and PDCP metrics](#rlc-and-pdcp-metrics) |
| 14 PDCP | PDCP metrics containers, reordering (out-of-order, t-Reordering losses), crypto latency; version 5 RX crypto time, RX SDU latency, integrity failures |
| 15 GTP-U | PSUP tunnel TX/RX, slot allocated per tunnel, N3 demux unknown TEID |
| 16 rusage | `getrusage(RUSAGE_SELF)` deltas |
| 17 threads | `thread/` (procfs / eBPF collectors copied from OAI) |
| 18 infra | `infra/`, run by `aurora_reader --infra-enabled yes` |
| F1-C (`f1c_*`) | F1-C gateways (`lib/f1ap/gateways/f1c_aurora_tap.cpp`): CU-CP SCTP server, DU SCTP client, co-located connector |
| F1-U (`f1u_*`) | CU-UP F1-U TX/RX metric helpers; DU `f1u_bearer_impl` in a DU-only process |

**F1-C and F1-U.** These fields are part of `struct aurora_metrics` (after `thread_stats`, before `ext`). DL is
CU-CP/CU-UP to DU, UL is DU to CU-CP/CU-UP.

- F1-C: F1AP messages, encoded bytes and largest message per direction; RRC Message Transfer messages and bytes (SRB
  traffic on F1-C); decode errors, Initial UL RRC Message Transfers, Paging, DU-initiated UE Context Release Requests,
  F1 Resets, Error Indications; F1 links up; and for F1 Setup, UE Context Setup, Modification and Release the
  attempts, successes, failures and request-to-outcome latency (matched by gNB-CU UE F1AP ID or transaction ID). A
  request without outcome after 5 s counts in `f1c_proc_timeouts`. Each message is counted once per process, at the
  F1-C gateway; the co-located gNB connector encodes the messages to measure them while AURORA is active.
- F1-U: NR-U DL/UL PDUs, drops per direction, PDCP discards requested towards the DU, Data Delivery Status messages
  and their handling failures. Counted on the CU-UP side, or on the DU side in a DU-only process, so a gNB counts each
  PDU once. The byte counts stay in Group 1 (`mhtx_*`, `mhrx_*`, `f1u_rlc`, `rlc_f1`).

**Default thread whitelist.** It covers every thread name the OCUDU code base sets, as they appear in
`/proc/<pid>/task/<tid>/comm` (`unique_thread` truncates to 15 characters). A test checks it against the real names
(`aurora_core_test`, `aurora_thread_whitelist.*`).

| Source | Names |
|--------|-------|
| Main thread of each app | `gnb`, `odu`, `ocu`, `ocucp`, `ocuup`, `odu_low`. The ocudulog backend thread and unnamed library threads inherit this name. |
| `apps/services/worker_manager` | `main_pool#*`, `phy_worker`, `radio`, `split6`, `ru_timing`, `ru_txrx_#*`, `ru_dummy`, `lower_phy#*`, `lower_phy_tx#*`, `lower_phy_rx#*`, `lower_phy_ul#*` |
| Optional dedicated layer workers (`expert_execution.threads`) | `mac_sched#*` (MAC scheduler, one per cell), `pdcp` (CU-UP PDCP), `cu_cp` (CU-CP, SRB PDCP included) |
| Support threads | `io_broker_epoll`, `ws_server` (remote control), `tracer_worker` (event tracing), `rx_symb_print` (PHY RX grid printer) |
| `ocudu_phy_tap` and libzmq | `SRSIQDump`, `ULPhyTap`, `ZMQbg/*` |
| AURORA | `aurora_reset` |
| `apps/examples` | `async_thread`, `lower_phy`, `lower_phy_dl`, `lower_phy_ul`, `lower_phy_prach`, `low_rx`, `low_tx`, `low_dl`, `low_ul`, `ru_rx_#*`, `ru_emu_#*`, `ru_emulator`, `radio_ssb`, `radio_util_samp`, `rx_power_analyz` |

Whitespace and newlines around entries are ignored, so the list can span several YAML lines. The registry keeps at most
64 patterns and tracks at most 64 threads.

`aurora_reader` appends `_<tid>` to the CSV columns of threads whose name is shared with another thread.

## ANOMALY

The ANOMALY server uses the same line protocol and ports as OAI:

- Commands: `PING`, `STATUS`, `SET target=... type=... duration_ms=...`, `CLEAR`, and (OCUDU) `LABEL value=...`.
- OCUDU: `PING` and `STATUS` replies carry `started_us`, the wall-clock time the anomaly server (and with it the AURORA
  publisher) started, i.e. where the samples and aurora_reader's warm-up begin.
- Ports: 47010 (gNB), 47011 (DU), 47012 (CU), 47013 (CU-CP), 47014 (CU-UP).
- Environment variables `AURORA_ANOMALY_PORT`, `AURORA_ANOMALY_BIND` and `AURORA_ANOMALY_TOKEN` apply as before.

The server binds to `127.0.0.1` by default, so an injector sidecar in the same pod (shared network namespace) reaches
it without exposing the port. Example, a MAC contention rising from 10 % to 80 % over one minute:

```bash
echo "SET type=MAC_CONTENTION duration_ms=60000 load_min=10 load_max=80 step_ms=5000" | nc 127.0.0.1 47010
```

### MAC_CONTENTION and PDCP_CONTENTION

These start `stress-ng` on the CPUs of the dedicated `mac_sched#<cell>` or `pdcp` worker, with the worker's own
scheduling policy and priority. With `SCHED_FIFO` at the same priority neither preempts the other: each keeps the CPU
until it blocks, so the worker waits for up to one stressor busy slice whenever it wakes up during one.

- The workers are found by thread name and must exist: enable `expert_execution.threads.mac_sched` (gNB, DU) or
  `expert_execution.threads.pdcp` (gNB, CU, CU-UP), see `configs/dedicated_layer_workers.yml`. Otherwise `SET` returns
  `ERR code=NO_WORKER`.
- Give each worker its own CPUs (`expert_execution.affinities.mac_sched_cpus` / `pdcp_cpus`). Without them it falls
  back to the main thread pool CPUs, and the stressor hits the pool as well; the `SET` reply then carries
  `warning=other_rt_threads_share_these_cpus`.
- `stress-ng` must be on `PATH` (it is in the Docker images), or set `AURORA_ANOMALY_STRESS_NG` to its path. It is
  started by the RAN process itself, so it lands in the same container and CPU set as the worker.

| Parameter | Default | Meaning |
|-----------|---------|---------|
| `duration_ms` | 10000 | stressor lifetime (max 1 h); `CLEAR` stops it earlier |
| `load` | 50 | constant busy share of the stressor in percent (1-100), when no ramp is given |
| `load_min` | `load` | ramp start in percent (1-100) |
| `load_max` | `load_min` | ramp end in percent (1-100); the load rises linearly from `load_min` to `load_max` over `duration_ms` |
| `step_ms` | 1000 | ramp step (>= 100). stress-ng cannot change its load while running, so each step restarts it, leaving a gap of a few ms |
| `slice_ms` | 1 | busy slice in ms (1-100), i.e. the longest wait it imposes on the worker per wake-up |
| `prio_offset` | 0 | stressor priority relative to the worker (-10..10), capped at 98, one below the listener thread. `1` preempts the worker: a deterministic CPU steal of `load` % instead of competition |
| `cell` | all | MAC only: target `mac_sched#<cell>` |

The reply reports what was targeted, e.g. `OK applied=1 ... threads=1 cpus=12 policy=SCHED_FIFO worker_prio=97
stress_prio=97 load_min=10 load_max=80 step_ms=5000 steps=12 slice_ms=1 pid=1234 shared_rt_threads=0`. It also reports `load_min`, `load_max`,
`step_ms` and `steps`. `STATUS` adds `mac_stress_cpus`, `mac_stress_load`, `pdcp_stress_cpus` and `pdcp_stress_load`
(the load of the running step). stress-ng also gets `--timeout duration + 2 s`, so it stops even if the RAN process dies.

`SCHED_DEADLINE` is not offered: the kernel does not allow a deadline task to be pinned to a subset of the CPUs.

### Anomaly label

The `anomaly_label` of every sample comes from the anomaly-injector sidecar only, so it can also name anomalies the
RAN process cannot inject itself (network impairment, host stress, ...):

- `LABEL value=<label>` sets it: 1-31 characters of `a-z 0-9 _ + -`, e.g. `mac_contention`, `link_flap`, `normal`.
  The reply is `OK label=<label> changed=<0|1>`, and `STATUS` shows it as `label=`.
- The RAN process keeps the label until the next `LABEL`, and the publisher stamps it on every sample
  (`ext.anomaly_label`). It is `normal` from the start until the first `LABEL`. `SET` / `CLEAR` never change it.
- `aurora_reader` writes it as the last CSV column, `anomaly_label`, and as the `anomaly_label` field of the
  `aurora_anomaly` InfluxDB measurement. It reads `unknown` from a producer older than extension version 2.
- The sidecar sends the label when it changes and re-sends it every second, so a restarted RAN process (label back to
  `normal`) gets it again within a second. One command costs the RAN process about 15 us of CPU on the listener
  thread. The listener runs at the top `SCHED_FIFO` priority (99), so a stressor and the real-time workers filling
  every CPU of the process cannot starve it and keep a burst from ending; it blocks in `select()` between commands.

A sample is labelled by the label the RAN process holds when the sample is published. For an anomaly injected by
another tool, set the label right before injecting it and back to `normal` right after stopping it.

### anomaly-injector sidecar (`docker/anomaly_injector/`)

`utils/anomaly_injector/anomaly_injector.py` runs as a sidecar in the RAN pod (shared network namespace), image
`24whitedevil/netsys-ocudu-anomaly-injector`. As a daemon it holds the label, plays an optional schedule, and offers a
control port, `127.0.0.1:47020` (`ANOMALY_INJECTOR_PORT`), with the same line protocol: `LABEL value=...` changes the
daemon's label, every other line is forwarded to the RAN process. Tools in other containers of the pod label their
anomalies there, because a label sent directly to the RAN process would be overwritten by the daemon's next re-send.

```bash
anomaly-injector                                                            # daemon: run if $ANOMALY_SCHEDULE is set, else idle
anomaly-injector label link_flap                                            # through the daemon (direct if none runs)
echo "LABEL value=normal" | nc 127.0.0.1 47020                              # same, from any container of the pod
anomaly-injector send SET type=PDCP_CONTENTION duration_ms=30000 load=40   # one command to the RAN process
anomaly-injector status
```

A schedule is JSON, given as a file path or inline in `ANOMALY_SCHEDULE`. Either fixed steps, see
`docker/anomaly_injector/schedule.example.json`:

```json
{"repeat": true, "start_delay_ms": 30000, "steps": [
  {"type": "NONE", "duration_ms": 60000},
  {"type": "MAC_CONTENTION", "duration_ms": 120000, "load_min": 10, "load_max": 80, "step_ms": 10000},
  {"type": "LABEL_ONLY", "label": "link_flap", "duration_ms": 30000}]}
```

- `NONE`: a normal period, label `normal`.
- `LABEL_ONLY`: sets `label` for the step; the anomaly itself comes from elsewhere.
- Any other type is sent as `SET` with the other keys as parameters. Its label is `label`, by default the lower-case
  type (`mac_contention`). It is set once the RAN process has confirmed the `SET`, and back to `normal` after the
  step's `CLEAR`, so labelled samples always lie inside the anomaly.

Or random RAN-injected anomalies separated by normal gaps, each range drawn uniformly:

```json
{"random": {"types": ["MAC_CONTENTION", "PDCP_CONTENTION"], "duration_ms": [30000, 120000],
            "gap_ms": [30000, 90000], "load_min": [5, 30], "load_max": [40, 95], "step_ms": 5000,
            "count": 0, "seed": 1}}
```

The daemon waits until the RAN process answers `PING` and starts from label `normal`. It logs every command and reply
to stdout as JSON lines with the wall-clock time (`ts_us`, comparable with `timestamp_us`); the periodic re-sends are
not logged. After a schedule it keeps holding the label. On SIGTERM it changes nothing: the pod, RAN process included,
is stopping, and the samples published meanwhile keep the current label. Environment: `AURORA_ANOMALY_HOST` (127.0.0.1), `AURORA_ANOMALY_PORT` (47010;
47011 DU, 47012 CU, 47013 CU-CP, 47014 CU-UP), `AURORA_ANOMALY_TOKEN`, `ANOMALY_SCHEDULE`, `ANOMALY_CONNECT_TIMEOUT_S`
(0 = wait forever), `ANOMALY_LABEL_RESEND_S` (1; 0 = only on change), `ANOMALY_INJECTOR_PORT` (47020; 0 = none),
`ANOMALY_RESTART_DEPLOYMENT` (watchdog, below).

Control-port commands besides `LABEL` and forwarding (also as `anomaly-injector inject|lease|daemon-status`):

| Command | Effect |
|---------|--------|
| `INJECT label=<label> type=<TYPE> <SET parameters>` | `SET` to the RAN process; on `OK` sets the label (default: lower-case type) |
| `LABEL value=<label> duration_ms=<ms>` | as `LABEL`, and tells the watchdog when the anomaly (injected elsewhere) ends |
| `LEASE ttl_s=<s>` | renews the controller lease |
| `DAEMON` | `OK label=... lease_s=<left> anomaly_s=<left> fronthaul_mbps=<rate> bursts=<lane:on/off/count,...>` |

**Bursts.** An `INJECT` (or `MULTI`, or one anomaly of a `MULTI`) with `burst_ms` is not one continuous anomaly: inside
its `duration_ms` the sidecar plays repeated short bursts, so the controller only sets the segment and the sidecar
decides when each burst runs.

```text
INJECT label=pdcp_preemption type=PDCP_CONTENTION duration_ms=3500000 burst_ms=800-6000 period_ms=10000 load_min=92 load_max=98 prio_offset=1
```

- `burst_ms` and `period_ms` (start to start) are ranges (`min-max`, or one value) drawn for every burst. The level is
  drawn per burst from `load_min`..`load_max` (or `load=lo-hi`), `rate_min_mbps`..`rate_max_mbps` for `FRONTHAUL`. Other
  keys (`prio_offset`, `slice_ms`, ...) go to `SET` unchanged.
- Each burst is one `SET` of the burst's length plus 300 ms, then `CLEAR`. The label is set once the burst is applied
  and back to `normal` before it is stopped, so labelled samples lie inside the anomaly.
- In a burst `MULTI` every anomaly bursts on its own schedule (`burst_ms` / `period_ms` at the top level are the
  default) and the label names the anomalies active at that moment, joined by `+`: `mac`, `pdcp`, `fh` by default, e.g.
  `mac+fh` (a sub-anomaly's `label` overrides; every combination must fit 31 characters).
- Every burst is logged as a `burst` event with `label`, `level`, `dur_ms`, `start_us` and `end_us` (same clock as the
  AURORA `timestamp_us`).
- The first burst of every anomaly is applied before the reply (all-or-nothing), so a bad parameter fails the `INJECT`;
  the reply carries the segment's `duration_ms` (anomaly-ctl's clamp guard). A new `INJECT` / `MULTI` or
  `CLEAR type=ALL` ends the bursts; with a lost lease they run to the end of the segment, which leaves the label
  `normal`.

In an anomaly-ctl campaign the same keys go in the segment, ranges as strings or lists:
`{"type": "PDCP_CONTENTION", "duration_s": 3500, "burst_ms": [800, 6000], "period_ms": 10000, "load_min": 92,
"load_max": 98, "prio_offset": 1, "label": "pdcp_preemption"}`.

**Watchdog.** Armed by the first `LEASE`. If the lease runs out while the label is not `normal`, the sidecar lets the
current anomaly end (its `duration_ms`), sends `CLEAR type=ALL`, labels `recovery` and restarts its own pod: it patches
the pod template of `ANOMALY_RESTART_DEPLOYMENT` like `kubectl rollout restart`, through the Kubernetes API with the
pod's service account (token, CA and namespace under `/var/run/secrets/kubernetes.io/serviceaccount`). That needs a
Role with `patch` on that Deployment. The restarted pod has no lease, so it stays `normal`. With the label `normal`
the watchdog does nothing.

### anomaly-ctl (management node)

`utils/anomaly_injector/anomaly_ctl.py` (also `/usr/local/bin/anomaly-ctl` in the injector image) plays campaigns on a
RAN pod through `kubectl` only:

```bash
anomaly-ctl --log run.jsonl run campaign.json      # namespace / deployment in the file, or -n / -d
anomaly-ctl -n <ns> -d <deployment> status | restart | label <label> | send <line>
```

For every segment (`NONE`, `LABEL_ONLY`, or an anomaly type with its `SET` parameters, `duration_s` recorded):

1. `kubectl rollout restart`, wait for Ready and for the RAN process to answer; retried `--restart-retries` (5) times
   with `--ready-timeout` (300 s) each, then the campaign is aborted.
2. Wait for the warm-up: `AURORA_WARMUP_S`, read from the Deployment.
3. `--inject-lead` (3 s) before it ends, `inject` / `label` through the sidecar, with `--margin` (30 s) more anomaly
   than the segment needs, so the anomaly still runs when the next restart stops the pod.
4. Record `duration_s`; the log gets a `segment_recorded` line with the label and `record_start_us` /
   `record_end_us`.

It renews the sidecar lease every 10 s (valid 60 s) and, at the end or on Ctrl-C, restarts the pod once more and leaves
it `normal`. Campaign files may also use `"random"` (anomaly types, `duration_s` / `gap_s` / load ranges, `count`,
`seed`) and `"repeat"` (0 = forever). See the docstring for the format; the campus5g-ng deployment and campaigns are
in `metrics/anomaly/` of campus5g-ng.

### Other anomaly types

They are injected on the data path. In OAI, the MAC/RLC/PDCP hooks ran in the ~1 Hz statistics thread.

| Hook | Injection point | Anomaly types |
|------|-----------------|---------------|
| MAC | every scheduler slot of a cell | `L1_THREAD_CONTENTION` (`delay_us`), `QUEUE_TUNING` (`jitter_us`) |
| RLC | every RLC TX SDU | `QUEUE_TUNING` |
| PDCP | every PDCP TX SDU | `QUEUE_TUNING` |

`MEMORY_LEAK` (`bytes_per_sec`) runs in its own worker thread.

## Build

- The framework is always built and stays inactive until `aurora.enable: true`.
- The eBPF backends are compiled when libbpf >= 1.0, clang and bpftool are found, unless
  `-DENABLE_AURORA_EBPF=OFF` is set.
- The BPF programs target the build architecture, x86-64 or arm64. `lib/aurora/bpf/<arch>/vmlinux.h` holds the kernel
  types (`bpftool btf dump file /sys/kernel/btf/vmlinux format c` on a host of that architecture). Tracepoints that
  only x86 has (`exceptions/page_fault_user`, `irq_vectors/*`) are optional: on arm64 the container page faults come
  from procfs and the thread metrics count no system interrupt vectors.
- **libbpf >= 1.0 is required.** Kernels >= 6.0 publish `BTF_KIND_ENUM64` in `/sys/kernel/btf/vmlinux`, which older
  libbpf cannot parse. Loading then fails at runtime with `failed to find valid kernel BTF`.
- Ubuntu 22.04 ships libbpf 0.5. Build a newer one locally and point CMake at it:

  ```bash
  git clone --depth 1 --branch v1.4.0 https://github.com/libbpf/libbpf.git build/third_party/libbpf-src
  mkdir -p build/third_party/libbpf-obj
  make -C build/third_party/libbpf-src/src BUILD_STATIC_ONLY=1 OBJDIR=$PWD/build/third_party/libbpf-obj \
       DESTDIR=$PWD/build/third_party/libbpf PREFIX=/ LIBDIR=/lib install
  cmake -B build -DAURORA_LIBBPF_DIR=$PWD/build/third_party/libbpf
  ```

- Running the eBPF backends needs root, or `CAP_BPF` + `CAP_PERFMON` (plus `CAP_SYS_ADMIN` for the infra cgroup
  lookup), and tracefs at `/sys/kernel/tracing` (in a container, mount the host's).
- Docker images built from `docker/Dockerfile` install the eBPF build and runtime dependencies on Debian and Ubuntu
  (`docker/scripts/install_aurora_ebpf_dependencies.sh`) and give the RAN binaries the `cap_bpf` and `cap_perfmon`
  file capabilities. The container must allow both, e.g. `privileged: true` or `cap_add: [BPF, PERFMON]`, otherwise
  the binary fails to start with "operation not permitted".
- The thread collectors (procfs or eBPF) are driven by the publisher once per interval, so every published interval is
  complete. OAI used a free-running collector thread that raced the reset and could destroy the BPF skeleton while still
  reading its maps.
- **eBPF counters are cumulative.** The BPF programs never reset the per-TID entries, and user space never writes to
  them: each interval it looks up the TID of every monitored slot (no map walk) and publishes the deltas against the
  previous totals. The per-interval maximum comes from an `interval_epoch` map that user space advances once per
  interval. Entries of exited threads are deleted when their slot is freed.
  - OAI reset every entry while walking the hash map with `get_next_key`. An update moves the element to the head of
    its bucket, so two TIDs in one bucket made the walk loop forever and hung the publisher.
- **eBPF voluntary/involuntary context switches** follow the kernel's `nvcsw`/`nivcsw` rule: a switch is involuntary
  when the task was still runnable (`prev_state` "R" or "R+").
  - OAI counted only "R+" (`0x100`) as involuntary.
  - User-space threads are preempted on return to user mode and report plain "R", so OAI counted every preemption as
    voluntary.

## Tests

| Test | What it checks |
|------|----------------|
| `tests/unittests/aurora/aurora_core_test` | Hook → publish semantics for every group |
| `tests/unittests/aurora/aurora_e2e_test` | Publisher thread and procfs thread collector through the SysV segment |
| `tests/unittests/aurora/aurora_e3_test` | `AURORA_KPM` encoding and an E3AP setup/subscribe/indication/release exchange |
| `tests/unittests/aurora/aurora_infra_test` | Infra host collectors on fake `/proc` and `/sys` trees: hwmon power, temperature and fan labels, RAPL wrap, host NIC filter, ethtool counter mapping (mocked ioctl) |
| `tests/unittests/aurora/aurora_reader_rb_test` | `aurora_reader` per-bearer InfluxDB points (`aurora_rlc_rb`, `aurora_pdcp_rb`, `aurora_gtp_tunnel`) and the per-bearer CSV |
| `tests/unittests/aurora/aurora_reader_aerial_test` | `aurora_reader` Aerial scrape: cell list and URL parsing, Prometheus parser, per-scrape deltas, `aerial_*` columns and `aurora_aerial` points |
| `tests/unittests/aurora/aurora_reader_ue_test` | `aurora_reader` per-UE rows, CSV and `aurora_ue` points; CU-CP `aurora_ue_meas` / `aurora_cucp_ue` and `aurora_handover_du` points |
| `du_high_test --gtest_filter=*aurora*` | Scheduler, MAC, RLC and F1-U in a real DU-high UE flow |
| `cu_up_test --gtest_filter=*aurora*` | Real N3 socket, GTP-U, PDCP |
| `cu_cp_test --gtest_filter=*aurora*` | Inter-DU handover counters |

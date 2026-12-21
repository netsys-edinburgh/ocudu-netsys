#!/bin/sh
# aurora_reader sidecar entrypoint.
#
# Arguments, if any, are passed to aurora_reader unchanged (e.g. `--once`). Otherwise the command line is built from:
#   AURORA_CONFIG          OCUDU app YAML with an `aurora:` section (shm_key / collection_interval_ms / ran_type)
#   AURORA_SHM_KEY         SysV key of the RAN process segment            (default 0xDEADBEEF)
#   AURORA_RAN_TYPE        gnb|du|cu|cu_cp|cu_up; empty = read from SHM   (default empty)
#   AURORA_INTERVAL_MS     poll interval                                   (default: from config / 100)
#   AURORA_SAMPLES         rows buffered per CSV flush                     (default 100)
#   AURORA_OUTPUT          CSV path; the RAN type is prefixed to the name  (default /data/aurora_metrics_<ts>.csv)
#   AURORA_INFRA           yes|no host/container metrics                   (default yes)
#   AURORA_INFRA_BACKEND   auto|ebpf|procfs                                (default auto)
#   AURORA_INFRA_CONTAINER RAN container name; empty = auto by RAN type    (default empty)
#   AURORA_INFRA_POD_UID   Kubernetes pod UID: find the RAN container in the pod's cgroup (default empty = docker)
#   AURORA_INFRA_PROC_NAME RAN process name in that pod, e.g. odu, ocu, gnb (needs AURORA_INFRA_POD_UID)
#   AURORA_INFRA_INTERVAL  infra poll interval, ms                         (default 1000)
#   AURORA_HOST_PREFIX     where the host /proc and /sys are mounted       (default /host)
#   AURORA_INFRA_GPU       yes|no NVIDIA GPU metrics via nvidia-smi (needs AURORA_INFRA yes)   (default no)
#   AURORA_AERIAL_URL      Aerial L1 Prometheus endpoint to scrape, http://host:port/path; empty = off
#                                                                          (default empty)
#   AURORA_AERIAL_CELLS    Aerial 'cell' labels to keep, comma-separated   (default: aurora_reader's, "1")
#   AURORA_AERIAL_INTERVAL Aerial scrape interval, ms                      (default: aurora_reader's, 1000)
#   AURORA_AERIAL_TIMEOUT  Aerial scrape timeout, ms                       (default: aurora_reader's, 300)
#   AURORA_WAIT_S          seconds to wait for the RAN segment, 0 = forever (default 0)
# Read by aurora_reader itself (passed through the environment):
#   AURORA_OUTPUT_MODE     csv|influx|both                                 (default csv)
#   AURORA_INFLUX_URL      Telegraf socket_listener, udp://|tcp://host:port or unix:///path
#                                                                          (default udp://127.0.0.1:8094)
#   AURORA_INFLUX_TAGS     extra tags on every InfluxDB point, k=v,k=v      (default empty)
set -eu

if [ "$#" -gt 0 ]; then
    exec aurora_reader "$@"
fi

set --
[ -n "${AURORA_CONFIG:-}" ] && set -- "$@" "${AURORA_CONFIG}"
[ -n "${AURORA_SHM_KEY:-}" ] && set -- "$@" --shm-key "${AURORA_SHM_KEY}"
[ -n "${AURORA_RAN_TYPE:-}" ] && set -- "$@" --ran-type "${AURORA_RAN_TYPE}"
[ -n "${AURORA_INTERVAL_MS:-}" ] && set -- "$@" --interval "${AURORA_INTERVAL_MS}"
set -- "$@" --samples "${AURORA_SAMPLES:-100}"
[ -n "${AURORA_OUTPUT:-}" ] && set -- "$@" --output "${AURORA_OUTPUT}"

if [ "${AURORA_INFRA:-yes}" = "yes" ]; then
    set -- "$@" --infra-enabled yes \
        --infra-backend "${AURORA_INFRA_BACKEND:-auto}" \
        --infra-interval "${AURORA_INFRA_INTERVAL:-1000}" \
        --infra-host-proc "${AURORA_HOST_PREFIX:-/host}" \
        --infra-host-sys "${AURORA_HOST_PREFIX:-/host}"
    [ -n "${AURORA_INFRA_CONTAINER:-}" ] && set -- "$@" --infra-container "${AURORA_INFRA_CONTAINER}"
    [ -n "${AURORA_INFRA_POD_UID:-}" ] && set -- "$@" --infra-pod-uid "${AURORA_INFRA_POD_UID}"
    [ -n "${AURORA_INFRA_PROC_NAME:-}" ] && set -- "$@" --infra-proc-name "${AURORA_INFRA_PROC_NAME}"
    [ "${AURORA_INFRA_GPU:-no}" = "yes" ] && set -- "$@" --infra-gpu yes
fi
if [ -n "${AURORA_AERIAL_URL:-}" ]; then
    set -- "$@" --aerial-metrics-url "${AURORA_AERIAL_URL}"
    [ -n "${AURORA_AERIAL_CELLS:-}" ] && set -- "$@" --aerial-cells "${AURORA_AERIAL_CELLS}"
    [ -n "${AURORA_AERIAL_INTERVAL:-}" ] && set -- "$@" --aerial-interval "${AURORA_AERIAL_INTERVAL}"
    [ -n "${AURORA_AERIAL_TIMEOUT:-}" ] && set -- "$@" --aerial-timeout "${AURORA_AERIAL_TIMEOUT}"
fi

# Wait until the RAN process has created its AURORA segment (it may start after the sidecar).
key="${AURORA_SHM_KEY:-0xDEADBEEF}"
waited=0
until aurora_reader --shm-key "$key" --once >/dev/null 2>&1; do
    if [ "${AURORA_WAIT_S:-0}" -gt 0 ] && [ "$waited" -ge "${AURORA_WAIT_S}" ]; then
        echo "aurora_reader sidecar: no AURORA segment with key $key after ${waited}s" >&2
        exit 1
    fi
    [ "$waited" -eq 0 ] && echo "aurora_reader sidecar: waiting for AURORA segment key $key ..." >&2
    sleep 1
    waited=$((waited + 1))
done

cd /data
echo "aurora_reader sidecar: aurora_reader $*" >&2
exec aurora_reader "$@"

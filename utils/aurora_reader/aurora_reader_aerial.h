/*
 * aurora_reader NVIDIA Aerial L1 scrape (OCUDU).
 *
 * The Aerial GPU L1 (cuphycontroller) exposes its counters only on its Prometheus endpoint
 * (aerial_metrics_backend_address, e.g. http://127.0.0.1:8081/metrics). They never reach the DU process, so they are
 * not in the AURORA shared memory. With --aerial-metrics-url, a scraper thread fetches that page every
 * --aerial-interval ms with a plain HTTP/1.1 GET (short timeout, no dependency), keeps a fixed set of families and
 * turns counters into per-scrape deltas. Each sample takes the latest scrape not yet taken and writes it as aerial_* columns:
 *   aerial_c<L>_<field>   per Aerial cell, for every 'cell' label L of --aerial-cells (fixed at header time; L has no
 *                         underscore, so InfluxDB splits the name at the first one)
 *   aerial_<field>        node level: scrape status, fronthaul NIC, FAPI message counts, node and GPU power
 * A row without a new scrape since the previous row has empty aerial_* fields, so nothing is counted twice; the
 * InfluxDB output skips empty fields (measurement aurora_aerial, tag cell for the per-cell columns).
 *
 * The parser, the delta step and the CSV writer are separate functions so that the unit tests can feed them a
 * captured exposition text without a network.
 */

#ifndef AURORA_READER_AERIAL_H
#define AURORA_READER_AERIAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Largest number of Aerial cells in --aerial-cells. */
#define AURORA_AERIAL_MAX_CELLS 8
/* Largest length of one 'cell' label value. */
#define AURORA_AERIAL_CELL_LABEL_LEN 16
/* Largest HTTP response kept (headers and body). */
#define AURORA_AERIAL_MAX_RESPONSE (4u * 1024u * 1024u)

/* Raw per-cell samples of one scrape. Counters, including the histogram _sum/_count series. */
enum {
    AERIAL_RAW_PDSCH_TB,
    AERIAL_RAW_PDSCH_TB_BYTES,
    AERIAL_RAW_PUSCH_TB,
    AERIAL_RAW_PUSCH_TB_BYTES,
    AERIAL_RAW_PUSCH_TB_CRC_ERR,
    AERIAL_RAW_DL_SLOTS,
    AERIAL_RAW_UL_SLOTS,
    AERIAL_RAW_PRACH_PREAMBLES,
    AERIAL_RAW_UL_UPLANE_EARLY,
    AERIAL_RAW_UL_UPLANE_ONTIME,
    AERIAL_RAW_UL_UPLANE_LATE,
    AERIAL_RAW_SRS_UPLANE_EARLY,
    AERIAL_RAW_SRS_UPLANE_ONTIME,
    AERIAL_RAW_SRS_UPLANE_LATE,
    AERIAL_RAW_PUSCH_LOST_PRBS,
    AERIAL_RAW_PRACH_LOST_PRBS,
    AERIAL_RAW_SRS_LOST_PRBS,
    AERIAL_RAW_CPLANE_TX_PKTS,
    AERIAL_RAW_CPLANE_TX_BYTES,
    AERIAL_RAW_UPLANE_TX_PKTS,
    AERIAL_RAW_UPLANE_TX_BYTES,
    AERIAL_RAW_UPLANE_RX_PKTS,
    AERIAL_RAW_UPLANE_RX_BYTES,
    AERIAL_RAW_PDSCH_PROC_SUM,
    AERIAL_RAW_PUSCH_PROC_SUM,
    AERIAL_RAW_PUCCH_PROC_SUM,
    AERIAL_RAW_PRACH_PROC_SUM,
    AERIAL_RAW_PDSCH_PROC_CNT,
    AERIAL_RAW_PUSCH_PROC_CNT,
    AERIAL_RAW_PUCCH_PROC_CNT,
    AERIAL_RAW_PRACH_PROC_CNT,
    AERIAL_RAW_PDSCH_UES_SUM,
    AERIAL_RAW_PUSCH_UES_SUM,
    AERIAL_RAW_PDSCH_UES_CNT,
    AERIAL_RAW_PUSCH_UES_CNT,
    AERIAL_RAW_CELL_N
};

/* Raw node samples of one scrape: NIC counters (summed over 'nic'), NIC gauges (max over 'nic'), FAPI message counters
 * (summed over 'cell'), power gauges (summed over 'socket' / 'gpu'). */
enum {
    AERIAL_RAW_NIC_RX_DROPPED,
    AERIAL_RAW_NIC_RX_FAILED,
    AERIAL_RAW_NIC_RX_NOMBUF,
    AERIAL_RAW_NIC_TX_FAILED,
    AERIAL_RAW_NIC_TX_SCHED_MISSED_IRQ,
    AERIAL_RAW_NIC_TX_SCHED_REARM_Q,
    AERIAL_RAW_NIC_TX_SCHED_CLOCK_Q,
    AERIAL_RAW_NIC_TX_SCHED_TS_PAST,
    AERIAL_RAW_NIC_TX_SCHED_TS_FUTURE,
    AERIAL_RAW_NIC_TX_SCHED_JITTER_NS, /* gauge */
    AERIAL_RAW_NIC_TX_SCHED_WANDER_NS, /* gauge */
    AERIAL_RAW_FAPI_L2L1_FIRST,        /* 10 L2 to L1 message types, k_fapi_l2l1 order */
    AERIAL_RAW_FAPI_L1L2_FIRST = AERIAL_RAW_FAPI_L2L1_FIRST + 10, /* 12 L1 to L2 message types */
    AERIAL_RAW_POWER_MODULE_W  = AERIAL_RAW_FAPI_L1L2_FIRST + 12, /* gauges from here on */
    AERIAL_RAW_POWER_GRACE_W,
    AERIAL_RAW_POWER_CPU_W,
    AERIAL_RAW_POWER_SYSIO_W,
    AERIAL_RAW_POWER_GPU_W,
    AERIAL_RAW_POWER_GPU_MODULE_W,
    AERIAL_RAW_NODE_N
};

/* One scrape, reduced to the kept families. present[] is 1 when at least one sample of the slot was seen. */
typedef struct {
    double        cell[AURORA_AERIAL_MAX_CELLS][AERIAL_RAW_CELL_N];
    unsigned char cell_present[AURORA_AERIAL_MAX_CELLS][AERIAL_RAW_CELL_N];
    double        node[AERIAL_RAW_NODE_N];
    unsigned char node_present[AERIAL_RAW_NODE_N];
} aurora_aerial_raw_t;

/* Number of per-cell and node output columns (aerial_c<L>_* / aerial_*). */
#define AURORA_AERIAL_CELL_COLS 33
#define AURORA_AERIAL_NODE_COLS 45

/* One published scrape: the values of every output column, present[] = 0 for an empty CSV field. */
typedef struct {
    uint64_t      seq; /* incremented per scrape attempt, 0 before the first */
    double        cell[AURORA_AERIAL_MAX_CELLS][AURORA_AERIAL_CELL_COLS];
    unsigned char cell_present[AURORA_AERIAL_MAX_CELLS][AURORA_AERIAL_CELL_COLS];
    double        node[AURORA_AERIAL_NODE_COLS];
    unsigned char node_present[AURORA_AERIAL_NODE_COLS];
} aurora_aerial_values_t;

/* Splits "1,2,..." into at most AURORA_AERIAL_MAX_CELLS 'cell' label values ([A-Za-z0-9], up to
 * AURORA_AERIAL_CELL_LABEL_LEN - 1 characters). Returns the number of cells, -1 on an invalid list. */
int aurora_aerial_parse_cells(const char *list, char cells[][AURORA_AERIAL_CELL_LABEL_LEN], int max_cells);

/* Splits "http://host[:port][/path]" (port 80 and path "/metrics" by default). Returns 0, or -1 when invalid. */
int aurora_aerial_parse_url(const char *url, char *host, size_t host_len, char *port, size_t port_len, char *path,
                            size_t path_len);

/* Checks an HTTP/1.x response of @len bytes in @resp: returns the status code, or -1 when malformed. On status 200,
 * *body / *body_len give the body; a chunked body is de-chunked in place. */
int aurora_aerial_http_body(char *resp, size_t len, char **body, size_t *body_len);

/* Parses a Prometheus text exposition of @len bytes and fills @raw (cleared first) with the kept families of the
 * @nof_cells 'cell' labels in @cells. '#' lines, unknown families, other cells, NaN and infinite values are skipped;
 * a trailing timestamp is ignored. Returns the number of samples kept. */
int aurora_aerial_parse(const char *text, size_t len, const char cells[][AURORA_AERIAL_CELL_LABEL_LEN], int nof_cells,
                        aurora_aerial_raw_t *raw);

/* Computes the output columns of the scrape @cur from the previous good scrape @prev (NULL for the first one), @dt_ms
 * apart. A counter becomes a delta; it is empty on the first scrape and when it went back (L1 restart). Gauges keep
 * the value read. @scrape_ms is the duration of the HTTP exchange. @infra_gpu_mw is the latest infra GPU 0 power (mW),
 * negative when unknown. out->seq is left unchanged. */
void aurora_aerial_compute(const aurora_aerial_raw_t *prev, const aurora_aerial_raw_t *cur, double dt_ms,
                           double scrape_ms, int nof_cells, double infra_gpu_mw, aurora_aerial_values_t *out);

/* Fills @out for a failed scrape: aerial_scrape_ok 0 and aerial_scrape_ms, every other field empty. */
void aurora_aerial_failed(double scrape_ms, aurora_aerial_values_t *out);

/* CSV columns: ",aerial_<node col>..." then ",aerial_c<L>_<cell col>..." per cell. @v NULL writes empty fields. */
void aurora_aerial_write_header(FILE *fp, const char cells[][AURORA_AERIAL_CELL_LABEL_LEN], int nof_cells);
void aurora_aerial_write_row(FILE *fp, const aurora_aerial_values_t *v, int nof_cells);

/* Scraper thread. */
typedef struct {
    const char *url;          /* http://host:port/path */
    const char *cells;        /* --aerial-cells list, NULL = "1" */
    unsigned    interval_ms;  /* scrape period */
    unsigned    timeout_ms;   /* whole HTTP exchange */
} aurora_aerial_cfg_t;

/* Starts the scraper thread. Returns 0, or -1 on an invalid configuration (the scrape stays off). */
int  aurora_aerial_start(const aurora_aerial_cfg_t *cfg);
/* 1 when the scraper is running (the CSV has aerial_* columns). */
int  aurora_aerial_enabled(void);
/* Latest infra GPU 0 power (mW, negative when unknown), used by the next scrape for aerial_gpu_energy_per_mbit_mj. */
void aurora_aerial_set_infra_gpu_power(double mw);
/* Copies the latest scrape into @out once: returns 1 when a scrape newer than the last one taken exists, 0 otherwise
 * (and when the scraper is off). Called once per sample, so that a scrape lands in exactly one row. */
int  aurora_aerial_take(aurora_aerial_values_t *out);
/* Header and row of the running scraper; nothing is written when it is off. @v NULL writes empty fields. */
void aurora_aerial_csv_header(FILE *fp);
void aurora_aerial_csv_row(FILE *fp, const aurora_aerial_values_t *v);
void aurora_aerial_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* AURORA_READER_AERIAL_H */

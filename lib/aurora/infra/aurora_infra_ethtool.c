/*
 * aurora_infra_ethtool.c: Fronthaul NIC driver counters (ethtool -S).
 *
 * With the Aerial L1 the fronthaul runs in cuPHY/DPDK, so OCUDU has no OFH
 * metrics. The NIC port counters (mlx5 *_phy, ice *.nic) are the host-side
 * fronthaul health signal: discards, out-of-buffer, CRC/symbol errors, pause
 * frames, link-down events.
 *
 * The aurora_reader pod is not in the host network namespace, so init joins
 * <host_proc_prefix>/proc/1/ns/net just long enough to create one socket and
 * then restores its own namespace. SIOCETHTOOL resolves the interface in the
 * namespace of the socket, so polls need no further setns(). Joining needs
 * CAP_SYS_ADMIN; without it the socket stays in our own namespace, which only
 * works when the NIC is visible there (hostNetwork).
 *
 * Init maps the wanted counter names to ETHTOOL_GSTATS indices and allocates
 * the stats buffer once; each poll is one ioctl per NIC.
 */

#define _GNU_SOURCE
#include "aurora_infra.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

/* One output counter and the driver names that feed it, first match wins
 * (mlx5 names, then ice/E810 names, then generic driver names). */
typedef struct {
    size_t      offset; /* in aurora_host_ethtool_nic_t */
    const char *names[5];
} wanted_counter_t;

#define NIC_FIELD(f) offsetof(aurora_host_ethtool_nic_t, f)

static const wanted_counter_t k_wanted[] = {
    {NIC_FIELD(rx_bytes),           {"rx_bytes_phy", "rx_bytes.nic", "port.rx_bytes", "rx_bytes", NULL}},
    {NIC_FIELD(tx_bytes),           {"tx_bytes_phy", "tx_bytes.nic", "port.tx_bytes", "tx_bytes", NULL}},
    {NIC_FIELD(rx_pkts),            {"rx_packets_phy", "rx_packets", NULL, NULL}},
    {NIC_FIELD(tx_pkts),            {"tx_packets_phy", "tx_packets", NULL, NULL}},
    {NIC_FIELD(rx_discards),        {"rx_discards_phy", "rx_dropped.nic", "port.rx_dropped", NULL}},
    {NIC_FIELD(tx_discards),        {"tx_discards_phy", "tx_dropped_link_down.nic", "port.tx_dropped_link_down", NULL}},
    {NIC_FIELD(rx_out_of_buffer),   {"rx_out_of_buffer", "rx_missed_errors", NULL, NULL}},
    {NIC_FIELD(rx_crc_err),         {"rx_crc_errors_phy", "rx_crc_errors.nic", "port.rx_crc_errors", "rx_crc_errors", NULL}},
    {NIC_FIELD(rx_symbol_err),      {"rx_symbol_err_phy", "illegal_bytes.nic", "port.illegal_bytes", NULL}},
    {NIC_FIELD(rx_len_err),         {"rx_in_range_len_errors_phy", "rx_length_errors.nic", "port.rx_length_errors",
                                     NULL}},
    {NIC_FIELD(rx_pause),           {"rx_pause_ctrl_phy", "link_xon_rx.nic", "port.link_xon_rx", NULL}},
    {NIC_FIELD(tx_pause),           {"tx_pause_ctrl_phy", "link_xon_tx.nic", "port.link_xon_tx", NULL}},
    {NIC_FIELD(link_down_events),   {"link_down_events_phy", "link_down_events", NULL, NULL}},
    {NIC_FIELD(fec_corrected_bits), {"rx_corrected_bits_phy", NULL, NULL, NULL}},
};
#define NOF_WANTED (sizeof(k_wanted) / sizeof(k_wanted[0]))

typedef struct {
    char                  name[IFNAMSIZ];
    uint32_t              nof_stats;
    int32_t               index[NOF_WANTED]; /* -1 = counter not provided by the driver */
    struct ethtool_stats *stats;             /* cmd header + nof_stats u64 */
} ethtool_nic_t;

static struct {
    int                           fd;
    aurora_infra_ethtool_ioctl_fn ioctl_fn;
    uint32_t                      num;
    ethtool_nic_t                 nics[AURORA_INFRA_MAX_ETHTOOL_NICS];
} g_eth = {.fd = -1};

static int real_ioctl(int fd, const char *ifname, void *cmd)
{
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    ifr.ifr_data = cmd;
    return ioctl(fd, SIOCETHTOOL, &ifr);
}

/* A PCI BDF looks like dddd:bb:dd.f. */
static int is_pci_bdf(const char *s)
{
    unsigned dom, bus, dev, fn;
    char tail;
    return sscanf(s, "%x:%x:%x.%x%c", &dom, &bus, &dev, &fn, &tail) == 4;
}

/* First netdev of a PCI function, from <host_sys_prefix>/sys/bus/pci/devices/<bdf>/net/. */
static int resolve_bdf(const char *sys_prefix, const char *bdf, char *name, size_t namesz)
{
    char path[AURORA_INFRA_PATH_LEN + 96];
    snprintf(path, sizeof(path), "%s/sys/bus/pci/devices/%s/net", sys_prefix, bdf);
    DIR *d = opendir(path);
    if (!d)
        return -1;
    struct dirent *e;
    int rc = -1;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        snprintf(name, namesz, "%.15s", e->d_name);
        rc = 0;
        break;
    }
    closedir(d);
    return rc;
}

/* Socket in the host network namespace, else in our own. Aborts if our own
 * namespace cannot be restored: every later read of the collector thread
 * would silently use the wrong namespace (same policy as
 * read_container_carrier_changes() in aurora_infra_procfs.c). */
static int open_host_netns_socket(const char *proc_prefix)
{
    char host_ns[AURORA_INFRA_PATH_LEN + 32];
    snprintf(host_ns, sizeof(host_ns), "%s/proc/1/ns/net", proc_prefix);

    int self_fd = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
    int host_fd = self_fd >= 0 ? open(host_ns, O_RDONLY | O_CLOEXEC) : -1;
    int sock    = -1;
    if (host_fd >= 0 && setns(host_fd, CLONE_NEWNET) == 0) {
        sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (setns(self_fd, CLONE_NEWNET) != 0) {
            fprintf(stderr, "AURORA_INFRA: FATAL: failed to restore own network namespace after creating the "
                            "ethtool socket -- aborting to avoid reading every later metric in the host namespace\n");
            abort();
        }
    } else {
        fprintf(stderr, "AURORA_INFRA: ethtool: cannot join %s (%s), using own network namespace\n", host_ns,
                strerror(errno));
    }
    if (host_fd >= 0)
        close(host_fd);
    if (self_fd >= 0)
        close(self_fd);
    if (sock < 0)
        sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    return sock;
}

/* Reads the ETH_SS_STATS names and fills nic->index. Returns 0 on success. */
static int map_counters(ethtool_nic_t *nic)
{
    /* struct ethtool_sset_info is followed by one u32 per set bit of sset_mask. */
    uint64_t                  sset_buf[(sizeof(struct ethtool_sset_info) + sizeof(uint32_t) + 7) / 8];
    struct ethtool_sset_info *sset = (struct ethtool_sset_info *)sset_buf;
    memset(sset_buf, 0, sizeof(sset_buf));
    sset->cmd = ETHTOOL_GSSET_INFO;
    sset->sset_mask = 1ULL << ETH_SS_STATS;
    if (g_eth.ioctl_fn(g_eth.fd, nic->name, sset) != 0 || !(sset->sset_mask & (1ULL << ETH_SS_STATS)) ||
        sset->data[0] == 0)
        return -1;
    nic->nof_stats = sset->data[0];

    struct ethtool_gstrings *strs = calloc(1, sizeof(*strs) + (size_t)nic->nof_stats * ETH_GSTRING_LEN);
    if (!strs)
        return -1;
    strs->cmd = ETHTOOL_GSTRINGS;
    strs->string_set = ETH_SS_STATS;
    strs->len = nic->nof_stats;
    if (g_eth.ioctl_fn(g_eth.fd, nic->name, strs) != 0) {
        free(strs);
        return -1;
    }
    uint32_t n = strs->len < nic->nof_stats ? strs->len : nic->nof_stats;
    for (size_t w = 0; w < NOF_WANTED; w++) {
        nic->index[w] = -1;
        for (int a = 0; a < 5 && k_wanted[w].names[a] && nic->index[w] < 0; a++) {
            for (uint32_t i = 0; i < n; i++) {
                const char *s = (const char *)strs->data + (size_t)i * ETH_GSTRING_LEN;
                if (strncmp(s, k_wanted[w].names[a], ETH_GSTRING_LEN) == 0) {
                    nic->index[w] = (int32_t)i;
                    break;
                }
            }
        }
    }
    free(strs);

    nic->stats = calloc(1, sizeof(*nic->stats) + (size_t)nic->nof_stats * sizeof(uint64_t));
    return nic->stats ? 0 : -1;
}

void aurora_infra_ethtool_shutdown(void)
{
    for (uint32_t i = 0; i < g_eth.num; i++)
        free(g_eth.nics[i].stats);
    if (g_eth.fd >= 0 && g_eth.ioctl_fn == real_ioctl)
        close(g_eth.fd);
    memset(&g_eth, 0, sizeof(g_eth));
    g_eth.fd = -1;
}

int aurora_infra_ethtool_init(const aurora_infra_config_t *cfg, aurora_infra_ethtool_ioctl_fn ioctl_fn)
{
    aurora_infra_ethtool_shutdown();
    if (cfg->ethtool_nics[0] == '\0')
        return 0;

    g_eth.ioctl_fn = ioctl_fn ? ioctl_fn : real_ioctl;
    g_eth.fd = ioctl_fn ? 0 : open_host_netns_socket(cfg->host_proc_prefix);
    if (g_eth.fd < 0) {
        fprintf(stderr, "AURORA_INFRA: ethtool: socket failed (%s), fronthaul NIC counters off\n", strerror(errno));
        return 0;
    }

    char list[AURORA_INFRA_PATH_LEN];
    snprintf(list, sizeof(list), "%s", cfg->ethtool_nics);
    char *save = NULL;
    for (char *tok = strtok_r(list, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        while (*tok == ' ')
            tok++;
        if (*tok == '\0')
            continue;
        if (g_eth.num == AURORA_INFRA_MAX_ETHTOOL_NICS) {
            fprintf(stderr, "AURORA_INFRA: ethtool: more than %d NICs, ignoring '%s'\n", AURORA_INFRA_MAX_ETHTOOL_NICS,
                    tok);
            continue;
        }
        ethtool_nic_t *nic = &g_eth.nics[g_eth.num];
        memset(nic, 0, sizeof(*nic));
        if (is_pci_bdf(tok)) {
            if (resolve_bdf(cfg->host_sys_prefix, tok, nic->name, sizeof(nic->name)) != 0) {
                fprintf(stderr, "AURORA_INFRA: ethtool: no netdev for PCI %s, column slot infra_fh%u stays 0\n", tok,
                        g_eth.num);
                snprintf(nic->name, sizeof(nic->name), "%.15s", tok);
                g_eth.num++;
                continue;
            }
        } else {
            snprintf(nic->name, sizeof(nic->name), "%.15s", tok);
        }
        if (map_counters(nic) != 0) {
            fprintf(stderr, "AURORA_INFRA: ethtool: ETHTOOL_GSTRINGS failed on %s, infra_fh%u stays 0\n", nic->name,
                    g_eth.num);
            free(nic->stats);
            nic->stats = NULL;
            nic->nof_stats = 0;
        } else {
            unsigned found = 0;
            for (size_t w = 0; w < NOF_WANTED; w++)
                found += nic->index[w] >= 0;
            fprintf(stderr, "AURORA_INFRA: infra_fh%u = %s (%u of %zu counters, %u driver stats)\n", g_eth.num,
                    nic->name, found, NOF_WANTED, nic->nof_stats);
        }
        g_eth.num++;
    }
    return (int)g_eth.num;
}

void aurora_infra_ethtool_collect(aurora_host_ethtool_t *out)
{
    out->num = g_eth.num;
    for (uint32_t i = 0; i < g_eth.num; i++) {
        ethtool_nic_t             *nic = &g_eth.nics[i];
        aurora_host_ethtool_nic_t *o   = &out->nics[i];
        snprintf(o->name, sizeof(o->name), "%s", nic->name);
        if (!nic->stats) {
            o->valid = 0;
            continue;
        }
        nic->stats->cmd = ETHTOOL_GSTATS;
        nic->stats->n_stats = nic->nof_stats;
        if (g_eth.ioctl_fn(g_eth.fd, nic->name, nic->stats) != 0) {
            o->valid = 0;
            continue;
        }
        uint32_t n = nic->stats->n_stats < nic->nof_stats ? nic->stats->n_stats : nic->nof_stats;
        for (size_t w = 0; w < NOF_WANTED; w++) {
            uint64_t *dst = (uint64_t *)((char *)o + k_wanted[w].offset);
            *dst = (nic->index[w] >= 0 && (uint32_t)nic->index[w] < n) ? nic->stats->data[nic->index[w]] : 0;
        }
        o->valid = 1;
    }
}

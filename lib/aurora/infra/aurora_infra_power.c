/*
 * aurora_infra_power.c: Host power, temperature and fan sensors.
 *
 * Power: hwmon power meters (power<N>_average or power<N>_input, in uW). On
 * GH200 the ACPI power meter labels its inputs through device/power<N>_oem_info
 * ("Module Power Socket 0", "Grace Power Socket 0", ...). Hosts without a
 * hwmon power input fall back to the top-level Intel RAPL packages
 * (powercap intel-rapl:<N>/energy_uj, converted to power between two samples).
 *
 * Temperatures and fans: hwmon temp<N>_input (m°C) and fan<N>_input (rpm).
 *
 * Discovery runs once (aurora_infra_power_init); each collection only reads
 * the recorded files. Runs on the infra collector thread of aurora_reader.
 */

#define _GNU_SOURCE
#include "aurora_infra.h"

#include <dirent.h>
#include <stdarg.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define POWER_MAX_INPUTS_PER_CHIP 16
#define TEMP_MAX_INPUTS_PER_CHIP  32
#define FAN_MAX_INPUTS_PER_CHIP   8

typedef struct {
    char path[AURORA_INFRA_PATH_LEN + 128];
    char label[AURORA_INFRA_SENSOR_LABEL_LEN];
} sensor_file_t;

typedef struct {
    sensor_file_t value;
    char          crit_path[AURORA_INFRA_PATH_LEN + 128]; /* empty if absent */
} temp_file_t;

typedef struct {
    char     energy_path[AURORA_INFRA_PATH_LEN + 128];
    char     label[AURORA_INFRA_SENSOR_LABEL_LEN];
    uint64_t max_range_uj;
    uint64_t prev_uj;
    uint64_t prev_us;
    int      have_prev;
} rapl_pkg_t;

static struct {
    uint32_t      source;
    uint32_t      nof_power;
    sensor_file_t power[AURORA_INFRA_MAX_POWER_SENSORS];
    rapl_pkg_t    rapl[AURORA_INFRA_MAX_POWER_SENSORS];
    uint32_t      nof_temps;
    temp_file_t   temps[AURORA_INFRA_MAX_HWMON_TEMPS];
    uint32_t      nof_fans;
    sensor_file_t fans[AURORA_INFRA_MAX_HWMON_FANS];
} g_pwr;

/* snprintf() for sysfs paths; a truncated path just fails to open. */
__attribute__((format(printf, 3, 4))) static void fmt_path(char *dst, size_t dstsz, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dst, dstsz, fmt, ap);
    va_end(ap);
}

static int read_line(const char *path, char *buf, size_t bufsz)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    if (!fgets(buf, (int)bufsz, f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    buf[strcspn(buf, "\n")] = '\0';
    return 0;
}

static int read_u64_file(const char *path, uint64_t *out)
{
    char buf[64];
    if (read_line(path, buf, sizeof(buf)) < 0)
        return -1;
    char *end = NULL;
    unsigned long long v = strtoull(buf, &end, 10);
    if (end == buf)
        return -1;
    *out = (uint64_t)v;
    return 0;
}

static int read_i64_file(const char *path, int64_t *out)
{
    char buf[64];
    if (read_line(path, buf, sizeof(buf)) < 0)
        return -1;
    char *end = NULL;
    long long v = strtoll(buf, &end, 10);
    if (end == buf)
        return -1;
    *out = (int64_t)v;
    return 0;
}

static int file_exists(const char *path)
{
    return access(path, R_OK) == 0;
}

/* Label of a hwmon input: <kind><N>_label, else device/<kind><N>_oem_info
 * (ACPI power meter), else "<chip name> <kind><N>". */
static void input_label(const char *dir, const char *chip, const char *kind, int n,
                        char *label, size_t labelsz)
{
    char path[AURORA_INFRA_PATH_LEN + 128];
    char buf[AURORA_INFRA_SENSOR_LABEL_LEN];
    fmt_path(path, sizeof(path), "%s/%s%d_label", dir, kind, n);
    if (read_line(path, buf, sizeof(buf)) == 0 && buf[0] != '\0') {
        snprintf(label, labelsz, "%s", buf);
        return;
    }
    fmt_path(path, sizeof(path), "%s/device/%s%d_oem_info", dir, kind, n);
    if (read_line(path, buf, sizeof(buf)) == 0 && buf[0] != '\0') {
        snprintf(label, labelsz, "%s", buf);
        return;
    }
    snprintf(label, labelsz, "%.31s %s%d", chip, kind, n);
}

static void scan_hwmon_chip(const char *dir)
{
    char path[AURORA_INFRA_PATH_LEN + 128];
    char chip[32] = "hwmon";
    fmt_path(path, sizeof(path), "%s/name", dir);
    read_line(path, chip, sizeof(chip));

    for (int n = 1; n <= POWER_MAX_INPUTS_PER_CHIP && g_pwr.nof_power < AURORA_INFRA_MAX_POWER_SENSORS; n++) {
        sensor_file_t *s = &g_pwr.power[g_pwr.nof_power];
        fmt_path(s->path, sizeof(s->path), "%s/power%d_average", dir, n);
        if (!file_exists(s->path)) {
            fmt_path(s->path, sizeof(s->path), "%s/power%d_input", dir, n);
            if (!file_exists(s->path))
                continue;
        }
        input_label(dir, chip, "power", n, s->label, sizeof(s->label));
        g_pwr.nof_power++;
    }
    for (int n = 1; n <= TEMP_MAX_INPUTS_PER_CHIP && g_pwr.nof_temps < AURORA_INFRA_MAX_HWMON_TEMPS; n++) {
        temp_file_t *t = &g_pwr.temps[g_pwr.nof_temps];
        fmt_path(t->value.path, sizeof(t->value.path), "%s/temp%d_input", dir, n);
        if (!file_exists(t->value.path))
            continue;
        input_label(dir, chip, "temp", n, t->value.label, sizeof(t->value.label));
        fmt_path(t->crit_path, sizeof(t->crit_path), "%s/temp%d_crit", dir, n);
        if (!file_exists(t->crit_path))
            t->crit_path[0] = '\0';
        g_pwr.nof_temps++;
    }
    for (int n = 1; n <= FAN_MAX_INPUTS_PER_CHIP && g_pwr.nof_fans < AURORA_INFRA_MAX_HWMON_FANS; n++) {
        sensor_file_t *f = &g_pwr.fans[g_pwr.nof_fans];
        fmt_path(f->path, sizeof(f->path), "%s/fan%d_input", dir, n);
        if (!file_exists(f->path))
            continue;
        input_label(dir, chip, "fan", n, f->label, sizeof(f->label));
        g_pwr.nof_fans++;
    }
}

static int is_hwmon_entry(const struct dirent *d)
{
    return strncmp(d->d_name, "hwmon", 5) == 0;
}

/* Top-level RAPL package zones only: "intel-rapl:<N>", not "intel-rapl:<N>:<M>". */
static int is_rapl_package(const struct dirent *d)
{
    const char *p = d->d_name;
    if (strncmp(p, "intel-rapl:", 11) != 0)
        return 0;
    p += 11;
    if (*p == '\0')
        return 0;
    for (; *p; p++)
        if (*p < '0' || *p > '9')
            return 0;
    return 1;
}

static void scan_rapl(const char *sys_prefix)
{
    char base[AURORA_INFRA_PATH_LEN + 64];
    fmt_path(base, sizeof(base), "%s/sys/class/powercap", sys_prefix);
    struct dirent **list = NULL;
    int n = scandir(base, &list, is_rapl_package, versionsort);
    if (n < 0)
        return;
    for (int i = 0; i < n; i++) {
        if (g_pwr.nof_power < AURORA_INFRA_MAX_POWER_SENSORS) {
            rapl_pkg_t *r = &g_pwr.rapl[g_pwr.nof_power];
            char path[AURORA_INFRA_PATH_LEN + 128];
            fmt_path(r->energy_path, sizeof(r->energy_path), "%s/%s/energy_uj", base, list[i]->d_name);
            if (file_exists(r->energy_path)) {
                fmt_path(path, sizeof(path), "%s/%s/max_energy_range_uj", base, list[i]->d_name);
                if (read_u64_file(path, &r->max_range_uj) < 0)
                    r->max_range_uj = 0;
                fmt_path(path, sizeof(path), "%s/%s/name", base, list[i]->d_name);
                if (read_line(path, r->label, sizeof(r->label)) < 0 || r->label[0] == '\0')
                    snprintf(r->label, sizeof(r->label), "%.40s", list[i]->d_name);
                g_pwr.nof_power++;
            }
        }
        free(list[i]);
    }
    free(list);
}

int aurora_infra_power_init(const aurora_infra_config_t *cfg)
{
    memset(&g_pwr, 0, sizeof(g_pwr));

    char base[AURORA_INFRA_PATH_LEN + 64];
    fmt_path(base, sizeof(base), "%s/sys/class/hwmon", cfg->host_sys_prefix);
    struct dirent **list = NULL;
    int n = scandir(base, &list, is_hwmon_entry, versionsort);
    for (int i = 0; i < n; i++) {
        char dir[AURORA_INFRA_PATH_LEN + 128];
        fmt_path(dir, sizeof(dir), "%s/%s", base, list[i]->d_name);
        scan_hwmon_chip(dir);
        free(list[i]);
    }
    free(list);

    if (g_pwr.nof_power > 0) {
        g_pwr.source = AURORA_HOST_POWER_SRC_HWMON;
    } else {
        scan_rapl(cfg->host_sys_prefix);
        if (g_pwr.nof_power > 0)
            g_pwr.source = AURORA_HOST_POWER_SRC_RAPL;
    }

    for (uint32_t i = 0; i < g_pwr.nof_power; i++)
        fprintf(stderr, "AURORA_INFRA: infra_host_pwr%u_mw = %s (%s)\n", i,
                g_pwr.source == AURORA_HOST_POWER_SRC_RAPL ? g_pwr.rapl[i].label : g_pwr.power[i].label,
                g_pwr.source == AURORA_HOST_POWER_SRC_RAPL ? "rapl" : "hwmon");
    for (uint32_t i = 0; i < g_pwr.nof_temps; i++)
        fprintf(stderr, "AURORA_INFRA: infra_host_temp%u_mc = %s\n", i, g_pwr.temps[i].value.label);
    for (uint32_t i = 0; i < g_pwr.nof_fans; i++)
        fprintf(stderr, "AURORA_INFRA: infra_host_fan%u_rpm = %s\n", i, g_pwr.fans[i].label);
    if (g_pwr.nof_power == 0)
        fprintf(stderr, "AURORA_INFRA: no hwmon power meter or RAPL package under %s/sys\n", cfg->host_sys_prefix);

    return (int)(g_pwr.nof_power + g_pwr.nof_temps + g_pwr.nof_fans);
}

/* Energy counter delta in uJ, with wrap at max_range_uj (0 = unknown range). */
static uint64_t rapl_delta_uj(uint64_t prev, uint64_t cur, uint64_t max_range)
{
    if (cur >= prev)
        return cur - prev;
    return max_range > prev ? (max_range - prev) + cur : cur;
}

static void collect_rapl(uint64_t now_us, aurora_host_power_t *out)
{
    for (uint32_t i = 0; i < g_pwr.nof_power; i++) {
        rapl_pkg_t *r = &g_pwr.rapl[i];
        aurora_host_power_sensor_t *s = &out->s[i];
        snprintf(s->label, sizeof(s->label), "%s", r->label);
        uint64_t uj;
        if (read_u64_file(r->energy_path, &uj) < 0) {
            s->valid = 0;
            r->have_prev = 0;
            continue;
        }
        if (r->have_prev && now_us > r->prev_us) {
            /* uJ per us is W; times 1000 for mW. */
            uint64_t d = rapl_delta_uj(r->prev_uj, uj, r->max_range_uj);
            s->power_mw = (uint32_t)(d * 1000ULL / (now_us - r->prev_us));
            s->valid = 1;
        }
        r->prev_uj = uj;
        r->prev_us = now_us;
        r->have_prev = 1;
    }
}

static void collect_hwmon_power(aurora_host_power_t *out)
{
    for (uint32_t i = 0; i < g_pwr.nof_power; i++) {
        aurora_host_power_sensor_t *s = &out->s[i];
        snprintf(s->label, sizeof(s->label), "%s", g_pwr.power[i].label);
        uint64_t uw;
        s->valid = read_u64_file(g_pwr.power[i].path, &uw) == 0;
        s->power_mw = s->valid ? (uint32_t)(uw / 1000ULL) : 0;
    }
}

void aurora_infra_power_collect(uint64_t now_us, aurora_host_power_t *power, aurora_host_hwmon_t *hwmon)
{
    power->num = g_pwr.nof_power;
    power->source = g_pwr.source;
    if (g_pwr.source == AURORA_HOST_POWER_SRC_RAPL)
        collect_rapl(now_us, power);
    else
        collect_hwmon_power(power);

    uint64_t module = 0, all = 0;
    int have_module = 0;
    for (uint32_t i = 0; i < power->num; i++) {
        const aurora_host_power_sensor_t *s = &power->s[i];
        if (!s->valid)
            continue;
        all += s->power_mw;
        if (strncmp(s->label, "Module Power", 12) == 0) {
            module += s->power_mw;
            have_module = 1;
        }
    }
    uint64_t node = have_module ? module : all;
    power->node_power_mw = node > UINT32_MAX ? UINT32_MAX : (uint32_t)node;

    hwmon->num_temps = g_pwr.nof_temps;
    hwmon->max_temp_mc = 0;
    int have_temp = 0;
    for (uint32_t i = 0; i < g_pwr.nof_temps; i++) {
        aurora_host_hwmon_temp_t *t = &hwmon->temps[i];
        snprintf(t->label, sizeof(t->label), "%s", g_pwr.temps[i].value.label);
        int64_t v;
        t->valid = read_i64_file(g_pwr.temps[i].value.path, &v) == 0;
        t->milli_c = t->valid ? (int32_t)v : 0;
        t->crit_milli_c = 0;
        if (g_pwr.temps[i].crit_path[0] != '\0' && read_i64_file(g_pwr.temps[i].crit_path, &v) == 0)
            t->crit_milli_c = (int32_t)v;
        if (t->valid && (!have_temp || t->milli_c > hwmon->max_temp_mc)) {
            hwmon->max_temp_mc = t->milli_c;
            have_temp = 1;
        }
    }
    hwmon->num_fans = g_pwr.nof_fans;
    for (uint32_t i = 0; i < g_pwr.nof_fans; i++) {
        aurora_host_hwmon_fan_t *f = &hwmon->fans[i];
        snprintf(f->label, sizeof(f->label), "%s", g_pwr.fans[i].label);
        uint64_t rpm;
        f->valid = read_u64_file(g_pwr.fans[i].path, &rpm) == 0;
        f->rpm = f->valid ? (uint32_t)rpm : 0;
    }
}

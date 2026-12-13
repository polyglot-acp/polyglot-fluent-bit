/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */

/*  Fluent Bit
 *  ==========
 *  Copyright (C) 2015-2026 The Fluent Bit Authors
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 *  Modified by Polyglot (https://github.com/polyglot-acp/polyglot-fluent-bit):
 *  - Fixed invalid free of interior strsep pointer and getline/allocator mismatches.
 *  - Fixed out-of-bounds flb_sds_len() read on dirent->d_name in name_starts_with().
 *  - Added Podman Quadlet (--cgroups=split) systemd unit cgroup discovery and lookup.
 *  - Added cgroups v2 memory.stat anonymous RSS ("anon"), working-set computation,
 *    strict strtoull bounds checks, recursion depth limits, and "max" limit handling.
 */

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fluent-bit/flb_input_plugin.h>
#include <fluent-bit/flb_config.h>
#include <fluent-bit/flb_metrics.h>
#include <fluent-bit/flb_metrics_exporter.h>
#include <fluent-bit/flb_jsmn.h>

#include <monkey/mk_core/mk_list.h>

#include "podman_metrics_data.h"
#include "podman_metrics_config.h"

static int parse_strict_u64(const char *str, uint64_t *out)
{
    char *end = NULL;
    unsigned long long parsed;

    if (str == NULL || *str == '\0' || *str == '-') {
        return -1;
    }

    errno = 0;
    parsed = strtoull(str, &end, 10);
    if (errno == ERANGE || end == str) {
        return -1;
    }
    while (*end != '\0' && isspace((unsigned char) *end)) {
        end++;
    }
    if (*end != '\0' || parsed == UINT64_MAX) {
        return -1;
    }

    *out = (uint64_t) parsed;
    return 0;
}

static int add_sysfs_item(struct flb_in_metrics *ctx, const char *item_path)
{
    struct sysfs_path *pth;

    pth = flb_malloc(sizeof(struct sysfs_path));
    if (!pth) {
        flb_errno();
        return -1;
    }

    pth->path = flb_sds_create(item_path);
    if (!pth->path) {
        flb_errno();
        flb_free(pth);
        return -1;
    }

    flb_plg_debug(ctx->ins, "Collected sysfs directory: %s", pth->path);
    mk_list_add(&pth->_head, &ctx->sysfs_items);
    return 0;
}

/*
 * Read uint64_t value from the first line of given path. If this function fails,
 * it returns UINT64_MAX, which is treated as an invalid/unset metric value.
 */
uint64_t read_from_file_opt(struct flb_in_metrics *ctx, const char *path, int warn_on_missing)
{
    char buf[64];
    char *p;
    char *end;
    uint64_t value = UINT64_MAX;
    FILE *fp;

    if (path == NULL) {
        return UINT64_MAX;
    }

    fp = fopen(path, "r");
    if (!fp) {
        if (warn_on_missing) {
            flb_plg_warn(ctx->ins, "Failed to read %s", path);
        }
        else {
            flb_plg_debug(ctx->ins, "Optional file unavailable: %s", path);
        }
        return UINT64_MAX;
    }

    p = fgets(buf, sizeof(buf), fp);
    fclose(fp);
    if (!p) {
        if (warn_on_missing) {
            flb_plg_warn(ctx->ins, "Failed to read a number from %s", path);
        }
        return UINT64_MAX;
    }

    while (*p != '\0' && isspace((unsigned char) *p)) {
        p++;
    }
    end = p + strlen(p);
    while (end > p && isspace((unsigned char) *(end - 1))) {
        *(--end) = '\0';
    }

    if (strcmp(p, "max") == 0) {
        flb_plg_debug(ctx->ins, "Unlimited value 'max' in %s", path);
        return UINT64_MAX;
    }

    if (parse_strict_u64(p, &value) != 0) {
        if (warn_on_missing) {
            flb_plg_warn(ctx->ins, "Failed to read a number from %s", path);
        }
        return UINT64_MAX;
    }

    return value;
}

uint64_t read_from_file(struct flb_in_metrics *ctx, const char *path)
{
    return read_from_file_opt(ctx, path, FLB_TRUE);
}

/*
 * Read uint64_t value from given path for a "<key> <value>" or "<key>:<value>"
 * line. Returns UINT64_MAX if the file or key cannot be read.
 */
uint64_t read_key_value_from_file_opt(struct flb_in_metrics *ctx, const char *path,
                                      const char *key, int warn_on_missing)
{
    uint64_t value = UINT64_MAX;
    FILE *fp;
    char *line = NULL;
    char *cursor = NULL;
    char *field = NULL;
    size_t len = 0;
    int key_found;

    if (path == NULL || key == NULL) {
        return UINT64_MAX;
    }

    fp = fopen(path, "r");
    if (!fp) {
        if (warn_on_missing) {
            flb_plg_warn(ctx->ins, "Failed to read %s", path);
        }
        else {
            flb_plg_debug(ctx->ins, "Optional stat file unavailable: %s", path);
        }
        return UINT64_MAX;
    }

    while (getline(&line, &len, fp) != -1) {
        cursor = line;
        key_found = 0;

        while ((field = strsep(&cursor, " :\t\r\n")) != NULL) {
            if (*field == '\0') {
                continue;
            }
            if (!key_found) {
                if (strcmp(field, key) == 0) {
                    key_found = 1;
                    continue;
                }
                break;
            }
            if (parse_strict_u64(field, &value) == 0) {
                flb_plg_trace(ctx->ins, "Found key %s: %" PRIu64, key, value);
                fclose(fp);
                free(line);
                return value;
            }
            break;
        }
    }

    free(line);
    fclose(fp);
    if (warn_on_missing) {
        flb_plg_warn(ctx->ins, "%s not found in %s", key, path);
    }
    return UINT64_MAX;
}

uint64_t read_key_value_from_file(struct flb_in_metrics *ctx, const char *path, const char *key)
{
    return read_key_value_from_file_opt(ctx, path, key, FLB_TRUE);
}

/*
 * Read uint64_t value from path previously picked from sysfs directory list.
 * If key is not NULL, search for that key inside the file instead of reading a
 * single scalar line.
 */
uint64_t get_data_from_sysfs_opt(struct flb_in_metrics *ctx, flb_sds_t dir,
                                 const char *name, const char *key, int warn_on_missing)
{
    char path[SYSFS_FILE_PATH_SIZE];
    int n;
    uint64_t data = UINT64_MAX;

    if (dir == NULL || name == NULL) {
        return UINT64_MAX;
    }

    n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n < 0 || (size_t) n >= sizeof(path)) {
        flb_plg_warn(ctx->ins, "Sysfs path too long: %s/%s", dir, name);
        return UINT64_MAX;
    }

    if (key == NULL) {
        data = read_from_file_opt(ctx, path, warn_on_missing);
    }
    else {
        data = read_key_value_from_file_opt(ctx, path, key, warn_on_missing);
    }
    flb_plg_debug(ctx->ins, "%s: %" PRIu64, path, data);
    return data;
}

uint64_t get_data_from_sysfs(struct flb_in_metrics *ctx, flb_sds_t dir,
                             const char *name, const char *key)
{
    return get_data_from_sysfs_opt(ctx, dir, name, key, FLB_TRUE);
}

/*
 * Read all cgroups v2 io.stat counters in a single pass and store them in cnt.
 * io.stat lines look like:
 *   "8:0 rbytes=1024 wbytes=0 rios=2 wios=0 dbytes=0 dios=0"
 */
void read_io_stat(struct flb_in_metrics *ctx, flb_sds_t dir, const char *name,
                  struct container *cnt)
{
    char path[SYSFS_FILE_PATH_SIZE];
    FILE *fp;
    char *line = NULL;
    char *pos;
    size_t len = 0;
    int i;
    int n;
    struct {
        const char *key;
        size_t key_len;
        uint64_t *total;
    } fields[] = {
        { IO_STAT_KEY_READ_BYTES,  sizeof(IO_STAT_KEY_READ_BYTES) - 1,  &cnt->disk_read_bytes },
        { IO_STAT_KEY_WRITE_BYTES, sizeof(IO_STAT_KEY_WRITE_BYTES) - 1, &cnt->disk_write_bytes },
        { IO_STAT_KEY_READS,       sizeof(IO_STAT_KEY_READS) - 1,       &cnt->disk_reads },
        { IO_STAT_KEY_WRITES,      sizeof(IO_STAT_KEY_WRITES) - 1,      &cnt->disk_writes },
    };

    cnt->disk_read_bytes = UINT64_MAX;
    cnt->disk_write_bytes = UINT64_MAX;
    cnt->disk_reads = UINT64_MAX;
    cnt->disk_writes = UINT64_MAX;

    if (dir == NULL || name == NULL) {
        return;
    }

    n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n < 0 || (size_t) n >= sizeof(path)) {
        flb_plg_warn(ctx->ins, "Sysfs io.stat path too long: %s/%s", dir, name);
        return;
    }

    fp = fopen(path, "r");
    if (!fp) {
        flb_plg_debug(ctx->ins, "Optional io.stat file unavailable: %s", path);
        return;
    }

    for (i = 0; i < 4; i++) {
        *fields[i].total = 0;
    }

    while (getline(&line, &len, fp) != -1) {
        for (i = 0; i < 4; i++) {
            pos = line;
            while ((pos = strstr(pos, fields[i].key)) != NULL) {
                pos += fields[i].key_len;
                *fields[i].total += strtoull(pos, NULL, 10);
            }
        }
    }
    free(line);
    fclose(fp);

    flb_plg_debug(ctx->ins, "%s: rbytes=%" PRIu64 " wbytes=%" PRIu64 " rios=%" PRIu64 " wios=%" PRIu64,
                  path, cnt->disk_read_bytes, cnt->disk_write_bytes,
                  cnt->disk_reads, cnt->disk_writes);
}

/*
 * Find container cgroup directory in the collected sysfs list.
 * First checks classic Podman libpod-<id> directories, then falls back to
 * Podman Quadlet (--cgroups=split) "<unit>.service/container" directories.
 */
int get_container_sysfs_subdirectory(struct flb_in_metrics *ctx, flb_sds_t id,
                                     flb_sds_t name, flb_sds_t subsystem, flb_sds_t *path)
{
    struct sysfs_path *pth;
    struct mk_list *head;

    *path = NULL;

    if (id != NULL && flb_sds_len(id) > 0) {
        mk_list_foreach(head, &ctx->sysfs_items) {
            pth = mk_list_entry(head, struct sysfs_path, _head);
            if (strstr(pth->path, id) != NULL) {
                if (subsystem != NULL && strstr(pth->path, subsystem) == NULL) {
                    continue;
                }
                *path = pth->path;
                flb_plg_trace(ctx->ins, "Found path for %s: %s", id, pth->path);
                return 0;
            }
        }
    }

    if (name != NULL && flb_sds_len(name) > 0) {
        char direct_suffix[SYSFS_FILE_PATH_SIZE];
        char prefixed_suffix[SYSFS_FILE_PATH_SIZE];
        int n1 = snprintf(direct_suffix, sizeof(direct_suffix), "/%s%s/%s",
                          name, SYSFS_SERVICE_SUFFIX, SYSFS_QUADLET_CONTAINER);
        int n2 = snprintf(prefixed_suffix, sizeof(prefixed_suffix), "/%s%s%s/%s",
                          SYSFS_QUADLET_UNIT_PREFIX, name, SYSFS_SERVICE_SUFFIX,
                          SYSFS_QUADLET_CONTAINER);

        mk_list_foreach(head, &ctx->sysfs_items) {
            pth = mk_list_entry(head, struct sysfs_path, _head);
            if (subsystem != NULL && strstr(pth->path, subsystem) == NULL) {
                continue;
            }
            if ((n1 > 0 && (size_t) n1 < sizeof(direct_suffix) &&
                 name_ends_with(pth->path, direct_suffix) == 0) ||
                (n2 > 0 && (size_t) n2 < sizeof(prefixed_suffix) &&
                 name_ends_with(pth->path, prefixed_suffix) == 0)) {
                *path = pth->path;
                flb_plg_trace(ctx->ins, "Found Quadlet split-cgroup path for %s: %s",
                              name, pth->path);
                return 0;
            }
        }
    }

    return -1;
}

/*
 * Parse NUL-separated /proc/<pid>/cmdline arguments of a Podman conmon process
 * to extract exact container ID (-c <id>) and container name (-n <name>).
 */
static int parse_conmon_cmdline_buf(const char *buf, size_t nread,
                                    flb_sds_t *out_id, flb_sds_t *out_name)
{
    size_t pos = 0;
    int expect_id = 0;
    int expect_name = 0;

    if (buf == NULL || nread == 0) {
        return -1;
    }

    while (pos < nread) {
        const char *arg = buf + pos;
        size_t arg_len = strnlen(arg, nread - pos);

        if (arg_len > 0) {
            if (expect_id && arg[0] != '-') {
                if (out_id != NULL) {
                    flb_sds_destroy(*out_id);
                    *out_id = flb_sds_create_len(arg, arg_len);
                }
                expect_id = 0;
            }
            else if (expect_name && arg[0] != '-') {
                if (out_name != NULL) {
                    flb_sds_destroy(*out_name);
                    *out_name = flb_sds_create_len(arg, arg_len);
                }
                expect_name = 0;
            }
            else {
                expect_id = 0;
                expect_name = 0;
                if (arg_len == 2 && arg[0] == '-' && arg[1] == 'c') {
                    expect_id = 1;
                }
                else if (arg_len == 2 && arg[0] == '-' && arg[1] == 'n') {
                    expect_name = 1;
                }
            }
        }

        if (arg_len >= nread - pos) {
            break;
        }
        pos += arg_len + 1;
    }

    return ((out_id && *out_id) || (out_name && *out_name)) ? 0 : -1;
}

/*
 * Inspect sibling conmon cgroup ("runtime/cgroup.procs" on Podman 4.9+ Quadlet
 * or "conmon/cgroup.procs") under unit_dir and extract container id/name from
 * /proc/<conmon_pid>/cmdline.
 */
int read_conmon_identity(struct flb_in_metrics *ctx, const char *unit_dir,
                         flb_sds_t *out_id, flb_sds_t *out_name)
{
    const char *subdirs[] = { SYSFS_RUNTIME, SYSFS_CONMON };
    char procs_path[SYSFS_FILE_PATH_SIZE];
    char cmdline_path[PROCFS_FILE_PATH_SIZE];
    char buf[CONMON_CMDLINE_MAX_SIZE];
    uint64_t pid = UINT64_MAX;
    FILE *fp;
    size_t nread;
    size_t i;
    int n;

    if (out_id != NULL) {
        *out_id = NULL;
    }
    if (out_name != NULL) {
        *out_name = NULL;
    }
    if (ctx == NULL || unit_dir == NULL) {
        return -1;
    }

    for (i = 0; i < sizeof(subdirs) / sizeof(subdirs[0]); i++) {
        n = snprintf(procs_path, sizeof(procs_path), "%s/%s/%s",
                     unit_dir, subdirs[i], V2_SYSFS_FILE_PIDS);
        if (n < 0 || (size_t) n >= sizeof(procs_path)) {
            continue;
        }
        pid = read_from_file_opt(ctx, procs_path, FLB_FALSE);
        if (pid != 0 && pid != UINT64_MAX) {
            break;
        }
    }

    if (pid == 0 || pid == UINT64_MAX) {
        return -1;
    }

    n = snprintf(cmdline_path, sizeof(cmdline_path), "%s/%" PRIu64 "/%s",
                 ctx->procfs_path, pid, PROC_CMDLINE_SUFFIX);
    if (n < 0 || (size_t) n >= sizeof(cmdline_path)) {
        return -1;
    }

    fp = fopen(cmdline_path, "rb");
    if (fp == NULL) {
        return -1;
    }
    nread = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    if (nread == 0) {
        return -1;
    }
    buf[nread] = '\0';

    return parse_conmon_cmdline_buf(buf, nread, out_id, out_name);
}

/*
 * Read network usage counters for container PID from /proc/<pid>/net/dev.
 */
int get_net_data_from_proc(struct flb_in_metrics *ctx, struct container *cnt, uint64_t pid)
{
    char path[PROCFS_FILE_PATH_SIZE];
    char pid_buff[PID_BUFFER_SIZE];
    FILE *fp;
    char *line = NULL;
    char *cursor = NULL;
    char *field = NULL;
    size_t len = 0;
    size_t flen;
    int n;
    int curr_line = 0;
    int curr_field = 0;
    struct net_iface *iface;

    snprintf(pid_buff, sizeof(pid_buff), "%" PRIu64, pid);
    n = snprintf(path, sizeof(path), "%s/%s/%s", ctx->procfs_path, pid_buff, PROC_NET_SUFFIX);
    if (n < 0 || (size_t) n >= sizeof(path)) {
        flb_plg_warn(ctx->ins, "Procfs path too long for PID %s", pid_buff);
        return -1;
    }

    fp = fopen(path, "r");
    if (fp == NULL) {
        flb_plg_warn(ctx->ins, "Failed to open %s", path);
        return -1;
    }

    while (getline(&line, &len, fp) != -1) {
        cursor = line;
        if (curr_line++ < DEV_NET_IGNORE_LINES) {
            flb_plg_trace(ctx->ins, "Ignoring line %d in %s", curr_line, path);
            continue;
        }

        iface = flb_malloc(sizeof(struct net_iface));
        if (!iface) {
            flb_errno();
            free(line);
            fclose(fp);
            return -1;
        }
        iface->name = NULL;
        iface->rx_bytes = UINT64_MAX;
        iface->rx_errors = UINT64_MAX;
        iface->tx_bytes = UINT64_MAX;
        iface->tx_errors = UINT64_MAX;

        curr_field = 0;
        while ((field = strsep(&cursor, " \t\r\n")) != NULL) {
            if (*field == '\0') {
                continue;
            }
            switch (curr_field++) {
            case DEV_NET_NAME:
                flen = strlen(field);
                if (flen > 0 && field[flen - 1] == ':') {
                    flen--;
                }
                if (flen > 0) {
                    iface->name = flb_sds_create_len(field, flen);
                    if (!iface->name) {
                        flb_errno();
                        flb_free(iface);
                        free(line);
                        fclose(fp);
                        return -1;
                    }
                    flb_plg_trace(ctx->ins, "Reading name from %s: %s", path, iface->name);
                }
                break;

            case DEV_NET_RX_BYTES:
                parse_strict_u64(field, &iface->rx_bytes);
                flb_plg_trace(ctx->ins, "Reading rx_bytes from %s: %" PRIu64, path, iface->rx_bytes);
                break;

            case DEV_NET_RX_ERRORS:
                parse_strict_u64(field, &iface->rx_errors);
                flb_plg_trace(ctx->ins, "Reading rx_errors from %s: %" PRIu64, path, iface->rx_errors);
                break;

            case DEV_NET_TX_BYTES:
                parse_strict_u64(field, &iface->tx_bytes);
                flb_plg_trace(ctx->ins, "Reading tx_bytes from %s: %" PRIu64, path, iface->tx_bytes);
                break;

            case DEV_NET_TX_ERRORS:
                parse_strict_u64(field, &iface->tx_errors);
                flb_plg_trace(ctx->ins, "Reading tx_errors from %s: %" PRIu64, path, iface->tx_errors);
                break;

            default:
                break;
            }
        }

        if (iface->name == NULL || flb_sds_len(iface->name) == 0) {
            flb_sds_destroy(iface->name);
            flb_free(iface);
            continue;
        }

        /* Ignore virtual interfaces connected to podman containers */
        if (name_starts_with(iface->name, VETH_INTERFACE) == 0) {
            flb_plg_trace(ctx->ins, "Ignoring virtual interface %s", iface->name);
            flb_sds_destroy(iface->name);
            flb_free(iface);
            continue;
        }
        mk_list_add(&iface->_head, &cnt->net_data);
    }

    free(line);
    fclose(fp);
    return 0;
}

static int collect_sysfs_directories_depth(struct flb_in_metrics *ctx, const char *name, int depth)
{
    char path[SYSFS_FILE_PATH_SIZE];
    DIR *dir;
    struct dirent *entry;
    struct stat st;
    int is_dir;
    int n;

    if (name == NULL || depth > SYSFS_MAX_RECURSION_DEPTH) {
        return 0;
    }

    dir = opendir(name);
    if (!dir) {
        flb_plg_warn(ctx->ins, "Failed to open %s", name);
        return -1;
    }

    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, CURRENT_DIR) == 0 || strcmp(entry->d_name, PREV_DIR) == 0) {
            continue;
        }

        n = snprintf(path, sizeof(path), "%s/%s", name, entry->d_name);
        if (n < 0 || (size_t) n >= sizeof(path)) {
            continue;
        }

        if (entry->d_type == DT_DIR) {
            is_dir = 1;
        }
        else if (entry->d_type == DT_UNKNOWN) {
            is_dir = (lstat(path, &st) == 0 && S_ISDIR(st.st_mode));
        }
        else {
            is_dir = 0;
        }

        if (!is_dir) {
            continue;
        }

        if (name_starts_with(entry->d_name, SYSFS_CONTAINER_PREFIX) == 0 &&
            strcmp(entry->d_name, SYSFS_LIBPOD_PARENT) != 0 &&
            strstr(entry->d_name, SYSFS_CONMON) == NULL) {
            if (add_sysfs_item(ctx, path) == -1) {
                closedir(dir);
                return -1;
            }
        }
        else if (name_ends_with(entry->d_name, SYSFS_SERVICE_SUFFIX) == 0 &&
                 strstr(entry->d_name, SYSFS_CONMON) == NULL) {
            char container_dir[SYSFS_FILE_PATH_SIZE];
            char probe_cpu[SYSFS_FILE_PATH_SIZE];
            char probe_mem[SYSFS_FILE_PATH_SIZE];
            int nc = snprintf(container_dir, sizeof(container_dir), "%s/%s",
                              path, SYSFS_QUADLET_CONTAINER);
            if (nc > 0 && (size_t) nc < sizeof(container_dir)) {
                int np1 = snprintf(probe_cpu, sizeof(probe_cpu), "%s/%s",
                                   container_dir, V2_SYSFS_FILE_CPU_STAT);
                int np2 = snprintf(probe_mem, sizeof(probe_mem), "%s/%s",
                                   container_dir, V2_SYSFS_FILE_MEMORY);
                if ((np1 > 0 && (size_t) np1 < sizeof(probe_cpu) && access(probe_cpu, F_OK) == 0) ||
                    (np2 > 0 && (size_t) np2 < sizeof(probe_mem) && access(probe_mem, F_OK) == 0)) {
                    if (add_sysfs_item(ctx, container_dir) == -1) {
                        closedir(dir);
                        return -1;
                    }
                    continue;
                }
            }
        }

        if (collect_sysfs_directories_depth(ctx, path, depth + 1) == -1) {
            /* Subdirectory access failures (e.g. transient cgroup vanished) are non-fatal */
            flb_plg_debug(ctx->ins, "Skipped unreadable cgroup subdirectory %s", path);
        }
    }

    closedir(dir);
    return 0;
}

/*
 * Iterate over directories in sysfs cgroup hierarchy and collect container
 * cgroup paths (both classic libpod-* scopes and Quadlet --cgroups=split
 * *.service/container cgroups).
 */
int collect_sysfs_directories(struct flb_in_metrics *ctx, const char *name)
{
    return collect_sysfs_directories_depth(ctx, name, 0);
}

/*
 * Fill container counters from cgroups v1 hierarchy.
 */
int fill_counters_with_sysfs_data_v1(struct flb_in_metrics *ctx)
{
    uint64_t pid;
    flb_sds_t mem_path;
    flb_sds_t cpu_path;
    flb_sds_t systemd_path;
    struct container *cnt;
    struct mk_list *head;
    struct mk_list *tmp;

    mk_list_foreach_safe(head, tmp, &ctx->items) {
        cnt = mk_list_entry(head, struct container, _head);

        get_container_sysfs_subdirectory(ctx, cnt->id, cnt->name, V1_SYSFS_MEMORY, &mem_path);
        get_container_sysfs_subdirectory(ctx, cnt->id, cnt->name, V1_SYSFS_CPU, &cpu_path);
        get_container_sysfs_subdirectory(ctx, cnt->id, cnt->name, V1_SYSFS_SYSTEMD, &systemd_path);

        cnt->memory_usage = get_data_from_sysfs(ctx, mem_path, V1_SYSFS_FILE_MEMORY, NULL);
        cnt->memory_max_usage = get_data_from_sysfs_opt(ctx, mem_path, V1_SYSFS_FILE_MAX_MEMORY, NULL, FLB_FALSE);
        cnt->rss = get_data_from_sysfs_opt(ctx, mem_path, V1_SYSFS_FILE_MEMORY_STAT, STAT_KEY_RSS, FLB_FALSE);
        cnt->memory_limit = get_data_from_sysfs_opt(ctx, mem_path, V1_SYSFS_FILE_MEMORY_LIMIT, NULL, FLB_FALSE);
        cnt->cpu_user = get_data_from_sysfs_opt(ctx, cpu_path, V1_SYSFS_FILE_CPU_USER, NULL, FLB_FALSE);
        cnt->cpu = get_data_from_sysfs_opt(ctx, cpu_path, V1_SYSFS_FILE_CPU, NULL, FLB_FALSE);
        pid = get_data_from_sysfs_opt(ctx, systemd_path, V1_SYSFS_FILE_PIDS, NULL, FLB_FALSE);
        if (pid && pid != UINT64_MAX) {
            get_net_data_from_proc(ctx, cnt, pid);
        }
        else {
            flb_plg_debug(ctx->ins, "Failed to collect PID for %s", cnt->name);
        }
    }
    return 0;
}

/*
 * Fill container counters from cgroups v2 unified hierarchy.
 */
int fill_counters_with_sysfs_data_v2(struct flb_in_metrics *ctx)
{
    uint64_t pid;
    uint64_t inactive_file;
    flb_sds_t path;
    struct container *cnt;
    struct mk_list *head;
    struct mk_list *tmp;

    mk_list_foreach_safe(head, tmp, &ctx->items) {
        cnt = mk_list_entry(head, struct container, _head);

        if (get_container_sysfs_subdirectory(ctx, cnt->id, cnt->name, NULL, &path) != 0 ||
            path == NULL) {
            flb_plg_debug(ctx->ins, "No active cgroup v2 directory for container %s (%s)",
                          cnt->name, cnt->id);
            continue;
        }

        cnt->memory_usage = get_data_from_sysfs(ctx, path, V2_SYSFS_FILE_MEMORY, NULL);
        cnt->memory_max_usage = get_data_from_sysfs_opt(ctx, path, V2_SYSFS_FILE_MAX_MEMORY, NULL, FLB_FALSE);

        /* cgroups v2 memory.stat exports anonymous RSS as "anon"; fall back to "rss" for compatibility */
        cnt->rss = get_data_from_sysfs_opt(ctx, path, V2_SYSFS_FILE_MEMORY_STAT, STAT_KEY_V2_RSS, FLB_FALSE);
        if (cnt->rss == UINT64_MAX) {
            cnt->rss = get_data_from_sysfs_opt(ctx, path, V2_SYSFS_FILE_MEMORY_STAT, STAT_KEY_RSS, FLB_FALSE);
        }

        if (cnt->memory_usage != UINT64_MAX) {
            inactive_file = get_data_from_sysfs_opt(ctx, path, V2_SYSFS_FILE_MEMORY_STAT,
                                                    STAT_KEY_V2_INACTIVE_FILE, FLB_FALSE);
            if (inactive_file != UINT64_MAX) {
                cnt->memory_working_set = (cnt->memory_usage > inactive_file)
                                              ? (cnt->memory_usage - inactive_file)
                                              : 0;
            }
            else {
                cnt->memory_working_set = cnt->memory_usage;
            }
        }

        cnt->memory_limit = get_data_from_sysfs_opt(ctx, path, V2_SYSFS_FILE_MEMORY_LIMIT, NULL, FLB_FALSE);
        cnt->cpu_user = get_data_from_sysfs_opt(ctx, path, V2_SYSFS_FILE_CPU_STAT, STAT_KEY_CPU_USER, FLB_FALSE);
        cnt->cpu = get_data_from_sysfs_opt(ctx, path, V2_SYSFS_FILE_CPU_STAT, STAT_KEY_CPU, FLB_FALSE);
        read_io_stat(ctx, path, V2_SYSFS_FILE_IO_STAT, cnt);

        pid = get_data_from_sysfs_opt(ctx, path, V2_SYSFS_FILE_PIDS, NULL, FLB_FALSE);
        if (!pid || pid == UINT64_MAX) {
            pid = get_data_from_sysfs_opt(ctx, path, V2_SYSFS_FILE_PIDS_ALT, NULL, FLB_FALSE);
        }
        if (pid && pid != UINT64_MAX) {
            get_net_data_from_proc(ctx, cnt, pid);
        }
        else {
            flb_plg_debug(ctx->ins, "Failed to collect PID for %s", cnt->name);
        }
    }
    return 0;
}

/*
 * Check if C string s starts with prefix str.
 */
int name_starts_with(const char *s, const char *str)
{
    size_t len;
    size_t slen;

    if (s == NULL || str == NULL) {
        return -1;
    }

    len = strlen(str);
    slen = strlen(s);
    if (len > slen) {
        return -1;
    }

    return strncmp(s, str, len);
}

/*
 * Check if C string s ends with suffix.
 */
int name_ends_with(const char *s, const char *suffix)
{
    size_t slen;
    size_t suflen;

    if (s == NULL || suffix == NULL) {
        return -1;
    }

    slen = strlen(s);
    suflen = strlen(suffix);
    if (suflen > slen) {
        return -1;
    }

    return strcmp(s + (slen - suflen), suffix);
}

/*
 * Detect host cgroup version by checking for cgroup.controllers (cgroups v2).
 */
int get_cgroup_version(struct flb_in_metrics *ctx)
{
    char path[SYSFS_FILE_PATH_SIZE];
    int n;

    n = snprintf(path, sizeof(path), "%s/%s", ctx->sysfs_path, CGROUP_V2_PATH);
    if (n < 0 || (size_t) n >= sizeof(path)) {
        return CGROUP_V1;
    }
    return (access(path, F_OK) == 0) ? CGROUP_V2 : CGROUP_V1;
}

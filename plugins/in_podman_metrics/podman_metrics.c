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
 *  - Dynamic two-pass jsmn token allocation and per-object container JSON parsing.
 *  - Fixed cgroups v2 CPU microsecond-to-seconds double conversion (1e6 vs v1 1e9).
 *  - Fixed empty-file buffer leak, flb_free allocator matching, and init error cleanup.
 *  - Added container_memory_working_set_bytes gauge export.
 */

#include <inttypes.h>
#include <string.h>
#include <unistd.h>

#include <fluent-bit/flb_input_plugin.h>
#include <fluent-bit/flb_config.h>
#include <fluent-bit/flb_metrics.h>
#include <fluent-bit/flb_metrics_exporter.h>
#include <fluent-bit/flb_jsmn.h>

#include <monkey/mk_core/mk_list.h>

#include "podman_metrics.h"
#include "podman_metrics_config.h"
#include "podman_metrics_data.h"

/*
 * Collect information about podman containers (ID, Name, Image) from podman
 * storage JSON (default: /var/lib/containers/storage/overlay-containers/containers.json).
 * Uses two-pass dynamic jsmn parsing and inspects each top-level container object
 * independently so arbitrary key order, nested keys, or large container counts
 * are handled safely without leaking state across entries.
 */
static int collect_container_data(struct flb_in_metrics *ctx)
{
    char *buffer = NULL;
    jsmn_parser p;
    jsmntok_t *t = NULL;
    size_t read_bytes = 0;
    int token_count;
    int r;
    int i;
    int k;
    int j;
    int collected_containers = 0;

    if (flb_utils_read_file(ctx->config, &buffer, &read_bytes) != 0 || !buffer) {
        flb_plg_warn(ctx->ins, "Failed to open %s", ctx->config);
        return -1;
    }

    if (read_bytes == 0) {
        flb_plg_warn(ctx->ins, "Empty config file %s", ctx->config);
        flb_free(buffer);
        return -1;
    }

    buffer[read_bytes] = '\0';
    flb_plg_debug(ctx->ins, "Read %zu bytes", read_bytes);

    jsmn_init(&p);
    token_count = jsmn_parse(&p, buffer, read_bytes, NULL, 0);
    if (token_count < 0) {
        flb_plg_warn(ctx->ins, "Failed to parse JSON %d: %s", token_count, buffer);
        flb_free(buffer);
        return -1;
    }

    if (token_count < 1) {
        flb_plg_warn(ctx->ins, "Expected array at the json root");
        flb_free(buffer);
        return -1;
    }

    t = flb_calloc((size_t) token_count, sizeof(jsmntok_t));
    if (!t) {
        flb_errno();
        flb_free(buffer);
        return -1;
    }

    jsmn_init(&p);
    r = jsmn_parse(&p, buffer, read_bytes, t, (unsigned int) token_count);
    if (r < 1 || t[0].type != JSMN_ARRAY) {
        flb_plg_warn(ctx->ins, "Expected array at the json root");
        flb_free(t);
        flb_free(buffer);
        return -1;
    }

    flb_plg_debug(ctx->ins, "Got %d nested tokens", t[0].size);

    for (i = 1; i < r; i++) {
        if (t[i].parent != 0 || t[i].type != JSMN_OBJECT) {
            continue;
        }

        flb_sds_t id = NULL;
        flb_sds_t name = NULL;
        flb_sds_t image_name = NULL;
        flb_sds_t metadata = NULL;
        int obj_end = t[i].end;

        for (k = i + 1; k < r && t[k].start < obj_end; k++) {
            int key_len;
            int val_len;

            if (t[k].parent != i || t[k].type != JSMN_STRING || k + 1 >= r) {
                continue;
            }
            if (t[k].end < t[k].start) {
                continue;
            }
            key_len = t[k].end - t[k].start;

            if (key_len == (int) (sizeof(JSON_FIELD_ID) - 1) &&
                strncmp(buffer + t[k].start, JSON_FIELD_ID, key_len) == 0 &&
                t[k + 1].type == JSMN_STRING &&
                t[k + 1].end >= t[k + 1].start) {
                val_len = t[k + 1].end - t[k + 1].start;
                flb_sds_destroy(id);
                id = flb_sds_create_len(buffer + t[k + 1].start, val_len);
                if (!id) {
                    flb_errno();
                    continue;
                }
                flb_plg_trace(ctx->ins, "Found id %s", id);
            }
            else if (key_len == (int) (sizeof(JSON_FIELD_NAMES) - 1) &&
                     strncmp(buffer + t[k].start, JSON_FIELD_NAMES, key_len) == 0 &&
                     t[k + 1].type == JSMN_ARRAY) {
                int array_id = k + 1;
                j = array_id + 1;
                while (j < r && t[j].parent == array_id) {
                    if (t[j].type == JSMN_STRING && t[j].end >= t[j].start) {
                        val_len = t[j].end - t[j].start;
                        flb_sds_destroy(name);
                        name = flb_sds_create_len(buffer + t[j].start, val_len);
                        if (!name) {
                            flb_errno();
                            break;
                        }
                        flb_plg_trace(ctx->ins, "Found name %s", name);
                    }
                    j++;
                }
            }
            else if (key_len == (int) (sizeof(JSON_FIELD_METADATA) - 1) &&
                     strncmp(buffer + t[k].start, JSON_FIELD_METADATA, key_len) == 0 &&
                     t[k + 1].type == JSMN_STRING &&
                     t[k + 1].end >= t[k + 1].start) {
                char *metadata_token_start;
                char *metadata_token_stop = NULL;

                val_len = t[k + 1].end - t[k + 1].start;
                flb_sds_destroy(metadata);
                metadata = flb_sds_create_len(buffer + t[k + 1].start, val_len);
                if (!metadata) {
                    flb_errno();
                    continue;
                }

                metadata_token_start = strstr(metadata, JSON_SUBFIELD_IMAGE_NAME);
                if (metadata_token_start) {
                    metadata_token_stop = strstr(metadata_token_start +
                                                 JSON_SUBFIELD_SIZE_IMAGE_NAME, "\\\"");
                }
                if (metadata_token_start && metadata_token_stop &&
                    metadata_token_stop >= metadata_token_start + JSON_SUBFIELD_SIZE_IMAGE_NAME) {
                    size_t metadata_token_size = (size_t) (metadata_token_stop -
                                                           metadata_token_start -
                                                           JSON_SUBFIELD_SIZE_IMAGE_NAME);
                    flb_sds_destroy(image_name);
                    image_name = flb_sds_create_len(metadata_token_start +
                                                    JSON_SUBFIELD_SIZE_IMAGE_NAME,
                                                    metadata_token_size);
                    if (!image_name) {
                        flb_errno();
                        continue;
                    }
                    flb_plg_trace(ctx->ins, "Found image name %s", image_name);
                }
            }
        }

        if (id && name && flb_sds_len(id) > 0 && flb_sds_len(name) > 0) {
            int ret;
            if (image_name) {
                ret = add_container_to_list(ctx, id, name, image_name);
            }
            else {
                flb_plg_debug(ctx->ins, "Image name was not found for %s", id);
                ret = add_container_to_list(ctx, id, name, "unknown");
            }
            if (ret == 0) {
                collected_containers++;
            }
        }
        else {
            flb_plg_debug(ctx->ins, "skipping container without id or name");
        }

        flb_sds_destroy(id);
        flb_sds_destroy(name);
        flb_sds_destroy(image_name);
        flb_sds_destroy(metadata);
    }

    flb_plg_debug(ctx->ins, "Collected %d containers from podman config file", collected_containers);
    flb_free(t);
    flb_free(buffer);
    return collected_containers;
}

static int container_exists_in_list(struct flb_in_metrics *ctx, const char *id, const char *name)
{
    struct mk_list *head;
    struct container *cnt;

    mk_list_foreach(head, &ctx->items) {
        cnt = mk_list_entry(head, struct container, _head);
        if (id != NULL && cnt->id != NULL && strcmp(cnt->id, id) == 0) {
            return FLB_TRUE;
        }
        if (name != NULL && cnt->name != NULL && strcmp(cnt->name, name) == 0) {
            return FLB_TRUE;
        }
    }
    return FLB_FALSE;
}

/*
 * Derive a clean container fallback name from a systemd service directory name
 * (e.g. "polyglot-caddy.service" -> "polyglot-caddy",
 *  "container-app.service" -> "app").
 */
static flb_sds_t derive_name_from_service_dir(const char *parent_dir)
{
    const char *base;
    size_t len;
    size_t suf_len = sizeof(SYSFS_SERVICE_SUFFIX) - 1;
    size_t pref_len = sizeof(SYSFS_QUADLET_UNIT_PREFIX) - 1;

    if (parent_dir == NULL) {
        return NULL;
    }

    base = strrchr(parent_dir, '/');
    base = (base != NULL) ? (base + 1) : parent_dir;
    len = strlen(base);
    if (len <= suf_len || strcmp(base + (len - suf_len), SYSFS_SERVICE_SUFFIX) != 0) {
        return NULL;
    }
    len -= suf_len;

    if (len > pref_len && strncmp(base, SYSFS_QUADLET_UNIT_PREFIX, pref_len) == 0) {
        base += pref_len;
        len -= pref_len;
    }

    if (len == 0) {
        return NULL;
    }
    return flb_sds_create_len(base, len);
}

/*
 * Discover active Podman containers directly from collected cgroup directories
 * and sibling conmon /proc/<pid>/cmdline metadata when overlay-containers/
 * containers.json is absent (Podman 4.9+/5.x SQLite storage backend).
 */
static int discover_containers_from_sysfs(struct flb_in_metrics *ctx)
{
    struct mk_list *head;
    struct sysfs_path *pth;
    int discovered = 0;

    mk_list_foreach(head, &ctx->sysfs_items) {
        const char *slash;
        const char *leaf;
        flb_sds_t parent_dir = NULL;
        flb_sds_t conmon_id = NULL;
        flb_sds_t conmon_name = NULL;
        flb_sds_t id = NULL;
        flb_sds_t name = NULL;

        pth = mk_list_entry(head, struct sysfs_path, _head);
        if (pth->path == NULL) {
            continue;
        }

        slash = strrchr(pth->path, '/');
        if (slash == NULL || *(slash + 1) == '\0') {
            continue;
        }
        leaf = slash + 1;
        parent_dir = flb_sds_create_len(pth->path, (size_t) (slash - pth->path));
        if (!parent_dir) {
            flb_errno();
            continue;
        }

        if (name_starts_with(leaf, SYSFS_LIBPOD_PAYLOAD_PREFIX) == 0) {
            const char *raw_id = leaf + (sizeof(SYSFS_LIBPOD_PAYLOAD_PREFIX) - 1);
            if (*raw_id != '\0') {
                id = flb_sds_create(raw_id);
            }
            read_conmon_identity(ctx, parent_dir, &conmon_id, &conmon_name);
            if (conmon_id != NULL && flb_sds_len(conmon_id) > 0) {
                flb_sds_destroy(id);
                id = conmon_id;
                conmon_id = NULL;
            }
            if (conmon_name != NULL && flb_sds_len(conmon_name) > 0) {
                name = conmon_name;
                conmon_name = NULL;
            }
            else {
                name = derive_name_from_service_dir(parent_dir);
            }
        }
        else if (strcmp(leaf, SYSFS_QUADLET_CONTAINER) == 0) {
            read_conmon_identity(ctx, parent_dir, &conmon_id, &conmon_name);
            if (conmon_id != NULL && flb_sds_len(conmon_id) > 0) {
                id = conmon_id;
                conmon_id = NULL;
            }
            if (conmon_name != NULL && flb_sds_len(conmon_name) > 0) {
                name = conmon_name;
                conmon_name = NULL;
            }
            else {
                name = derive_name_from_service_dir(parent_dir);
            }
            if (id == NULL && name != NULL) {
                id = flb_sds_create(name);
            }
        }
        else if (name_starts_with(leaf, SYSFS_CONTAINER_PREFIX "-") == 0) {
            const char *raw_id = leaf + (sizeof(SYSFS_CONTAINER_PREFIX) - 1) + 1;
            size_t id_len = strlen(raw_id);
            size_t scope_len = sizeof(SYSFS_LIBPOD_SCOPE_SUFFIX) - 1;
            if (id_len > scope_len &&
                strcmp(raw_id + (id_len - scope_len), SYSFS_LIBPOD_SCOPE_SUFFIX) == 0) {
                id_len -= scope_len;
            }
            if (id_len > 0) {
                id = flb_sds_create_len(raw_id, id_len);
                name = flb_sds_create_len(raw_id, id_len);
            }
        }

        if (id != NULL && flb_sds_len(id) > 0 && name == NULL) {
            name = flb_sds_create(id);
        }

        if (id != NULL && name != NULL &&
            flb_sds_len(id) > 0 && flb_sds_len(name) > 0 &&
            container_exists_in_list(ctx, id, name) == FLB_FALSE) {
            if (add_container_to_list(ctx, id, name, "podman") == 0) {
                flb_plg_debug(ctx->ins, "Discovered Podman container from cgroups: name=%s id=%s",
                              name, id);
                discovered++;
            }
        }

        flb_sds_destroy(conmon_id);
        flb_sds_destroy(conmon_name);
        flb_sds_destroy(id);
        flb_sds_destroy(name);
        flb_sds_destroy(parent_dir);
    }

    flb_plg_debug(ctx->ins, "Discovered %d containers from sysfs cgroups", discovered);
    return discovered;
}

/*
 * Create structure instance based on previously found id, name and image name.
 * Set all metrics to UINT64_MAX sentinel until populated from cgroups/procfs.
 */
static int add_container_to_list(struct flb_in_metrics *ctx, flb_sds_t id, flb_sds_t name, flb_sds_t image_name)
{
    struct container *cnt;

    cnt = flb_malloc(sizeof(struct container));
    if (!cnt) {
        flb_errno();
        return -1;
    }
    cnt->id = flb_sds_create(id);
    cnt->name = flb_sds_create(name);
    cnt->image_name = flb_sds_create(image_name);
    if (!cnt->id || !cnt->name || !cnt->image_name) {
        flb_errno();
        flb_sds_destroy(cnt->id);
        flb_sds_destroy(cnt->name);
        flb_sds_destroy(cnt->image_name);
        flb_free(cnt);
        return -1;
    }

    cnt->memory_usage = UINT64_MAX;
    cnt->memory_max_usage = UINT64_MAX;
    cnt->memory_limit = UINT64_MAX;
    cnt->memory_working_set = UINT64_MAX;
    cnt->rss = UINT64_MAX;
    cnt->cpu_user = UINT64_MAX;
    cnt->cpu = UINT64_MAX;
    cnt->disk_read_bytes = UINT64_MAX;
    cnt->disk_write_bytes = UINT64_MAX;
    cnt->disk_reads = UINT64_MAX;
    cnt->disk_writes = UINT64_MAX;

    mk_list_init(&cnt->net_data);

    mk_list_add(&cnt->_head, &ctx->items);
    return 0;
}

/*
 * Iterate over container list and remove collected data.
 */
static int destroy_container_list(struct flb_in_metrics *ctx)
{
    struct container *cnt;
    struct net_iface *iface;
    struct sysfs_path *pth;
    struct mk_list *head;
    struct mk_list *tmp;
    struct mk_list *inner_head;
    struct mk_list *inner_tmp;

    mk_list_foreach_safe(head, tmp, &ctx->items) {
        cnt = mk_list_entry(head, struct container, _head);
        flb_plg_debug(ctx->ins, "Destroying container data (id: %s, name: %s)", cnt->id, cnt->name);

        flb_sds_destroy(cnt->id);
        flb_sds_destroy(cnt->name);
        flb_sds_destroy(cnt->image_name);
        mk_list_foreach_safe(inner_head, inner_tmp, &cnt->net_data) {
            iface = mk_list_entry(inner_head, struct net_iface, _head);
            flb_sds_destroy(iface->name);
            mk_list_del(&iface->_head);
            flb_free(iface);
        }
        mk_list_del(&cnt->_head);
        flb_free(cnt);
    }

    mk_list_foreach_safe(head, tmp, &ctx->sysfs_items) {
        pth = mk_list_entry(head, struct sysfs_path, _head);
        flb_plg_trace(ctx->ins, "Destroying sysfs data (name: %s)", pth->path);
        flb_sds_destroy(pth->path);
        mk_list_del(&pth->_head);
        flb_free(pth);
    }
    return 0;
}

/*
 * Create or update a CMetrics counter for a container metric.
 * CPU usage counters are converted to floating-point seconds according to the
 * active cgroup hierarchy unit (cgroups v2 uses microseconds; v1 uses nanoseconds).
 */
static int create_counter(struct flb_in_metrics *ctx, struct cmt_counter **counter, flb_sds_t id, flb_sds_t name, flb_sds_t image_name, flb_sds_t metric_prefix,
                          flb_sds_t *fields, flb_sds_t metric_name, flb_sds_t description, flb_sds_t interface, uint64_t value)
{
    flb_sds_t *labels;
    double metric_value = (double) value;
    int label_count;

    if (value == UINT64_MAX) {
        flb_plg_debug(ctx->ins, "Ignoring invalid counter for %s, %s_%s_%s", name, COUNTER_PREFIX, metric_prefix, metric_name);
        return -1;
    }

    if (strcmp(metric_name, COUNTER_CPU) == 0 || strcmp(metric_name, COUNTER_CPU_USER) == 0) {
        if (ctx->cgroup_version == CGROUP_V2) {
            metric_value = (double) value / 1000000.0;
            flb_plg_trace(ctx->ins, "Converting %s from microseconds to seconds (%" PRIu64 " -> %.6f)",
                          metric_name, value, metric_value);
        }
        else {
            metric_value = (double) value / 1000000000.0;
            flb_plg_trace(ctx->ins, "Converting %s from nanoseconds to seconds (%" PRIu64 " -> %.6f)",
                          metric_name, value, metric_value);
        }
    }

    labels = (char *[]){id, name, image_name, interface};
    if (interface == NULL) {
        label_count = 3;
    }
    else {
        label_count = 4;
    }

    if (*counter == NULL) {
        flb_plg_debug(ctx->ins, "Creating counter for %s, %s_%s_%s", name, COUNTER_PREFIX, metric_prefix, metric_name);
        *counter = cmt_counter_create(ctx->ins->cmt, COUNTER_PREFIX, metric_prefix, metric_name, description, label_count, fields);
        if (*counter == NULL) {
            flb_plg_warn(ctx->ins, "Failed to create counter for %s, %s_%s_%s", name, COUNTER_PREFIX, metric_prefix, metric_name);
            return -1;
        }
    }

    cmt_counter_allow_reset(*counter);
    flb_plg_debug(ctx->ins, "Set counter for %s, %s_%s_%s: %.6f", name, COUNTER_PREFIX, metric_prefix, metric_name, metric_value);
    if (cmt_counter_set(*counter, cfl_time_now(), metric_value, label_count, labels) == -1) {
        flb_plg_warn(ctx->ins, "Failed to set counter for %s, %s_%s_%s", name, COUNTER_PREFIX, metric_prefix, metric_name);
        return -1;
    }
    return 0;
}

/*
 * Create or update a CMetrics gauge for a container metric.
 */
static int create_gauge(struct flb_in_metrics *ctx, struct cmt_gauge **gauge, flb_sds_t id, flb_sds_t name, flb_sds_t image_name, flb_sds_t metric_prefix,
                        flb_sds_t *fields, flb_sds_t metric_name, flb_sds_t description, flb_sds_t interface, uint64_t value)
{
    flb_sds_t *labels;
    int label_count;

    (void) interface;

    if (value == UINT64_MAX) {
        flb_plg_debug(ctx->ins, "Ignoring invalid gauge for %s, %s_%s_%s", name, COUNTER_PREFIX, metric_prefix, metric_name);
        return -1;
    }

    labels = (char *[]){id, name, image_name};
    label_count = 3;

    if (*gauge == NULL) {
        flb_plg_debug(ctx->ins, "Creating gauge for %s, %s_%s_%s", name, COUNTER_PREFIX, metric_prefix, metric_name);
        *gauge = cmt_gauge_create(ctx->ins->cmt, COUNTER_PREFIX, metric_prefix, metric_name, description, label_count, fields);
        if (*gauge == NULL) {
            flb_plg_warn(ctx->ins, "Failed to create gauge for %s, %s_%s_%s", name, COUNTER_PREFIX, metric_prefix, metric_name);
            return -1;
        }
    }

    flb_plg_debug(ctx->ins, "Set gauge for %s, %s_%s_%s: %" PRIu64, name, COUNTER_PREFIX, metric_prefix, metric_name, value);
    if (cmt_gauge_set(*gauge, cfl_time_now(), (double) value, label_count, labels) == -1) {
        flb_plg_warn(ctx->ins, "Failed to set gauge for %s, %s_%s_%s", name, COUNTER_PREFIX, metric_prefix, metric_name);
        return -1;
    }
    return 0;
}

/*
 * Destroy previously registered podman metric series before rebuilding them
 * for the current active container set. This prevents stopped/replaced
 * containers (such as blue/green slots) from leaking stale series indefinitely.
 */
static void destroy_metric_series(struct flb_in_metrics *ctx)
{
    struct cmt_counter **counters[] = {
        &ctx->c_memory_usage,
        &ctx->c_memory_max_usage,
        &ctx->c_memory_limit,
        &ctx->c_cpu_user,
        &ctx->c_cpu,
        &ctx->c_disk_read_bytes,
        &ctx->c_disk_write_bytes,
        &ctx->c_disk_reads,
        &ctx->c_disk_writes,
        &ctx->rx_bytes,
        &ctx->rx_errors,
        &ctx->tx_bytes,
        &ctx->tx_errors,
    };
    struct cmt_gauge **gauges[] = {
        &ctx->g_rss,
        &ctx->g_memory_working_set,
    };
    size_t i;

    for (i = 0; i < sizeof(counters) / sizeof(counters[0]); i++) {
        if (*counters[i] != NULL) {
            cmt_counter_destroy(*counters[i]);
            *counters[i] = NULL;
        }
    }
    for (i = 0; i < sizeof(gauges) / sizeof(gauges[0]); i++) {
        if (*gauges[i] != NULL) {
            cmt_gauge_destroy(*gauges[i]);
            *gauges[i] = NULL;
        }
    }
}

/*
 * Emit all counters and gauges collected in the current scrape pass.
 */
static int create_counters(struct flb_in_metrics *ctx)
{
    struct container *cnt;
    struct net_iface *iface;
    struct mk_list *head;
    struct mk_list *tmp;
    struct mk_list *inner_head;
    struct mk_list *inner_tmp;

    destroy_metric_series(ctx);

    mk_list_foreach_safe(head, tmp, &ctx->items) {
        cnt = mk_list_entry(head, struct container, _head);
        create_counter(ctx, &ctx->c_memory_usage, cnt->id, cnt->name, cnt->image_name, COUNTER_MEMORY_PREFIX, FIELDS_METRIC, COUNTER_MEMORY_USAGE,
                       DESCRIPTION_MEMORY_USAGE, NULL, cnt->memory_usage);
        create_counter(ctx, &ctx->c_memory_max_usage, cnt->id, cnt->name, cnt->image_name, COUNTER_MEMORY_PREFIX, FIELDS_METRIC, COUNTER_MEMORY_MAX_USAGE,
                       DESCRIPTION_MEMORY_MAX_USAGE, NULL, cnt->memory_max_usage);
        create_counter(ctx, &ctx->c_memory_limit, cnt->id, cnt->name, cnt->image_name, COUNTER_SPEC_MEMORY_PREFIX, FIELDS_METRIC, COUNTER_MEMORY_LIMIT,
                       DESCRIPTION_MEMORY_LIMIT, NULL, cnt->memory_limit);
        create_gauge(ctx, &ctx->g_rss, cnt->id, cnt->name, cnt->image_name, COUNTER_MEMORY_PREFIX, FIELDS_METRIC, GAUGE_MEMORY_RSS,
                     DESCRIPTION_MEMORY_RSS, NULL, cnt->rss);
        create_gauge(ctx, &ctx->g_memory_working_set, cnt->id, cnt->name, cnt->image_name, COUNTER_MEMORY_PREFIX, FIELDS_METRIC, GAUGE_MEMORY_WORKING_SET,
                     DESCRIPTION_MEMORY_WORKING_SET, NULL, cnt->memory_working_set);
        create_counter(ctx, &ctx->c_cpu_user, cnt->id, cnt->name, cnt->image_name, COUNTER_CPU_PREFIX, FIELDS_METRIC, COUNTER_CPU_USER,
                       DESCRIPTION_CPU_USER, NULL, cnt->cpu_user);
        create_counter(ctx, &ctx->c_cpu, cnt->id, cnt->name, cnt->image_name, COUNTER_CPU_PREFIX, FIELDS_METRIC, COUNTER_CPU,
                       DESCRIPTION_CPU, NULL, cnt->cpu);
        create_counter(ctx, &ctx->c_disk_read_bytes, cnt->id, cnt->name, cnt->image_name, COUNTER_DISK_PREFIX, FIELDS_METRIC, COUNTER_DISK_READ_BYTES,
                       DESCRIPTION_DISK_READ_BYTES, NULL, cnt->disk_read_bytes);
        create_counter(ctx, &ctx->c_disk_write_bytes, cnt->id, cnt->name, cnt->image_name, COUNTER_DISK_PREFIX, FIELDS_METRIC, COUNTER_DISK_WRITE_BYTES,
                       DESCRIPTION_DISK_WRITE_BYTES, NULL, cnt->disk_write_bytes);
        create_counter(ctx, &ctx->c_disk_reads, cnt->id, cnt->name, cnt->image_name, COUNTER_DISK_PREFIX, FIELDS_METRIC, COUNTER_DISK_READS,
                       DESCRIPTION_DISK_READS, NULL, cnt->disk_reads);
        create_counter(ctx, &ctx->c_disk_writes, cnt->id, cnt->name, cnt->image_name, COUNTER_DISK_PREFIX, FIELDS_METRIC, COUNTER_DISK_WRITES,
                       DESCRIPTION_DISK_WRITES, NULL, cnt->disk_writes);
        mk_list_foreach_safe(inner_head, inner_tmp, &cnt->net_data) {
            iface = mk_list_entry(inner_head, struct net_iface, _head);
            create_counter(ctx, &ctx->rx_bytes, cnt->id, cnt->name, cnt->image_name, COUNTER_NETWORK_PREFIX, FIELDS_METRIC_WITH_IFACE, COUNTER_RX_BYTES,
                           DESCRIPTION_RX_BYTES, iface->name, iface->rx_bytes);
            create_counter(ctx, &ctx->rx_errors, cnt->id, cnt->name, cnt->image_name, COUNTER_NETWORK_PREFIX, FIELDS_METRIC_WITH_IFACE, COUNTER_RX_ERRORS,
                           DESCRIPTION_RX_ERRORS, iface->name, iface->rx_errors);
            create_counter(ctx, &ctx->tx_bytes, cnt->id, cnt->name, cnt->image_name, COUNTER_NETWORK_PREFIX, FIELDS_METRIC_WITH_IFACE, COUNTER_TX_BYTES,
                           DESCRIPTION_TX_BYTES, iface->name, iface->tx_bytes);
            create_counter(ctx, &ctx->tx_errors, cnt->id, cnt->name, cnt->image_name, COUNTER_NETWORK_PREFIX, FIELDS_METRIC_WITH_IFACE, COUNTER_TX_ERRORS,
                           DESCRIPTION_TX_ERRORS, iface->name, iface->tx_errors);
        }
    }
    return 0;
}

/*
 * Main scrape routine: clear previous scrape lists, gather container metadata
 * and cgroup/procfs stats, then update and append CMetrics.
 */
static int scrape_metrics(struct flb_config *config, struct flb_in_metrics *ctx)
{
    uint64_t start_ts = cfl_time_now();

    (void) config;
    flb_plg_debug(ctx->ins, "Starting to scrape podman metrics");
    if (destroy_container_list(ctx) == -1) {
        flb_plg_error(ctx->ins, "Could not destroy previous container data");
        return -1;
    }

    if (collect_sysfs_directories(ctx, ctx->sysfs_path) == -1) {
        flb_plg_error(ctx->ins, "Could not collect sysfs data");
        return -1;
    }

    if (access(ctx->config, F_OK) == 0) {
        if (collect_container_data(ctx) == -1) {
            flb_plg_error(ctx->ins, "Could not collect container ids");
            return -1;
        }
    }
    else if (ctx->discover_from_cgroups || ctx->podman_config_path == NULL) {
        if (discover_containers_from_sysfs(ctx) <= 0) {
            flb_plg_warn(ctx->ins, "Failed to open %s and no Podman cgroups discovered under %s",
                         ctx->config, ctx->sysfs_path);
            return -1;
        }
    }
    else {
        flb_plg_warn(ctx->ins, "Failed to open %s", ctx->config);
        flb_plg_error(ctx->ins, "Could not collect container ids");
        return -1;
    }

    if (ctx->cgroup_version == CGROUP_V1) {
        if (fill_counters_with_sysfs_data_v1(ctx) == -1) {
            flb_plg_error(ctx->ins, "Could not collect V1 sysfs data");
            return -1;
        }
    }
    else if (ctx->cgroup_version == CGROUP_V2) {
        if (fill_counters_with_sysfs_data_v2(ctx) == -1) {
            flb_plg_error(ctx->ins, "Could not collect V2 sysfs data");
            return -1;
        }
    }

    if (create_counters(ctx) == -1) {
        flb_plg_error(ctx->ins, "Could not create container counters");
        return -1;
    }

    if (flb_input_metrics_append(ctx->ins, NULL, 0, ctx->ins->cmt) == -1) {
        flb_plg_error(ctx->ins, "Could not append metrics");
        return -1;
    }

    flb_plg_info(ctx->ins, "Scraping metrics took %" PRIu64 "ns", cfl_time_now() - start_ts);
    return 0;
}

static int cb_metrics_collect_runtime(struct flb_input_instance *ins, struct flb_config *config, void *in_context)
{
    (void) ins;
    return scrape_metrics(config, in_context);
}

static int in_metrics_init(struct flb_input_instance *in, struct flb_config *config, void *data)
{
    struct flb_in_metrics *ctx;
    int coll_fd_runtime;

    (void) data;

    ctx = flb_calloc(1, sizeof(struct flb_in_metrics));
    if (!ctx) {
        return -1;
    }
    ctx->ins = in;

    mk_list_init(&ctx->items);
    mk_list_init(&ctx->sysfs_items);

    if (flb_input_config_map_set(in, (void *) ctx) == -1) {
        flb_free(ctx);
        return -1;
    }

    if (ctx->podman_config_path) {
        flb_plg_info(ctx->ins, "Using config file %s", ctx->podman_config_path);
        ctx->config = flb_sds_create(ctx->podman_config_path);
    }
    else {
        flb_plg_info(ctx->ins, "Using default config file %s", PODMAN_CONFIG_DEFAULT_PATH);
        ctx->config = flb_sds_create(PODMAN_CONFIG_DEFAULT_PATH);
    }

    if (!ctx->config) {
        flb_errno();
        flb_free(ctx);
        return -1;
    }

    flb_input_set_context(in, ctx);
    coll_fd_runtime = flb_input_set_collector_time(in, cb_metrics_collect_runtime, ctx->scrape_interval, 0, config);
    if (coll_fd_runtime == -1) {
        flb_plg_error(ctx->ins, "Could not set collector for podman metrics plugin");
        flb_sds_destroy(ctx->config);
        flb_input_set_context(in, NULL);
        flb_free(ctx);
        return -1;
    }
    ctx->coll_fd_runtime = coll_fd_runtime;

    if (get_cgroup_version(ctx) == CGROUP_V2) {
        flb_plg_info(ctx->ins, "Detected cgroups v2");
        ctx->cgroup_version = CGROUP_V2;
    }
    else {
        flb_plg_info(ctx->ins, "Detected cgroups v1");
        ctx->cgroup_version = CGROUP_V1;
    }

    if (ctx->scrape_interval >= 2 && ctx->scrape_on_start) {
        flb_plg_info(ctx->ins, "Generating podman metrics (initial scrape)");
        if (scrape_metrics(config, ctx) == -1) {
            flb_plg_warn(ctx->ins, "Initial scrape failed, retrying in %i seconds",
                         ctx->scrape_interval);
        }
    }

    flb_plg_info(ctx->ins, "Generating podman metrics");

    return 0;
}

static int in_metrics_exit(void *data, struct flb_config *config)
{
    struct flb_in_metrics *ctx = data;

    (void) config;

    if (!ctx) {
        return 0;
    }

    flb_sds_destroy(ctx->config);
    destroy_container_list(ctx);
    flb_free(ctx);
    return 0;
}

static void in_metrics_pause(void *data, struct flb_config *config)
{
    struct flb_in_metrics *ctx = data;

    (void) config;
    flb_input_collector_pause(ctx->coll_fd_runtime, ctx->ins);
}

static void in_metrics_resume(void *data, struct flb_config *config)
{
    struct flb_in_metrics *ctx = data;

    (void) config;
    flb_input_collector_resume(ctx->coll_fd_runtime, ctx->ins);
}

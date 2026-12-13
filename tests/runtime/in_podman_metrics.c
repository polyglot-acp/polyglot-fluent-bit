/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */

/*  Fluent Bit
 *  ==========
 *  Copyright (C) 2015-2016 Treasure Data Inc.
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
 *  - Added runtime tests for Podman Quadlet (--cgroups=split), cgroups v2 CPU
 *    microsecond floating-point conversion, cgroups v2 anon RSS & working-set
 *    memory, cgroups v1 CPU precision, dynamic jsmn token scaling (80+
 *    containers), empty config handling, and stale container eviction.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fluent-bit.h>
#include "flb_tests_runtime.h"

static double abs_diff(double a, double b)
{
    return (a >= b) ? (a - b) : (b - a);
}

#define DPATH_PODMAN_REGULAR          FLB_TESTS_DATA_PATH "/data/podman/regular"
#define DPATH_PODMAN_REVERSED         FLB_TESTS_DATA_PATH "/data/podman/reversed"
#define DPATH_PODMAN_NO_CONFIG        FLB_TESTS_DATA_PATH "/data/podman/no_config"
#define DPATH_PODMAN_GARBAGE_CONFIG   FLB_TESTS_DATA_PATH "/data/podman/garbage_config"
#define DPATH_PODMAN_NO_SYSFS         FLB_TESTS_DATA_PATH "/data/podman/no_sysfs"
#define DPATH_PODMAN_NO_PROC          FLB_TESTS_DATA_PATH "/data/podman/no_proc"
#define DPATH_PODMAN_GARBAGE          FLB_TESTS_DATA_PATH "/data/podman/garbage"
#define DPATH_PODMAN_CGROUP_V2        FLB_TESTS_DATA_PATH "/data/podman/cgroupv2"
#define DPATH_PODMAN_QUADLET_V2       FLB_TESTS_DATA_PATH "/data/podman/quadlet_cgroupv2"


int check_metric(flb_ctx_t *ctx, char *name) {
    struct mk_list *tmp;
    struct mk_list *head;
    struct cfl_list *inner_tmp;
    struct cfl_list *inner_head;

    struct flb_input_instance *i_ins;
    struct cmt_counter *counter;

    int number_of_metrics=0;

    mk_list_foreach_safe(head, tmp, &ctx->config->inputs) {
        i_ins = mk_list_entry(head, struct flb_input_instance, _head);
        cfl_list_foreach_safe(inner_head, inner_tmp, &i_ins->cmt->counters) {
            counter = cfl_list_entry(inner_head, struct cmt_counter, _head);

            if (strlen(name) != 0 && strcmp(name, counter->opts.name) == 0)
            {
                return 0;
            }
            number_of_metrics++;
        }
    }
    return number_of_metrics;

}

/* Whether a counter with the given name is present. check_metric() cannot
 * express this: it returns 0 both when the counter is found and when the input
 * exposes no counters at all. */
int metric_exists(flb_ctx_t *ctx, char *name) {
    struct mk_list *head;
    struct cfl_list *inner_head;
    struct flb_input_instance *i_ins;
    struct cmt_counter *counter;

    mk_list_foreach(head, &ctx->config->inputs) {
        i_ins = mk_list_entry(head, struct flb_input_instance, _head);
        cfl_list_foreach(inner_head, &i_ins->cmt->counters) {
            counter = cfl_list_entry(inner_head, struct cmt_counter, _head);
            if (strcmp(name, counter->opts.name) == 0) {
                return FLB_TRUE;
            }
        }
    }
    return FLB_FALSE;
}

static int get_counter_value(flb_ctx_t *ctx, const char *name,
                             int label_count, char **labels, double *out_val)
{
    struct mk_list *head;
    struct cfl_list *inner_head;
    struct flb_input_instance *i_ins;
    struct cmt_counter *counter;

    mk_list_foreach(head, &ctx->config->inputs) {
        i_ins = mk_list_entry(head, struct flb_input_instance, _head);
        cfl_list_foreach(inner_head, &i_ins->cmt->counters) {
            counter = cfl_list_entry(inner_head, struct cmt_counter, _head);
            if (strcmp(name, counter->opts.name) == 0) {
                if (cmt_counter_get_val(counter, label_count, labels, out_val) == 0) {
                    return 0;
                }
            }
        }
    }
    return -1;
}

static int get_gauge_value(flb_ctx_t *ctx, const char *name,
                           int label_count, char **labels, double *out_val)
{
    struct mk_list *head;
    struct cfl_list *inner_head;
    struct flb_input_instance *i_ins;
    struct cmt_gauge *gauge;

    mk_list_foreach(head, &ctx->config->inputs) {
        i_ins = mk_list_entry(head, struct flb_input_instance, _head);
        cfl_list_foreach(inner_head, &i_ins->cmt->gauges) {
            gauge = cfl_list_entry(inner_head, struct cmt_gauge, _head);
            if (strcmp(name, gauge->opts.name) == 0) {
                if (cmt_gauge_get_val(gauge, label_count, labels, out_val) == 0) {
                    return 0;
                }
            }
        }
    }
    return -1;
}

static void write_binary_file(const char *path, const char *data, size_t len)
{
    FILE *fp = fopen(path, "wb");
    TEST_CHECK(fp != NULL);
    if (fp != NULL) {
        if (data != NULL && len > 0) {
            TEST_CHECK(fwrite(data, 1, len, fp) == len);
        }
        fclose(fp);
    }
}

static void write_text_file(const char *path, const char *content)
{
    FILE *fp = fopen(path, "w");
    TEST_CHECK(fp != NULL);
    if (fp != NULL) {
        if (content != NULL && *content != '\0') {
            fputs(content, fp);
        }
        fclose(fp);
    }
}

void do_create(flb_ctx_t *ctx, char *system, ...)
{
    int in_ffd;
    va_list va;
    char *key;
    char *value;

    in_ffd = flb_input(ctx, (char *) system, NULL);

    va_start(va, system);
    while ((key = va_arg(va, char *))) {
        value = va_arg(va, char *);
        TEST_CHECK(value != NULL);
        TEST_CHECK(flb_input_set(ctx, in_ffd, key, value, NULL) == 0);
    }
    va_end(va);

    TEST_CHECK(flb_service_set(ctx, "Flush", "0.5",
                                    "Grace", "1",
                                    NULL) == 0);
}

void do_destroy(flb_ctx_t *ctx) {
    flb_stop(ctx);
    flb_destroy(ctx);
}

void flb_test_ipm_regular() {
    flb_ctx_t *ctx = flb_create();
    do_create(ctx,
            "podman_metrics",
            "path.config", DPATH_PODMAN_REGULAR "/config.json",
            "scrape_on_start", "true",
            "path.sysfs", DPATH_PODMAN_REGULAR,
            "path.procfs", DPATH_PODMAN_REGULAR,
            NULL);
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);
    TEST_CHECK(check_metric(ctx, "usage_bytes") == 0);
    TEST_CHECK(check_metric(ctx, "receive_bytes_total") == 0);
    do_destroy(ctx);
}

void flb_test_ipm_reversed() {
    flb_ctx_t *ctx = flb_create();
    do_create(ctx,
            "podman_metrics",
            "path.config", DPATH_PODMAN_REVERSED "/config.json",
            "scrape_on_start", "true",
            "path.sysfs", DPATH_PODMAN_REVERSED,
            "path.procfs", DPATH_PODMAN_REVERSED,
            NULL);
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);
    TEST_CHECK(check_metric(ctx, "usage_bytes") == 0);
    TEST_CHECK(check_metric(ctx, "receive_bytes_total") == 0);
    do_destroy(ctx);
}

void flb_test_ipm_garbage_config() {
    flb_ctx_t *ctx = flb_create();
    do_create(ctx,
            "podman_metrics",
            "path.config", DPATH_PODMAN_GARBAGE_CONFIG "/config.json",
            "scrape_on_start", "true",
            "path.sysfs", DPATH_PODMAN_GARBAGE_CONFIG,
            "path.procfs", DPATH_PODMAN_GARBAGE_CONFIG,
            NULL);
    /*
     * An unparsable config file must not abort startup. Podman rewrites
     * containers.json in place, so a scrape can race with that write and read
     * a partial file. The plugin warns and the interval collector retries, so
     * the engine starts but exposes no container metrics.
     */
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);
    TEST_CHECK(metric_exists(ctx, "usage_bytes") == FLB_FALSE);
    do_destroy(ctx);
}

void flb_test_ipm_no_config() {
    flb_ctx_t *ctx = flb_create();
    do_create(ctx,
            "podman_metrics",
            "path.config", DPATH_PODMAN_NO_CONFIG "/config.json",
            "scrape_on_start", "true",
            "path.sysfs", DPATH_PODMAN_NO_CONFIG,
            "path.procfs", DPATH_PODMAN_NO_CONFIG,
            NULL);
    /*
     * A missing config file must not abort startup either: podman may simply
     * not have run on this host yet. Same contract as the garbage config case.
     */
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);
    TEST_CHECK(metric_exists(ctx, "usage_bytes") == FLB_FALSE);
    do_destroy(ctx);
}

void flb_test_ipm_no_sysfs() {
    flb_ctx_t *ctx = flb_create();
    do_create(ctx,
            "podman_metrics",
            "path.config", DPATH_PODMAN_NO_SYSFS "/config.json",
            "scrape_on_start", "true",
            "path.sysfs", DPATH_PODMAN_NO_SYSFS,
            "path.procfs", DPATH_PODMAN_NO_SYSFS,
            NULL);
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);
    TEST_CHECK(check_metric(ctx, "usage_bytes") != 0);
    TEST_CHECK(check_metric(ctx, "receive_bytes_total") != 0);
    do_destroy(ctx);
}

void flb_test_ipm_no_proc() {
    flb_ctx_t *ctx = flb_create();
    do_create(ctx,
            "podman_metrics",
            "path.config", DPATH_PODMAN_NO_PROC "/config.json",
            "scrape_on_start", "true",
            "path.sysfs", DPATH_PODMAN_NO_PROC,
            "path.procfs", DPATH_PODMAN_NO_PROC,
            NULL);
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);
    TEST_CHECK(check_metric(ctx, "usage_bytes") == 0);
    TEST_CHECK(check_metric(ctx, "receive_bytes_total") != 0);
    do_destroy(ctx);
}

void flb_test_ipm_garbage() {
    flb_ctx_t *ctx = flb_create();
    do_create(ctx,
            "podman_metrics",
            "path.config", DPATH_PODMAN_GARBAGE "/config.json",
            "scrape_on_start", "true",
            "path.sysfs", DPATH_PODMAN_GARBAGE,
            "path.procfs", DPATH_PODMAN_GARBAGE,
            NULL);
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);
    TEST_CHECK(check_metric(ctx, "usage_bytes") != 0);
    TEST_CHECK(check_metric(ctx, "receive_bytes_total") != 0);
    do_destroy(ctx);
}

void flb_test_ipm_cgroupv2() {
    flb_ctx_t *ctx = flb_create();
    do_create(ctx,
            "podman_metrics",
            "path.config", DPATH_PODMAN_CGROUP_V2 "/config.json",
            "scrape_on_start", "true",
            "path.sysfs", DPATH_PODMAN_CGROUP_V2,
            "path.procfs", DPATH_PODMAN_CGROUP_V2,
            NULL);
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);
    TEST_CHECK(check_metric(ctx, "usage_bytes") == 0);
    TEST_CHECK(check_metric(ctx, "receive_bytes_total") == 0);
    do_destroy(ctx);
}

void flb_test_ipm_quadlet_cgroupv2() {
    flb_ctx_t *ctx = flb_create();
    double val = 0.0;

    char *server_labels[] = {
        "1111111111111111111111111111111111111111111111111111111111111111",
        "polyglot-server-blue",
        "ghcr.io/polyglot-acp/polyglot-server:relay"
    };
    char *server_eth0_labels[] = {
        "1111111111111111111111111111111111111111111111111111111111111111",
        "polyglot-server-blue",
        "ghcr.io/polyglot-acp/polyglot-server:relay",
        "eth0"
    };
    char *server_veth_labels[] = {
        "1111111111111111111111111111111111111111111111111111111111111111",
        "polyglot-server-blue",
        "ghcr.io/polyglot-acp/polyglot-server:relay",
        "veth0a"
    };
    char *caddy_labels[] = {
        "2222222222222222222222222222222222222222222222222222222222222222",
        "polyglot-caddy",
        "docker.io/library/caddy:2-alpine"
    };
    char *stopped_labels[] = {
        "3333333333333333333333333333333333333333333333333333333333333333",
        "polyglot-server-green",
        "ghcr.io/polyglot-acp/polyglot-server:relay"
    };

    do_create(ctx,
            "podman_metrics",
            "path.config", DPATH_PODMAN_QUADLET_V2 "/config.json",
            "scrape_on_start", "true",
            "path.sysfs", DPATH_PODMAN_QUADLET_V2,
            "path.procfs", DPATH_PODMAN_QUADLET_V2,
            NULL);
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);

    /* polyglot-server-blue: Quadlet split cgroup, arbitrary JSON key order, nested decoy keys */
    TEST_CHECK(get_counter_value(ctx, "usage_bytes", 3, server_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 24117248.0) < 0.1);

    TEST_CHECK(get_gauge_value(ctx, "rss", 3, server_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 20971520.0) < 0.1);

    TEST_CHECK(get_gauge_value(ctx, "working_set_bytes", 3, server_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 20971520.0) < 0.1);

    /* cgroups v2 cpu.stat uses microseconds -> exact floating-point seconds */
    TEST_CHECK(get_counter_value(ctx, "usage_seconds_total", 3, server_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 12.345678) < 1e-6);

    TEST_CHECK(get_counter_value(ctx, "user_seconds_total", 3, server_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 9.876543) < 1e-6);

    TEST_CHECK(get_counter_value(ctx, "read_bytes_total", 3, server_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 4096.0) < 0.1);

    TEST_CHECK(get_counter_value(ctx, "write_bytes_total", 3, server_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 8192.0) < 0.1);

    /* network eth0 collected; virtual veth0a excluded */
    TEST_CHECK(get_counter_value(ctx, "receive_bytes_total", 4, server_eth0_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 123456.0) < 0.1);
    TEST_CHECK(get_counter_value(ctx, "receive_bytes_total", 4, server_veth_labels, &val) != 0);

    /* polyglot-caddy */
    TEST_CHECK(get_counter_value(ctx, "usage_bytes", 3, caddy_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 18874368.0) < 0.1);

    TEST_CHECK(get_gauge_value(ctx, "working_set_bytes", 3, caddy_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 17825792.0) < 0.1);

    TEST_CHECK(get_counter_value(ctx, "usage_seconds_total", 3, caddy_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 2.5) < 1e-6);

    /* stopped container must not appear */
    TEST_CHECK(get_counter_value(ctx, "usage_bytes", 3, stopped_labels, &val) != 0);
    TEST_CHECK(get_counter_value(ctx, "usage_seconds_total", 3, stopped_labels, &val) != 0);

    do_destroy(ctx);
}

void flb_test_ipm_cgroupv1_cpu_precision() {
    char tmpdir[] = "/tmp/flb-podman-v1-XXXXXX";
    char path[512];
    double val = 0.0;
    flb_ctx_t *ctx;
    char *labels[] = {
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        "legacy-v1-app",
        "alpine:3.21"
    };

    TEST_CHECK(mkdtemp(tmpdir) != NULL);

    snprintf(path, sizeof(path), "%s/config.json", tmpdir);
    write_text_file(path,
        "[{\"id\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
        "\"names\":[\"legacy-v1-app\"],"
        "\"metadata\":\"{\\\"image-name\\\":\\\"alpine:3.21\\\"}\"}]");

    snprintf(path, sizeof(path), "%s/memory", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/memory/libpod-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/memory/libpod-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/memory.usage_in_bytes", tmpdir);
    write_text_file(path, "1048576\n");

    snprintf(path, sizeof(path), "%s/cpuacct", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/cpuacct/libpod-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/cpuacct/libpod-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/cpuacct.usage", tmpdir);
    write_text_file(path, "1500000000\n");
    snprintf(path, sizeof(path), "%s/cpuacct/libpod-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/cpuacct.usage_user", tmpdir);
    write_text_file(path, "750000000\n");

    ctx = flb_create();
    snprintf(path, sizeof(path), "%s/config.json", tmpdir);
    do_create(ctx,
            "podman_metrics",
            "path.config", path,
            "scrape_on_start", "true",
            "path.sysfs", tmpdir,
            "path.procfs", tmpdir,
            NULL);
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);

    /* cgroups v1 cpuacct.usage is in nanoseconds -> 1.5s and 0.75s */
    TEST_CHECK(get_counter_value(ctx, "usage_seconds_total", 3, labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 1.5) < 1e-6);

    TEST_CHECK(get_counter_value(ctx, "user_seconds_total", 3, labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 0.75) < 1e-6);

    do_destroy(ctx);

    snprintf(path, sizeof(path), "%s/cpuacct/libpod-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/cpuacct.usage_user", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/cpuacct/libpod-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/cpuacct.usage", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/cpuacct/libpod-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/cpuacct", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/memory/libpod-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/memory.usage_in_bytes", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/memory/libpod-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/memory", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/config.json", tmpdir);
    unlink(path);
    rmdir(tmpdir);
}

void flb_test_ipm_many_containers_dynamic_tokens() {
    char tmpdir[] = "/tmp/flb-podman-many-XXXXXX";
    char path[512];
    FILE *fp;
    int i;
    double val = 0.0;
    flb_ctx_t *ctx;
    char *target_labels[] = {
        "0000000000000000000000000000000000000000000000000000000000000079",
        "polyglot-worker-79",
        "ghcr.io/polyglot-acp/worker:79"
    };

    TEST_CHECK(mkdtemp(tmpdir) != NULL);

    snprintf(path, sizeof(path), "%s/cgroup.controllers", tmpdir);
    write_text_file(path, "cpu memory\n");

    /* Generate 80 containers (~5000+ JSON tokens, exceeding legacy JSON_TOKENS=2048) */
    snprintf(path, sizeof(path), "%s/config.json", tmpdir);
    fp = fopen(path, "w");
    TEST_CHECK(fp != NULL);
    fputs("[", fp);
    for (i = 0; i < 80; i++) {
        if (i > 0) {
            fputs(",", fp);
        }
        fprintf(fp,
            "{\"id\":\"000000000000000000000000000000000000000000000000000000000000%04d\","
            "\"names\":[\"polyglot-worker-%d\"],"
            "\"image\":\"sha256:%04d\","
            "\"layer\":\"layer-%04d\","
            "\"metadata\":\"{\\\"image-name\\\":\\\"ghcr.io/polyglot-acp/worker:%d\\\"}\","
            "\"flags\":{\"a\":\"1\",\"b\":\"2\",\"c\":\"3\",\"d\":\"4\"}}",
            i, i, i, i, i);
    }
    fputs("]\n", fp);
    fclose(fp);

    snprintf(path, sizeof(path), "%s/system.slice", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-worker-79.service", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-worker-79.service/container", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-worker-79.service/container/memory.current", tmpdir);
    write_text_file(path, "8388608\n");
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-worker-79.service/container/cpu.stat", tmpdir);
    write_text_file(path, "usage_usec 4200000\n");

    ctx = flb_create();
    snprintf(path, sizeof(path), "%s/config.json", tmpdir);
    do_create(ctx,
            "podman_metrics",
            "path.config", path,
            "scrape_on_start", "true",
            "path.sysfs", tmpdir,
            "path.procfs", tmpdir,
            NULL);
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);

    TEST_CHECK(get_counter_value(ctx, "usage_bytes", 3, target_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 8388608.0) < 0.1);
    TEST_CHECK(get_counter_value(ctx, "usage_seconds_total", 3, target_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 4.2) < 1e-6);

    do_destroy(ctx);

    snprintf(path, sizeof(path), "%s/system.slice/polyglot-worker-79.service/container/cpu.stat", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-worker-79.service/container/memory.current", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-worker-79.service/container", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-worker-79.service", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/cgroup.controllers", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/config.json", tmpdir);
    unlink(path);
    rmdir(tmpdir);
}

void flb_test_ipm_empty_config() {
    char tmpdir[] = "/tmp/flb-podman-empty-XXXXXX";
    char path[512];
    flb_ctx_t *ctx;

    TEST_CHECK(mkdtemp(tmpdir) != NULL);
    snprintf(path, sizeof(path), "%s/config.json", tmpdir);
    write_text_file(path, "");

    ctx = flb_create();
    do_create(ctx,
            "podman_metrics",
            "path.config", path,
            "scrape_on_start", "true",
            "path.sysfs", tmpdir,
            "path.procfs", tmpdir,
            NULL);
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);
    TEST_CHECK(metric_exists(ctx, "usage_bytes") == FLB_FALSE);
    do_destroy(ctx);

    unlink(path);
    rmdir(tmpdir);
}

void flb_test_ipm_stale_container_eviction() {
    char tmpdir[] = "/tmp/flb-podman-swap-XXXXXX";
    char path[512];
    double val = 0.0;
    flb_ctx_t *ctx;
    char *blue_labels[] = {
        "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
        "polyglot-server-blue",
        "ghcr.io/polyglot-acp/polyglot-server:relay"
    };
    char *green_labels[] = {
        "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
        "polyglot-server-green",
        "ghcr.io/polyglot-acp/polyglot-server:relay"
    };

    TEST_CHECK(mkdtemp(tmpdir) != NULL);

    snprintf(path, sizeof(path), "%s/cgroup.controllers", tmpdir);
    write_text_file(path, "cpu memory\n");

    snprintf(path, sizeof(path), "%s/config.json", tmpdir);
    write_text_file(path,
        "[{\"id\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
        "\"names\":[\"polyglot-server-blue\"],"
        "\"metadata\":\"{\\\"image-name\\\":\\\"ghcr.io/polyglot-acp/polyglot-server:relay\\\"}\"}]");

    snprintf(path, sizeof(path), "%s/system.slice", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-server-blue.service", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-server-blue.service/container", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-server-blue.service/container/memory.current", tmpdir);
    write_text_file(path, "16777216\n");

    ctx = flb_create();
    snprintf(path, sizeof(path), "%s/config.json", tmpdir);
    do_create(ctx,
            "podman_metrics",
            "path.config", path,
            "scrape_interval", "2",
            "scrape_on_start", "true",
            "path.sysfs", tmpdir,
            "path.procfs", tmpdir,
            NULL);
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);

    /* Scrape 1: blue active */
    TEST_CHECK(get_counter_value(ctx, "usage_bytes", 3, blue_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 16777216.0) < 0.1);

    /* Simulate Blue/Green swap: remove blue cgroup, activate green */
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-server-blue.service/container/memory.current", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-server-blue.service/container", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-server-blue.service", tmpdir);
    rmdir(path);

    snprintf(path, sizeof(path), "%s/system.slice/polyglot-server-green.service", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-server-green.service/container", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-server-green.service/container/memory.current", tmpdir);
    write_text_file(path, "20971520\n");

    snprintf(path, sizeof(path), "%s/config.json", tmpdir);
    write_text_file(path,
        "[{\"id\":\"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc\","
        "\"names\":[\"polyglot-server-green\"],"
        "\"metadata\":\"{\\\"image-name\\\":\\\"ghcr.io/polyglot-acp/polyglot-server:relay\\\"}\"}]");

    /* Wait for next 2s interval scrape */
    sleep(3);

    /* Scrape 2: blue evicted, green active */
    TEST_CHECK(get_counter_value(ctx, "usage_bytes", 3, blue_labels, &val) != 0);
    TEST_CHECK(get_counter_value(ctx, "usage_bytes", 3, green_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 20971520.0) < 0.1);

    do_destroy(ctx);

    snprintf(path, sizeof(path), "%s/system.slice/polyglot-server-green.service/container/memory.current", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-server-green.service/container", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-server-green.service", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/cgroup.controllers", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/config.json", tmpdir);
    unlink(path);
    rmdir(tmpdir);
}

void flb_test_ipm_quadlet_sqlite_no_config_json() {
    char tmpdir[] = "/tmp/flb-podman-sqlite-XXXXXX";
    char path[512];
    char cfg_missing[512];
    double val = 0.0;
    flb_ctx_t *ctx;

    const char cmdline_fb[] =
        "/usr/bin/conmon\0--api-version\0001\0-c\0"
        "6cc59e6fe6263371307ac9ebe6720f1fb9f14903b8d0390b0a73b2cce9499bad\0"
        "-n\0polyglot-fluent-bit\0--full-attach";

    char *fb_labels[] = {
        "6cc59e6fe6263371307ac9ebe6720f1fb9f14903b8d0390b0a73b2cce9499bad",
        "polyglot-fluent-bit",
        "podman"
    };
    char *caddy_labels[] = {
        "9999999999999999999999999999999999999999999999999999999999999999",
        "polyglot-caddy",
        "podman"
    };

    TEST_CHECK(mkdtemp(tmpdir) != NULL);

    snprintf(path, sizeof(path), "%s/cgroup.controllers", tmpdir);
    write_text_file(path, "cpu memory io pids\n");

    /* Exact Ubuntu 24.04 Podman 4.9 Quadlet layout: no containers.json,
     * libpod-payload-<id> + sibling runtime/cgroup.procs -> conmon cmdline */
    snprintf(path, sizeof(path), "%s/system.slice", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);

    /* Container 1: with sibling runtime/cgroup.procs + /proc/200/cmdline */
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service/libpod-payload-6cc59e6fe6263371307ac9ebe6720f1fb9f14903b8d0390b0a73b2cce9499bad", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service/libpod-payload-6cc59e6fe6263371307ac9ebe6720f1fb9f14903b8d0390b0a73b2cce9499bad/memory.current", tmpdir);
    write_text_file(path, "6291456\n");
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service/libpod-payload-6cc59e6fe6263371307ac9ebe6720f1fb9f14903b8d0390b0a73b2cce9499bad/memory.stat", tmpdir);
    write_text_file(path, "anon 5242880\ninactive_file 1048576\n");
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service/libpod-payload-6cc59e6fe6263371307ac9ebe6720f1fb9f14903b8d0390b0a73b2cce9499bad/cpu.stat", tmpdir);
    write_text_file(path, "usage_usec 3456789\nuser_usec 2000000\n");

    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service/runtime", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service/runtime/cgroup.procs", tmpdir);
    write_text_file(path, "200\n");
    snprintf(path, sizeof(path), "%s/200", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/200/cmdline", tmpdir);
    write_binary_file(path, cmdline_fb, sizeof(cmdline_fb));

    /* Container 2: without conmon runtime/ dir -> fallback name from service unit */
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-caddy.service", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-caddy.service/libpod-payload-9999999999999999999999999999999999999999999999999999999999999999", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-caddy.service/libpod-payload-9999999999999999999999999999999999999999999999999999999999999999/memory.current", tmpdir);
    write_text_file(path, "12582912\n");
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-caddy.service/libpod-payload-9999999999999999999999999999999999999999999999999999999999999999/cpu.stat", tmpdir);
    write_text_file(path, "usage_usec 1500000\n");

    snprintf(cfg_missing, sizeof(cfg_missing), "%s/nonexistent-containers.json", tmpdir);

    ctx = flb_create();
    do_create(ctx,
            "podman_metrics",
            "path.config", cfg_missing,
            "discover_from_cgroups", "true",
            "scrape_on_start", "true",
            "path.sysfs", tmpdir,
            "path.procfs", tmpdir,
            NULL);
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);

    TEST_CHECK(get_counter_value(ctx, "usage_bytes", 3, fb_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 6291456.0) < 0.1);
    TEST_CHECK(get_gauge_value(ctx, "working_set_bytes", 3, fb_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 5242880.0) < 0.1);
    TEST_CHECK(get_gauge_value(ctx, "rss", 3, fb_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 5242880.0) < 0.1);
    TEST_CHECK(get_counter_value(ctx, "usage_seconds_total", 3, fb_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 3.456789) < 1e-6);

    TEST_CHECK(get_counter_value(ctx, "usage_bytes", 3, caddy_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 12582912.0) < 0.1);
    TEST_CHECK(get_counter_value(ctx, "usage_seconds_total", 3, caddy_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 1.5) < 1e-6);

    do_destroy(ctx);

    snprintf(path, sizeof(path), "%s/system.slice/polyglot-caddy.service/libpod-payload-9999999999999999999999999999999999999999999999999999999999999999/cpu.stat", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-caddy.service/libpod-payload-9999999999999999999999999999999999999999999999999999999999999999/memory.current", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-caddy.service/libpod-payload-9999999999999999999999999999999999999999999999999999999999999999", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-caddy.service", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/200/cmdline", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/200", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service/runtime/cgroup.procs", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service/runtime", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service/libpod-payload-6cc59e6fe6263371307ac9ebe6720f1fb9f14903b8d0390b0a73b2cce9499bad/cpu.stat", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service/libpod-payload-6cc59e6fe6263371307ac9ebe6720f1fb9f14903b8d0390b0a73b2cce9499bad/memory.stat", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service/libpod-payload-6cc59e6fe6263371307ac9ebe6720f1fb9f14903b8d0390b0a73b2cce9499bad/memory.current", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service/libpod-payload-6cc59e6fe6263371307ac9ebe6720f1fb9f14903b8d0390b0a73b2cce9499bad", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-fluent-bit.service", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/cgroup.controllers", tmpdir);
    unlink(path);
    rmdir(tmpdir);
}

void flb_test_ipm_conmon_cmdline_edge_cases() {
    char tmpdir[] = "/tmp/flb-podman-edge-XXXXXX";
    char path[512];
    char cfg_missing[512];
    double val = 0.0;
    flb_ctx_t *ctx;

    /* Truncated cmdline ending with "-c" and no trailing NUL or argument */
    const char bad_cmdline[] = { 'c', 'o', 'n', 'm', 'o', 'n', '\0', '-', 'n', '\0', '-', 'c' };
    char *fallback_labels[] = {
        "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd",
        "polyglot-o11y",
        "podman"
    };

    TEST_CHECK(mkdtemp(tmpdir) != NULL);

    snprintf(path, sizeof(path), "%s/cgroup.controllers", tmpdir);
    write_text_file(path, "cpu memory\n");
    snprintf(path, sizeof(path), "%s/system.slice", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-o11y.service", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-o11y.service/libpod-payload-dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-o11y.service/libpod-payload-dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd/memory.current", tmpdir);
    write_text_file(path, "524288\n");

    snprintf(path, sizeof(path), "%s/system.slice/polyglot-o11y.service/runtime", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-o11y.service/runtime/cgroup.procs", tmpdir);
    write_text_file(path, "300\n");
    snprintf(path, sizeof(path), "%s/300", tmpdir);
    TEST_CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/300/cmdline", tmpdir);
    write_binary_file(path, bad_cmdline, sizeof(bad_cmdline));

    snprintf(cfg_missing, sizeof(cfg_missing), "%s/nonexistent.json", tmpdir);

    ctx = flb_create();
    do_create(ctx,
            "podman_metrics",
            "path.config", cfg_missing,
            "discover_from_cgroups", "true",
            "scrape_on_start", "true",
            "path.sysfs", tmpdir,
            "path.procfs", tmpdir,
            NULL);
    TEST_CHECK(flb_start(ctx) == 0);
    sleep(1);

    /* Malformed "-n -c" must not hijack container name; falls back cleanly to service unit name */
    TEST_CHECK(get_counter_value(ctx, "usage_bytes", 3, fallback_labels, &val) == 0);
    TEST_CHECK(abs_diff(val, 524288.0) < 0.1);

    do_destroy(ctx);

    snprintf(path, sizeof(path), "%s/300/cmdline", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/300", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-o11y.service/runtime/cgroup.procs", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-o11y.service/runtime", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-o11y.service/libpod-payload-dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd/memory.current", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-o11y.service/libpod-payload-dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice/polyglot-o11y.service", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/system.slice", tmpdir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/cgroup.controllers", tmpdir);
    unlink(path);
    rmdir(tmpdir);
}

TEST_LIST = {
    {"regular", flb_test_ipm_regular},
    {"reversed", flb_test_ipm_reversed},
    {"no_config", flb_test_ipm_no_config},
    {"garbage_config", flb_test_ipm_garbage_config},
    {"no_sysfs_data", flb_test_ipm_no_sysfs},
    {"no_proc_data", flb_test_ipm_no_proc},
    {"garbage_data", flb_test_ipm_garbage},
    {"cgroup_v2", flb_test_ipm_cgroupv2},
    {"quadlet_cgroup_v2", flb_test_ipm_quadlet_cgroupv2},
    {"cgroup_v1_cpu_precision", flb_test_ipm_cgroupv1_cpu_precision},
    {"many_containers_dynamic_tokens", flb_test_ipm_many_containers_dynamic_tokens},
    {"empty_config", flb_test_ipm_empty_config},
    {"stale_container_eviction", flb_test_ipm_stale_container_eviction},
    {"quadlet_sqlite_no_config_json", flb_test_ipm_quadlet_sqlite_no_config_json},
    {"conmon_cmdline_edge_cases", flb_test_ipm_conmon_cmdline_edge_cases},
    {NULL, NULL}};

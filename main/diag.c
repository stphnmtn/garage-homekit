#include "diag.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <esp_log.h>
#include <esp_timer.h>

// About a week of door use now that only commands, events and session changes are logged.
#define RING_SIZE 32768

static char ring[RING_SIZE];
static size_t head;   // next write position
static bool wrapped;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t uart_vprintf;
static diag_status_fn status_fn;

static int hook(const char *fmt, va_list ap)
{
    char line[192];
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);
    if (n > (int)sizeof(line) - 1) {
        n = sizeof(line) - 1;
    }
    taskENTER_CRITICAL(&lock);
    for (int i = 0; i < n; i++) {
        ring[head++] = line[i];
        if (head == RING_SIZE) {
            head = 0;
            wrapped = true;
        }
    }
    taskEXIT_CRITICAL(&lock);
    return uart_vprintf(fmt, ap);
}

void diag_init(void) { uart_vprintf = esp_log_set_vprintf(hook); }

// The HomeKit SDK reports through printf, which bypasses the ring: its errors (pair-verify,
// decryption, lost connection) were invisible. The linker routes every printf here
// (--wrap=printf in CMakeLists.txt); kept lines go out as ESP_LOG lines, so they get a
// timestamp and land in the ring. SDK lines start with a colour escape: 35 marks the
// per-request trace (hap_http_debug_enable), anything else a levelled message.
static const char *SDK = "hap";
static unsigned hap_reads, hap_writes, hap_db_gets, hap_freed;
static int64_t hap_last_us = -1;

static void sdk_line(char *line)
{
    int colour = 0;
    if (line[0] == '\e' && line[1] == '[') {
        char *m = strchr(line, 'm');
        if (!m) {
            return;
        }
        colour = atoi(line + 4);  // "\e[1;NNm"
        line = m + 1;
    }
    char *end = strstr(line, "\e[");
    if (end) {
        *end = 0;
    }
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
        line[--n] = 0;
    }
    if (!n) {
        return;
    }
    if (colour == 35) {
        char *req = strstr(line, "HTTP Request ");
        if (req) {
            req += strlen("HTTP Request ");
            if (!strncmp(req, "GET /accessories", 16)) {
                hap_db_gets++;  // also what a LAN probe sends: counted, never logged
                return;
            }
            hap_last_us = esp_timer_get_time();
            if (!strncmp(req, "GET ", 4)) {
                hap_reads++;  // state reads can be frequent: counted only
                return;
            }
            hap_writes++;
        } else if (strncmp(line, "Data Received", 13) && !strstr(line, "Event message")) {
            return;  // response bodies
        }
        ESP_LOGI(SDK, "%s", line);
        return;
    }
    if (strstr(line, "Notification Sent")) {
        return;  // the trace's "Event message" line says the same, with the values
    }
    if (strstr(line, "HomeKit Session terminated")) {
        hap_freed++;
    }
    if (colour == 31) {
        ESP_LOGE(SDK, "%s", line);
    } else if (colour == 32) {
        ESP_LOGW(SDK, "%s", line);
    } else {
        ESP_LOGI(SDK, "%s", line);
    }
}

int __wrap_printf(const char *fmt, ...)
{
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    sdk_line(line);
    return n;
}

void diag_hap_counters(diag_hap_t *c)
{
    c->reads = hap_reads;
    c->writes = hap_writes;
    c->db_gets = hap_db_gets;
    c->sessions_freed = hap_freed;
    c->idle_s = hap_last_us < 0 ? -1 : (int)((esp_timer_get_time() - hap_last_us) / 1000000);
}

static esp_err_t log_get(httpd_req_t *req)
{
    char *out = malloc(RING_SIZE);
    if (!out) {
        return httpd_resp_send_500(req);
    }
    size_t len;
    taskENTER_CRITICAL(&lock);
    if (wrapped) {
        memcpy(out, ring + head, RING_SIZE - head);
        memcpy(out + RING_SIZE - head, ring, head);
        len = RING_SIZE;
    } else {
        memcpy(out, ring, head);
        len = head;
    }
    taskEXIT_CRITICAL(&lock);
    httpd_resp_set_type(req, "text/plain");
    esp_err_t r = httpd_resp_send(req, out, len);
    free(out);
    return r;
}

static esp_err_t status_get(httpd_req_t *req)
{
    char out[512];
    status_fn(out, sizeof(out));
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, out);
}

void diag_register(httpd_handle_t srv, diag_status_fn status)
{
    if (!srv) {
        return;
    }
    status_fn = status;
    httpd_uri_t l = { .uri = "/log", .method = HTTP_GET, .handler = log_get };
    httpd_uri_t s = { .uri = "/status", .method = HTTP_GET, .handler = status_get };
    httpd_register_uri_handler(srv, &l);
    httpd_register_uri_handler(srv, &s);
}

/* REST calls to the hub. See hub_client.h.
 * SPDX-License-Identifier: MIT
 *
 * The esp_http_client use follows the pattern of src/bedside_clock/main/navidrome_client.c
 * (open, write, fetch headers, read), without TLS. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_http_client.h"
#include "esp_log.h"

#include "hub_client.h"
#include "settings.h"

static const char *TAG = "hub_client";

struct hub_stream {
    esp_http_client_handle_t client;
    hub_resp_t *resp;
    bool write_failed;
    bool is_head;
};

void hub_resp_init(hub_resp_t *resp, char *body, size_t body_cap)
{
    memset(resp, 0, sizeof(*resp));
    resp->status = -1;
    resp->body = body;
    resp->body_cap = body_cap;
    if (body != NULL && body_cap > 0) {
        body[0] = '\0';
    }
}

static esp_err_t http_event(esp_http_client_event_t *evt)
{
    hub_resp_t *r = evt->user_data;
    if (evt->event_id != HTTP_EVENT_ON_HEADER || r == NULL || evt->header_key == NULL || evt->header_value == NULL) {
        return ESP_OK;
    }
    if (strcasecmp(evt->header_key, "ETag") == 0) {
        bc_etag_unquote(evt->header_value, r->etag, sizeof(r->etag));
    } else if (strcasecmp(evt->header_key, "Upload-Offset") == 0) {
        char *end = NULL;
        unsigned long long v = strtoull(evt->header_value, &end, 10);
        if (end != evt->header_value) {
            r->upload_offset = (uint64_t)v;
            r->has_upload_offset = true;
        }
    } else if (strcasecmp(evt->header_key, "X-Complete") == 0) {
        r->has_complete = true;
        r->complete = strcmp(evt->header_value, "1") == 0;
    } else if (strcasecmp(evt->header_key, "X-Still-Time") == 0) {
        r->still_time = (uint64_t)strtoull(evt->header_value, NULL, 10);
    }
    return ESP_OK;
}

static esp_http_client_method_t method_of(const char *m)
{
    if (strcmp(m, "POST") == 0) {
        return HTTP_METHOD_POST;
    }
    if (strcmp(m, "PUT") == 0) {
        return HTTP_METHOD_PUT;
    }
    if (strcmp(m, "HEAD") == 0) {
        return HTTP_METHOD_HEAD;
    }
    if (strcmp(m, "DELETE") == 0) {
        return HTTP_METHOD_DELETE;
    }
    return HTTP_METHOD_GET;
}

static esp_http_client_handle_t make_client(const hub_req_t *req, hub_resp_t *resp)
{
    settings_t set;
    settings_get(&set);
    if (set.hub_url[0] == '\0' || set.dev_id[0] == '\0' || set.dev_key[0] == '\0') {
        return NULL;
    }
    size_t url_len = strlen(set.hub_url) + strlen("/api/v1") + strlen(req->path) + 1;
    char *url = malloc(url_len);
    if (url == NULL) {
        return NULL;
    }
    snprintf(url, url_len, "%s/api/v1%s", set.hub_url, req->path);
    esp_http_client_config_t cfg = {
        .url = url,
        .method = method_of(req->method),
        .timeout_ms = req->timeout_ms > 0 ? req->timeout_ms : HUB_TIMEOUT_MS,
        .event_handler = http_event,
        .user_data = resp,
        .buffer_size = 2048,
        .buffer_size_tx = 1536,
        .disable_auto_redirect = true,
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    free(url);
    if (c == NULL) {
        memset(set.dev_key, 0, sizeof(set.dev_key));
        memset(set.wifi_pass, 0, sizeof(set.wifi_pass));
        return NULL;
    }
    esp_http_client_set_header(c, "X-Device-Id", set.dev_id);
    esp_http_client_set_header(c, "X-Api-Key", set.dev_key);
    memset(set.dev_key, 0, sizeof(set.dev_key));
    memset(set.wifi_pass, 0, sizeof(set.wifi_pass));
    if (req->if_none_match != NULL && req->if_none_match[0] != '\0') {
        char q[BC_ETAG_MAX + 3];
        snprintf(q, sizeof(q), "\"%s\"", req->if_none_match);
        esp_http_client_set_header(c, "If-None-Match", q);
    }
    if (req->content_type != NULL) {
        esp_http_client_set_header(c, "Content-Type", req->content_type);
    }
    if (req->x_volume != NULL) {
        esp_http_client_set_header(c, "X-Volume", req->x_volume);
    }
    if (req->upload_length != NULL) {
        esp_http_client_set_header(c, "Upload-Length", req->upload_length);
    }
    if (req->crc32 != NULL) {
        esp_http_client_set_header(c, "X-Clip-Crc32", req->crc32);
    }
    return c;
}

/* Headers and (unless HEAD) the body into resp. */
static void read_answer(esp_http_client_handle_t c, hub_resp_t *resp, bool is_head)
{
    int64_t cl = esp_http_client_fetch_headers(c);
    if (cl < 0) {
        resp->status = -1;
        return;
    }
    int status = esp_http_client_get_status_code(c);
    if (status <= 0) {
        resp->status = -1;
        return;
    }
    resp->status = status;
    if (is_head || resp->body == NULL || resp->body_cap == 0) {
        return;
    }
    size_t len = 0;
    for (;;) {
        if (len + 1 >= resp->body_cap) {
            char drain[64];
            resp->body_truncated = esp_http_client_read(c, drain, sizeof(drain)) > 0;
            break;
        }
        int n = esp_http_client_read(c, resp->body + len, (int)(resp->body_cap - 1 - len));
        if (n <= 0) {
            break;
        }
        len += (size_t)n;
    }
    resp->body[len] = '\0';
    resp->body_len = len;
}

esp_err_t hub_request(const hub_req_t *req, hub_resp_t *resp)
{
    resp->status = -1;
    esp_http_client_handle_t c = make_client(req, resp);
    if (c == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = esp_http_client_open(c, (int)req->body_len);
    if (err == ESP_OK && req->body_len > 0) {
        const char *p = req->body;
        size_t left = req->body_len;
        while (left > 0) {
            int n = esp_http_client_write(c, p, (int)left);
            if (n <= 0) {
                break;          /* the hub may still have answered: read it */
            }
            p += n;
            left -= (size_t)n;
        }
    }
    if (err == ESP_OK) {
        read_answer(c, resp, strcmp(req->method, "HEAD") == 0);
    } else {
        ESP_LOGD(TAG, "%s %s: %s", req->method, req->path, esp_err_to_name(err));
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return resp->status > 0 ? ESP_OK : ESP_FAIL;
}

hub_stream_t *hub_stream_open(const hub_req_t *req, size_t content_length, hub_resp_t *resp)
{
    resp->status = -1;
    hub_stream_t *s = calloc(1, sizeof(*s));
    if (s == NULL) {
        return NULL;
    }
    s->resp = resp;
    s->is_head = strcmp(req->method, "HEAD") == 0;
    s->client = make_client(req, resp);
    if (s->client == NULL) {
        free(s);
        return NULL;
    }
    if (esp_http_client_open(s->client, (int)content_length) != ESP_OK) {
        esp_http_client_cleanup(s->client);
        free(s);
        return NULL;
    }
    return s;
}

bool hub_stream_write(hub_stream_t *s, const void *buf, size_t len)
{
    if (s->write_failed) {
        return false;
    }
    const char *p = buf;
    while (len > 0) {
        int n = esp_http_client_write(s->client, p, (int)len);
        if (n <= 0) {
            s->write_failed = true;
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

void hub_stream_finish(hub_stream_t *s)
{
    /* Even after a failed write the hub may have answered early (wrong offset, already held)
     * and closed; its answer may still be readable (display_protocol.py's put()). */
    read_answer(s->client, s->resp, s->is_head);
    esp_http_client_close(s->client);
    esp_http_client_cleanup(s->client);
    free(s);
}

void hub_stream_abort(hub_stream_t *s)
{
    esp_http_client_close(s->client);
    esp_http_client_cleanup(s->client);
    free(s);
}

bool hub_client_configured(void)
{
    return settings_provisioned();
}

bool hub_client_ws_uri(const char *path, char *out, size_t cap)
{
    settings_t set;
    settings_get(&set);
    char host[64];
    int port = 80;
    if (!settings_parse_hub_url(set.hub_url, host, sizeof(host), &port)) {
        return false;
    }
    int n = snprintf(out, cap, "ws://%s:%d%s", host, port, path != NULL && path[0] == '/' ? path : "/api/v1/device/ws");
    return n > 0 && (size_t)n < cap;
}
